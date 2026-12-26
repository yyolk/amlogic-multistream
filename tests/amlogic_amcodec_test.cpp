#include "amlogic_amcodec_decoder.h"
#include "amvideo_renderer.h"
#include "stream_manager.h"
#include "stream_player.h"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef FFMPEG_CLI
#define FFMPEG_CLI ""
#endif

namespace {

constexpr int kSkip = 77;
int g_failed = 0;

void check(bool cond, const char* expr, const char* file, int line) {
    if (!cond) {
        std::cerr << "FAIL " << file << ":" << line << " " << expr << "\n";
        ++g_failed;
    }
}

#define CHECK(cond) check(static_cast<bool>(cond), #cond, __FILE__, __LINE__)

class TempDir {
public:
    TempDir()
        : path_(std::filesystem::temp_directory_path() /
                ("amlogic-amcodec-test-" + std::to_string(static_cast<long long>(::getpid())))) {
        std::filesystem::remove_all(path_);
        std::filesystem::create_directories(path_);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

std::string readFile(const std::filesystem::path& path) {
    std::ifstream in(path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void writeFile(const std::filesystem::path& path, const std::string& content) {
    std::ofstream out(path, std::ios::trunc);
    out << content;
}

std::string ffmpegBinary() {
    const char* configured = FFMPEG_CLI;
    if (configured != nullptr && configured[0] != '\0') {
        return configured;
    }
    return "ffmpeg";
}

int runCmd(const std::vector<std::string>& args, const std::filesystem::path& logFile) {
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const std::string& a : args) {
        argv.push_back(const_cast<char*>(a.c_str()));
    }
    argv.push_back(nullptr);

    const pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        const int fd = ::open(logFile.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd != STDOUT_FILENO && fd != STDERR_FILENO) {
                ::close(fd);
            }
        }
        execvp(argv[0], argv.data());
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status)) {
        return -1;
    }
    return WEXITSTATUS(status);
}

// Fake AmcodecOps recording every call, enforcing STREAM_TYPE_FRAME / Annex-B
// checks, and simulating /dev/video10 DQBUF/QBUF, EAGAIN stalls, and wedged
// codec_close() inside quiesce().
class FakeAmcodecOps : public AmcodecOps {
public:
    struct ReadyPicture {
        uint32_t index = 0;
        uint64_t ptsUs64 = 0;
    };

    int codecInit(amcodec::CodecPara* para) override {
        std::lock_guard<std::mutex> lock(mu);
        ++initCalls;
        lastPara = *para;
        if (failInit) {
            return -1;
        }
        para->handle = 101;
        para->cntl_handle = 102;
        return 0;
    }

    int codecClose(amcodec::CodecPara*) override {
        {
            std::lock_guard<std::mutex> lock(mu);
            ++closeCalls;
            closeThreadIds.push_back(std::this_thread::get_id());
            inClose = true;
        }
        cv.notify_all();
        if (blockClose.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> lock(mu);
            cv.wait(lock, [&] { return releaseClose; });
        }
        {
            std::lock_guard<std::mutex> lock(mu);
            inClose = false;
            ++closeCompleted;
        }
        cv.notify_all();
        return 0;
    }

    int codecWrite(amcodec::CodecPara*, void* buf, int len) override {
        if (stallWrites.load(std::memory_order_acquire)) {
            {
                std::lock_guard<std::mutex> lock(mu);
                ++writeEagainCalls;
            }
            cv.notify_all();
            errno = EAGAIN;
            return -1;
        }
        std::lock_guard<std::mutex> lock(mu);
        ++writeCalls;
        totalBytesWritten += static_cast<size_t>(len);
        const auto* bytes = static_cast<const uint8_t*>(buf);
        if (len >= 4 && bytes[0] == 0 && bytes[1] == 0 && bytes[2] == 0 && bytes[3] == 1) {
            ++annexBPackets;
        } else if (len >= 3 && bytes[0] == 0 && bytes[1] == 0 && bytes[2] == 1) {
            ++annexBPackets;
        }
        // Produce a ready decoded picture on /dev/video10 for each ES packet
        // (skipping header-only writes that had no PTS check-in).
        if (hasCheckedInPts) {
            readyQueue.push_back(ReadyPicture{nextIndex++, lastPtsUs64});
            hasCheckedInPts = false;
        }
        return len;
    }

    int codecCheckinPtsUs64(amcodec::CodecPara*, uint64_t ptsUs64) override {
        std::lock_guard<std::mutex> lock(mu);
        ++ptsCheckinCalls;
        lastPtsUs64 = ptsUs64;
        hasCheckedInPts = true;
        return 0;
    }

    int codecGetVbufState(amcodec::CodecPara*, amcodec::BufStatus* status) override {
        status->size = 1024 * 1024;
        status->data_len = 0;
        status->free_len = 1024 * 1024;
        status->read_pointer = 0;
        status->write_pointer = 0;
        return 0;
    }

    int codecSetCntlMode(amcodec::CodecPara*, unsigned int mode) override {
        std::lock_guard<std::mutex> lock(mu);
        ++cntlModeCalls;
        lastCntlMode = mode;
        return 0;
    }

    int codecGetVdecInfo(amcodec::CodecPara*, amcodec::VdecInfo* info) override {
        std::memset(info, 0, sizeof(*info));
        std::lock_guard<std::mutex> lock(mu);
        info->frame_width = reportedWidth;
        info->frame_height = reportedHeight;
        return 0;
    }

    int openVideoDevice(const std::string& path) override {
        std::lock_guard<std::mutex> lock(mu);
        ++videoOpens;
        lastVideoPath = path;
        if (failVideoOpen) {
            errno = ENOENT;
            return -1;
        }
        return 77;
    }

    void closeVideoDevice(int fd) override {
        std::lock_guard<std::mutex> lock(mu);
        ++videoCloses;
        lastClosedVideoFd = fd;
    }

    int dequeueVideoFrame(int, uint32_t& index, uint64_t& ptsUs64) override {
        std::lock_guard<std::mutex> lock(mu);
        ++dqbufCalls;
        if (readyQueue.empty()) {
            return EAGAIN;
        }
        const ReadyPicture pic = readyQueue.front();
        readyQueue.pop_front();
        index = pic.index;
        ptsUs64 = pic.ptsUs64;
        return 0;
    }

    int queueVideoFrame(int, uint32_t index, bool drop) override {
        std::lock_guard<std::mutex> lock(mu);
        ++qbufCalls;
        if (drop) {
            ++qbufDropCalls;
        }
        lastQbufIndex = index;
        return 0;
    }

    void unblockClose() {
        {
            std::lock_guard<std::mutex> lock(mu);
            releaseClose = true;
        }
        cv.notify_all();
    }

    std::mutex mu;
    std::condition_variable cv;
    amcodec::CodecPara lastPara{};
    bool failInit = false;
    bool failVideoOpen = false;
    std::atomic<bool> stallWrites{false};
    std::atomic<bool> blockClose{false};
    bool releaseClose = false;
    bool inClose = false;
    unsigned int reportedWidth = 0;
    unsigned int reportedHeight = 0;

    int initCalls = 0;
    int closeCalls = 0;
    int closeCompleted = 0;
    int writeCalls = 0;
    int writeEagainCalls = 0;
    int annexBPackets = 0;
    int ptsCheckinCalls = 0;
    int cntlModeCalls = 0;
    unsigned int lastCntlMode = 99;
    int videoOpens = 0;
    int videoCloses = 0;
    int lastClosedVideoFd = -1;
    int dqbufCalls = 0;
    int qbufCalls = 0;
    int qbufDropCalls = 0;
    uint32_t lastQbufIndex = 0;
    size_t totalBytesWritten = 0;
    uint64_t lastPtsUs64 = 0;
    bool hasCheckedInPts = false;
    uint32_t nextIndex = 0;
    std::string lastVideoPath;
    std::deque<ReadyPicture> readyQueue;
    std::vector<std::thread::id> closeThreadIds;
};

template <typename Pred>
bool waitUntil(Pred pred, int timeoutMs = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred();
}

void testMissingLibraryFailure() {
    // 1. Default search ("libamcodec.so") on a normal Linux host must fail
    //    cleanly in open() without crashing or leaking, and quiesce()/close()
    //    must be safe no-ops.
    {
        AmlogicAmcodecDecoder decoder;
        CHECK(decoder.isHardware());
        CHECK(decoder.outputFormat() == FramePixelFormat::SelfPresented);
        CHECK(!decoder.open("http://127.0.0.1:1/missing.m3u8"));
        CHECK(decoder.lastError().find("libamcodec.so") != std::string::npos);
        DecodedFrame frame;
        CHECK(!decoder.readFrame(frame));
        decoder.abort();
        decoder.quiesce();
        decoder.close();
        decoder.close();
    }

    // 2. Explicit nonexistent library path.
    {
        AmlogicAmcodecOptions opts;
        opts.libraryPath = "/nonexistent/path/libamcodec_does_not_exist.so";
        AmlogicAmcodecDecoder decoder(opts);
        CHECK(!decoder.open("http://127.0.0.1:1/missing.m3u8"));
        CHECK(!decoder.lastError().empty());
        decoder.close();
    }

    // 3. Existing shared library that lacks libamcodec symbols (libc/libm)
    //    must fail cleanly on missing required symbol.
    {
        AmlogicAmcodecOptions opts;
        opts.libraryPath = "libm.so.6";
        AmlogicAmcodecDecoder decoder(opts);
        CHECK(!decoder.open("http://127.0.0.1:1/missing.m3u8"));
        CHECK(decoder.lastError().find("missing required libamcodec symbol") != std::string::npos);
        decoder.close();
    }
}

void testWithFixtures(const std::filesystem::path& hlsPath,
                      const std::filesystem::path& mp4Path,
                      const std::filesystem::path& mjpegPath,
                      const std::filesystem::path& sysfsVideoDir,
                      const std::filesystem::path& sysfsTsyncDir) {
    // 1. Local H.264 HLS fixture through FakeAmcodecOps + AmvideoRenderer.
    {
        auto ops = std::make_shared<FakeAmcodecOps>();
        ops->reportedWidth = 160;
        ops->reportedHeight = 120;

        AmlogicAmcodecOptions opts;
        opts.ops = ops;
        opts.videoDevicePath = "/dev/video10";
        opts.sysfsVideoRoot = sysfsVideoDir.string();
        opts.sysfsTsyncRoot = sysfsTsyncDir.string();
        opts.enforceSingleInstance = true;

        AmlogicAmcodecDecoder decoder(opts);
        decoder.setAllowLocalFile(true);
        CHECK(decoder.open(hlsPath.string()));
        CHECK(ops->initCalls == 1);
        CHECK(ops->videoOpens == 1);
        CHECK(ops->lastVideoPath == "/dev/video10");
        CHECK(ops->lastPara.stream_type == amcodec::kStreamTypeEsVideo);
        CHECK(ops->lastPara.dec_mode == amcodec::kDecModeFrame);
        CHECK(ops->lastPara.video_path == amcodec::kFrameBasePathAmlvideoAmvideo);
        CHECK(ops->lastPara.display_mode == amcodec::kDisplayModeAmvideo);
        CHECK(ops->lastPara.has_video == 1);
        CHECK(ops->lastPara.has_audio == 0);
        CHECK(ops->lastPara.noblock == 1);
        CHECK(ops->lastPara.video_type == amcodec::kVFormatH264);
        CHECK(ops->lastPara.am_sysinfo.format == amcodec::kVideoDecFormatH264);
        CHECK(ops->lastPara.am_sysinfo.width == 160);
        CHECK(ops->lastPara.am_sysinfo.height == 120);
        CHECK(readFile(sysfsTsyncDir / "enable") == "0\n");
        CHECK(readFile(sysfsVideoDir / "freerun_mode") == "1\n");

        // Stage-1 single-instance guard rejects a second concurrent decoder.
        {
            AmlogicAmcodecDecoder second(opts);
            second.setAllowLocalFile(true);
            CHECK(!second.open(hlsPath.string()));
            CHECK(second.lastError().find("slot busy") != std::string::npos);
        }

        AmvideoRenderer renderer(sysfsVideoDir.string());
        CHECK(renderer.init(1920, 1080));

        DecodedFrame frame;
        int got = 0;
        for (int i = 0; i < 3; ++i) {
            if (!decoder.readFrame(frame)) {
                break;
            }
            CHECK(frame.format == FramePixelFormat::SelfPresented);
            CHECK(frame.width == 160 && frame.height == 120);
            CHECK(frame.data[0] == nullptr);
            CHECK(renderer.present(frame, LayoutEngine::Rect{0, 0, 1920, 1080}));
            ++got;
        }
        CHECK(got == 3);
        CHECK(ops->writeCalls >= 3);
        CHECK(ops->annexBPackets >= 3);
        CHECK(ops->ptsCheckinCalls >= 3);
        CHECK(ops->dqbufCalls >= 3);
        CHECK(ops->qbufCalls >= 3);
        CHECK(readFile(sysfsVideoDir / "axis") == "240 0 1679 1079\n");
        CHECK(readFile(sysfsVideoDir / "disable_video") == "0\n");

        // quiesce() closes codec + /dev/video10 + restores sysfs once;
        // subsequent close() does NOT double-call codec_close or closeVideo.
        decoder.quiesce();
        CHECK(ops->closeCalls == 1);
        CHECK(ops->videoCloses == 1);
        CHECK(ops->lastClosedVideoFd == 77);
        CHECK(readFile(sysfsTsyncDir / "enable") == "1\n");
        CHECK(readFile(sysfsVideoDir / "disable_video") == "1\n");

        decoder.close();
        CHECK(ops->closeCalls == 1);
        CHECK(ops->videoCloses == 1);
        renderer.shutdown();
    }

    // 2. H.264 MP4 (avcC) triggers h264_mp4toannexb BSF and produces Annex-B packets.
    {
        auto ops = std::make_shared<FakeAmcodecOps>();
        AmlogicAmcodecOptions opts;
        opts.ops = ops;
        opts.sysfsVideoRoot = sysfsVideoDir.string();
        opts.sysfsTsyncRoot = sysfsTsyncDir.string();

        AmlogicAmcodecDecoder decoder(opts);
        decoder.setAllowLocalFile(true);
        CHECK(decoder.open(mp4Path.string()));
        DecodedFrame frame;
        CHECK(decoder.readFrame(frame));
        CHECK(frame.format == FramePixelFormat::SelfPresented);
        CHECK(ops->annexBPackets >= 1);
        decoder.close();
        CHECK(ops->closeCalls == 1);
        CHECK(ops->videoCloses == 1);
    }

    // 3. Unsupported codec (MJPEG) rejected cleanly before opening /dev/video10.
    {
        auto ops = std::make_shared<FakeAmcodecOps>();
        AmlogicAmcodecOptions opts;
        opts.ops = ops;
        opts.sysfsVideoRoot = sysfsVideoDir.string();
        opts.sysfsTsyncRoot = sysfsTsyncDir.string();

        AmlogicAmcodecDecoder decoder(opts);
        decoder.setAllowLocalFile(true);
        CHECK(!decoder.open(mjpegPath.string()));
        CHECK(ops->videoOpens == 0);
        CHECK(ops->initCalls == 0);
        decoder.close();
    }

    // 4. Failed codec_init cleans up /dev/video10 and releases hardware slot.
    {
        auto ops = std::make_shared<FakeAmcodecOps>();
        ops->failInit = true;
        AmlogicAmcodecOptions opts;
        opts.ops = ops;
        opts.sysfsVideoRoot = sysfsVideoDir.string();
        opts.sysfsTsyncRoot = sysfsTsyncDir.string();

        AmlogicAmcodecDecoder decoder(opts);
        decoder.setAllowLocalFile(true);
        CHECK(!decoder.open(hlsPath.string()));
        CHECK(ops->videoOpens == 1);
        CHECK(ops->videoCloses == 1);
        CHECK(ops->closeCalls == 0);

        // Slot was released: a healthy open immediately succeeds.
        ops->failInit = false;
        AmlogicAmcodecDecoder second(opts);
        second.setAllowLocalFile(true);
        CHECK(second.open(hlsPath.string()));
        second.close();
    }

    // 5. abort() from another thread unblocks a stalled codec_write (EAGAIN)
    //    within ~100 ms via eventfd wake_fd_ (no sleep_for, no ioctl in abort()).
    {
        auto ops = std::make_shared<FakeAmcodecOps>();
        ops->stallWrites.store(true, std::memory_order_release);
        AmlogicAmcodecOptions opts;
        opts.ops = ops;
        opts.sysfsVideoRoot = sysfsVideoDir.string();
        opts.sysfsTsyncRoot = sysfsTsyncDir.string();
        opts.stallTimeoutMs = 5000;

        AmlogicAmcodecDecoder decoder(opts);
        decoder.setAllowLocalFile(true);
        CHECK(decoder.open(hlsPath.string()));

        std::atomic<bool> readReturned{false};
        std::atomic<bool> readOk{true};
        std::thread reader([&] {
            DecodedFrame frame;
            readOk.store(decoder.readFrame(frame));
            readReturned.store(true);
        });

        CHECK(waitUntil([&] {
            std::lock_guard<std::mutex> lock(ops->mu);
            return ops->writeEagainCalls >= 1;
        }));

        const auto abortAt = std::chrono::steady_clock::now();
        decoder.abort();
        reader.join();
        const auto wakeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - abortAt)
                                .count();
        CHECK(readReturned.load());
        CHECK(!readOk.load());
        CHECK(wakeMs < 500);
        decoder.close();
    }

    // 6. StreamPlayer + AmvideoRenderer integration: codec_close runs inside
    //    quiesce() on the worker thread (NOT tick thread), and a wedged
    //    codec_close stays on the reaper without blocking tick().
    {
        auto ops = std::make_shared<FakeAmcodecOps>();
        ops->blockClose.store(true, std::memory_order_release);
        const auto tickThreadId = std::this_thread::get_id();

        StreamManager streams;
        AmvideoRenderer renderer(sysfsVideoDir.string());
        StreamPlayer player(
            streams, renderer,
            [ops, sysfsVideoDir, sysfsTsyncDir, hlsPath]() -> std::unique_ptr<DecoderBackend> {
                AmlogicAmcodecOptions opts;
                opts.ops = ops;
                opts.sysfsVideoRoot = sysfsVideoDir.string();
                opts.sysfsTsyncRoot = sysfsTsyncDir.string();
                opts.enforceSingleInstance = true;
                struct LocalFixtureWrapper : public AmlogicAmcodecDecoder {
                    std::string localPath;
                    LocalFixtureWrapper(AmlogicAmcodecOptions o, std::string p)
                        : AmlogicAmcodecDecoder(std::move(o)), localPath(std::move(p)) {
                        setAllowLocalFile(true);
                    }
                    bool open(const std::string&) override {
                        return AmlogicAmcodecDecoder::open(localPath);
                    }
                };
                return std::make_unique<LocalFixtureWrapper>(opts, hlsPath.string());
            },
            1920, 1080);

        CHECK(player.init());
        CHECK(streams.addStream("cam1", "http://example/live.m3u8"));
        CHECK(waitUntil([&] {
            player.tick(true);
            return renderer.framesPresented() >= 1;
        }));
        CHECK(readFile(sysfsVideoDir / "axis") == "240 0 1679 1079\n");

        // Stop playback -> worker enters quiesce() -> blocks in FakeAmcodecOps::codecClose.
        CHECK(player.tick(false) == 0);
        CHECK(waitUntil([&] {
            std::lock_guard<std::mutex> lock(ops->mu);
            return ops->inClose;
        }));
        {
            std::lock_guard<std::mutex> lock(ops->mu);
            CHECK(ops->closeCalls == 1);
            CHECK(ops->closeThreadIds.size() == 1);
            CHECK(ops->closeThreadIds[0] != tickThreadId);
        }
        // Tick thread stays non-blocking and drain() reports busy.
        CHECK(!player.drain(std::chrono::milliseconds(50)));

        // Unblock codec_close -> worker exits cleanly, drain() returns true,
        // close() on tick does not call codec_close a second time.
        ops->unblockClose();
        CHECK(player.drain(std::chrono::milliseconds(2000)));
        {
            std::lock_guard<std::mutex> lock(ops->mu);
            CHECK(ops->closeCalls == 1);
            CHECK(ops->closeCompleted == 1);
            CHECK(ops->videoCloses == 1);
        }
    }
}

}  // namespace

int main() {
    testMissingLibraryFailure();

    TempDir tmp;
    const auto log = tmp.path() / "ffmpeg.log";
    const auto sysfsVideo = tmp.path() / "sys-video";
    const auto sysfsTsync = tmp.path() / "sys-tsync";
    std::filesystem::create_directories(sysfsVideo);
    std::filesystem::create_directories(sysfsTsync);
    writeFile(sysfsVideo / "axis", "0 0 0 0\n");
    writeFile(sysfsVideo / "disable_video", "1\n");
    writeFile(sysfsVideo / "freerun_mode", "0\n");
    writeFile(sysfsTsync / "enable", "1\n");

    const auto hls = tmp.path() / "local.m3u8";
    const auto segPattern = (tmp.path() / "seg-%03d.ts").string();
    const int genHls = runCmd(
        {ffmpegBinary(), "-y", "-loglevel", "error", "-f", "lavfi", "-i",
         "testsrc=size=160x120:rate=10:duration=0.6", "-c:v", "libx264", "-preset", "ultrafast",
         "-pix_fmt", "yuv420p", "-f", "hls", "-hls_time", "1", "-hls_list_size", "0",
         "-hls_segment_filename", segPattern, hls.string()},
        log);
    if (genHls == 127) {
        std::cout << "SKIP ffmpeg CLI not found (missing-library tests passed)\n";
        return g_failed == 0 ? kSkip : 1;
    }
    if (genHls != 0) {
        std::cerr << "failed to generate H.264 HLS fixture (exit " << genHls << ")\n"
                  << readFile(log);
        return 1;
    }

    const auto mp4 = tmp.path() / "avcc.mp4";
    const int genMp4 = runCmd(
        {ffmpegBinary(), "-y", "-loglevel", "error", "-f", "lavfi", "-i",
         "testsrc=size=160x120:rate=10:duration=0.4", "-c:v", "libx264", "-preset", "ultrafast",
         "-pix_fmt", "yuv420p", mp4.string()},
        log);
    if (genMp4 != 0) {
        std::cerr << "failed to generate H.264 MP4 fixture (exit " << genMp4 << ")\n"
                  << readFile(log);
        return 1;
    }

    const auto mjpeg = tmp.path() / "mjpeg.mp4";
    const int genMjpeg = runCmd(
        {ffmpegBinary(), "-y", "-loglevel", "error", "-f", "lavfi", "-i",
         "testsrc=size=160x120:rate=10:duration=0.2", "-c:v", "mjpeg", mjpeg.string()},
        log);
    if (genMjpeg != 0) {
        std::cerr << "failed to generate MJPEG fixture (exit " << genMjpeg << ")\n"
                  << readFile(log);
        return 1;
    }

    testWithFixtures(hls, mp4, mjpeg, sysfsVideo, sysfsTsync);

    if (g_failed != 0) {
        std::cerr << g_failed << " check(s) failed\n";
        return 1;
    }
    std::cout << "amlogic_amcodec_test passed\n";
    return 0;
}
