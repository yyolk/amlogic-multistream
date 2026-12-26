#pragma once

#include "decoder_backend.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct AVBSFContext;
struct AVFormatContext;
struct AVPacket;

// Clean-room ABI definitions matching CoreELEC 22 (aarch64) libamcodec.so
// for runtime dlopen() without vendoring proprietary headers or linking
// against libamcodec.
namespace amcodec {

static constexpr size_t kAudioExtraDataSize = 4096;

enum StreamType : int {
    kStreamTypeUnknown = 0,
    kStreamTypeEsVideo = 1,
    kStreamTypeEsAudio = 2,
    kStreamTypeEsSub = 3,
    kStreamTypePs = 4,
    kStreamTypeTs = 5,
    kStreamTypeRm = 6,
};

enum DecMode : int {
    kDecModeSingle = 0,
    kDecModeFrame = 1,
    kDecModeStream = 2,
};

enum DisplayMode : int {
    kDisplayModeAmvideo = 0,
    kDisplayModePipVideo = 1,
};

enum FrameBaseVideoPath : int {
    kFrameBasePathIonVideo = 0,
    kFrameBasePathAmlvideoAmvideo = 1,
    kFrameBasePathAmlvideo1Amvideo2 = 2,
    kFrameBasePathDiAmvideo = 3,
    kFrameBasePathAmvideo = 4,
    kFrameBasePathAmvideo2 = 5,
    kFrameBasePathAmlvideoVideoProducer = 6,
    kFrameBasePathTunnelMode = 7,
    kFrameBasePathV4lOsd = 8,
    kFrameBasePathDiV4lVideo = 9,
    kFrameBasePathPipTunnelMode = 10,
};

enum VFormat : int {
    kVFormatUnknown = -1,
    kVFormatMpeg12 = 0,
    kVFormatMpeg4 = 1,
    kVFormatH264 = 2,
    kVFormatMjpeg = 3,
    kVFormatReal = 4,
    kVFormatJpeg = 5,
    kVFormatVc1 = 6,
    kVFormatAvs = 7,
    kVFormatSw = 8,
    kVFormatH264Mvc = 9,
    kVFormatH264_4k2k = 10,
    kVFormatHevc = 11,
    kVFormatVp9 = 14,
    kVFormatAvs2 = 15,
    kVFormatAv1 = 16,
};

enum VdecType : unsigned int {
    kVideoDecFormatUnknown = 0,
    kVideoDecFormatH264 = 4,
    kVideoDecFormatH264_4k2k = 14,
    kVideoDecFormatHevc = 15,
    kVideoDecFormatVp9 = 16,
};

static constexpr uintptr_t kParamExternalPts = 1u;
static constexpr uintptr_t kParamSyncOutside = 2u;
static constexpr unsigned int kTrickModeNone = 0u;

struct DecSysinfo {
    unsigned int format;
    unsigned int width;
    unsigned int height;
    unsigned int rate;
    unsigned int extra;
    unsigned int status;
    unsigned int ratio;
    void* param;
    unsigned long long ratio64;
};

struct AudioInfo {
    int valid;
    int sample_rate;
    int channels;
    int bitrate;
    int codec_id;
    int block_align;
    int extradata_size;
    char extradata[kAudioExtraDataSize];
    int error_num;
    int decoded_nb_frames;
    int dropped_nb_frames;
};

struct Hdr10pData {
    void* pointer;
    unsigned int len;
};

// Matches CE22 libamcodec codec_para_t field order and alignment.
struct CodecPara {
    int handle;
    int cntl_handle;
    int sub_handle;
    int audio_utils_handle;
    int stream_type;
    unsigned int has_video : 1;
    unsigned int has_audio : 1;
    unsigned int has_sub : 1;
    unsigned int noblock : 1;
    unsigned int dv_enable : 1;
    int video_type;
    int audio_type;
    int sub_type;
    int video_pid;
    int audio_pid;
    int sub_pid;
    int audio_channels;
    int audio_samplerate;
    int vbuf_size;
    int abuf_size;
    DecSysinfo am_sysinfo;
    AudioInfo audio_info;
    int packet_size;
    int avsync_threshold;
    void* adec_priv;
    void* amsub_priv;
    int session_id;
    int dspdec_not_supported;
    int switch_audio_flag;
    int automute_flag;
    char* sub_filename;
    int localplay_flag;
    int player_id;
    int start_no_out;
    int associate_dec_supported;
    int mixing_level;
    unsigned int drmmode;
    int dec_mode;
    int video_path;
    int display_mode;
    char* config;
    int config_len;
    Hdr10pData hdr10p_data;
};

struct BufStatus {
    int size;
    int data_len;
    int free_len;
    unsigned int read_pointer;
    unsigned int write_pointer;
};

struct VdecInfo {
    char vdec_name[16];
    unsigned int ver;
    unsigned int frame_width;
    unsigned int frame_height;
    unsigned int frame_rate;
    unsigned int bit_rate;
    unsigned int frame_dur;
    unsigned int frame_data;
    unsigned int error_count;
    unsigned int status;
    unsigned int frame_count;
    unsigned int error_frame_count;
    unsigned int drop_frame_count;
    unsigned long long total_data;
    unsigned int samp_cnt;
    unsigned int offset;
    unsigned int ratio_control;
    char reserved[32];
};

}  // namespace amcodec

// Injectable seam over libamcodec.so + /dev/video10 so host tests can verify
// STREAM_TYPE_FRAME initialization, PTS/write/DQBUF/QBUF pumping, abort()
// unblocking, and quiesce()/close() ordering without device hardware.
struct AmcodecOps {
    virtual ~AmcodecOps() = default;

    virtual int codecInit(amcodec::CodecPara* para) = 0;
    virtual int codecClose(amcodec::CodecPara* para) = 0;
    virtual int codecWrite(amcodec::CodecPara* para, void* buf, int len) = 0;
    virtual int codecCheckinPtsUs64(amcodec::CodecPara* para, uint64_t ptsUs64) = 0;
    virtual int codecGetVbufState(amcodec::CodecPara* para, amcodec::BufStatus* status) = 0;
    virtual int codecSetCntlMode(amcodec::CodecPara* para, unsigned int mode) = 0;

    virtual int codecSetVideoDelayLimitedMs(amcodec::CodecPara* para, int delayMs) {
        (void)para;
        (void)delayMs;
        return 0;
    }
    virtual int codecSetSyncEnable(amcodec::CodecPara* para, int enable) {
        (void)para;
        (void)enable;
        return 0;
    }
    virtual int codecSetFreerunMode(amcodec::CodecPara* para, unsigned int mode) {
        (void)para;
        (void)mode;
        return 0;
    }
    virtual int codecGetVdecInfo(amcodec::CodecPara* para, amcodec::VdecInfo* info) {
        (void)para;
        (void)info;
        return -1;
    }

    virtual int openVideoDevice(const std::string& path) = 0;
    virtual void closeVideoDevice(int fd) = 0;
    // Returns 0 on success (filling index and ptsUs64), or positive errno (e.g. EAGAIN).
    virtual int dequeueVideoFrame(int fd, uint32_t& index, uint64_t& ptsUs64) = 0;
    // Returns 0 on success, or negative on failure.
    virtual int queueVideoFrame(int fd, uint32_t index, bool drop) = 0;
};

struct AmlogicAmcodecOptions {
    // Empty uses default search candidates ("libamcodec.so", "libamcodec.so.0",
    // "/usr/lib/libamcodec.so", "/usr/lib/libamcodec.so.0"). Non-empty tries
    // only that exact path.
    std::string libraryPath;
    std::string videoDevicePath = "/dev/video10";
    std::string sysfsVideoRoot = "/sys/class/video";
    std::string sysfsTsyncRoot = "/sys/class/tsync";
    bool enforceSingleInstance = true;
    int stallTimeoutMs = 5000;
    std::shared_ptr<AmcodecOps> ops;
};

// Stage-1 Amlogic hardware decoder using runtime dlopen("libamcodec.so"),
// STREAM_TYPE_FRAME + FRAME_BASE_PATH_AMLVIDEO_AMVIDEO, and /dev/video10
// non-blocking DQBUF/QBUF pumping on the calling decode worker thread.
//
// Compiled into amlogic-multistream only when -DAMLOGIC_AMCODEC=ON (default
// OFF). Never links -lamcodec and never spawns an extra thread.
class AmlogicAmcodecDecoder : public DecoderBackend {
public:
    explicit AmlogicAmcodecDecoder(AmlogicAmcodecOptions options = {});
    ~AmlogicAmcodecDecoder() override;

    AmlogicAmcodecDecoder(const AmlogicAmcodecDecoder&) = delete;
    AmlogicAmcodecDecoder& operator=(const AmlogicAmcodecDecoder&) = delete;

    // Allow FFmpeg's file protocol for local CLI --url fixtures. Defaults to
    // false so MQTT mode accepts only http/https streams.
    void setAllowLocalFile(bool allow) { allowLocalFile_ = allow; }

    bool open(const std::string& url) override;
    bool readFrame(DecodedFrame& frame) override;
    void abort() override;
    void quiesce() override;
    void close() override;

    bool isHardware() const override { return true; }
    FramePixelFormat outputFormat() const override { return FramePixelFormat::SelfPresented; }

    // Async-signal-safe wake identical to abort(), usable from SIGINT/SIGTERM
    // handlers on the one-shot --url path.
    void abortFromSignal() noexcept;

    const std::string& lastError() const { return lastError_; }

private:
    static int interruptCallback(void* opaque);
    bool writeSysfsBestEffort(const std::string& path, const std::string& value) const;
    bool waitSlice(int maxMs) const;
    bool writePacket(const uint8_t* data, int size, int64_t ptsUs, bool& gotPendingFrame);
    bool tryDequeueFrame(DecodedFrame& out);
    void fillSelfPresented(DecodedFrame& out, uint64_t ptsUs64);
    void releaseFfmpeg();

    AmlogicAmcodecOptions options_;
    std::shared_ptr<AmcodecOps> activeOps_;
    amcodec::CodecPara para_{};

    AVFormatContext* fmtCtx_ = nullptr;
    AVBSFContext* bsfCtx_ = nullptr;
    AVPacket* pkt_ = nullptr;
    AVPacket* bsfPkt_ = nullptr;
    int videoStreamIndex_ = -1;
    int width_ = 0;
    int height_ = 0;
    int videoFd_ = -1;
    int64_t heldBufferIndex_ = -1;
    std::vector<uint8_t> annexBHeader_;
    bool headerSent_ = false;
    bool allowLocalFile_ = false;
    bool open_ = false;
    bool eofReached_ = false;
    bool codecInitialized_ = false;
    bool tsyncDisabled_ = false;
    bool hwSlotHeld_ = false;
    bool hasPendingFrame_ = false;
    DecodedFrame pendingFrame_{};
    std::string lastError_;

    std::atomic<bool> aborted_{false};
    std::atomic<int> wakeFd_{-1};
};
