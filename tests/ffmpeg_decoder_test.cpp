#include "ffmpeg_decoder.h"

#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/log.h>
}

// Local software-decode smoke test. Generates a tiny fixture with the
// ffmpeg CLI and pulls one YUV420P frame through FfmpegDecoder.
// Exit 77 when the CLI is missing so ctest can mark the test skipped.
// FFmpeg dev libraries are required to link this binary; CMake omits the
// target when they are absent.
//
// The dual-variant case serves a master playlist on 127.0.0.1 from this
// process. It does not use an outside network. It fails if a later segment
// of the variant that was not selected is still requested.
//
// SURVIVING4 H1 / Nit F6: HLS masters with a TYPE=AUDIO rendition are
// rewritten to the first STREAM-INF before open (AUDIT12 D4). Masters with
// packed-audio STREAM-INF variants (ADTS, AC-3, E-AC-3, MP3) and no
// TYPE=AUDIO tag still open each variant inside hls.c under the copied
// format and codec whitelists; open() must succeed without whitelist errors
// and present a video frame.
//
// AUDIT4 A4 / Nit F5: a standalone song.mp3 with an ID3 APIC cover must not
// open, and streams marked AV_DISPOSITION_ATTACHED_PIC (in m4a/mp4 or
// HLS-wrapped audio) must be skipped by firstVideoStreamIndex().

#ifndef FFMPEG_CLI
#define FFMPEG_CLI ""
#endif

namespace {

int g_failures = 0;
const char* g_case = "";

void check(bool cond, const char* expr, int line) {
    if (cond) {
        return;
    }
    std::cerr << "FAIL " << g_case << " " << expr << " (" << __FILE__ << ":" << line << ")\n";
    ++g_failures;
}

#define CHECK(cond) check(static_cast<bool>(cond), #cond, __LINE__)

constexpr int kSkip = 77;

bool decoderTestsRequired() {
    const char* value = std::getenv("AMS_REQUIRE_DECODER_TESTS");
    return value != nullptr && std::string(value) == "1";
}
constexpr int kWidth = 160;
constexpr int kHeight = 120;

class TempDir {
public:
    TempDir()
        : path_(std::filesystem::temp_directory_path() /
                ("amlogic-ffmpeg-decoder-" + std::to_string(static_cast<long long>(::getpid())))) {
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

std::string* g_av_log_buf = nullptr;

void captureAvLogCallback(void* ptr, int level, const char* fmt, va_list vl) {
    if (level > AV_LOG_ERROR) {
        return;
    }
    char line[1024];
    int print_prefix = 1;
    av_log_format_line(ptr, level, fmt, vl, line, sizeof(line), &print_prefix);
    if (g_av_log_buf != nullptr) {
        g_av_log_buf->append(line);
    }
}

class AvLogCapture {
public:
    AvLogCapture() : prev_(g_av_log_buf) {
        g_av_log_buf = &buf_;
        av_log_set_callback(&captureAvLogCallback);
    }
    ~AvLogCapture() {
        g_av_log_buf = prev_;
        if (prev_ == nullptr) {
            av_log_set_callback(&av_log_default_callback);
        }
    }
    AvLogCapture(const AvLogCapture&) = delete;
    AvLogCapture& operator=(const AvLogCapture&) = delete;

    const std::string& str() const { return buf_; }

private:
    std::string buf_;
    std::string* prev_ = nullptr;
};

int countLogPath(const std::string& log, const std::string& path) {
    int count = 0;
    std::istringstream in(log);
    std::string line;
    while (std::getline(in, line)) {
        if (line == path) {
            ++count;
        }
    }
    return count;
}

// Returns the child exit status, 127 if the executable cannot be run, or -1
// on a fork/wait failure. stderr is captured in err_file.
int run(const std::vector<std::string>& args, const std::filesystem::path& err_file) {
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const std::string& arg : args) {
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);

    const pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        const int fd = ::open(err_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, STDERR_FILENO);
            if (fd != STDERR_FILENO) {
                ::close(fd);
            }
        }
        execvp(argv[0], argv.data());
        _exit(127);
    }

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        return -1;
    }
    if (!WIFEXITED(status)) {
        return -1;
    }
    return WEXITSTATUS(status);
}

std::string ffmpegBinary() {
    const char* configured = FFMPEG_CLI;
    if (configured != nullptr && configured[0] != '\0') {
        return configured;
    }
    return "ffmpeg";
}

bool encoderMissing(const std::string& log) {
    const bool unknown = log.find("Unknown encoder") != std::string::npos;
    const bool not_found = log.find("not found") != std::string::npos;
    return unknown || (not_found && log.find("libx264") != std::string::npos);
}

void expectYuv420(const DecodedFrame& frame) {
    CHECK(frame.format == FramePixelFormat::Yuv420p);
    CHECK(frame.width == kWidth);
    CHECK(frame.height == kHeight);
    CHECK(frame.data[0] != nullptr);
    CHECK(frame.data[1] != nullptr);
    CHECK(frame.data[2] != nullptr);
    CHECK(frame.linesize[0] >= frame.width);
    const int chroma_w = (frame.width + 1) / 2;
    CHECK(frame.linesize[1] >= chroma_w);
    CHECK(frame.linesize[2] >= chroma_w);
    if (frame.data[0] == nullptr || frame.data[1] == nullptr || frame.data[2] == nullptr) {
        return;
    }
    // Touch the planes so a bad pointer fails here instead of looking valid.
    const volatile uint8_t y = frame.data[0][0];
    const volatile uint8_t u = frame.data[1][0];
    const volatile uint8_t v = frame.data[2][0];
    (void)y;
    (void)u;
    (void)v;
}

void testDecode(const std::string& url) {
    FfmpegDecoder decoder;
    CHECK(decoder.isHardware() == false);
    // Without the CLI allowance a local path must not reach the demuxer.
    CHECK(!decoder.open(url));
    decoder.setAllowLocalFile(true);

    const bool opened = decoder.open(url);
    CHECK(opened);
    CHECK(decoder.isHardware() == false);
    if (!opened) {
        decoder.close();
        return;
    }

    int got = 0;
    for (; got < 32; ++got) {
        DecodedFrame frame;
        if (!decoder.readFrame(frame)) {
            break;
        }
        expectYuv420(frame);
    }
    CHECK(got >= 1);
    CHECK(got < 32);

    decoder.close();
    decoder.close();

    CHECK(decoder.open(url));
    DecodedFrame again;
    CHECK(decoder.readFrame(again));
    expectYuv420(again);
    decoder.close();
}

// One-connection-at-a-time HTTP/1.1 server. Enough for libavformat's HLS
// client against files in root. Every request path is appended to log_path.
struct LocalHttp {
    pid_t pid = -1;
    int port = 0;

    LocalHttp() = default;
    LocalHttp(const LocalHttp&) = delete;
    LocalHttp& operator=(const LocalHttp&) = delete;
    LocalHttp(LocalHttp&& other) noexcept : pid(other.pid), port(other.port) {
        other.pid = -1;
        other.port = 0;
    }
    LocalHttp& operator=(LocalHttp&& other) noexcept {
        if (this != &other) {
            stop();
            pid = other.pid;
            port = other.port;
            other.pid = -1;
            other.port = 0;
        }
        return *this;
    }

    ~LocalHttp() { stop(); }

    void stop() {
        if (pid <= 0) {
            return;
        }
        kill(pid, SIGTERM);
        int status = 0;
        waitpid(pid, &status, 0);
        pid = -1;
    }
};

bool startsWith(const std::string& value, const char* prefix) {
    const std::string p(prefix);
    return value.size() >= p.size() && value.compare(0, p.size(), p) == 0;
}

void appendLog(const std::filesystem::path& log_path, const std::string& path) {
    const int fd = ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        return;
    }
    const std::string line = path + "\n";
    const ssize_t n = ::write(fd, line.data(), line.size());
    ::close(fd);
    (void)n;
}

std::string readRequest(int fd) {
    std::string data;
    char buf[2048];
    while (data.find("\r\n\r\n") == std::string::npos && data.size() < 65536) {
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, 2000);
        if (pr <= 0) {
            break;
        }
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        data.append(buf, static_cast<size_t>(n));
    }
    return data;
}

std::string requestRawUrl(const std::string& headers) {
    const auto line_end = headers.find("\r\n");
    const std::string line = headers.substr(0, line_end == std::string::npos ? headers.size() : line_end);
    if (!startsWith(line, "GET ")) {
        return {};
    }
    const auto sp = line.find(' ', 4);
    if (sp == std::string::npos) {
        return {};
    }
    std::string url = line.substr(4, sp - 4);
    const auto scheme = url.find("://");
    if (scheme != std::string::npos) {
        const auto slash = url.find('/', scheme + 3);
        url = slash == std::string::npos ? "/" : url.substr(slash);
    }
    return url;
}

std::string requestPath(const std::string& headers) {
    std::string url = requestRawUrl(headers);
    const auto query = url.find('?');
    if (query != std::string::npos) {
        url = url.substr(0, query);
    }
    return url;
}

bool safeRelative(const std::string& url, std::filesystem::path& rel) {
    if (url.empty() || url[0] != '/') {
        return false;
    }
    rel = std::filesystem::path(url.substr(1));
    for (const std::filesystem::path& part : rel) {
        if (part == "..") {
            return false;
        }
    }
    return true;
}

void rstClose(int fd) {
    linger lin{};
    lin.l_onoff = 1;
    lin.l_linger = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &lin, sizeof(lin));
    ::close(fd);
}

std::string mpegTsSyncPrefix() {
    std::string body(377, 'X');
    body[0] = body[188] = body[376] = static_cast<char>(0x47);
    return body;
}

std::string ftypPrefix() {
    std::string body(32, '\0');
    body[4] = 'f';
    body[5] = 't';
    body[6] = 'y';
    body[7] = 'p';
    return body;
}

void sendAll(int fd, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        const ssize_t n = ::write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (n == 0) {
            return;
        }
        off += static_cast<size_t>(n);
    }
}

void sendResponse(int fd, int status, const std::string& body, const char* content_type) {
    const char* text = status == 200 ? "OK" : "Not Found";
    std::ostringstream hdr;
    hdr << "HTTP/1.1 " << status << " " << text
        << "\r\nContent-Length: " << body.size()
        << "\r\nContent-Type: " << content_type
        << "\r\nConnection: close\r\n\r\n";
    const std::string header = hdr.str();
    sendAll(fd, header.data(), header.size());
    if (!body.empty()) {
        sendAll(fd, body.data(), body.size());
    }
}

[[noreturn]] void serveLoop(int listen_fd,
                            const std::filesystem::path& root,
                            const std::filesystem::path& log_path) {
    ::signal(SIGPIPE, SIG_IGN);
    while (true) {
        const int client = ::accept(listen_fd, nullptr, nullptr);
        if (client < 0) {
            if (errno == EINTR) {
                continue;
            }
            _exit(0);
        }
        const std::string headers = readRequest(client);
        const std::string rawUrl = requestRawUrl(headers);
        const std::string url = requestPath(headers);
        if (!rawUrl.empty()) {
            appendLog(log_path, rawUrl);
        }
        auto sendBody = [&](const std::string& payload, const char* type) {
            sendResponse(client, 200, payload, type);
            ::close(client);
        };
        if (rawUrl == "/d4-query.m3u8?x=1") {
            std::ifstream in(root / "d4-id3-media.m3u8");
            std::ostringstream ss;
            ss << in.rdbuf();
            sendBody(ss.str(), "application/vnd.apple.mpegurl");
            continue;
        }
        if (rawUrl == "/dotdot/../id3/media.m3u8") {
            std::ifstream in(root / "d4-video.m3u8");
            std::ostringstream ss;
            ss << in.rdbuf();
            sendBody(ss.str(), "application/vnd.apple.mpegurl");
            continue;
        }
        std::filesystem::path rel;
        std::string body;
        bool ok = !url.empty() && safeRelative(url, rel);
        if (ok && rel == "seg.ts") {
            const char* redir =
                "HTTP/1.1 302 Found\r\nLocation: /d4-space.m3u8\r\n"
                "Content-Length: 0\r\nConnection: close\r\n\r\n";
            sendAll(client, redir, std::char_traits<char>::length(redir));
            ::close(client);
            continue;
        }
        if (ok && rel == "failpeek.m3u8") {
            static int failpeek_hits = 0;
            if (failpeek_hits++ == 0) {
                ::close(client);
                continue;
            }
        }
        if (ok && rel == "garbage.m3u8") {
            static int garbage_hits = 0;
            if (garbage_hits++ == 0) {
                sendResponse(client, 200, "X", "application/vnd.apple.mpegurl");
                ::close(client);
                continue;
            }
        }
        if (ok && rel == "partial.m3u8") {
            static int partial_hits = 0;
            if (partial_hits++ == 0) {
                const char* stub =
                    "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n"
                    "Content-Type: video/mp2t\r\nConnection: close\r\n\r\nX";
                sendAll(client, stub, std::char_traits<char>::length(stub));
                rstClose(client);
                continue;
            }
        }
        if (ok && rel == "decoy256") {
            std::string stub =
                "HTTP/1.1 200 OK\r\nContent-Length: 400\r\n"
                "Content-Type: video/mp2t\r\nConnection: close\r\n\r\n";
            stub.append(256, 'X');
            sendAll(client, stub.data(), stub.size());
            rstClose(client);
            continue;
        }
        if (ok && rel == "hop.m3u8") {
            static int hop_hits = 0;
            const char* loc = hop_hits++ == 0 ? "/decoy256" : "/playlist";
            std::string redir = std::string("HTTP/1.1 302 Found\r\nLocation: ") + loc +
                                "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            sendAll(client, redir.data(), redir.size());
            ::close(client);
            continue;
        }
        auto sendDecoyRst = [&](const std::string& body, const char* type, size_t extra) {
            std::ostringstream hdr;
            hdr << "HTTP/1.1 200 OK\r\nContent-Length: " << (body.size() + extra)
                << "\r\nContent-Type: " << type << "\r\nConnection: close\r\n\r\n";
            const std::string header = hdr.str();
            sendAll(client, header.data(), header.size());
            sendAll(client, body.data(), body.size());
            rstClose(client);
        };
        if (ok && (rel == "decoyts" || rel == "syncrst")) {
            static int decoyts_hits = 0;
            if (rel == "syncrst" || decoyts_hits++ == 0) {
                sendDecoyRst(mpegTsSyncPrefix(), "video/mp2t", 200);
                continue;
            }
        }
        if (ok && (rel == "decoyftyp" || rel == "ftyprst")) {
            static int decoyftyp_hits = 0;
            if (rel == "ftyprst" || decoyftyp_hits++ == 0) {
                sendDecoyRst(ftypPrefix(), "video/mp4", 200);
                continue;
            }
        }
        if (ok && (rel == "decoyfin" || rel == "finrst")) {
            static int decoyfin_hits = 0;
            if (rel == "finrst" || decoyfin_hits++ == 0) {
                std::ifstream in(root / "small-pmt.ts", std::ios::binary);
                std::ostringstream ss;
                ss << in.rdbuf();
                sendDecoyRst(ss.str(), "video/mp2t", 128);
                continue;
            }
        }
        auto sendFlipMaster = [&]() {
            std::ifstream in(root / "d4-master-audio.m3u8");
            std::ostringstream ss;
            ss << in.rdbuf();
            sendResponse(client, 200, ss.str(), "application/vnd.apple.mpegurl");
            ::close(client);
        };
        if (ok && (rel == "flip.ts" || rel == "flip.mp4")) {
            static int flip_ts_hits = 0;
            static int flip_mp4_hits = 0;
            int* hits = rel == "flip.ts" ? &flip_ts_hits : &flip_mp4_hits;
            if ((*hits)++ == 0) {
                if (rel == "flip.ts") {
                    std::ifstream in(root / "small-pmt.ts", std::ios::binary);
                    std::ostringstream ss;
                    ss << in.rdbuf();
                    sendResponse(client, 200, ss.str(), "video/mp2t");
                } else {
                    sendResponse(client, 200, ftypPrefix(), "video/mp4");
                }
                ::close(client);
                continue;
            }
            sendFlipMaster();
            continue;
        }
        if (ok && rel == "flip-hop.ts") {
            static int flip_hop_hits = 0;
            if (flip_hop_hits++ == 0) {
                const char* redir =
                    "HTTP/1.1 302 Found\r\nLocation: /small-pmt.ts\r\n"
                    "Content-Length: 0\r\nConnection: close\r\n\r\n";
                sendAll(client, redir, std::char_traits<char>::length(redir));
                ::close(client);
                continue;
            }
            sendFlipMaster();
            continue;
        }
        if (ok && (rel == "fin-sync" || rel == "fin-ftyp" || rel == "fin-small")) {
            static int fin_sync_hits = 0;
            static int fin_ftyp_hits = 0;
            static int fin_small_hits = 0;
            int* hits = rel == "fin-sync" ? &fin_sync_hits : rel == "fin-ftyp" ? &fin_ftyp_hits
                                                                              : &fin_small_hits;
            if ((*hits)++ == 0) {
                if (rel == "fin-sync") {
                    sendResponse(client, 200, mpegTsSyncPrefix(), "video/mp2t");
                } else if (rel == "fin-ftyp") {
                    sendResponse(client, 200, ftypPrefix(), "video/mp4");
                } else {
                    std::ifstream in(root / "small-pmt.ts", std::ios::binary);
                    std::ostringstream ss;
                    ss << in.rdbuf();
                    sendResponse(client, 200, ss.str(), "video/mp2t");
                }
                ::close(client);
                continue;
            }
        }
        if (ok && (rel == "hop-ts.m3u8" || rel == "hop-ftyp.m3u8" || rel == "hop-fin.m3u8")) {
            static int hop_ts_hits = 0;
            static int hop_ftyp_hits = 0;
            static int hop_fin_hits = 0;
            const char* loc = "/playlist";
            if (rel == "hop-ts.m3u8") {
                loc = hop_ts_hits++ == 0 ? "/syncrst" : "/playlist";
            } else if (rel == "hop-ftyp.m3u8") {
                loc = hop_ftyp_hits++ == 0 ? "/ftyprst" : "/playlist";
            } else {
                loc = hop_fin_hits++ == 0 ? "/finrst" : "/playlist";
            }
            std::string redir = std::string("HTTP/1.1 302 Found\r\nLocation: ") + loc +
                                "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            sendAll(client, redir.data(), redir.size());
            ::close(client);
            continue;
        }
        if (ok) {
            const std::filesystem::path full = root / rel;
            std::ifstream in(full, std::ios::binary);
            if (!in) {
                ok = false;
            } else {
                std::ostringstream ss;
                ss << in.rdbuf();
                body = ss.str();
            }
        }
        if (ok && rel == "trunc.m3u8") {
            static int trunc_hits = 0;
            if (trunc_hits++ == 0) {
                sendResponse(client, 200, "#EXTM3U\n", "application/vnd.apple.mpegurl");
                ::close(client);
                continue;
            }
        }
        if (!ok) {
            sendResponse(client, 404, "missing\n", "text/plain");
        } else {
            const char* type = "application/octet-stream";
            if (rel.extension() == ".m3u8" || body.compare(0, 7, "#EXTM3U") == 0) {
                type = "application/vnd.apple.mpegurl";
            }
            sendResponse(client, 200, body, type);
        }
        ::close(client);
    }
}

LocalHttp startLocalHttp(const std::filesystem::path& root, const std::filesystem::path& log_path) {
    LocalHttp server;
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        return server;
    }
    const int yes = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(0);
    if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd, 16) != 0) {
        ::close(listen_fd);
        return server;
    }
    sockaddr_in bound{};
    socklen_t bound_len = sizeof(bound);
    if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&bound), &bound_len) != 0) {
        ::close(listen_fd);
        return server;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        ::close(listen_fd);
        return server;
    }
    if (pid == 0) {
        serveLoop(listen_fd, root, log_path);
    }
    ::close(listen_fd);
    server.pid = pid;
    server.port = ntohs(bound.sin_port);
    return server;
}

bool parseSegmentIndex(const std::string& name, int& index) {
    const std::string prefix = "index";
    const std::string suffix = ".ts";
    if (name.size() <= prefix.size() + suffix.size()) {
        return false;
    }
    if (name.compare(0, prefix.size(), prefix) != 0) {
        return false;
    }
    if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) {
        return false;
    }
    const std::string num = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    if (num.empty()) {
        return false;
    }
    for (char c : num) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    index = std::stoi(num);
    return true;
}

int maxSegmentIndex(const std::filesystem::path& dir) {
    int max_index = -1;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        int index = -1;
        if (!parseSegmentIndex(entry.path().filename().string(), index)) {
            continue;
        }
        if (index > max_index) {
            max_index = index;
        }
    }
    return max_index;
}

void writeMaster(const std::filesystem::path& path, bool low_first) {
    std::ofstream out(path);
    out << "#EXTM3U\n";
    const char* low = "#EXT-X-STREAM-INF:BANDWIDTH=400000,RESOLUTION=320x240\nlo/index.m3u8\n";
    const char* high = "#EXT-X-STREAM-INF:BANDWIDTH=1500000,RESOLUTION=640x480\nhi/index.m3u8\n";
    if (low_first) {
        out << low << high;
    } else {
        out << high << low;
    }
}

// First listed variant is the one open() keeps. The other variant's last
// segment must not be requested. Probe traffic during avformat_find_stream_info
// still fetches the early segments of both; the fixture is long enough that
// the last segment is past that probe.
void testMasterOrder(LocalHttp& server,
                     const std::filesystem::path& root,
                     const std::filesystem::path& log_path,
                     bool low_first,
                     int last_index) {
    const char* master_name = low_first ? "master-low-first.m3u8" : "master-high-first.m3u8";
    writeMaster(root / master_name, low_first);
    std::ofstream trunc(log_path, std::ios::trunc);
    trunc.close();

    const int expect_w = low_first ? 320 : 640;
    const int expect_h = low_first ? 240 : 480;
    const std::string chosen = low_first ? "lo" : "hi";
    const std::string other = low_first ? "hi" : "lo";
    const std::string chosen_last = "/" + chosen + "/index" + std::to_string(last_index) + ".ts";
    const std::string other_last = "/" + other + "/index" + std::to_string(last_index) + ".ts";
    const std::string url =
        "http://127.0.0.1:" + std::to_string(server.port) + "/" + master_name;

    g_case = low_first ? "hls master low first" : "hls master high first";
    FfmpegDecoder decoder;
    const bool opened = decoder.open(url);
    CHECK(opened);
    if (!opened) {
        std::cerr << readFile(log_path);
        return;
    }

    int got = 0;
    int width = 0;
    int height = 0;
    for (; got < 400; ++got) {
        DecodedFrame frame;
        if (!decoder.readFrame(frame)) {
            break;
        }
        if (got == 0) {
            width = frame.width;
            height = frame.height;
        }
        CHECK(frame.format == FramePixelFormat::Yuv420p);
    }
    decoder.close();

    const std::string log = readFile(log_path);
    if (got < 1 || width != expect_w || height != expect_h || log.find(chosen_last) == std::string::npos ||
        log.find(other_last) != std::string::npos || log.find("/lo/index0.ts") == std::string::npos ||
        log.find("/hi/index0.ts") == std::string::npos) {
        std::cerr << "GET log for " << url << ":\n" << log;
    }
    CHECK(got >= 1);
    CHECK(width == expect_w);
    CHECK(height == expect_h);
    CHECK(log.find("/lo/index0.ts") != std::string::npos);
    CHECK(log.find("/hi/index0.ts") != std::string::npos);
    CHECK(log.find(chosen_last) != std::string::npos);
    CHECK(log.find(other_last) == std::string::npos);
}

void testRejectGif(const std::string& ffmpeg, const std::filesystem::path& dir) {
    g_case = "generate gif";
    const std::filesystem::path gif = dir / "clip.gif";
    const std::filesystem::path log = dir / "gif-ffmpeg.log";
    const int gif_rc = run(
        {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
         "-i", "testsrc=size=16x16:rate=1:duration=0.2", gif.string()},
        log);
    if (gif_rc != 0) {
        std::cerr << "failed to generate GIF fixture (exit " << gif_rc << ")\n" << readFile(log);
        ++g_failures;
        return;
    }

    g_case = "gif local";
    FfmpegDecoder local;
    local.setAllowLocalFile(true);
    CHECK(!local.open(gif.string()));
    local.close();

    g_case = "gif http";
    const std::filesystem::path get_log = dir / "gif-gets.log";
    LocalHttp server = startLocalHttp(dir, get_log);
    CHECK(server.pid > 0);
    CHECK(server.port > 0);
    if (server.pid <= 0 || server.port <= 0) {
        return;
    }
    const std::string url = "http://127.0.0.1:" + std::to_string(server.port) + "/clip.gif";
    FfmpegDecoder http;
    const bool opened = http.open(url);
    CHECK(!opened);
    http.close();
    server.stop();
}

// ID3v2.3 MP3 with a JPEG APIC cover. The mp3 demuxer is on format_whitelist
// so an HLS packed-audio rendition can open, and it is not accepted as the
// top-level format. Before that split, open() selected the cover as mjpeg.
void testRejectCoverMp3(const std::string& ffmpeg, const std::filesystem::path& dir) {
    g_case = "generate song.mp3";
    const std::filesystem::path mp3 = dir / "song.mp3";
    const std::filesystem::path log = dir / "song-mp3-ffmpeg.log";
    const int mp3_rc = run(
        {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
         "-i", "sine=frequency=440:sample_rate=44100:duration=0.4",
         "-f", "lavfi", "-i", "color=c=red:s=16x16:d=0.04,format=rgb24",
         "-map", "0:a", "-map", "1:v",
         "-c:a", "libmp3lame", "-b:a", "64k", "-c:v", "mjpeg",
         "-id3v2_version", "3",
         "-metadata:s:v", "title=Album cover",
         "-metadata:s:v", "comment=Cover (front)",
         "-disposition:v:0", "attached_pic",
         mp3.string()},
        log);
    if (mp3_rc != 0) {
        std::cerr << "failed to generate song.mp3 fixture (exit " << mp3_rc << ")\n"
                  << readFile(log);
        ++g_failures;
        return;
    }

    {
        std::ifstream in(mp3, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const bool id3 = bytes.size() >= 3 && bytes[0] == 'I' && bytes[1] == 'D' && bytes[2] == '3';
        const bool apic = bytes.find("APIC") != std::string::npos;
        const bool jpeg = bytes.find(std::string("\xFF\xD8", 2)) != std::string::npos;
        if (!in || !id3 || !apic || !jpeg) {
            std::cerr << "song.mp3 fixture is missing an ID3 APIC JPEG cover\n";
            ++g_failures;
            return;
        }
    }

    g_case = "song.mp3 local";
    FfmpegDecoder local;
    local.setAllowLocalFile(true);
    CHECK(!local.open(mp3.string()));
    local.close();

    g_case = "song.mp3 http";
    const std::filesystem::path get_log = dir / "song-mp3-gets.log";
    LocalHttp server = startLocalHttp(dir, get_log);
    CHECK(server.pid > 0);
    CHECK(server.port > 0);
    if (server.pid <= 0 || server.port <= 0) {
        return;
    }
    const std::string url = "http://127.0.0.1:" + std::to_string(server.port) + "/song.mp3";
    FfmpegDecoder http;
    CHECK(!http.open(url));
    http.close();
    server.stop();
}

// Nit F5: allowed containers (m4a/mp4 via mov demuxer) and HLS-wrapped audio
// (m4a and ID3-APIC mp3 without transportStreamTimestamp) can carry cover art
// marked AV_DISPOSITION_ATTACHED_PIC. firstVideoStreamIndex() must skip those
// streams so cover art is never decoded as video, and a leading attached-pic
// variant must not shadow a real video stream.
void testRejectAttachedPic(const std::string& ffmpeg,
                           const std::filesystem::path& mp4,
                           const std::filesystem::path& dir) {
    const std::filesystem::path root = dir / "attached-pic";
    std::filesystem::create_directories(root);
    const std::filesystem::path log = root / "ffmpeg.log";

    g_case = "generate song.m4a with attached JPEG art";
    const std::filesystem::path m4a = root / "song.m4a";
    const int m4a_rc = run(
        {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
         "-i", "sine=frequency=440:sample_rate=44100:duration=0.4",
         "-f", "lavfi", "-i", "color=c=red:s=16x16:d=0.04,format=rgb24",
         "-map", "0:a", "-map", "1:v",
         "-c:a", "aac", "-b:a", "64k", "-c:v", "mjpeg",
         "-disposition:v:0", "attached_pic",
         m4a.string()},
        log);
    if (m4a_rc != 0) {
        std::cerr << "failed to generate song.m4a fixture (exit " << m4a_rc << ")\n"
                  << readFile(log);
        ++g_failures;
        return;
    }
    {
        std::ifstream in(m4a, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const bool ftyp = bytes.size() >= 8 && bytes.compare(4, 4, "ftyp") == 0;
        const bool covr = bytes.find("covr") != std::string::npos;
        const bool jpeg = bytes.find(std::string("\xFF\xD8", 2)) != std::string::npos;
        if (!in || !ftyp || !covr || !jpeg) {
            std::cerr << "song.m4a fixture is missing an attached JPEG covr atom\n";
            ++g_failures;
            return;
        }
    }

    // Same mov/mp4 container with .mp4 extension so the HTTP path is also
    // admitted by urlLooksLikeMediaSegment() and pinned to the mp4 demuxer.
    const std::filesystem::path mp4_cover = root / "song-cover.mp4";
    std::filesystem::copy_file(m4a, mp4_cover, std::filesystem::copy_options::overwrite_existing);

    // Reuse song.mp3 (ID3v2.3 APIC JPEG cover, no transportStreamTimestamp)
    // generated by testRejectCoverMp3 so HLS-wrapped MP3 cover art can be
    // tested both locally and via HTTP.
    const std::filesystem::path mp3_src = dir / "song.mp3";
    const std::filesystem::path mp3_cover = root / "song-cover.mp3";
    if (!std::filesystem::exists(mp3_src)) {
        std::cerr << "missing song.mp3 fixture from testRejectCoverMp3\n";
        ++g_failures;
        return;
    }
    std::filesystem::copy_file(mp3_src, mp3_cover,
                               std::filesystem::copy_options::overwrite_existing);

    const std::filesystem::path m4a_hls = root / "m4a-cover.m3u8";
    {
        std::ofstream out(m4a_hls);
        out << "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n"
            << "#EXT-X-MEDIA-SEQUENCE:0\n#EXTINF:0.400,\n"
            << m4a.filename().string() << "\n#EXT-X-ENDLIST\n";
    }
    const std::filesystem::path mp3_hls = root / "mp3-cover.m3u8";
    {
        std::ofstream out(mp3_hls);
        out << "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n"
            << "#EXT-X-MEDIA-SEQUENCE:0\n#EXTINF:0.400,\n"
            << mp3_cover.filename().string() << "\n#EXT-X-ENDLIST\n";
    }

    auto expectNoVideoReject = [&](const std::string& url, bool allow_local) {
        std::ostringstream captured;
        struct RestoreCerr {
            std::streambuf* old;
            ~RestoreCerr() { std::cerr.rdbuf(old); }
        } restore{std::cerr.rdbuf(captured.rdbuf())};
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(allow_local);
        const bool opened = decoder.open(url);
        decoder.close();
        const std::string err = captured.str();
        std::cerr.rdbuf(restore.old);
        const bool no_video = err.find("no video stream") != std::string::npos;
        if (opened || !no_video) {
            std::cerr << "expected no-video rejection for " << url << ", got opened=" << opened
                      << "\n"
                      << err;
        }
        CHECK(!opened);
        CHECK(no_video);
    };

    g_case = "song.m4a attached_pic local rejects";
    expectNoVideoReject(m4a.string(), true);

    g_case = "song-cover.mp4 attached_pic local rejects";
    expectNoVideoReject(mp4_cover.string(), true);

    g_case = "hls-wrapped song.m4a attached_pic local rejects";
    expectNoVideoReject(m4a_hls.string(), true);

    g_case = "hls-wrapped song.mp3 attached_pic local rejects";
    expectNoVideoReject(mp3_hls.string(), true);

    // Multi-stream HLS master: variant 0 carries attached JPEG art (16x16),
    // variant 1 carries real 160x120 mpeg4 video. firstVideoStreamIndex()
    // must skip the attached picture and decode the real video stream.
    const std::filesystem::path clip_copy = root / "clip.mp4";
    std::filesystem::copy_file(mp4, clip_copy, std::filesystem::copy_options::overwrite_existing);
    const std::filesystem::path clip_hls = root / "clip-video.m3u8";
    {
        std::ofstream out(clip_hls);
        out << "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n"
            << "#EXT-X-MEDIA-SEQUENCE:0\n#EXTINF:0.400,\n"
            << clip_copy.filename().string() << "\n#EXT-X-ENDLIST\n";
    }
    const std::filesystem::path master_cover_first = root / "master-cover-first.m3u8";
    {
        std::ofstream out(master_cover_first);
        out << "#EXTM3U\n#EXT-X-VERSION:4\n"
            << "#EXT-X-STREAM-INF:BANDWIDTH=64000\n"
            << m4a_hls.filename().string() << "\n"
            << "#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
            << clip_hls.filename().string() << "\n";
    }

    g_case = "hls master leading attached_pic skips cover and decodes video";
    {
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(true);
        const bool opened = decoder.open(master_cover_first.string());
        CHECK(opened);
        if (opened) {
            DecodedFrame frame;
            CHECK(decoder.readFrame(frame));
            expectYuv420(frame);
        }
        decoder.close();
    }

    const std::filesystem::path get_log = root / "attached-pic-gets.log";
    LocalHttp server = startLocalHttp(root, get_log);
    CHECK(server.pid > 0);
    CHECK(server.port > 0);
    if (server.pid <= 0 || server.port <= 0) {
        return;
    }
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port);

    g_case = "song-cover.mp4 attached_pic http rejects";
    expectNoVideoReject(base + "/song-cover.mp4", false);

    g_case = "hls-wrapped song.m4a attached_pic http rejects";
    expectNoVideoReject(base + "/m4a-cover.m3u8", false);

    g_case = "hls-wrapped song.mp3 attached_pic http rejects";
    expectNoVideoReject(base + "/mp3-cover.m3u8", false);

    server.stop();
}

// Master playlist with an external #EXT-X-MEDIA:TYPE=AUDIO ADTS rendition.
// After AUDIT12 D4 (#70), preferFirstHlsVariantIfExternalAudio() rewrites any
// master naming TYPE=AUDIO directly to its first STREAM-INF (video/index.m3u8)
// before avformat_open_input, so hls.c never opens audio0.aac on this path.
// Non-rewritten packed-audio STREAM-INF variants are covered separately in
// testPackedAudioStreamInfMasters().
void testAdtsAudioMaster(const std::string& ffmpeg, const std::filesystem::path& dir) {
    g_case = "generate adts hls master";
    const std::filesystem::path root = dir / "adts-master";
    const std::filesystem::path video_dir = root / "video";
    std::filesystem::create_directories(video_dir);
    const std::filesystem::path log = root / "ffmpeg.log";

    const int video_rc = run(
        {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
         "-i", "testsrc=size=160x120:rate=10:duration=0.4",
         "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-an",
         "-hls_time", "1", "-hls_list_size", "0", "-hls_playlist_type", "vod",
         "-hls_segment_filename", (video_dir / "index%d.ts").string(),
         (video_dir / "index.m3u8").string()},
        log);
    if (video_rc != 0) {
        std::cerr << "failed to generate ADTS-master video (exit " << video_rc << ")\n"
                  << readFile(log);
        ++g_failures;
        return;
    }

    const int audio_rc = run(
        {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
         "-i", "sine=frequency=440:sample_rate=44100:duration=0.4",
         "-c:a", "aac", "-f", "adts", (root / "audio0.aac").string()},
        log);
    if (audio_rc != 0) {
        std::cerr << "failed to generate ADTS audio (exit " << audio_rc << ")\n"
                  << readFile(log);
        ++g_failures;
        return;
    }
    {
        std::ifstream adts(root / "audio0.aac", std::ios::binary);
        unsigned char hdr[2] = {};
        adts.read(reinterpret_cast<char*>(hdr), 2);
        if (!adts || hdr[0] != 0xFF || (hdr[1] & 0xF0) != 0xF0) {
            std::cerr << "ADTS fixture does not start with the ADTS sync word\n";
            ++g_failures;
            return;
        }
    }

    {
        std::ofstream audio(root / "audio.m3u8");
        audio << "#EXTM3U\n"
              << "#EXT-X-VERSION:3\n"
              << "#EXT-X-TARGETDURATION:1\n"
              << "#EXT-X-MEDIA-SEQUENCE:0\n"
              << "#EXTINF:0.400,\n"
              << "audio0.aac\n"
              << "#EXT-X-ENDLIST\n";
        std::ofstream master(root / "master.m3u8");
        master << "#EXTM3U\n"
               << "#EXT-X-VERSION:4\n"
               << "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"en\",DEFAULT=YES,"
                  "AUTOSELECT=YES,URI=\"audio.m3u8\"\n"
               << "#EXT-X-STREAM-INF:BANDWIDTH=400000,CODECS=\"avc1.42e01e,mp4a.40.2\","
                  "AUDIO=\"aud\"\n"
               << "video/index.m3u8\n";
    }

    g_case = "hls adts TYPE=AUDIO master local";
    {
        FfmpegDecoder local;
        local.setAllowLocalFile(true);
        const bool opened = local.open((root / "master.m3u8").string());
        CHECK(opened);
        if (opened) {
            int got = 0;
            for (; got < 32; ++got) {
                DecodedFrame frame;
                if (!local.readFrame(frame)) {
                    break;
                }
                expectYuv420(frame);
            }
            CHECK(got >= 1);
        }
        local.close();
    }

    g_case = "hls adts TYPE=AUDIO master http rewrites to video";
    const std::filesystem::path get_log = root / "gets.log";
    LocalHttp server = startLocalHttp(root, get_log);
    CHECK(server.pid > 0);
    CHECK(server.port > 0);
    if (server.pid <= 0 || server.port <= 0) {
        return;
    }
    const std::string url = "http://127.0.0.1:" + std::to_string(server.port) + "/master.m3u8";
    FfmpegDecoder decoder;
    const bool opened = decoder.open(url);
    CHECK(opened);
    if (!opened) {
        decoder.close();
        server.stop();
        return;
    }

    int got = 0;
    for (; got < 32; ++got) {
        DecodedFrame frame;
        if (!decoder.readFrame(frame)) {
            break;
        }
        expectYuv420(frame);
    }
    CHECK(got >= 1);
    decoder.close();
    server.stop();

    const std::string gets = readFile(get_log);
    CHECK(countLogPath(gets, "/video/index.m3u8") >= 1);
    CHECK(countLogPath(gets, "/audio0.aac") == 0);
}

// Nit F6: HLS masters with a packed-audio #EXT-X-STREAM-INF variant and no
// #EXT-X-MEDIA:TYPE=AUDIO tag are NOT rewritten by AUDIT12 D4. hls.c opens
// every variant under the copied format_whitelist, and avformat_find_stream_info
// probes audio decoders under codec_whitelist. Exercise all four packed-audio
// demuxers (aac/ADTS, ac3, eac3, mp3) and verify the audio segment is fetched
// by hls.c and opens with no whitelist errors.
void testPackedAudioStreamInfMasters(const std::string& ffmpeg, const std::filesystem::path& dir) {
    g_case = "generate packed-audio STREAM-INF masters";
    const std::filesystem::path root = dir / "packed-audio-masters";
    const std::filesystem::path video_dir = root / "video";
    std::filesystem::create_directories(video_dir);
    const std::filesystem::path log = root / "ffmpeg.log";

    const int video_rc = run(
        {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
         "-i", "testsrc=size=160x120:rate=10:duration=0.4",
         "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-an",
         "-hls_time", "1", "-hls_list_size", "0", "-hls_playlist_type", "vod",
         "-hls_segment_filename", (video_dir / "index%d.ts").string(),
         (video_dir / "index.m3u8").string()},
        log);
    if (video_rc != 0) {
        std::cerr << "failed to generate packed-audio master video (exit " << video_rc << ")\n"
                  << readFile(log);
        ++g_failures;
        return;
    }

    struct PackedAudioCase {
        const char* label;
        const char* ext;
        std::vector<std::string> enc_args;
    };
    const std::vector<PackedAudioCase> cases = {
        {"adts", "aac", {"-c:a", "aac", "-f", "adts"}},
        {"ac3", "ac3", {"-c:a", "ac3", "-b:a", "192k", "-f", "ac3"}},
        {"eac3", "eac3", {"-c:a", "eac3", "-b:a", "192k", "-f", "eac3"}},
        {"mp3", "mp3", {"-c:a", "libmp3lame", "-b:a", "64k", "-write_xing", "0", "-id3v2_version", "0", "-f", "mp3"}},
    };

    for (const PackedAudioCase& c : cases) {
        const std::filesystem::path seg = root / (std::string("audio0.") + c.ext);
        std::vector<std::string> cmd = {
            ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
            "-i", "sine=frequency=440:sample_rate=44100:duration=0.4"};
        cmd.insert(cmd.end(), c.enc_args.begin(), c.enc_args.end());
        cmd.push_back(seg.string());
        const int rc = run(cmd, log);
        if (rc != 0) {
            std::cerr << "failed to generate packed-audio " << c.label << " fixture (exit " << rc
                      << ")\n"
                      << readFile(log);
            ++g_failures;
            return;
        }
        std::ifstream in(seg, std::ios::binary);
        unsigned char hdr[6] = {};
        in.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
        bool sync_ok = static_cast<bool>(in);
        if (sync_ok) {
            if (std::string(c.ext) == "aac") {
                sync_ok = hdr[0] == 0xFF && (hdr[1] & 0xF0) == 0xF0;
            } else if (std::string(c.ext) == "ac3") {
                sync_ok = hdr[0] == 0x0B && hdr[1] == 0x77 && (hdr[5] >> 3) <= 10;
            } else if (std::string(c.ext) == "eac3") {
                sync_ok = hdr[0] == 0x0B && hdr[1] == 0x77 && (hdr[5] >> 3) > 10;
            } else if (std::string(c.ext) == "mp3") {
                sync_ok = hdr[0] == 0xFF && (hdr[1] & 0xE6) == 0xE2;
            }
        }
        if (!sync_ok) {
            std::cerr << "packed-audio " << c.label << " fixture failed sync-word check\n";
            ++g_failures;
            return;
        }

        std::ofstream audio_pl(root / (std::string("audio-") + c.ext + ".m3u8"));
        audio_pl << "#EXTM3U\n"
                 << "#EXT-X-VERSION:3\n"
                 << "#EXT-X-TARGETDURATION:1\n"
                 << "#EXT-X-MEDIA-SEQUENCE:0\n"
                 << "#EXTINF:0.400,\n"
                 << seg.filename().string() << "\n"
                 << "#EXT-X-ENDLIST\n";

        std::ofstream master_pl(root / (std::string("master-") + c.ext + ".m3u8"));
        master_pl << "#EXTM3U\n"
                  << "#EXT-X-VERSION:4\n"
                  << "#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
                  << "video/index.m3u8\n"
                  << "#EXT-X-STREAM-INF:BANDWIDTH=64000\n"
                  << "audio-" << c.ext << ".m3u8\n";
    }

    // Also test a master where the packed-audio STREAM-INF precedes video.
    {
        std::ofstream master_audio_first(root / "master-mp3-first.m3u8");
        master_audio_first << "#EXTM3U\n"
                           << "#EXT-X-VERSION:4\n"
                           << "#EXT-X-STREAM-INF:BANDWIDTH=64000\n"
                           << "audio-mp3.m3u8\n"
                           << "#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
                           << "video/index.m3u8\n";
    }

    const std::filesystem::path get_log = root / "gets.log";
    LocalHttp server = startLocalHttp(root, get_log);
    CHECK(server.pid > 0);
    CHECK(server.port > 0);
    if (server.pid <= 0 || server.port <= 0) {
        return;
    }
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port);

    auto runMasterCase = [&](const char* case_name, const std::string& master_path,
                             const std::string& expected_audio_seg) {
        g_case = case_name;
        {
            std::ofstream trunc(get_log, std::ios::trunc);
        }
        AvLogCapture avlog;
        FfmpegDecoder decoder;
        const bool opened = decoder.open(base + master_path);
        CHECK(opened);
        int got = 0;
        if (opened) {
            for (; got < 32; ++got) {
                DecodedFrame frame;
                if (!decoder.readFrame(frame)) {
                    break;
                }
                expectYuv420(frame);
            }
        }
        decoder.close();

        const std::string gets = readFile(get_log);
        const int seg_hits = countLogPath(gets, expected_audio_seg);
        const bool whitelist_err = avlog.str().find("not on whitelist") != std::string::npos;
        if (!opened || got < 1 || seg_hits < 2 || whitelist_err) {
            std::cerr << "case " << case_name << " opened=" << opened << " got=" << got
                      << " seg_hits=" << seg_hits << "\nGETs:\n"
                      << gets << "av_log:\n"
                      << avlog.str();
        }
        CHECK(got >= 1);
        // 1st GET is playlistWouldNestedId3Probe() peek; 2nd GET is hls.c
        // opening the packed-audio variant under kFormatWhitelist.
        CHECK(seg_hits >= 2);
        CHECK(!whitelist_err);
    };

    runMasterCase("hls packed-audio STREAM-INF adts", "/master-aac.m3u8", "/audio0.aac");
    runMasterCase("hls packed-audio STREAM-INF ac3", "/master-ac3.m3u8", "/audio0.ac3");
    runMasterCase("hls packed-audio STREAM-INF eac3", "/master-eac3.m3u8", "/audio0.eac3");
    runMasterCase("hls packed-audio STREAM-INF mp3", "/master-mp3.m3u8", "/audio0.mp3");
    runMasterCase("hls packed-audio STREAM-INF mp3 before video", "/master-mp3-first.m3u8",
                  "/audio0.mp3");

    server.stop();
}

void testExtentCap(const std::string& ffmpeg, const std::filesystem::path& dir) {
    const std::filesystem::path log = dir / "extent-ffmpeg.log";

    g_case = "generate 8224x32";
    const std::filesystem::path wide = dir / "wide-8224.mp4";
    const int wide_rc = run(
        {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
         "-i", "testsrc=size=8224x32:rate=10:duration=0.4",
         "-c:v", "libx264", "-pix_fmt", "yuv420p", wide.string()},
        log);
    if (wide_rc != 0) {
        if (encoderMissing(readFile(log))) {
            std::cout << "extent cap fixture skipped: libx264 encoder not available\n";
            return;
        }
        std::cerr << "failed to generate 8224x32 fixture (exit " << wide_rc << ")\n"
                  << readFile(log);
        ++g_failures;
        return;
    }

    g_case = "8224x32 reject before convert";
    {
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(true);
        const bool opened = decoder.open(wide.string());
        CHECK(opened);
        if (opened) {
            DecodedFrame frame;
            CHECK(!decoder.readFrame(frame));
            CHECK(frame.width == 0);
            CHECK(frame.height == 0);
        }
        decoder.close();
    }

    g_case = "generate 8192x32";
    const std::filesystem::path edge = dir / "edge-8192.mp4";
    const int edge_rc = run(
        {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
         "-i", "testsrc=size=8192x32:rate=10:duration=0.4",
         "-c:v", "libx264", "-pix_fmt", "yuv420p", edge.string()},
        log);
    if (edge_rc != 0) {
        std::cerr << "failed to generate 8192x32 fixture (exit " << edge_rc << ")\n"
                  << readFile(log);
        ++g_failures;
        return;
    }

    g_case = "8192x32 presentable";
    {
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(true);
        const bool opened = decoder.open(edge.string());
        CHECK(opened);
        if (opened) {
            DecodedFrame frame;
            CHECK(decoder.readFrame(frame));
            CHECK(frame.format == FramePixelFormat::Yuv420p);
            CHECK(frame.width == 8192);
            CHECK(frame.height == 32);
        }
        decoder.close();
    }

    g_case = "generate 12000x12000 mjpeg";
    const std::filesystem::path huge = dir / "huge-12000.mp4";
    const int huge_rc = run(
        {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
         "-i", "color=c=red:s=12000x12000:d=0.04", "-frames:v", "1",
         "-c:v", "mjpeg", "-q:v", "31", huge.string()},
        log);
    if (huge_rc != 0) {
        std::cerr << "failed to generate 12000x12000 fixture (exit " << huge_rc << ")\n"
                  << readFile(log);
        ++g_failures;
        return;
    }

    g_case = "12000x12000 reject";
    {
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(true);
        DecodedFrame frame;
        const bool opened = decoder.open(huge.string());
        const bool got = opened && decoder.readFrame(frame);
        CHECK(!got);
        CHECK(frame.width == 0);
        CHECK(frame.height == 0);
        decoder.close();
    }
}

// Drop PAT/PMT/SI so MPEG-TS streams appear only during demux (AUDIT10 D2).
bool writePsiLessTs(const std::filesystem::path& src, const std::filesystem::path& dst) {
    std::ifstream in(src, std::ios::binary);
    std::ofstream out(dst, std::ios::binary);
    char pkt[188];
    bool kept = false;
    while (in.read(pkt, 188) && in.gcount() == 188) {
        if (static_cast<unsigned char>(pkt[0]) != 0x47) {
            return false;
        }
        const int pid = ((static_cast<unsigned char>(pkt[1]) & 0x1f) << 8) |
                        static_cast<unsigned char>(pkt[2]);
        if (pid >= 0x20 && pid != 0x1000) {
            out.write(pkt, 188);
            kept = true;
        }
    }
    return kept && out.good();
}

// Keep the PMT program from `pmt`, then append `extra`'s video PID remapped
// to 0x101 so it is born during demux (AUDIT10 D2).
bool writeExtraPidTs(const std::filesystem::path& pmt,
                     const std::filesystem::path& extra,
                     const std::filesystem::path& dst) {
    std::ifstream base(pmt, std::ios::binary);
    std::ifstream more(extra, std::ios::binary);
    std::ofstream out(dst, std::ios::binary);
    out << base.rdbuf();
    char pkt[188];
    bool kept = false;
    while (more.read(pkt, 188) && more.gcount() == 188) {
        if (static_cast<unsigned char>(pkt[0]) != 0x47) {
            return false;
        }
        const int pid = ((static_cast<unsigned char>(pkt[1]) & 0x1f) << 8) |
                        static_cast<unsigned char>(pkt[2]);
        if (pid == 0x100) {
            pkt[1] = static_cast<char>((pkt[1] & 0xE0) | 0x01);
            pkt[2] = 0x01;
            out.write(pkt, 188);
            kept = true;
        }
    }
    return kept && out.good();
}

void writeMediaPlaylist(const std::filesystem::path& playlist, const std::string& segment) {
    std::ofstream out(playlist);
    out << "#EXTM3U\n"
        << "#EXT-X-VERSION:3\n"
        << "#EXT-X-TARGETDURATION:1\n"
        << "#EXT-X-MEDIA-SEQUENCE:0\n"
        << "#EXTINF:0.400,\n"
        << segment << "\n"
        << "#EXT-X-ENDLIST\n";
}

// ID3v2.3 PRIV com.apple.streaming.transportStreamTimestamp. FFmpeg 6.1.1
// hls.c sets is_id3_timestamped from this tag and runs find_stream_info(NULL).
std::string id3Synchsafe(uint32_t n) {
    std::string s(4, '\0');
    s[0] = static_cast<char>((n >> 21) & 0x7f);
    s[1] = static_cast<char>((n >> 14) & 0x7f);
    s[2] = static_cast<char>((n >> 7) & 0x7f);
    s[3] = static_cast<char>(n & 0x7f);
    return s;
}

std::string id3v23Frame(const char id[4], const std::string& payload, unsigned char flags2 = 0) {
    std::string f(10, '\0');
    std::memcpy(&f[0], id, 4);
    const uint32_t n = static_cast<uint32_t>(payload.size());
    f[4] = static_cast<char>((n >> 24) & 0xff);
    f[5] = static_cast<char>((n >> 16) & 0xff);
    f[6] = static_cast<char>((n >> 8) & 0xff);
    f[7] = static_cast<char>(n & 0xff);
    f[9] = static_cast<char>(flags2);
    return f + payload;
}

std::string id3v23Tag(const std::string& frames) {
    std::string tag = "ID3";
    tag.push_back(3);
    tag.push_back(0);
    tag.push_back(0);
    tag += id3Synchsafe(static_cast<uint32_t>(frames.size()));
    return tag + frames;
}

std::string id3PrivPayload(const char* owner) {
    std::string p(owner);
    p.push_back('\0');
    p.append(5, '\0');
    p.push_back(0x01);
    p.push_back(static_cast<char>(0x5F));
    p.push_back(static_cast<char>(0x90));
    return p;
}

std::string id3v23HlsTimestampTag(const char* owner = "com.apple.streaming.transportStreamTimestamp",
                                  size_t pad_before_priv = 0, unsigned char priv_flags2 = 0) {
    std::string frames(pad_before_priv, '\0');
    frames += id3v23Frame("PRIV", id3PrivPayload(owner), priv_flags2);
    return id3v23Tag(frames);
}

std::string id3v23Tit2Tag() {
    return id3v23Tag(id3v23Frame("TIT2", std::string("\x00en", 3) + "decoy"));
}

// ID3v2.3 PRIV with FFmpeg ID3v2_FLAG_COMPRESSION (0x08) and a real zlib
// payload of transportStreamTimestamp. The v2.3 spec uses 0x80; FFmpeg
// still inflates 0x08 on v2.3.
std::string id3v23ZlibPrivFlag08() {
    static const unsigned char z[] = {
        0x78, 0x9c, 0x4b, 0xce, 0xcf, 0xd5, 0x4b, 0x2c, 0x28, 0xc8, 0x49, 0xd5, 0x2b, 0x2e,
        0x29, 0x4a, 0x4d, 0xcc, 0xcd, 0xcc, 0x4b, 0xd7, 0x2b, 0x29, 0x4a, 0xcc, 0x2b, 0x2e,
        0xc8, 0x2f, 0x2a, 0x09, 0x06, 0x0b, 0x85, 0x64, 0xe6, 0xa6, 0x16, 0x97, 0x24, 0xe6,
        0x16, 0x30, 0x80, 0x01, 0x63, 0xfc, 0x04, 0x00, 0x27, 0xd6, 0x12, 0xa3};
    return id3v23Tag(id3v23Frame("PRIV",
                                 std::string(reinterpret_cast<const char*>(z), sizeof(z)), 0x08));
}

// Tag flag 0x40 = extended header. The 4-byte size starts with 0x00 so a
// frame walk that ignores the flag stops before the zlib PRIV.
std::string id3v23ExtHdrZlibPriv() {
    static const unsigned char z[] = {
        0x78, 0x9c, 0x4b, 0xce, 0xcf, 0xd5, 0x4b, 0x2c, 0x28, 0xc8, 0x49, 0xd5, 0x2b, 0x2e,
        0x29, 0x4a, 0x4d, 0xcc, 0xcd, 0xcc, 0x4b, 0xd7, 0x2b, 0x29, 0x4a, 0xcc, 0x2b, 0x2e,
        0xc8, 0x2f, 0x2a, 0x09, 0x06, 0x0b, 0x85, 0x64, 0xe6, 0xa6, 0x16, 0x97, 0x24, 0xe6,
        0x16, 0x30, 0x80, 0x01, 0x63, 0xfc, 0x04, 0x00, 0x27, 0xd6, 0x12, 0xa3};
    const std::string frames = id3v23Frame(
        "PRIV", std::string(reinterpret_cast<const char*>(z), sizeof(z)), 0x08);
    std::string ext(10, '\0');
    ext[3] = 6;
    std::string tag = "ID3";
    tag.push_back(3);
    tag.push_back(0);
    tag.push_back(0x40);
    tag += id3Synchsafe(static_cast<uint32_t>(ext.size() + frames.size()));
    return tag + ext + frames;
}

std::string id3v24Frame(const char id[4], const std::string& payload, unsigned char flags2 = 0) {
    std::string f(10, '\0');
    std::memcpy(&f[0], id, 4);
    const std::string sz = id3Synchsafe(static_cast<uint32_t>(payload.size()));
    std::memcpy(&f[4], sz.data(), 4);
    f[9] = static_cast<char>(flags2);
    return f + payload;
}

std::string id3v24Tag(const std::string& frames) {
    std::string tag = "ID3";
    tag.push_back(4);
    tag.push_back(0);
    tag.push_back(0);
    tag += id3Synchsafe(static_cast<uint32_t>(frames.size()));
    return tag + frames;
}

// Valid ID3v2.4 timestamp tag matching Apple's alternate-audio sample:
// synchsafe sizes (tag 0x3f, frame 0x35), flags 00 00, uncompressed PRIV.
std::string id3v24AppleTimestampTag() {
    std::string payload("com.apple.streaming.transportStreamTimestamp");
    payload.push_back('\0');
    payload.append(6, '\0');
    payload.push_back(0x0d);
    payload.push_back(static_cast<char>(0xbb));
    return id3v24Tag(id3v24Frame("PRIV", payload, 0));
}

// Issue #73: ID3v2.4 TIT2 with non-synchsafe size 00 00 00 80 (raw 128,
// synchsafe 0) followed by a zlib PRIV with flag 0x08.
std::string id3v24NonSynchsafeTit2ZlibPriv() {
    static const unsigned char z[] = {
        0x78, 0x9c, 0x4b, 0xce, 0xcf, 0xd5, 0x4b, 0x2c, 0x28, 0xc8, 0x49, 0xd5, 0x2b, 0x2e,
        0x29, 0x4a, 0x4d, 0xcc, 0xcd, 0xcc, 0x4b, 0xd7, 0x2b, 0x29, 0x4a, 0xcc, 0x2b, 0x2e,
        0xc8, 0x2f, 0x2a, 0x09, 0x06, 0x0b, 0x85, 0x64, 0xe6, 0xa6, 0x16, 0x97, 0x24, 0xe6,
        0x16, 0x30, 0x80, 0x01, 0x63, 0xfc, 0x04, 0x00, 0x27, 0xd6, 0x12, 0xa3};
    std::string tit2_payload(128, 'A');
    tit2_payload[0] = '\0';
    // Plain v2.3-style size (00 00 00 80) inside a v2.4 tag.
    const std::string tit2 = id3v23Frame("TIT2", tit2_payload, 0);
    const std::string priv = id3v24Frame(
        "PRIV", std::string(reinterpret_cast<const char*>(z), sizeof(z)), 0x08);
    return id3v24Tag(tit2 + priv);
}

std::string id3v24BenignSynchsafeTag() {
    std::string tit2_payload(128, 'B');
    tit2_payload[0] = '\0';
    return id3v24Tag(id3v24Frame("TIT2", tit2_payload, 0));
}

bool writePrefixed(const std::filesystem::path& src, const std::filesystem::path& dst,
                   const std::string& prefix) {
    std::ifstream in(src, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ofstream out(dst, std::ios::binary);
    out << prefix;
    out << in.rdbuf();
    return static_cast<bool>(out);
}

bool writeId3Prefixed(const std::filesystem::path& src, const std::filesystem::path& dst) {
    return writePrefixed(src, dst, id3v23HlsTimestampTag());
}

void testLateStreamMaxPixels(const std::string& ffmpeg, const std::filesystem::path& dir) {
    const std::filesystem::path log = dir / "late-stream-ffmpeg.log";

    g_case = "generate small psi-less ts";
    const std::filesystem::path smallPmt = dir / "small-pmt.ts";
    const std::filesystem::path smallPsi = dir / "small-psiless.ts";
    const int small_rc = run(
        {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
         "-i", "testsrc=size=160x120:rate=10:duration=0.4",
         "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
         "-f", "mpegts", smallPmt.string()},
        log);
    if (small_rc != 0) {
        if (encoderMissing(readFile(log))) {
            std::cout << "late-stream fixture skipped: libx264 encoder not available\n";
            return;
        }
        std::cerr << "failed to generate small mpegts fixture (exit " << small_rc << ")\n"
                  << readFile(log);
        ++g_failures;
        return;
    }
    if (!writePsiLessTs(smallPmt, smallPsi)) {
        std::cerr << "failed to strip PSI from small mpegts fixture\n";
        ++g_failures;
        return;
    }

    g_case = "small psi-less ts presentable";
    testDecode(smallPsi.string());

    g_case = "small psi-less hls presentable";
    const std::filesystem::path smallHls = dir / "small-psiless.m3u8";
    writeMediaPlaylist(smallHls, smallPsi.filename().string());
    testDecode(smallHls.string());

    g_case = "generate 12000x12000 psi-less ts";
    const std::filesystem::path hugePmt = dir / "huge-pmt.ts";
    const std::filesystem::path hugePsi = dir / "huge-psiless.ts";
    const int huge_rc = run(
        {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
         "-i", "color=c=red:s=12000x12000:d=0.04", "-frames:v", "1",
         "-c:v", "libx264", "-preset", "ultrafast", "-tune", "stillimage",
         "-crf", "51", "-pix_fmt", "yuv420p", "-f", "mpegts", hugePmt.string()},
        log);
    if (huge_rc != 0) {
        std::cerr << "failed to generate 12000x12000 mpegts fixture (exit " << huge_rc << ")\n"
                  << readFile(log);
        ++g_failures;
        return;
    }
    if (!writePsiLessTs(hugePmt, hugePsi)) {
        std::cerr << "failed to strip PSI from 12000x12000 mpegts fixture\n";
        ++g_failures;
        return;
    }

    g_case = "12000x12000 psi-less reject";
    {
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(true);
        DecodedFrame frame;
        const bool opened = decoder.open(hugePsi.string());
        const bool got = opened && decoder.readFrame(frame);
        CHECK(!got);
        CHECK(frame.width == 0);
        CHECK(frame.height == 0);
        decoder.close();
    }

    g_case = "generate extra-pid ts";
    const std::filesystem::path extraPid = dir / "extra-pid.ts";
    if (!writeExtraPidTs(smallPmt, hugePmt, extraPid)) {
        std::cerr << "failed to build extra-PID mpegts fixture\n";
        ++g_failures;
        return;
    }

    g_case = "extra-pid ts presents small stream";
    testDecode(extraPid.string());

    g_case = "extra-pid hls presents small stream";
    const std::filesystem::path extraHls = dir / "extra-pid.m3u8";
    writeMediaPlaylist(extraHls, extraPid.filename().string());
    testDecode(extraHls.string());

    // AUDIT12 D4: AUDIO group points at the 12000x12000 TS; video is small.
    g_case = "hls master audio huge ts presents small stream";
    const std::filesystem::path d4audio = dir / "d4-audio.m3u8";
    const std::filesystem::path d4video = dir / "d4-video.m3u8";
    const std::filesystem::path d4master = dir / "d4-master-audio.m3u8";
    writeMediaPlaylist(d4audio, hugePmt.filename().string());
    writeMediaPlaylist(d4video, smallPmt.filename().string());
    {
        std::ofstream master(d4master);
        master << "#EXTM3U\n"
               << "#EXT-X-VERSION:4\n"
               << "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"en\",DEFAULT=YES,"
                  "AUTOSELECT=YES,URI=\""
               << d4audio.filename().string() << "\"\n"
               << "#EXT-X-STREAM-INF:BANDWIDTH=400000,CODECS=\"avc1.42e01e,mp4a.40.2\","
                  "AUDIO=\"aud\"\n"
               << d4video.filename().string() << "\n";
    }
    testDecode(d4master.string());

    g_case = "hls media-only AUDIO no STREAM-INF refuses";
    const std::filesystem::path d4media = dir / "d4-media-only.m3u8";
    {
        std::ofstream playlist(d4media);
        playlist << "#EXTM3U\n"
                 << "#EXT-X-VERSION:4\n"
                 << "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"en\",DEFAULT=YES,URI=\""
                 << d4audio.filename().string() << "\"\n"
                 << "#EXT-X-TARGETDURATION:1\n"
                 << "#EXT-X-MEDIA-SEQUENCE:0\n"
                 << "#EXTINF:0.400,\n"
                 << smallPmt.filename().string() << "\n"
                 << "#EXT-X-ENDLIST\n";
    }
    {
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(true);
        CHECK(!decoder.open(d4media.string()));
        decoder.close();
    }

    g_case = "hls self-loop STREAM-INF refuses";
    const std::filesystem::path d4self = dir / "d4-self.m3u8";
    {
        std::ofstream playlist(d4self);
        playlist << "#EXTM3U\n"
                 << "#EXT-X-VERSION:4\n"
                 << "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"en\",DEFAULT=YES,URI=\""
                 << d4audio.filename().string() << "\"\n"
                 << "#EXT-X-STREAM-INF:BANDWIDTH=400000,AUDIO=\"aud\"\n"
                 << d4self.filename().string() << "\n";
    }
    {
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(true);
        CHECK(!decoder.open(d4self.string()));
        decoder.close();
    }

    g_case = "hls nested master audio presents small stream";
    const std::filesystem::path d4inner = dir / "d4-nested-inner.m3u8";
    const std::filesystem::path d4outer = dir / "d4-nested-outer.m3u8";
    {
        std::ofstream inner(d4inner);
        inner << "#EXTM3U\n"
              << "#EXT-X-VERSION:4\n"
              << "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"en\",DEFAULT=YES,URI=\""
              << d4audio.filename().string() << "\"\n"
              << "#EXT-X-STREAM-INF:BANDWIDTH=400000,AUDIO=\"aud\"\n"
              << d4video.filename().string() << "\n";
        std::ofstream outer(d4outer);
        outer << "#EXTM3U\n"
              << "#EXT-X-VERSION:4\n"
              << "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"en\",DEFAULT=YES,URI=\""
              << d4audio.filename().string() << "\"\n"
              << "#EXT-X-STREAM-INF:BANDWIDTH=400000,AUDIO=\"aud\"\n"
              << d4inner.filename().string() << "\n";
    }
    testDecode(d4outer.string());

    g_case = "hls space-separated MEDIA presents small stream";
    const std::filesystem::path d4space = dir / "d4-space.m3u8";
    {
        std::ostringstream space;
        space << "#EXTM3U\n"
              << "#EXT-X-VERSION:4\n"
              << "#EXT-X-MEDIA:TYPE=AUDIO GROUP-ID=\"aud\" NAME=\"en\" DEFAULT=YES URI=\""
              << d4audio.filename().string() << "\"\n"
              << "#EXT-X-STREAM-INF:BANDWIDTH=400000 AUDIO=\"aud\"\n"
              << d4video.filename().string() << "\n";
        std::ofstream(d4space) << space.str();
        std::ofstream(dir / "playlist.ts") << space.str();
        std::ofstream(dir / "trunc.m3u8") << space.str();
    }
    testDecode(d4space.string());

    g_case = "hls last-wins TYPE/URI presents small stream";
    const std::filesystem::path d4last = dir / "d4-lastwins.m3u8";
    {
        std::ofstream playlist(d4last);
        playlist << "#EXTM3U\n"
                 << "#EXT-X-VERSION:4\n"
                 << "#EXT-X-MEDIA:TYPE=VIDEO,TYPE=AUDIO,URI=\"\",URI=\""
                 << d4audio.filename().string() << "\"\n"
                 << "#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
                 << d4video.filename().string() << "\n";
    }
    testDecode(d4last.string());

    g_case = "hls unclosed URI quote presents small stream";
    const std::filesystem::path d4unclosed = dir / "d4-unclosed.m3u8";
    {
        std::ofstream playlist(d4unclosed);
        playlist << "#EXTM3U\n"
                 << "#EXT-X-VERSION:4\n"
                 << "#EXT-X-MEDIA:TYPE=AUDIO,URI=\"" << d4audio.filename().string() << "\n"
                 << "#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
                 << d4video.filename().string() << "\n";
    }
    testDecode(d4unclosed.string());

    auto writeD4Master = [&](const std::filesystem::path& path, const std::string& media_prefix,
                             bool media_after_streaminf) {
        std::string body = "#EXTM3U\n#EXT-X-VERSION:4\n";
        const std::string media = std::string("#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",") +
                                  "NAME=\"en\",DEFAULT=YES,URI=\"" + d4audio.filename().string() +
                                  "\"";
        const std::string stream = "#EXT-X-STREAM-INF:BANDWIDTH=400000,AUDIO=\"aud\"";
        if (media_after_streaminf) {
            body += stream;
            body += media_prefix;
            body += media;
            body += '\n';
        } else {
            body += media_prefix;
            body += media;
            body += '\n';
            body += stream;
            body += '\n';
        }
        body += d4video.filename().string();
        body += '\n';
        std::ofstream(path, std::ios::binary) << body;
    };

    g_case = "hls CR-prefixed MEDIA presents small stream";
    writeD4Master(dir / "d4-cr-media.m3u8", std::string(1, '\r'), false);
    testDecode((dir / "d4-cr-media.m3u8").string());

    g_case = "hls NUL-prefixed MEDIA presents small stream";
    writeD4Master(dir / "d4-nul-media.m3u8", std::string(1, '\0'), false);
    testDecode((dir / "d4-nul-media.m3u8").string());

    g_case = "hls comment-NUL MEDIA presents small stream";
    writeD4Master(dir / "d4-cnul-media.m3u8", std::string("#c") + '\0', false);
    testDecode((dir / "d4-cnul-media.m3u8").string());

    g_case = "hls STREAM-INF CR MEDIA presents small stream";
    writeD4Master(dir / "d4-streaminf-cr-media.m3u8", std::string(1, '\r'), true);
    testDecode((dir / "d4-streaminf-cr-media.m3u8").string());

    g_case = "hls NOTAKEY URI= presents small stream";
    {
        std::ofstream playlist(dir / "d4-notakey-uri.m3u8");
        playlist << "#EXTM3U\n"
                 << "#EXT-X-VERSION:4\n"
                 << "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"en\",DEFAULT=YES,URI=\""
                 << d4audio.filename().string() << "\",NOTAKEY URI=\"\"\n"
                 << "#EXT-X-STREAM-INF:BANDWIDTH=400000,AUDIO=\"aud\"\n"
                 << d4video.filename().string() << "\n";
    }
    testDecode((dir / "d4-notakey-uri.m3u8").string());

    g_case = "hls NOTAKEY TYPE=VIDEO presents small stream";
    {
        std::ofstream playlist(dir / "d4-notakey-type.m3u8");
        playlist << "#EXTM3U\n"
                 << "#EXT-X-VERSION:4\n"
                 << "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"en\",DEFAULT=YES,URI=\""
                 << d4audio.filename().string() << "\",NOTAKEY TYPE=VIDEO\n"
                 << "#EXT-X-STREAM-INF:BANDWIDTH=400000,AUDIO=\"aud\"\n"
                 << d4video.filename().string() << "\n";
    }
    testDecode((dir / "d4-notakey-type.m3u8").string());

    g_case = "hls NOTAKEY URI= EXTINF media refuses";
    {
        std::ofstream playlist(dir / "d4-notakey-extinf.m3u8");
        playlist << "#EXTM3U\n"
                 << "#EXT-X-VERSION:4\n"
                 << "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"en\",DEFAULT=YES,URI=\""
                 << d4audio.filename().string() << "\",NOTAKEY URI=\"\"\n"
                 << "#EXT-X-TARGETDURATION:1\n"
                 << "#EXT-X-MEDIA-SEQUENCE:0\n"
                 << "#EXTINF:0.400,\n"
                 << smallPmt.filename().string() << "\n"
                 << "#EXT-X-ENDLIST\n";
    }
    {
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(true);
        CHECK(!decoder.open((dir / "d4-notakey-extinf.m3u8").string()));
        decoder.close();
    }

    g_case = "hls overlong MEDIA line presents small stream";
    {
        std::string media = "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"en\",DEFAULT=YES,URI=\"";
        media += d4audio.filename().string();
        media += "\",PAD=";
        if (media.size() < 4095) {
            media.append(4095 - media.size(), 'x');
        }
        media += ",TYPE=VIDEO,URI=\"\"";
        std::string body = "#EXTM3U\n#EXT-X-VERSION:4\n";
        body += media;
        body += "\n#EXT-X-STREAM-INF:BANDWIDTH=400000,AUDIO=\"aud\"\n";
        body += d4video.filename().string();
        body += '\n';
        std::ofstream(dir / "d4-overlong.m3u8", std::ios::binary) << body;
    }
    testDecode((dir / "d4-overlong.m3u8").string());

    g_case = "hls chomp TYPE=AUDIO space presents small stream";
    {
        std::ofstream playlist(dir / "d4-chomp-space.m3u8", std::ios::binary);
        playlist << "#EXTM3U\n#EXT-X-VERSION:4\n#EXT-X-MEDIA:TYPE=\"AUDIO \n"
                 << "#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
                 << d4video.filename().string() << "\n";
    }
    testDecode((dir / "d4-chomp-space.m3u8").string());

    g_case = "hls chomp TYPE=AUDIO backslash presents small stream";
    {
        std::ofstream playlist(dir / "d4-chomp-bs.m3u8", std::ios::binary);
        playlist << "#EXTM3U\n#EXT-X-VERSION:4\n#EXT-X-MEDIA:TYPE=\"AUDIO\\\n"
                 << "#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
                 << d4video.filename().string() << "\n";
    }
    testDecode((dir / "d4-chomp-bs.m3u8").string());

    g_case = "hls chomp spaces to 4095 presents small stream";
    {
        std::string media = "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"en\",DEFAULT=YES,URI=\"";
        media += d4audio.filename().string();
        media += '"';
        if (media.size() < 4095) {
            media.append(4095 - media.size(), ' ');
        }
        media += ",TYPE=VIDEO,URI=\"\"";
        std::string body = "#EXTM3U\n#EXT-X-VERSION:4\n";
        body += media;
        body += "\n#EXT-X-STREAM-INF:BANDWIDTH=400000,AUDIO=\"aud\"\n";
        body += d4video.filename().string();
        body += '\n';
        std::ofstream(dir / "d4-chomp-overlong.m3u8", std::ios::binary) << body;
    }
    testDecode((dir / "d4-chomp-overlong.m3u8").string());

    g_case = "hls in-band AUDIO small variant presents";
    {
        std::ofstream playlist(dir / "d4-inband-small.m3u8");
        playlist << "#EXTM3U\n"
                 << "#EXT-X-VERSION:4\n"
                 << "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"en\",DEFAULT=YES\n"
                 << "#EXT-X-STREAM-INF:BANDWIDTH=400000,AUDIO=\"aud\"\n"
                 << d4video.filename().string() << "\n";
    }
    testDecode((dir / "d4-inband-small.m3u8").string());

    g_case = "hls in-band AUDIO huge variant stays capped";
    {
        std::ofstream playlist(dir / "d4-inband-huge.m3u8");
        playlist << "#EXTM3U\n"
                 << "#EXT-X-VERSION:4\n"
                 << "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"en\",DEFAULT=YES,URI=\"\"\n"
                 << "#EXT-X-STREAM-INF:BANDWIDTH=400000,AUDIO=\"aud\"\n"
                 << d4audio.filename().string() << "\n";
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(true);
        const bool opened = decoder.open((dir / "d4-inband-huge.m3u8").string());
        if (opened) {
            DecodedFrame frame;
            CHECK(!decoder.readFrame(frame) || (frame.width < 200 && frame.height < 200));
        }
        decoder.close();
    }

    g_case = "hls ID3-timestamped huge media playlist refuses";
    const std::filesystem::path d4id3ts = dir / "d4-id3-huge.ts";
    const std::filesystem::path d4id3media = dir / "d4-id3-media.m3u8";
    if (!writeId3Prefixed(hugePmt, d4id3ts)) {
        std::cerr << "failed to write ID3-prefixed huge TS\n";
        ++g_failures;
        return;
    }
    writeMediaPlaylist(d4id3media, d4id3ts.filename().string());
    {
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(true);
        CHECK(!decoder.open(d4id3media.string()));
        decoder.close();
    }

    g_case = "hls rewrite to ID3-timestamped media playlist refuses";
    {
        std::ofstream playlist(dir / "d4-id3-rewrite.m3u8");
        playlist << "#EXTM3U\n"
                 << "#EXT-X-VERSION:4\n"
                 << "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"en\",DEFAULT=YES,URI=\""
                 << d4audio.filename().string() << "\"\n"
                 << "#EXT-X-STREAM-INF:BANDWIDTH=400000,AUDIO=\"aud\"\n"
                 << d4id3media.filename().string() << "\n";
        playlist.close();
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(true);
        CHECK(!decoder.open((dir / "d4-id3-rewrite.m3u8").string()));
        decoder.close();
    }

    g_case = "hls STREAM-INF ID3-timestamped variant refuses";
    {
        std::ofstream playlist(dir / "d4-id3-variant.m3u8");
        playlist << "#EXTM3U\n"
                 << "#EXT-X-VERSION:4\n"
                 << "#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
                 << d4id3media.filename().string() << "\n";
        playlist.close();
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(true);
        CHECK(!decoder.open((dir / "d4-id3-variant.m3u8").string()));
        decoder.close();
    }

    auto refuseOpen = [&](const std::filesystem::path& path) {
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(true);
        CHECK(!decoder.open(path.string()));
        decoder.close();
    };

    // Assert that the HLS peek itself refused the open before avformat_open_input
    // could run FFmpeg's uncapped nested probe (which would otherwise decode the
    // 12000x12000 frame and only fail later in avcodec_open2).
    auto refusePeek = [&](const std::filesystem::path& path) {
        std::ostringstream captured;
        struct RestoreCerr {
            std::streambuf* old;
            ~RestoreCerr() { std::cerr.rdbuf(old); }
        } restore{std::cerr.rdbuf(captured.rdbuf())};
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(true);
        const bool opened = decoder.open(path.string());
        decoder.close();
        const std::string err = captured.str();
        const bool peek_refused =
            err.find("HLS playlist would run an uncapped nested probe") != std::string::npos;
        const bool reached_codec = err.find("avcodec_open2") != std::string::npos;
        std::cerr.rdbuf(restore.old);
        if (opened || !peek_refused || reached_codec) {
            std::cerr << err;
        }
        CHECK(!opened);
        CHECK(peek_refused);
        CHECK(!reached_codec);
    };

    g_case = "hls ID3 uppercase owner refuses";
    {
        const auto ts = dir / "d4-id3-upper.ts";
        CHECK(writePrefixed(hugePmt, ts,
                            id3v23HlsTimestampTag("COM.APPLE.STREAMING.TRANSPORTSTREAMTIMESTAMP")));
        writeMediaPlaylist(dir / "d4-id3-upper.m3u8", ts.filename().string());
        refuseOpen(dir / "d4-id3-upper.m3u8");
    }

    g_case = "hls second ID3 tag PRIV refuses";
    {
        const auto ts = dir / "d4-id3-second.ts";
        CHECK(writePrefixed(hugePmt, ts, id3v23Tit2Tag() + id3v23HlsTimestampTag()));
        writeMediaPlaylist(dir / "d4-id3-second.m3u8", ts.filename().string());
        refuseOpen(dir / "d4-id3-second.m3u8");
    }

    g_case = "hls zlib-compressed PRIV refuses";
    {
        const auto ts = dir / "d4-id3-zlib.ts";
        CHECK(writePrefixed(hugePmt, ts, id3v23HlsTimestampTag(
                                            "com.apple.streaming.transportStreamTimestamp", 0, 0x80)));
        writeMediaPlaylist(dir / "d4-id3-zlib.m3u8", ts.filename().string());
        refuseOpen(dir / "d4-id3-zlib.m3u8");
    }

    g_case = "hls ID3 PRIV past 4096 peek window refuses";
    {
        const auto ts = dir / "d4-id3-late.ts";
        CHECK(writePrefixed(hugePmt, ts, id3v23HlsTimestampTag(
                                            "com.apple.streaming.transportStreamTimestamp", 5000)));
        writeMediaPlaylist(dir / "d4-id3-late.m3u8", ts.filename().string());
        refuseOpen(dir / "d4-id3-late.m3u8");
    }

    g_case = "hls BYTERANGE ID3 segment refuses";
    {
        const auto ranged = dir / "d4-id3-range.ts";
        {
            std::ofstream out(ranged, std::ios::binary);
            out << std::string(1000, 'X');
            out << id3v23HlsTimestampTag();
            std::ifstream in(hugePmt, std::ios::binary);
            out << in.rdbuf();
        }
        const auto prefix = id3v23HlsTimestampTag();
        const uint64_t slice = prefix.size() + std::filesystem::file_size(hugePmt);
        std::ofstream playlist(dir / "d4-id3-range.m3u8");
        playlist << "#EXTM3U\n#EXT-X-VERSION:4\n#EXT-X-TARGETDURATION:1\n"
                 << "#EXT-X-MEDIA-SEQUENCE:0\n#EXTINF:0.040,\n"
                 << "#EXT-X-BYTERANGE:" << slice << "@1000\n"
                 << ranged.filename().string() << "\n#EXT-X-ENDLIST\n";
        playlist.close();
        refuseOpen(dir / "d4-id3-range.m3u8");
    }

    g_case = "hls AES-128 first segment refuses";
    {
        std::ofstream(dir / "d4-id3-key.bin", std::ios::binary) << std::string(16, 'K');
        std::ofstream playlist(dir / "d4-id3-aes.m3u8");
        playlist << "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n"
                 << "#EXT-X-KEY:METHOD=AES-128,URI=\"" << (dir / "d4-id3-key.bin").filename().string()
                 << "\"\n#EXTINF:0.040,\n"
                 << hugePmt.filename().string() << "\n#EXT-X-ENDLIST\n";
        playlist.close();
        refuseOpen(dir / "d4-id3-aes.m3u8");
    }

    g_case = "hls live playlist ID3 on second segment refuses";
    {
        std::ofstream playlist(dir / "d4-id3-live.m3u8");
        playlist << "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n"
                 << "#EXT-X-MEDIA-SEQUENCE:0\n#EXTINF:0.400,\n"
                 << smallPmt.filename().string() << "\n#EXTINF:0.040,\n"
                 << d4id3ts.filename().string() << "\n";
        playlist.close();
        refuseOpen(dir / "d4-id3-live.m3u8");
    }

    g_case = "hls second STREAM-INF ID3 media refuses";
    {
        std::ofstream playlist(dir / "d4-id3-second-var.m3u8");
        playlist << "#EXTM3U\n#EXT-X-VERSION:4\n"
                 << "#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
                 << d4video.filename().string() << "\n"
                 << "#EXT-X-STREAM-INF:BANDWIDTH=500000\n"
                 << d4id3media.filename().string() << "\n";
        playlist.close();
        refuseOpen(dir / "d4-id3-second-var.m3u8");
    }

    g_case = "hls nested master ID3 media refuses";
    {
        std::ofstream inner(dir / "d4-id3-nested-inner.m3u8");
        inner << "#EXTM3U\n#EXT-X-VERSION:4\n#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
              << d4id3media.filename().string() << "\n";
        inner.close();
        std::ofstream outer(dir / "d4-id3-nested-outer.m3u8");
        outer << "#EXTM3U\n#EXT-X-VERSION:4\n#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
              << (dir / "d4-id3-nested-inner.m3u8").filename().string() << "\n";
        outer.close();
        refuseOpen(dir / "d4-id3-nested-outer.m3u8");
    }

    g_case = "hls nested master without outer AUDIO presents small stream";
    {
        std::ofstream outer(dir / "d4-nested-noaudio-outer.m3u8");
        outer << "#EXTM3U\n#EXT-X-VERSION:4\n"
              << "#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
              << d4inner.filename().string() << "\n";
        outer.close();
        testDecode((dir / "d4-nested-noaudio-outer.m3u8").string());
    }

    g_case = "hls live STREAM-INF ID3 at live_start_index refuses";
    {
        std::ofstream live(dir / "d4-id3-live4.m3u8");
        live << "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n"
             << "#EXT-X-MEDIA-SEQUENCE:0\n"
             << "#EXTINF:0.400,\n" << smallPmt.filename().string() << "\n"
             << "#EXTINF:0.040,\n" << d4id3ts.filename().string() << "\n"
             << "#EXTINF:0.400,\n" << smallPmt.filename().string() << "\n"
             << "#EXTINF:0.400,\n" << smallPmt.filename().string() << "\n";
        live.close();
        std::ofstream master(dir / "d4-id3-live-var.m3u8");
        master << "#EXTM3U\n#EXT-X-VERSION:4\n#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
               << "d4-id3-live4.m3u8\n";
        master.close();
        refuseOpen(dir / "d4-id3-live-var.m3u8");
    }

    g_case = "hls ID3v2.3 compression flag 0x08 refuses";
    {
        const auto ts = dir / "d4-id3-zlib08.ts";
        CHECK(writePrefixed(hugePmt, ts, id3v23ZlibPrivFlag08()));
        writeMediaPlaylist(dir / "d4-id3-zlib08.m3u8", ts.filename().string());
        refuseOpen(dir / "d4-id3-zlib08.m3u8");
    }

    g_case = "hls ID3v2.3 extended header 0x40 zlib PRIV refuses";
    {
        const auto ts = dir / "d4-id3-exthdr.ts";
        CHECK(writePrefixed(hugePmt, ts, id3v23ExtHdrZlibPriv()));
        writeMediaPlaylist(dir / "d4-id3-exthdr.m3u8", ts.filename().string());
        refuseOpen(dir / "d4-id3-exthdr.m3u8");
    }

    g_case = "hls leading-space segment URI refuses";
    {
        const auto spaced = dir / " video.ts";
        CHECK(writePrefixed(hugePmt, spaced, id3v23HlsTimestampTag()));
        {
            std::ifstream in(smallPmt, std::ios::binary);
            std::ofstream(dir / "video.ts", std::ios::binary) << in.rdbuf();
        }
        std::ofstream playlist(dir / "d4-id3-leadws.m3u8");
        playlist << "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n"
                 << "#EXT-X-MEDIA-SEQUENCE:0\n#EXTINF:0.040,\n"
                 << " video.ts\n#EXT-X-ENDLIST\n";
        playlist.close();
        refuseOpen(dir / "d4-id3-leadws.m3u8");
    }

    g_case = "hls EXT-X-MEDIA TYPE=VIDEO ID3 URI refuses";
    {
        std::ofstream playlist(dir / "d4-id3-media-video.m3u8");
        playlist << "#EXTM3U\n#EXT-X-VERSION:4\n"
                 << "#EXT-X-MEDIA:TYPE=VIDEO,GROUP-ID=\"vid\",NAME=\"main\",DEFAULT=YES,URI=\""
                 << d4id3media.filename().string() << "\"\n"
                 << "#EXT-X-STREAM-INF:BANDWIDTH=400000,VIDEO=\"vid\"\n"
                 << d4video.filename().string() << "\n";
        playlist.close();
        refuseOpen(dir / "d4-id3-media-video.m3u8");
    }

    g_case = "hls two live variants ID3 on shorter index 2 refuses";
    {
        std::ofstream live5(dir / "d4-id3-live5.m3u8");
        live5 << "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n"
              << "#EXT-X-MEDIA-SEQUENCE:0\n"
              << "#EXTINF:0.400,\n" << smallPmt.filename().string() << "\n"
              << "#EXTINF:0.400,\n" << smallPmt.filename().string() << "\n"
              << "#EXTINF:0.400,\n" << smallPmt.filename().string() << "\n"
              << "#EXTINF:0.400,\n" << smallPmt.filename().string() << "\n"
              << "#EXTINF:0.400,\n" << smallPmt.filename().string() << "\n";
        live5.close();
        std::ofstream live4(dir / "d4-id3-live4b.m3u8");
        live4 << "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n"
              << "#EXT-X-MEDIA-SEQUENCE:0\n"
              << "#EXTINF:0.400,\n" << smallPmt.filename().string() << "\n"
              << "#EXTINF:0.400,\n" << smallPmt.filename().string() << "\n"
              << "#EXTINF:0.040,\n" << d4id3ts.filename().string() << "\n"
              << "#EXTINF:0.400,\n" << smallPmt.filename().string() << "\n";
        live4.close();
        std::ofstream master(dir / "d4-id3-live-align.m3u8");
        master << "#EXTM3U\n#EXT-X-VERSION:4\n"
               << "#EXT-X-STREAM-INF:BANDWIDTH=500000\n"
               << "d4-id3-live5.m3u8\n"
               << "#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
               << "d4-id3-live4b.m3u8\n";
        master.close();
        refuseOpen(dir / "d4-id3-live-align.m3u8");
    }

    auto openLocalFirstFrame = [&](const std::filesystem::path& path) {
        FfmpegDecoder decoder;
        decoder.setAllowLocalFile(true);
        const bool opened = decoder.open(path.string());
        CHECK(opened);
        if (opened) {
            DecodedFrame frame;
            CHECK(decoder.readFrame(frame));
            expectYuv420(frame);
        }
        decoder.close();
    };

    // Issue #71: live MEDIA-SEQUENCE alignment with finished vs live siblings,
    // sequence deltas 0, +1, and +2. Live playlist d4-seq-live4.m3u8 has 4
    // segments starting at MEDIA-SEQUENCE 0 (cur_seq_no = 1), with ID3-huge at
    // index 2 (seq 2). Benign segments are 6s at 2fps so the 5s probe window
    // finishes inside the first segment instead of waiting at the live edge.
    {
        const std::filesystem::path smallLongPmt = dir / "small-long-pmt.ts";
        const int long_rc = run(
            {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
             "-i", "testsrc=size=160x120:rate=2:duration=8",
             "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
             "-g", "2", "-f", "mpegts", smallLongPmt.string()},
            log);
        CHECK(long_rc == 0);
        if (long_rc != 0) {
            std::cerr << "failed to generate 6s small mpegts fixture (exit " << long_rc << ")\n"
                      << readFile(log);
            return;
        }
        {
            std::ofstream live4(dir / "d4-seq-live4.m3u8");
            live4 << "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:6\n"
                  << "#EXT-X-MEDIA-SEQUENCE:0\n"
                  << "#EXTINF:6.000,\n" << smallLongPmt.filename().string() << "\n"
                  << "#EXTINF:6.000,\n" << smallLongPmt.filename().string() << "\n"
                  << "#EXTINF:0.040,\n" << d4id3ts.filename().string() << "\n"
                  << "#EXTINF:6.000,\n" << smallLongPmt.filename().string() << "\n";
        }
        auto writeFinishedSeq = [&](const std::filesystem::path& p, int seq) {
            std::ofstream out(p);
            out << "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:6\n"
                << "#EXT-X-MEDIA-SEQUENCE:" << seq << "\n"
                << "#EXTINF:6.000,\n" << smallLongPmt.filename().string() << "\n"
                << "#EXT-X-ENDLIST\n";
        };
        auto writeLiveSeq = [&](const std::filesystem::path& p, int seq) {
            std::ofstream out(p);
            out << "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:6\n"
                << "#EXT-X-MEDIA-SEQUENCE:" << seq << "\n"
                << "#EXTINF:6.000,\n" << smallLongPmt.filename().string() << "\n"
                << "#EXTINF:6.000,\n" << smallLongPmt.filename().string() << "\n"
                << "#EXTINF:6.000,\n" << smallLongPmt.filename().string() << "\n"
                << "#EXTINF:6.000,\n" << smallLongPmt.filename().string() << "\n";
        };
        auto writeStreamInfMaster = [&](const std::filesystem::path& p,
                                        const std::string& first,
                                        const std::string& second) {
            std::ofstream out(p);
            out << "#EXTM3U\n#EXT-X-VERSION:4\n"
                << "#EXT-X-STREAM-INF:BANDWIDTH=500000\n" << first << "\n"
                << "#EXT-X-STREAM-INF:BANDWIDTH=400000\n" << second << "\n";
        };
        auto writeMediaVideoMaster = [&](const std::filesystem::path& p,
                                         const std::string& video_rendition,
                                         const std::string& live_variant) {
            std::ofstream out(p);
            out << "#EXTM3U\n#EXT-X-VERSION:4\n"
                << "#EXT-X-MEDIA:TYPE=VIDEO,GROUP-ID=\"vid\",NAME=\"main\",DEFAULT=YES,URI=\""
                << video_rendition << "\"\n"
                << "#EXT-X-STREAM-INF:BANDWIDTH=400000,VIDEO=\"vid\"\n"
                << live_variant << "\n";
        };

        // Finished STREAM-INF sibling: deltas 0 (seq 1), +1 (seq 2), +2 (seq 3).
        writeFinishedSeq(dir / "d4-seq-fin-d0.m3u8", 1);
        writeFinishedSeq(dir / "d4-seq-fin-d1.m3u8", 2);
        writeFinishedSeq(dir / "d4-seq-fin-d2.m3u8", 3);

        g_case = "hls finished sibling delta 0 presents";
        writeStreamInfMaster(dir / "d4-seq-fin-m0.m3u8", "d4-seq-fin-d0.m3u8", "d4-seq-live4.m3u8");
        testDecode((dir / "d4-seq-fin-m0.m3u8").string());

        g_case = "hls finished sibling delta +1 refuses";
        writeStreamInfMaster(dir / "d4-seq-fin-m1.m3u8", "d4-seq-fin-d1.m3u8", "d4-seq-live4.m3u8");
        refusePeek(dir / "d4-seq-fin-m1.m3u8");

        g_case = "hls finished sibling delta +2 presents";
        writeStreamInfMaster(dir / "d4-seq-fin-m2.m3u8", "d4-seq-fin-d2.m3u8", "d4-seq-live4.m3u8");
        testDecode((dir / "d4-seq-fin-m2.m3u8").string());

        // Finished EXT-X-MEDIA TYPE=VIDEO sibling: deltas 0, +1, +2.
        g_case = "hls finished TYPE=VIDEO sibling delta 0 presents";
        writeMediaVideoMaster(dir / "d4-seq-vid-m0.m3u8", "d4-seq-fin-d0.m3u8", "d4-seq-live4.m3u8");
        openLocalFirstFrame(dir / "d4-seq-vid-m0.m3u8");

        g_case = "hls finished TYPE=VIDEO sibling delta +1 refuses";
        writeMediaVideoMaster(dir / "d4-seq-vid-m1.m3u8", "d4-seq-fin-d1.m3u8", "d4-seq-live4.m3u8");
        refusePeek(dir / "d4-seq-vid-m1.m3u8");

        g_case = "hls finished TYPE=VIDEO sibling delta +2 presents";
        writeMediaVideoMaster(dir / "d4-seq-vid-m2.m3u8", "d4-seq-fin-d2.m3u8", "d4-seq-live4.m3u8");
        openLocalFirstFrame(dir / "d4-seq-vid-m2.m3u8");

        // Benign finished sibling delta +1 (all smallLongPmt) still presents.
        g_case = "hls benign finished sibling delta +1 presents";
        writeLiveSeq(dir / "d4-seq-live-benign.m3u8", 0);
        writeStreamInfMaster(dir / "d4-seq-fin-benign.m3u8", "d4-seq-fin-d1.m3u8",
                             "d4-seq-live-benign.m3u8");
        testDecode((dir / "d4-seq-fin-benign.m3u8").string());

        // Live STREAM-INF sibling (4 segs -> cur_seq_no = seq + 1):
        // deltas 0 (seq 0), +1 (seq 1), +2 (seq 2).
        writeLiveSeq(dir / "d4-seq-live-d0.m3u8", 0);
        writeLiveSeq(dir / "d4-seq-live-d1.m3u8", 1);
        writeLiveSeq(dir / "d4-seq-live-d2.m3u8", 2);

        g_case = "hls live sibling delta 0 presents";
        writeStreamInfMaster(dir / "d4-seq-live-m0.m3u8", "d4-seq-live-d0.m3u8", "d4-seq-live4.m3u8");
        openLocalFirstFrame(dir / "d4-seq-live-m0.m3u8");

        g_case = "hls live sibling delta +1 refuses";
        writeStreamInfMaster(dir / "d4-seq-live-m1.m3u8", "d4-seq-live-d1.m3u8", "d4-seq-live4.m3u8");
        refusePeek(dir / "d4-seq-live-m1.m3u8");

        g_case = "hls live sibling delta +2 presents";
        writeStreamInfMaster(dir / "d4-seq-live-m2.m3u8", "d4-seq-live-d2.m3u8", "d4-seq-live4.m3u8");
        openLocalFirstFrame(dir / "d4-seq-live-m2.m3u8");
    }

    // Issue #72: EXT-X-BYTERANGE compact N@offset, spaced "N @offset",
    // space after '@', no-offset implicit continuation, and Apple's compact
    // #EXT-X-BYTERANGE:326744@0 form.
    {
        const auto ranged_space = dir / "d4-id3-range-space.ts";
        const std::string id3_prefix = id3v23HlsTimestampTag();
        {
            std::ofstream out(ranged_space, std::ios::binary);
            out << std::string(20, 'X');
            out << id3_prefix;
            std::ifstream in(hugePmt, std::ios::binary);
            out << in.rdbuf();
        }
        const uint64_t slice = id3_prefix.size() + std::filesystem::file_size(hugePmt);

        auto writeSingleByteRange = [&](const std::filesystem::path& p,
                                        const std::string& range_spec,
                                        const std::string& seg_name) {
            std::ofstream out(p);
            out << "#EXTM3U\n#EXT-X-VERSION:4\n#EXT-X-TARGETDURATION:1\n"
                << "#EXT-X-MEDIA-SEQUENCE:0\n#EXTINF:0.040,\n"
                << "#EXT-X-BYTERANGE:" << range_spec << "\n"
                << seg_name << "\n#EXT-X-ENDLIST\n";
        };

        g_case = "hls BYTERANGE compact N@20 ID3 refuses";
        writeSingleByteRange(dir / "d4-br-compact.m3u8", std::to_string(slice) + "@20",
                             ranged_space.filename().string());
        refusePeek(dir / "d4-br-compact.m3u8");

        g_case = "hls BYTERANGE spaced N @20 ID3 refuses";
        writeSingleByteRange(dir / "d4-br-space-before.m3u8", std::to_string(slice) + " @20",
                             ranged_space.filename().string());
        refusePeek(dir / "d4-br-space-before.m3u8");

        g_case = "hls BYTERANGE space after @ ID3 refuses";
        writeSingleByteRange(dir / "d4-br-space-after.m3u8", std::to_string(slice) + "@ 20",
                             ranged_space.filename().string());
        refusePeek(dir / "d4-br-space-after.m3u8");

        g_case = "hls BYTERANGE spaces around @ ID3 refuses";
        writeSingleByteRange(dir / "d4-br-space-both.m3u8", std::to_string(slice) + " @ 20",
                             ranged_space.filename().string());
        refusePeek(dir / "d4-br-space-both.m3u8");

        g_case = "hls BYTERANGE benign spaced N @offset skips leading ID3";
        const auto benign_spaced = dir / "d4-br-benign-space.ts";
        {
            std::ofstream out(benign_spaced, std::ios::binary);
            out << id3_prefix;
            std::ifstream in(smallPmt, std::ios::binary);
            out << in.rdbuf();
        }
        writeSingleByteRange(dir / "d4-br-benign-space.m3u8",
                             std::to_string(std::filesystem::file_size(smallPmt)) + " @" +
                                 std::to_string(id3_prefix.size()),
                             benign_spaced.filename().string());
        testDecode((dir / "d4-br-benign-space.m3u8").string());

        // Compact Apple form (#EXT-X-BYTERANGE:326744@0) followed by an
        // implicit-offset range (no '@') starting at 326744.
        constexpr uint64_t kAppleRangeLen = 326744;
        std::string small_bytes;
        {
            std::ifstream in(smallPmt, std::ios::binary);
            std::ostringstream ss;
            ss << in.rdbuf();
            small_bytes = ss.str();
        }
        CHECK(!small_bytes.empty() && small_bytes.size() <= kAppleRangeLen &&
              (small_bytes.size() % 188) == 0);
        std::string padded_apple = small_bytes;
        std::string null_ts(188, static_cast<char>(0xFF));
        null_ts[0] = 0x47;
        null_ts[1] = 0x1F;
        null_ts[2] = static_cast<char>(0xFF);
        null_ts[3] = 0x10;
        while (padded_apple.size() + 188 <= kAppleRangeLen) {
            padded_apple += null_ts;
        }
        CHECK(padded_apple.size() == kAppleRangeLen);

        g_case = "hls BYTERANGE Apple 326744@0 + implicit offset benign presents";
        const auto apple_ok = dir / "d4-br-apple-ok.ts";
        {
            std::ofstream out(apple_ok, std::ios::binary);
            out << padded_apple << small_bytes;
        }
        {
            std::ofstream out(dir / "d4-br-apple-ok.m3u8");
            out << "#EXTM3U\n#EXT-X-VERSION:4\n#EXT-X-TARGETDURATION:11\n"
                << "#EXT-X-MEDIA-SEQUENCE:0\n#EXT-X-PLAYLIST-TYPE:VOD\n"
                << "#EXTINF:0.400,\t\n"
                << "#EXT-X-BYTERANGE:326744@0\n"
                << apple_ok.filename().string() << "\n"
                << "#EXTINF:0.400,\t\n"
                << "#EXT-X-BYTERANGE:" << small_bytes.size() << "\n"
                << apple_ok.filename().string() << "\n"
                << "#EXT-X-ENDLIST\n";
        }
        testDecode((dir / "d4-br-apple-ok.m3u8").string());

        g_case = "hls BYTERANGE Apple 326744@0 + implicit offset ID3 refuses";
        const auto apple_id3 = dir / "d4-br-apple-id3.ts";
        {
            std::ofstream out(apple_id3, std::ios::binary);
            out << padded_apple << id3_prefix;
            std::ifstream in(hugePmt, std::ios::binary);
            out << in.rdbuf();
        }
        {
            std::ofstream out(dir / "d4-br-apple-id3.m3u8");
            out << "#EXTM3U\n#EXT-X-VERSION:4\n#EXT-X-TARGETDURATION:11\n"
                << "#EXT-X-MEDIA-SEQUENCE:0\n#EXT-X-PLAYLIST-TYPE:VOD\n"
                << "#EXTINF:0.400,\n"
                << "#EXT-X-BYTERANGE:326744@0\n"
                << apple_id3.filename().string() << "\n"
                << "#EXTINF:0.040,\n"
                << "#EXT-X-BYTERANGE:" << slice << "\n"
                << apple_id3.filename().string() << "\n"
                << "#EXT-X-ENDLIST\n";
        }
        refusePeek(dir / "d4-br-apple-id3.m3u8");
    }

    // Issue #73: ID3v2.4 non-synchsafe frame size 00 00 00 80 + zlib PRIV,
    // plus valid Apple-style ID3v2.4 synchsafe timestamp tag and benign v2.4.
    {
        g_case = "hls ID3v2.4 non-synchsafe size 0x80 zlib PRIV refuses";
        const auto ts_bad = dir / "d4-id3v24-nonsynch.ts";
        CHECK(writePrefixed(hugePmt, ts_bad, id3v24NonSynchsafeTit2ZlibPriv()));
        writeMediaPlaylist(dir / "d4-id3v24-nonsynch.m3u8", ts_bad.filename().string());
        refusePeek(dir / "d4-id3v24-nonsynch.m3u8");

        g_case = "hls ID3v2.4 valid Apple timestamp PRIV refuses";
        const std::string apple_v24 = id3v24AppleTimestampTag();
        CHECK(apple_v24.size() == 73);
        CHECK(apple_v24[3] == 4);
        CHECK(static_cast<unsigned char>(apple_v24[9]) == 0x3f);
        CHECK(static_cast<unsigned char>(apple_v24[17]) == 0x35);
        CHECK(apple_v24[18] == 0 && apple_v24[19] == 0);
        const auto ts_apple = dir / "d4-id3v24-apple.ts";
        CHECK(writePrefixed(hugePmt, ts_apple, apple_v24));
        writeMediaPlaylist(dir / "d4-id3v24-apple.m3u8", ts_apple.filename().string());
        refusePeek(dir / "d4-id3v24-apple.m3u8");

        g_case = "hls ID3v2.4 benign synchsafe tag presents";
        const auto ts_ok = dir / "d4-id3v24-benign.ts";
        CHECK(writePrefixed(smallPmt, ts_ok, id3v24BenignSynchsafeTag()));
        writeMediaPlaylist(dir / "d4-id3v24-benign.m3u8", ts_ok.filename().string());
        testDecode((dir / "d4-id3v24-benign.m3u8").string());
    }

    {
        std::ifstream src(d4master);
        std::ofstream(dir / "failpeek.m3u8") << src.rdbuf();
    }
    {
        std::ifstream src(d4master);
        std::ofstream(dir / "garbage.m3u8") << src.rdbuf();
    }
    {
        std::ifstream src(d4master);
        std::ofstream(dir / "partial.m3u8") << src.rdbuf();
    }
    {
        std::ifstream src(dir / "d4-notakey-uri.m3u8");
        std::ofstream(dir / "notakey-http.m3u8") << src.rdbuf();
    }

    g_case = "hls extensionless http master audio";
    {
        std::ifstream src(d4master);
        std::ofstream dst(dir / "playlist");
        dst << src.rdbuf();
    }
    const std::filesystem::path get_log = dir / "d4-extless-gets.log";
    LocalHttp server = startLocalHttp(dir, get_log);
    CHECK(server.pid > 0);
    CHECK(server.port > 0);
    if (server.pid > 0 && server.port > 0) {
        const std::string httpBase = "http://127.0.0.1:" + std::to_string(server.port);
        auto openHttpSmall = [&](const std::string& url) {
            FfmpegDecoder decoder;
            const bool opened = decoder.open(url);
            CHECK(opened);
            if (opened) {
                DecodedFrame frame;
                CHECK(decoder.readFrame(frame));
                expectYuv420(frame);
            }
            decoder.close();
        };
        openHttpSmall(httpBase + "/playlist");
        g_case = "hls playlist.ts mpegurl http master audio";
        openHttpSmall(httpBase + "/playlist.ts");
        g_case = "hls seg.ts redirect http master audio";
        openHttpSmall(httpBase + "/seg.ts");
        g_case = "hls truncated EXTM3U preview refuses";
        FfmpegDecoder trunc;
        CHECK(!trunc.open(httpBase + "/trunc.m3u8"));
        trunc.close();
        g_case = "hls http peek failure refuses";
        FfmpegDecoder failpeek;
        CHECK(!failpeek.open(httpBase + "/failpeek.m3u8"));
        failpeek.close();
        g_case = "hls mpegurl body X refuses";
        FfmpegDecoder garbage;
        CHECK(!garbage.open(httpBase + "/garbage.m3u8"));
        garbage.close();
        g_case = "hls NOTAKEY URI= http presents small stream";
        openHttpSmall(httpBase + "/notakey-http.m3u8");
        g_case = "hls partial peek reset refuses";
        FfmpegDecoder partial;
        CHECK(!partial.open(httpBase + "/partial.m3u8"));
        partial.close();
        g_case = "hls chomp TYPE=AUDIO space http presents";
        {
            std::ifstream src(dir / "d4-chomp-space.m3u8");
            std::ofstream(dir / "chomp-http.m3u8") << src.rdbuf();
        }
        openHttpSmall(httpBase + "/chomp-http.m3u8");
        g_case = "hls 256-byte video/mp2t reset refuses";
        FfmpegDecoder decoy;
        CHECK(!decoy.open(httpBase + "/decoy256"));
        decoy.close();
        g_case = "hls 302 decoy then master refuses";
        FfmpegDecoder hop;
        CHECK(!hop.open(httpBase + "/hop.m3u8"));
        hop.close();
        {
            std::ifstream src(d4master);
            std::ofstream(dir / "decoyts") << src.rdbuf();
            std::ifstream src2(d4master);
            std::ofstream(dir / "decoyftyp") << src2.rdbuf();
            std::ifstream src3(d4master);
            std::ofstream(dir / "decoyfin") << src3.rdbuf();
        }
        g_case = "hls TS sync prefix reset refuses";
        FfmpegDecoder decoyts;
        CHECK(!decoyts.open(httpBase + "/decoyts"));
        decoyts.close();
        g_case = "hls ftyp prefix reset refuses";
        FfmpegDecoder decoyftyp;
        CHECK(!decoyftyp.open(httpBase + "/decoyftyp"));
        decoyftyp.close();
        g_case = "hls finished small TS reset refuses";
        FfmpegDecoder decoyfin;
        CHECK(!decoyfin.open(httpBase + "/decoyfin"));
        decoyfin.close();
        g_case = "hls 302 TS decoy then master refuses";
        FfmpegDecoder hopts;
        CHECK(!hopts.open(httpBase + "/hop-ts.m3u8"));
        hopts.close();
        g_case = "hls 302 ftyp decoy then master refuses";
        FfmpegDecoder hopftyp;
        CHECK(!hopftyp.open(httpBase + "/hop-ftyp.m3u8"));
        hopftyp.close();
        g_case = "hls 302 finished-TS decoy then master refuses";
        FfmpegDecoder hopfin;
        CHECK(!hopfin.open(httpBase + "/hop-fin.m3u8"));
        hopfin.close();
        {
            std::ifstream src(d4master);
            std::ofstream(dir / "fin-sync") << src.rdbuf();
            std::ifstream src2(d4master);
            std::ofstream(dir / "fin-ftyp") << src2.rdbuf();
            std::ifstream src3(d4master);
            std::ofstream(dir / "fin-small") << src3.rdbuf();
        }
        g_case = "hls finished sync exact-CL then master refuses";
        FfmpegDecoder finsync;
        CHECK(!finsync.open(httpBase + "/fin-sync"));
        finsync.close();
        g_case = "hls finished ftyp exact-CL then master refuses";
        FfmpegDecoder finftyp;
        CHECK(!finftyp.open(httpBase + "/fin-ftyp"));
        finftyp.close();
        g_case = "hls finished small TS exact-CL then master refuses";
        FfmpegDecoder finsmall;
        CHECK(!finsmall.open(httpBase + "/fin-small"));
        finsmall.close();

        {
            std::ofstream query(dir / "d4-query.m3u8");
            query << "#EXTM3U\n#EXT-X-VERSION:4\n#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
                  << "d4-query.m3u8?x=1\n";
            std::filesystem::create_directories(dir / "dotdot");
            std::filesystem::create_directories(dir / "id3");
            std::ofstream(dir / "dotdot" / "master.m3u8")
                << "#EXTM3U\n#EXT-X-VERSION:4\n#EXT-X-STREAM-INF:BANDWIDTH=400000\n"
                << "../id3/media.m3u8\n";
            std::ifstream id3src(d4id3media);
            std::ofstream(dir / "id3" / "media.m3u8") << id3src.rdbuf();
        }
        g_case = "hls query-stripped STREAM-INF ID3 refuses";
        FfmpegDecoder qurl;
        CHECK(!qurl.open(httpBase + "/d4-query.m3u8"));
        qurl.close();
        g_case = "hls relative .. STREAM-INF ID3 refuses";
        FfmpegDecoder dotdot;
        CHECK(!dotdot.open(httpBase + "/dotdot/master.m3u8"));
        dotdot.close();
        g_case = "hls .ts finished then master Content-Type flip refuses";
        FfmpegDecoder flipts;
        CHECK(!flipts.open(httpBase + "/flip.ts"));
        flipts.close();
        g_case = "hls .mp4 ftyp then master Content-Type flip refuses";
        FfmpegDecoder flipmp4;
        CHECK(!flipmp4.open(httpBase + "/flip.mp4"));
        flipmp4.close();
        g_case = "hls .ts 302 finished TS then master refuses";
        FfmpegDecoder fliphop;
        CHECK(!fliphop.open(httpBase + "/flip-hop.ts"));
        fliphop.close();
    }
    server.stop();
}

void testMissingFile(const std::filesystem::path& dir) {
    g_case = "missing file";
    FfmpegDecoder decoder;
    decoder.setAllowLocalFile(true);
    const std::string url = (dir / "no-such-file.mp4").string();
    CHECK(!decoder.open(url));
    CHECK(decoder.isHardware() == false);
    decoder.close();
    decoder.close();
}

// AUDIT7 B2: an HTTP playlist whose only segment is file:///… must not
// decode unless the caller set the local-file allowance. MQTT add and an
// http(s) --url leave that flag off. The allowance-on case proves the
// fixture is a real file segment, not a broken playlist.
void testHttpPlaylistFileSegment(const std::filesystem::path& mp4, const std::filesystem::path& dir) {
    g_case = "http playlist file:// segment";
    const std::filesystem::path playlist = dir / "file_seg.m3u8";
    {
        std::ofstream out(playlist);
        out << "#EXTM3U\n"
            << "#EXT-X-VERSION:3\n"
            << "#EXT-X-TARGETDURATION:1\n"
            << "#EXT-X-MEDIA-SEQUENCE:0\n"
            << "#EXTINF:0.400,\n"
            << "file://" << mp4.string() << "\n"
            << "#EXT-X-ENDLIST\n";
    }

    const std::filesystem::path get_log = dir / "file-seg-gets.log";
    LocalHttp server = startLocalHttp(dir, get_log);
    CHECK(server.pid > 0);
    CHECK(server.port > 0);
    if (server.pid <= 0 || server.port <= 0) {
        return;
    }
    const std::string hostPath = "127.0.0.1:" + std::to_string(server.port) + "/file_seg.m3u8";
    const std::string url = "http://" + hostPath;
    const std::string hlsUrl = "hls+http://" + hostPath;

    FfmpegDecoder remote;
    CHECK(!remote.open(url));
    remote.close();

    g_case = "hls+http playlist file:// segment";
    FfmpegDecoder nested;
    CHECK(!nested.open(hlsUrl));
    nested.close();
    g_case = "http playlist file:// segment";

    FfmpegDecoder local;
    local.setAllowLocalFile(true);
    const bool opened = local.open(url);
    CHECK(opened);
    if (opened) {
        DecodedFrame frame;
        CHECK(local.readFrame(frame));
        expectYuv420(frame);
    }
    local.close();
    server.stop();
}

}  // namespace

int main() {
    try {
        const std::string ffmpeg = ffmpegBinary();
        TempDir tmp;
        const std::filesystem::path log = tmp.path() / "ffmpeg.log";
        const std::filesystem::path mp4 = tmp.path() / "clip.mp4";

        g_case = "generate mp4";
        const int mp4_rc = run(
            {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
             "-i", "testsrc=size=160x120:rate=10:duration=0.4",
             "-c:v", "mpeg4", "-pix_fmt", "yuv420p", mp4.string()},
            log);
        if (mp4_rc == 127) {
            std::cout << "SKIP ffmpeg CLI not found\n";
            return kSkip;
        }
        if (mp4_rc != 0) {
            std::cerr << "failed to generate MP4 fixture (exit " << mp4_rc << ")\n"
                      << readFile(log);
            return 1;
        }

        g_case = "mp4";
        testDecode(mp4.string());
        testMissingFile(tmp.path());
        testRejectGif(ffmpeg, tmp.path());
        testRejectCoverMp3(ffmpeg, tmp.path());
        testRejectAttachedPic(ffmpeg, mp4, tmp.path());
        testHttpPlaylistFileSegment(mp4, tmp.path());
        testExtentCap(ffmpeg, tmp.path());
        testLateStreamMaxPixels(ffmpeg, tmp.path());

        g_case = "generate hls";
        const std::filesystem::path hls_dir = tmp.path() / "hls";
        std::filesystem::create_directories(hls_dir);
        const std::filesystem::path playlist = hls_dir / "index.m3u8";
        const int hls_rc = run(
            {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
             "-i", "testsrc=size=160x120:rate=10:duration=0.4",
             "-c:v", "libx264", "-pix_fmt", "yuv420p",
             "-hls_time", "1", "-hls_list_size", "0", playlist.string()},
            log);
        bool hls_decoded = false;
        if (hls_rc == 0) {
            g_case = "hls";
            testDecode(playlist.string());
            hls_decoded = true;
            testAdtsAudioMaster(ffmpeg, tmp.path());
            testPackedAudioStreamInfMasters(ffmpeg, tmp.path());

            g_case = "generate hls master";
            const std::filesystem::path master_root = tmp.path() / "master";
            const std::filesystem::path lo_dir = master_root / "lo";
            const std::filesystem::path hi_dir = master_root / "hi";
            std::filesystem::create_directories(lo_dir);
            std::filesystem::create_directories(hi_dir);
            // Eight seconds, one-second segments. find_stream_info probes the
            // start of both variants; the last segment is past that probe, so
            // a discard miss still fetches it and this test fails.
            const int lo_enc = run(
                {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
                 "-i", "testsrc=size=320x240:rate=10:duration=8",
                 "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
                 "-g", "10", "-hls_time", "1", "-hls_list_size", "0",
                 "-hls_playlist_type", "vod",
                 "-hls_segment_filename", (lo_dir / "index%d.ts").string(),
                 (lo_dir / "index.m3u8").string()},
                log);
            const int hi_enc = run(
                {ffmpeg, "-y", "-loglevel", "error", "-f", "lavfi",
                 "-i", "testsrc=size=640x480:rate=10:duration=8",
                 "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
                 "-g", "10", "-hls_time", "1", "-hls_list_size", "0",
                 "-hls_playlist_type", "vod",
                 "-hls_segment_filename", (hi_dir / "index%d.ts").string(),
                 (hi_dir / "index.m3u8").string()},
                log);
            if (lo_enc != 0 || hi_enc != 0) {
                std::cerr << "failed to generate dual-variant HLS fixture (lo " << lo_enc
                          << " hi " << hi_enc << ")\n"
                          << readFile(log);
                return 1;
            }
            const int last_index = maxSegmentIndex(lo_dir);
            const int hi_last = maxSegmentIndex(hi_dir);
            if (last_index < 4 || hi_last != last_index) {
                std::cerr << "dual-variant fixture segments lo=" << last_index
                          << " hi=" << hi_last << "\n";
                return 1;
            }
            const std::filesystem::path get_log = master_root / "gets.log";
            LocalHttp server = startLocalHttp(master_root, get_log);
            if (server.pid <= 0 || server.port <= 0) {
                std::cerr << "failed to bind local HLS server\n";
                return 1;
            }
            testMasterOrder(server, master_root, get_log, true, last_index);
            testMasterOrder(server, master_root, get_log, false, last_index);
            server.stop();
        } else if (hls_rc == 127) {
            std::cout << "SKIP ffmpeg CLI not found\n";
            return kSkip;
        } else {
            const std::string hls_log = readFile(log);
            if (!encoderMissing(hls_log)) {
                std::cerr << "failed to generate HLS fixture (exit " << hls_rc << ")\n" << hls_log;
                return 1;
            }
            std::cout << "HLS fixture skipped: libx264 encoder not available\n";
        }

        if (decoderTestsRequired() && !hls_decoded) {
            std::cerr << "HLS coverage required (AMS_REQUIRE_DECODER_TESTS=1) but it did not run\n";
            return 1;
        }

        if (g_failures != 0) {
            std::cerr << g_failures << " check(s) failed\n";
            return 1;
        }
        std::cout << "ffmpeg_decoder_tests ok (" << (hls_decoded ? "mp4, hls" : "mp4") << ")\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "FAIL exception " << ex.what() << "\n";
        return 1;
    }
}
