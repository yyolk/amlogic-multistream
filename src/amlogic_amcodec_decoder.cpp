#include "amlogic_amcodec_decoder.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <iostream>
#include <linux/videodev2.h>
#include <mutex>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavutil/avstring.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
}

namespace {

constexpr const char* kRwTimeoutUs = "15000000";
constexpr const char* kFormatWhitelist = "hls,mpegts,mov,mp4,mpeg";
constexpr int kMaxPollSliceMs = 100;
constexpr int kWriteRetrySliceMs = 20;
constexpr int kEofDrainTimeoutMs = 500;
constexpr int kMaxExtent = 8192;

std::atomic<bool> gHwSlotBusy{false};

std::string avErrString(int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(err, buf, sizeof(buf));
    return std::string(buf);
}

bool hasAnnexBStartCode(const uint8_t* data, int size) {
    if (data == nullptr || size < 3) {
        return false;
    }
    if (size >= 4 && data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1) {
        return true;
    }
    return data[0] == 0 && data[1] == 0 && data[2] == 1;
}

unsigned int computeAmcodecRate(const AVStream* stream) {
    if (stream != nullptr) {
        AVRational fps = stream->avg_frame_rate;
        if (fps.num <= 0 || fps.den <= 0) {
            fps = stream->r_frame_rate;
        }
        if (fps.num > 0 && fps.den > 0) {
            const int64_t rate = (96000LL * static_cast<int64_t>(fps.den)) / static_cast<int64_t>(fps.num);
            if (rate >= 400 && rate <= 96000) {
                return static_cast<unsigned int>(rate);
            }
        }
    }
    return 96000u / 30u;
}

// Runtime dlopen wrapper around CoreELEC's on-image libamcodec.so.
// Once loaded, the default library handle stays resident for the life of the
// process (never dlclosed on the tick thread).
class DlAmcodecOps : public AmcodecOps {
public:
    using CodecInitFn = int (*)(amcodec::CodecPara*);
    using CodecCloseFn = int (*)(amcodec::CodecPara*);
    using CodecWriteFn = int (*)(amcodec::CodecPara*, void*, int);
    using CodecCheckinPtsUs64Fn = int (*)(amcodec::CodecPara*, uint64_t);
    using CodecGetVbufStateFn = int (*)(amcodec::CodecPara*, amcodec::BufStatus*);
    using CodecSetCntlModeFn = int (*)(amcodec::CodecPara*, unsigned int);
    using CodecSetVideoDelayFn = int (*)(amcodec::CodecPara*, int);
    using CodecSetSyncEnableFn = int (*)(amcodec::CodecPara*, int);
    using CodecSetFreerunFn = int (*)(amcodec::CodecPara*, unsigned int);
    using CodecGetVdecInfoFn = int (*)(amcodec::CodecPara*, amcodec::VdecInfo*);

    static std::shared_ptr<AmcodecOps> load(const std::string& requestedPath, std::string& error) {
        if (requestedPath.empty()) {
            static std::mutex mu;
            static std::shared_ptr<DlAmcodecOps> cached;
            std::lock_guard<std::mutex> lock(mu);
            if (cached) {
                return cached;
            }
            const char* candidates[] = {
                "libamcodec.so",
                "libamcodec.so.0",
                "/usr/lib/libamcodec.so",
                "/usr/lib/libamcodec.so.0",
            };
            std::string lastErr;
            for (const char* path : candidates) {
                auto loaded = loadOne(path, lastErr);
                if (loaded) {
                    cached = std::move(loaded);
                    return cached;
                }
            }
            error = "dlopen libamcodec.so failed: " + lastErr;
            return nullptr;
        }
        return loadOne(requestedPath.c_str(), error);
    }

    int codecInit(amcodec::CodecPara* para) override { return codecInit_(para); }
    int codecClose(amcodec::CodecPara* para) override { return codecClose_(para); }
    int codecWrite(amcodec::CodecPara* para, void* buf, int len) override {
        return codecWrite_(para, buf, len);
    }
    int codecCheckinPtsUs64(amcodec::CodecPara* para, uint64_t ptsUs64) override {
        return codecCheckinPtsUs64_(para, ptsUs64);
    }
    int codecGetVbufState(amcodec::CodecPara* para, amcodec::BufStatus* status) override {
        return codecGetVbufState_(para, status);
    }
    int codecSetCntlMode(amcodec::CodecPara* para, unsigned int mode) override {
        return codecSetCntlMode_(para, mode);
    }
    int codecSetVideoDelayLimitedMs(amcodec::CodecPara* para, int delayMs) override {
        return codecSetVideoDelay_ ? codecSetVideoDelay_(para, delayMs) : 0;
    }
    int codecSetSyncEnable(amcodec::CodecPara* para, int enable) override {
        return codecSetSyncEnable_ ? codecSetSyncEnable_(para, enable) : 0;
    }
    int codecSetFreerunMode(amcodec::CodecPara* para, unsigned int mode) override {
        return codecSetFreerun_ ? codecSetFreerun_(para, mode) : 0;
    }
    int codecGetVdecInfo(amcodec::CodecPara* para, amcodec::VdecInfo* info) override {
        return codecGetVdecInfo_ ? codecGetVdecInfo_(para, info) : -1;
    }

    int openVideoDevice(const std::string& path) override {
        return ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    }

    void closeVideoDevice(int fd) override {
        if (fd >= 0) {
            ::close(fd);
        }
    }

    int dequeueVideoFrame(int fd, uint32_t& index, uint64_t& ptsUs64) override {
        struct v4l2_buffer vbuf {};
        vbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (::ioctl(fd, VIDIOC_DQBUF, &vbuf) < 0) {
            return errno != 0 ? errno : EIO;
        }
        index = vbuf.index;
        ptsUs64 = (static_cast<uint64_t>(static_cast<uint32_t>(vbuf.timestamp.tv_sec)) << 32) |
                  static_cast<uint64_t>(static_cast<uint32_t>(vbuf.timestamp.tv_usec));
        return 0;
    }

    int queueVideoFrame(int fd, uint32_t index, bool drop) override {
        struct v4l2_buffer vbuf {};
        vbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        vbuf.index = index;
        if (drop) {
            vbuf.flags |= V4L2_BUF_FLAG_DONE;
        }
        return ::ioctl(fd, VIDIOC_QBUF, &vbuf);
    }

private:
    template <typename Fn>
    static bool resolveRequired(void* handle, const char* name, Fn& out, std::string& error) {
        ::dlerror();
        void* sym = ::dlsym(handle, name);
        const char* err = ::dlerror();
        if (sym == nullptr || err != nullptr) {
            error = std::string("missing required libamcodec symbol '") + name + "'" +
                    (err ? (std::string(": ") + err) : std::string());
            return false;
        }
        static_assert(sizeof(Fn) == sizeof(void*), "function pointer size mismatch");
        std::memcpy(&out, &sym, sizeof(out));
        return true;
    }

    template <typename Fn>
    static void resolveOptional(void* handle, const char* name, Fn& out) {
        ::dlerror();
        void* sym = ::dlsym(handle, name);
        if (sym != nullptr && ::dlerror() == nullptr) {
            static_assert(sizeof(Fn) == sizeof(void*), "function pointer size mismatch");
            std::memcpy(&out, &sym, sizeof(out));
        }
    }

    static std::shared_ptr<DlAmcodecOps> loadOne(const char* path, std::string& error) {
        ::dlerror();
        void* handle = ::dlopen(path, RTLD_LAZY | RTLD_LOCAL);
        if (handle == nullptr) {
            const char* err = ::dlerror();
            error = err != nullptr ? err : "unknown dlopen error";
            return nullptr;
        }

        auto ops = std::make_shared<DlAmcodecOps>();
        ops->handle_ = handle;
        if (!resolveRequired(handle, "codec_init", ops->codecInit_, error) ||
            !resolveRequired(handle, "codec_close", ops->codecClose_, error) ||
            !resolveRequired(handle, "codec_write", ops->codecWrite_, error) ||
            !resolveRequired(handle, "codec_checkin_pts_us64", ops->codecCheckinPtsUs64_, error) ||
            !resolveRequired(handle, "codec_get_vbuf_state", ops->codecGetVbufState_, error) ||
            !resolveRequired(handle, "codec_set_cntl_mode", ops->codecSetCntlMode_, error)) {
            ::dlclose(handle);
            ops->handle_ = nullptr;
            return nullptr;
        }
        resolveOptional(handle, "codec_set_video_delay_limited_ms", ops->codecSetVideoDelay_);
        resolveOptional(handle, "codec_set_syncenable", ops->codecSetSyncEnable_);
        resolveOptional(handle, "codec_set_freerun_mode", ops->codecSetFreerun_);
        resolveOptional(handle, "codec_get_vdec_info", ops->codecGetVdecInfo_);
        return ops;
    }

    void* handle_ = nullptr;
    CodecInitFn codecInit_ = nullptr;
    CodecCloseFn codecClose_ = nullptr;
    CodecWriteFn codecWrite_ = nullptr;
    CodecCheckinPtsUs64Fn codecCheckinPtsUs64_ = nullptr;
    CodecGetVbufStateFn codecGetVbufState_ = nullptr;
    CodecSetCntlModeFn codecSetCntlMode_ = nullptr;
    CodecSetVideoDelayFn codecSetVideoDelay_ = nullptr;
    CodecSetSyncEnableFn codecSetSyncEnable_ = nullptr;
    CodecSetFreerunFn codecSetFreerun_ = nullptr;
    CodecGetVdecInfoFn codecGetVdecInfo_ = nullptr;
};

}  // namespace

AmlogicAmcodecDecoder::AmlogicAmcodecDecoder(AmlogicAmcodecOptions options)
    : options_(std::move(options)) {
    std::memset(&para_, 0, sizeof(para_));
    para_.handle = -1;
    para_.cntl_handle = -1;
    para_.sub_handle = -1;
    para_.audio_utils_handle = -1;
}

AmlogicAmcodecDecoder::~AmlogicAmcodecDecoder() {
    close();
}

int AmlogicAmcodecDecoder::interruptCallback(void* opaque) {
    auto* self = static_cast<AmlogicAmcodecDecoder*>(opaque);
    return (self != nullptr && self->aborted_.load(std::memory_order_acquire)) ? 1 : 0;
}

void AmlogicAmcodecDecoder::abortFromSignal() noexcept {
    aborted_.store(true, std::memory_order_release);
    const int fd = wakeFd_.load(std::memory_order_acquire);
    if (fd >= 0) {
        const uint64_t one = 1;
        const ssize_t ignored = ::write(fd, &one, sizeof(one));
        (void)ignored;
    }
}

void AmlogicAmcodecDecoder::abort() {
    abortFromSignal();
}

bool AmlogicAmcodecDecoder::writeSysfsBestEffort(const std::string& path,
                                                 const std::string& value) const {
    const int fd = ::open(path.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    const ssize_t n = ::write(fd, value.data(), value.size());
    ::close(fd);
    return n == static_cast<ssize_t>(value.size());
}

bool AmlogicAmcodecDecoder::waitSlice(int maxMs) const {
    if (aborted_.load(std::memory_order_acquire)) {
        return false;
    }
    const int timeoutMs = std::min(std::max(maxMs, 1), kMaxPollSliceMs);
    const int fd = wakeFd_.load(std::memory_order_acquire);
    if (fd < 0) {
        return !aborted_.load(std::memory_order_acquire);
    }
    struct pollfd pfd {};
    pfd.fd = fd;
    pfd.events = POLLIN;
    const int rc = ::poll(&pfd, 1, timeoutMs);
    if (rc < 0 && errno != EINTR) {
        return false;
    }
    return !aborted_.load(std::memory_order_acquire);
}

bool AmlogicAmcodecDecoder::open(const std::string& url) {
    close();
    lastError_.clear();

#if !defined(AMLOGIC_AMCODEC)
    (void)url;
    lastError_ = "AmlogicAmcodecDecoder requires GS-King X / CoreELEC (built without AMLOGIC_AMCODEC)";
    std::cerr << lastError_ << "\n";
    return false;
#else
    if (aborted_.load(std::memory_order_acquire)) {
        lastError_ = "AmlogicAmcodecDecoder: aborted before open";
        return false;
    }
    if (url.empty() || url.find('\0') != std::string::npos) {
        lastError_ = "AmlogicAmcodecDecoder: invalid URL";
        std::cerr << lastError_ << "\n";
        return false;
    }

    if (options_.ops) {
        activeOps_ = options_.ops;
    } else {
        std::string loadErr;
        activeOps_ = DlAmcodecOps::load(options_.libraryPath, loadErr);
        if (!activeOps_) {
            lastError_ = "AmlogicAmcodecDecoder: " + loadErr;
            std::cerr << lastError_ << "\n";
            return false;
        }
    }

    if (options_.enforceSingleInstance) {
        if (gHwSlotBusy.exchange(true, std::memory_order_acq_rel)) {
            lastError_ = "AmlogicAmcodecDecoder: hardware decode slot busy (stage-1 supports 1 stream)";
            std::cerr << lastError_ << "\n";
            activeOps_.reset();
            return false;
        }
        hwSlotHeld_ = true;
    }

    const int efd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (efd < 0) {
        lastError_ = std::string("AmlogicAmcodecDecoder: eventfd failed: ") + std::strerror(errno);
        std::cerr << lastError_ << "\n";
        quiesce();
        return false;
    }
    wakeFd_.store(efd, std::memory_order_release);
    if (aborted_.load(std::memory_order_acquire)) {
        lastError_ = "AmlogicAmcodecDecoder: aborted";
        quiesce();
        return false;
    }

    fmtCtx_ = avformat_alloc_context();
    if (fmtCtx_ == nullptr) {
        lastError_ = "AmlogicAmcodecDecoder: avformat_alloc_context failed";
        std::cerr << lastError_ << "\n";
        quiesce();
        return false;
    }
    fmtCtx_->interrupt_callback.callback = &AmlogicAmcodecDecoder::interruptCallback;
    fmtCtx_->interrupt_callback.opaque = this;

    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "rw_timeout", kRwTimeoutUs, 0);
    av_dict_set(&opts, "user_agent", "amlogic-multistream/0.1", 0);
    av_dict_set(&opts, "protocol_whitelist",
                allowLocalFile_ ? "file,http,https,tls,tcp,crypto,hls"
                                : "http,https,tls,tcp,crypto,hls",
                0);
    av_dict_set(&opts, "format_whitelist", kFormatWhitelist, 0);

    int ret = avformat_open_input(&fmtCtx_, url.c_str(), nullptr, &opts);
    av_dict_free(&opts);
    if (ret < 0) {
        lastError_ = "AmlogicAmcodecDecoder: avformat_open_input failed: " + avErrString(ret);
        std::cerr << lastError_ << "\n";
        quiesce();
        return false;
    }
    if (fmtCtx_->iformat == nullptr || fmtCtx_->iformat->name == nullptr ||
        av_match_list(fmtCtx_->iformat->name, kFormatWhitelist, ',') <= 0) {
        lastError_ = "AmlogicAmcodecDecoder: container format rejected";
        std::cerr << lastError_ << "\n";
        quiesce();
        return false;
    }

    ret = avformat_find_stream_info(fmtCtx_, nullptr);
    if (ret < 0) {
        lastError_ = "AmlogicAmcodecDecoder: avformat_find_stream_info failed: " + avErrString(ret);
        std::cerr << lastError_ << "\n";
        quiesce();
        return false;
    }

    videoStreamIndex_ = av_find_best_stream(fmtCtx_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (videoStreamIndex_ < 0) {
        lastError_ = "AmlogicAmcodecDecoder: no video stream in input";
        std::cerr << lastError_ << "\n";
        quiesce();
        return false;
    }

    for (unsigned int i = 0; i < fmtCtx_->nb_streams; ++i) {
        if (static_cast<int>(i) != videoStreamIndex_) {
            fmtCtx_->streams[i]->discard = AVDISCARD_ALL;
        }
    }

    AVStream* stream = fmtCtx_->streams[videoStreamIndex_];
    const AVCodecParameters* par = stream->codecpar;
    if (par == nullptr || par->width <= 0 || par->height <= 0 ||
        par->width > kMaxExtent || par->height > kMaxExtent) {
        lastError_ = "AmlogicAmcodecDecoder: invalid video dimensions";
        std::cerr << lastError_ << "\n";
        quiesce();
        return false;
    }

    width_ = par->width;
    height_ = par->height;
    const bool is4k = (width_ > 1920 || height_ > 1080);

    int vformat = amcodec::kVFormatUnknown;
    unsigned int decFormat = amcodec::kVideoDecFormatUnknown;
    const char* bsfName = nullptr;
    bool needsBsf = false;

    if (par->codec_id == AV_CODEC_ID_H264) {
        vformat = is4k ? amcodec::kVFormatH264_4k2k : amcodec::kVFormatH264;
        decFormat = is4k ? amcodec::kVideoDecFormatH264_4k2k : amcodec::kVideoDecFormatH264;
        bsfName = "h264_mp4toannexb";
        needsBsf = (par->extradata_size > 0 && par->extradata != nullptr &&
                    !hasAnnexBStartCode(par->extradata, par->extradata_size));
    } else if (par->codec_id == AV_CODEC_ID_HEVC) {
        vformat = amcodec::kVFormatHevc;
        decFormat = amcodec::kVideoDecFormatHevc;
        bsfName = "hevc_mp4toannexb";
        needsBsf = (par->extradata_size > 0 && par->extradata != nullptr &&
                    !hasAnnexBStartCode(par->extradata, par->extradata_size));
    } else {
        lastError_ = "AmlogicAmcodecDecoder: unsupported codec (stage-1 supports H.264 and HEVC)";
        std::cerr << lastError_ << "\n";
        quiesce();
        return false;
    }

    if (needsBsf) {
        const AVBitStreamFilter* filter = av_bsf_get_by_name(bsfName);
        if (filter == nullptr) {
            lastError_ = std::string("AmlogicAmcodecDecoder: bitstream filter not found: ") + bsfName;
            std::cerr << lastError_ << "\n";
            quiesce();
            return false;
        }
        ret = av_bsf_alloc(filter, &bsfCtx_);
        if (ret < 0 || bsfCtx_ == nullptr) {
            lastError_ = "AmlogicAmcodecDecoder: av_bsf_alloc failed: " + avErrString(ret);
            std::cerr << lastError_ << "\n";
            quiesce();
            return false;
        }
        ret = avcodec_parameters_copy(bsfCtx_->par_in, par);
        if (ret < 0) {
            lastError_ = "AmlogicAmcodecDecoder: avcodec_parameters_copy failed: " + avErrString(ret);
            std::cerr << lastError_ << "\n";
            quiesce();
            return false;
        }
        bsfCtx_->time_base_in = stream->time_base;
        ret = av_bsf_init(bsfCtx_);
        if (ret < 0) {
            lastError_ = "AmlogicAmcodecDecoder: av_bsf_init failed: " + avErrString(ret);
            std::cerr << lastError_ << "\n";
            quiesce();
            return false;
        }
    } else if (par->extradata_size > 0 && par->extradata != nullptr &&
               hasAnnexBStartCode(par->extradata, par->extradata_size)) {
        annexBHeader_.assign(par->extradata, par->extradata + par->extradata_size);
    }

    pkt_ = av_packet_alloc();
    bsfPkt_ = av_packet_alloc();
    if (pkt_ == nullptr || bsfPkt_ == nullptr) {
        lastError_ = "AmlogicAmcodecDecoder: av_packet_alloc failed";
        std::cerr << lastError_ << "\n";
        quiesce();
        return false;
    }

    if (aborted_.load(std::memory_order_acquire)) {
        lastError_ = "AmlogicAmcodecDecoder: aborted before device open";
        quiesce();
        return false;
    }

    videoFd_ = activeOps_->openVideoDevice(options_.videoDevicePath);
    if (videoFd_ < 0) {
        lastError_ = "AmlogicAmcodecDecoder: cannot open " + options_.videoDevicePath + ": " +
                     std::strerror(errno);
        std::cerr << lastError_ << "\n";
        quiesce();
        return false;
    }

    std::memset(&para_, 0, sizeof(para_));
    para_.handle = -1;
    para_.cntl_handle = -1;
    para_.sub_handle = -1;
    para_.audio_utils_handle = -1;
    para_.stream_type = amcodec::kStreamTypeEsVideo;
    para_.has_video = 1;
    para_.has_audio = 0;
    para_.has_sub = 0;
    para_.noblock = 1;
    para_.video_type = vformat;
    para_.dec_mode = amcodec::kDecModeFrame;
    para_.video_path = amcodec::kFrameBasePathAmlvideoAmvideo;
    para_.display_mode = amcodec::kDisplayModeAmvideo;
    para_.am_sysinfo.format = decFormat;
    para_.am_sysinfo.width = static_cast<unsigned int>(width_);
    para_.am_sysinfo.height = static_cast<unsigned int>(height_);
    para_.am_sysinfo.rate = computeAmcodecRate(stream);
    para_.am_sysinfo.param =
        reinterpret_cast<void*>(amcodec::kParamExternalPts | amcodec::kParamSyncOutside);

    const int initRc = activeOps_->codecInit(&para_);
    if (initRc != 0) {
        lastError_ = "AmlogicAmcodecDecoder: codec_init failed (" + std::to_string(initRc) + ")";
        std::cerr << lastError_ << "\n";
        quiesce();
        return false;
    }
    codecInitialized_ = true;

    activeOps_->codecSetCntlMode(&para_, amcodec::kTrickModeNone);
    activeOps_->codecSetVideoDelayLimitedMs(&para_, 1000);
    activeOps_->codecSetSyncEnable(&para_, 0);
    activeOps_->codecSetFreerunMode(&para_, 1);

    tsyncDisabled_ = writeSysfsBestEffort(options_.sysfsTsyncRoot + "/enable", "0\n");
    writeSysfsBestEffort(options_.sysfsVideoRoot + "/freerun_mode", "1\n");

    headerSent_ = false;
    eofReached_ = false;
    hasPendingFrame_ = false;
    heldBufferIndex_ = -1;
    open_ = true;
    return true;
#endif
}

void AmlogicAmcodecDecoder::fillSelfPresented(DecodedFrame& out, uint64_t ptsUs64) {
    amcodec::VdecInfo info{};
    if (activeOps_ && activeOps_->codecGetVdecInfo(&para_, &info) == 0) {
        if (info.frame_width > 0 && info.frame_width <= static_cast<unsigned int>(kMaxExtent) &&
            info.frame_height > 0 && info.frame_height <= static_cast<unsigned int>(kMaxExtent)) {
            width_ = static_cast<int>(info.frame_width);
            height_ = static_cast<int>(info.frame_height);
        }
    }
    out = DecodedFrame{};
    out.format = FramePixelFormat::SelfPresented;
    out.width = width_;
    out.height = height_;
    out.pts = static_cast<int64_t>(ptsUs64);
    out.time_base_num = 1;
    out.time_base_den = 1000000;
}

bool AmlogicAmcodecDecoder::tryDequeueFrame(DecodedFrame& out) {
    if (!activeOps_ || videoFd_ < 0) {
        return false;
    }
    uint32_t index = 0;
    uint64_t ptsUs64 = 0;
    const int dqRc = activeOps_->dequeueVideoFrame(videoFd_, index, ptsUs64);
    if (dqRc != 0) {
        return false;
    }
    heldBufferIndex_ = static_cast<int64_t>(index);
    const int qRc = activeOps_->queueVideoFrame(videoFd_, index, false);
    if (qRc == 0) {
        heldBufferIndex_ = -1;
    }
    fillSelfPresented(out, ptsUs64);
    return true;
}

bool AmlogicAmcodecDecoder::writePacket(const uint8_t* data,
                                        int size,
                                        int64_t ptsUs,
                                        bool& gotPendingFrame) {
    if (data == nullptr || size <= 0) {
        return true;
    }
    if (ptsUs >= 0) {
        activeOps_->codecCheckinPtsUs64(&para_, static_cast<uint64_t>(ptsUs));
    }

    int offset = 0;
    const auto stallDeadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(options_.stallTimeoutMs);

    while (offset < size) {
        if (aborted_.load(std::memory_order_acquire)) {
            return false;
        }

        amcodec::BufStatus status{};
        if (activeOps_->codecGetVbufState(&para_, &status) == 0 && status.size > 0 &&
            status.free_len == 0) {
            if (!gotPendingFrame && tryDequeueFrame(pendingFrame_)) {
                gotPendingFrame = true;
            }
            if (std::chrono::steady_clock::now() >= stallDeadline) {
                lastError_ = "AmlogicAmcodecDecoder: video buffer remained full past timeout";
                return false;
            }
            if (!waitSlice(kWriteRetrySliceMs)) {
                return false;
            }
            continue;
        }

        errno = 0;
        const int written = activeOps_->codecWrite(
            &para_, const_cast<uint8_t*>(data + offset), size - offset);
        if (written > 0) {
            offset += written;
            continue;
        }
        if (written == 0 || errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            if (!gotPendingFrame && tryDequeueFrame(pendingFrame_)) {
                gotPendingFrame = true;
            }
            if (std::chrono::steady_clock::now() >= stallDeadline) {
                lastError_ = "AmlogicAmcodecDecoder: codec_write timed out";
                return false;
            }
            if (!waitSlice(kWriteRetrySliceMs)) {
                return false;
            }
            continue;
        }
        lastError_ = "AmlogicAmcodecDecoder: codec_write failed (" + std::to_string(written) + ")";
        return false;
    }
    return true;
}

bool AmlogicAmcodecDecoder::readFrame(DecodedFrame& frame) {
    frame = DecodedFrame{};
#if !defined(AMLOGIC_AMCODEC)
    return false;
#else
    if (!open_ || !codecInitialized_ || !activeOps_ ||
        aborted_.load(std::memory_order_acquire)) {
        return false;
    }

    if (hasPendingFrame_) {
        frame = pendingFrame_;
        hasPendingFrame_ = false;
        return true;
    }

    if (tryDequeueFrame(frame)) {
        return true;
    }

    const auto stallDeadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(options_.stallTimeoutMs);

    while (!aborted_.load(std::memory_order_acquire)) {
        if (!eofReached_) {
            av_packet_unref(pkt_);
            const int r = av_read_frame(fmtCtx_, pkt_);
            if (r == AVERROR_EOF) {
                eofReached_ = true;
            } else if (r < 0) {
                lastError_ = "AmlogicAmcodecDecoder: av_read_frame failed: " + avErrString(r);
                return false;
            } else {
                if (pkt_->stream_index != videoStreamIndex_) {
                    continue;
                }
                if (!headerSent_ && !annexBHeader_.empty()) {
                    bool pending = false;
                    if (!writePacket(annexBHeader_.data(),
                                     static_cast<int>(annexBHeader_.size()), -1, pending)) {
                        return false;
                    }
                    headerSent_ = true;
                    if (pending) {
                        hasPendingFrame_ = true;
                    }
                }

                const AVRational tb = fmtCtx_->streams[videoStreamIndex_]->time_base;
                auto packetPtsUs = [&](const AVPacket* p) -> int64_t {
                    const int64_t ts = (p->pts != AV_NOPTS_VALUE) ? p->pts : p->dts;
                    if (ts == AV_NOPTS_VALUE || tb.num <= 0 || tb.den <= 0) {
                        return -1;
                    }
                    const int64_t us = av_rescale_q(ts, tb, AVRational{1, 1000000});
                    return us < 0 ? 0 : us;
                };

                if (bsfCtx_ != nullptr) {
                    const int sendRc = av_bsf_send_packet(bsfCtx_, pkt_);
                    if (sendRc < 0) {
                        lastError_ = "AmlogicAmcodecDecoder: av_bsf_send_packet failed: " +
                                     avErrString(sendRc);
                        return false;
                    }
                    while (true) {
                        av_packet_unref(bsfPkt_);
                        const int recvRc = av_bsf_receive_packet(bsfCtx_, bsfPkt_);
                        if (recvRc == AVERROR(EAGAIN) || recvRc == AVERROR_EOF) {
                            break;
                        }
                        if (recvRc < 0) {
                            lastError_ = "AmlogicAmcodecDecoder: av_bsf_receive_packet failed: " +
                                         avErrString(recvRc);
                            return false;
                        }
                        bool pending = hasPendingFrame_;
                        if (!writePacket(bsfPkt_->data, bsfPkt_->size, packetPtsUs(bsfPkt_),
                                         pending)) {
                            return false;
                        }
                        hasPendingFrame_ = pending;
                    }
                } else {
                    bool pending = hasPendingFrame_;
                    if (!writePacket(pkt_->data, pkt_->size, packetPtsUs(pkt_), pending)) {
                        return false;
                    }
                    hasPendingFrame_ = pending;
                }

                if (hasPendingFrame_) {
                    frame = pendingFrame_;
                    hasPendingFrame_ = false;
                    return true;
                }
                if (tryDequeueFrame(frame)) {
                    return true;
                }
                if (std::chrono::steady_clock::now() >= stallDeadline) {
                    lastError_ = "AmlogicAmcodecDecoder: no decoded picture within timeout";
                    return false;
                }
                continue;
            }
        }

        // EOF reached: drain any remaining buffered pictures from /dev/video10.
        const auto drainDeadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(kEofDrainTimeoutMs);
        while (std::chrono::steady_clock::now() < drainDeadline &&
               !aborted_.load(std::memory_order_acquire)) {
            if (tryDequeueFrame(frame)) {
                return true;
            }
            if (!waitSlice(kWriteRetrySliceMs)) {
                return false;
            }
        }
        return false;
    }

    return false;
#endif
}

void AmlogicAmcodecDecoder::releaseFfmpeg() {
    if (bsfPkt_ != nullptr) {
        av_packet_free(&bsfPkt_);
    }
    if (pkt_ != nullptr) {
        av_packet_free(&pkt_);
    }
    if (bsfCtx_ != nullptr) {
        av_bsf_free(&bsfCtx_);
    }
    if (fmtCtx_ != nullptr) {
        avformat_close_input(&fmtCtx_);
    }
    videoStreamIndex_ = -1;
    annexBHeader_.clear();
}

void AmlogicAmcodecDecoder::quiesce() {
    if (activeOps_) {
        if (heldBufferIndex_ >= 0 && videoFd_ >= 0) {
            activeOps_->queueVideoFrame(videoFd_, static_cast<uint32_t>(heldBufferIndex_), true);
            heldBufferIndex_ = -1;
        }
        if (codecInitialized_) {
            activeOps_->codecSetCntlMode(&para_, amcodec::kTrickModeNone);
            activeOps_->codecClose(&para_);
            codecInitialized_ = false;
            writeSysfsBestEffort(options_.sysfsVideoRoot + "/disable_video", "1\n");
        }
        if (tsyncDisabled_) {
            writeSysfsBestEffort(options_.sysfsTsyncRoot + "/enable", "1\n");
            tsyncDisabled_ = false;
        }
        if (videoFd_ >= 0) {
            activeOps_->closeVideoDevice(videoFd_);
            videoFd_ = -1;
        }
    }
    releaseFfmpeg();
    open_ = false;
    hasPendingFrame_ = false;
    if (hwSlotHeld_) {
        gHwSlotBusy.store(false, std::memory_order_release);
        hwSlotHeld_ = false;
    }
}

void AmlogicAmcodecDecoder::close() {
    quiesce();
    const int fd = wakeFd_.exchange(-1, std::memory_order_acq_rel);
    if (fd >= 0) {
        ::close(fd);
    }
    activeOps_.reset();
    width_ = 0;
    height_ = 0;
}
