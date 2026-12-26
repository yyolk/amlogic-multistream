#pragma once

#include <cstdint>
#include <memory>
#include <string>

// Sentinel for DecodedFrame::pts when the stream did not provide a timestamp.
constexpr int64_t kDecodedFrameNoPts = INT64_MIN;

// Decoded frame handed from a DecoderBackend to a Renderer.
//
// For Yuv420p: plane pointers are owned by the DecoderBackend that filled the
// struct. They stay valid only until the next readFrame() or close() on that
// same instance. A renderer that needs the bytes for longer must copy them.
// Renderer stays free of FFmpeg and DRM types.
//
// Yuv420p layout: data[0] = Y, data[1] = U, data[2] = V, all 8-bit.
// linesize[i] is the byte stride of that plane and may be greater than the
// plane width. U and V are (width+1)/2 by (height+1)/2.
//
// For DrmPrime: data[] is null; drm describes DMA-BUF planes and hold keeps
// the underlying buffer alive until every copy of hold is dropped.
//
// For SelfPresented: data[] is null and hold is null; the hardware decoder
// presents directly onto the VPU video plane (e.g. Amlogic amvideo), and the
// frame carries timing/dimensions so the renderer can place the video rect.
enum class FramePixelFormat {
    Unknown = 0,
    Yuv420p,
    DrmPrime,
    SelfPresented,
};

// Plain-integer DMA-BUF descriptor so decoder_backend.h stays free of libdrm
// headers.
struct DrmPrimeDesc {
    static constexpr int kMaxPlanes = 4;
    int num_planes = 0;
    int fd[kMaxPlanes] = {-1, -1, -1, -1};
    uint32_t offset[kMaxPlanes] = {};
    uint32_t pitch[kMaxPlanes] = {};
    uint32_t fourcc = 0;
    uint64_t modifier = 0;
    enum class Matrix { Bt601, Bt709, Bt2020 };
    enum class Range { Limited, Full };
    Matrix matrix = Matrix::Bt709;
    Range range = Range::Limited;
    uint64_t buffer_id = 0;
};

struct DecodedFrame {
    const uint8_t* data[4] = {};
    int linesize[4] = {};
    int width = 0;
    int height = 0;
    FramePixelFormat format = FramePixelFormat::Unknown;
    // pts is in stream time_base units (time_base_num/time_base_den).
    int64_t pts = kDecodedFrameNoPts;
    // Both zero when the container did not provide a time base.
    int time_base_num = 0;
    int time_base_den = 0;
    DrmPrimeDesc drm;
    std::shared_ptr<const void> hold;
};

// Demux/decode backend. close() must be safe to call more than once,
// including after a failed open().
//
// open(), readFrame(), quiesce(), close(), isHardware(), and outputFormat()
// are not called concurrently with each other on the same instance.
// StreamPlayer calls open(), readFrame(), and quiesce() on the worker thread,
// then joins the worker and calls close() on the tick thread. abort() is the
// exception: a different thread may call it while open() or readFrame() is
// blocked in I/O. abort() latches for the life of the object and must never
// block on driver teardown or mutexes held across I/O. quiesce() performs any
// potentially blocking device/driver teardown on the worker thread before the
// worker marks done = true, leaving close() CPU-only on the tick thread.
// Single-threaded callers that invoke close() without quiesce() still tear
// down cleanly because close() handles any unquiesced state.
class DecoderBackend {
public:
    virtual ~DecoderBackend() = default;
    virtual bool open(const std::string& url) = 0;
    virtual void close() = 0;
    virtual bool isHardware() const = 0;

    // Unblock an in-flight open() or readFrame() on this instance. Safe to
    // call from another thread, and safe to call more than once. The default
    // does nothing so a backend with no blocking I/O stays unchanged.
    virtual void abort() {}

    // Called on the decode worker thread on every exit path before the worker
    // marks done = true. Backends with potentially blocking driver teardown
    // (for example codec_close or closing /dev/amstream* / /dev/video10) must
    // do that work here rather than in close(), so the tick thread never
    // blocks in the kernel. Must be idempotent and safe after a failed open().
    virtual void quiesce() {}

    // Pixel/delivery format produced by this backend. Checked against
    // Renderer::accepts() after open().
    virtual FramePixelFormat outputFormat() const { return FramePixelFormat::Yuv420p; }

    // Pull one decoded video frame.
    // true  -> frame is filled; for Yuv420p, plane pointers stay valid until
    //          the next readFrame() or close() on this instance.
    // false -> end of stream or a hard error. frame is left zeroed.
    // The default returns false so a backend that cannot yield frames stays
    // linkable.
    virtual bool readFrame(DecodedFrame& frame) {
        frame = DecodedFrame{};
        return false;
    }
};
