#pragma once

#include "renderer.h"

#include <string>

// Stage-1 Amlogic amvideo renderer.
//
// Accepts FramePixelFormat::SelfPresented frames produced by
// AmlogicAmcodecDecoder (which decodes via libamcodec STREAM_TYPE_FRAME into
// FRAME_BASE_PATH_AMLVIDEO_AMVIDEO) and positions the VPU video plane by
// writing "x1 y1 x2 y2" to <sysfsVideoRoot>/axis (default
// "/sys/class/video/axis") and toggling <sysfsVideoRoot>/disable_video.
//
// Compiled into amlogic-multistream only when -DAMLOGIC_AMCODEC=ON (default
// OFF). Does not open /dev/dri.
class AmvideoRenderer : public Renderer {
public:
    static constexpr int kMaxExtent = 8192;

    explicit AmvideoRenderer(std::string sysfsVideoRoot = "/sys/class/video");
    ~AmvideoRenderer() override;

    AmvideoRenderer(const AmvideoRenderer&) = delete;
    AmvideoRenderer& operator=(const AmvideoRenderer&) = delete;
    AmvideoRenderer(AmvideoRenderer&&) = delete;
    AmvideoRenderer& operator=(AmvideoRenderer&&) = delete;

    // Format inclusive "x1 y1 x2 y2" coordinates fitting frameWidth x
    // frameHeight inside dest while preserving aspect ratio. Returns empty
    // string on invalid dimensions.
    static std::string formatAxis(int frameWidth, int frameHeight, const LayoutEngine::Rect& dest);

    bool init(int viewportWidth, int viewportHeight) override;
    bool present(const DecodedFrame& frame, const LayoutEngine::Rect& dest) override;
    void shutdown() override;

    bool accepts(FramePixelFormat format) const override {
        return format == FramePixelFormat::SelfPresented;
    }

    void commit() override {}
    void clearViewport() override;

    bool ready() const { return ready_; }
    int viewportWidth() const { return width_; }
    int viewportHeight() const { return height_; }
    int framesPresented() const { return framesPresented_; }
    const std::string& lastAxis() const { return lastAxis_; }
    const std::string& sysfsVideoRoot() const { return sysfsVideoRoot_; }

private:
    bool writeSysfs(const std::string& path, const std::string& value, bool logErrors) const;

    std::string sysfsVideoRoot_;
    std::string lastAxis_;
    int width_ = 0;
    int height_ = 0;
    int framesPresented_ = 0;
    bool ready_ = false;
    bool videoEnabled_ = false;
};
