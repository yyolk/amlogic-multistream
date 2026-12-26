#pragma once

#include "decoder_backend.h"
#include "layout_engine.h"

// Presents one decoded frame into a layout cell.
//
// For Yuv420p frames, implementations copy plane bytes during present().
// DecodedFrame pointers expire on the next DecoderBackend::readFrame() or
// close() for that decoder. For DrmPrime frames, present() may retain a copy
// of frame.hold until the frame is no longer scanned out. For SelfPresented
// frames, present() updates the video plane rectangle (e.g. amvideo axis).
// This header does not include FFmpeg or libdrm types.
//
// The caller places the stream. LayoutEngine::compute() supplies dest for a
// single cell; a renderer does not build the grid. One present() draws one
// stream. Unused cells stay untouched.
//
// init() prepares a viewport of the given size in pixels. shutdown() releases
// that viewport and is safe to call more than once. Methods other than
// accepts() are not thread-safe; accepts() must be a pure capability query
// safe to call from decode worker threads.
class Renderer {
public:
    virtual ~Renderer() = default;

    virtual bool init(int viewportWidth, int viewportHeight) = 0;
    virtual bool present(const DecodedFrame& frame, const LayoutEngine::Rect& dest) = 0;
    virtual void shutdown() = 0;

    // Capability gate checked after DecoderBackend::open(). Must be pure and
    // safe to call from decode worker threads.
    virtual bool accepts(FramePixelFormat format) const {
        return format == FramePixelFormat::Yuv420p;
    }

    // Called once per StreamPlayer::tick() after all visible tiles have been
    // presented. Backends that stage per-tile updates commit them here.
    virtual void commit() {}

    // Clear the viewport when playback stops, layout fails, or tile topology
    // changes. No-op by default for renderers that do not hold a viewport.
    virtual void clearViewport() {}
};
