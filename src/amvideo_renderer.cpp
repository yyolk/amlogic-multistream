#include "amvideo_renderer.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <sstream>
#include <unistd.h>

namespace {

bool writeAll(int fd, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        const ssize_t n = ::write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        off += static_cast<size_t>(n);
    }
    return true;
}

}  // namespace

AmvideoRenderer::AmvideoRenderer(std::string sysfsVideoRoot)
    : sysfsVideoRoot_(sysfsVideoRoot.empty() ? std::string("/sys/class/video")
                                             : std::move(sysfsVideoRoot)) {}

AmvideoRenderer::~AmvideoRenderer() {
    shutdown();
}

std::string AmvideoRenderer::formatAxis(int frameWidth,
                                        int frameHeight,
                                        const LayoutEngine::Rect& dest) {
    if (frameWidth <= 0 || frameHeight <= 0 || dest.width <= 0 || dest.height <= 0 ||
        dest.x < 0 || dest.y < 0) {
        return {};
    }

    const int64_t fw = frameWidth;
    const int64_t fh = frameHeight;
    const int64_t dw = dest.width;
    const int64_t dh = dest.height;

    int64_t outW = dw;
    int64_t outH = dh;
    if (fw * dh > dw * fh) {
        outW = dw;
        outH = std::max<int64_t>(1, (dw * fh + fw / 2) / fw);
    } else if (fw * dh < dw * fh) {
        outH = dh;
        outW = std::max<int64_t>(1, (dh * fw + fh / 2) / fh);
    }
    outW = std::min(outW, dw);
    outH = std::min(outH, dh);

    const int64_t x1 = dest.x + (dw - outW) / 2;
    const int64_t y1 = dest.y + (dh - outH) / 2;
    const int64_t x2 = x1 + outW - 1;
    const int64_t y2 = y1 + outH - 1;

    std::ostringstream ss;
    ss << x1 << ' ' << y1 << ' ' << x2 << ' ' << y2;
    return ss.str();
}

bool AmvideoRenderer::writeSysfs(const std::string& path,
                                 const std::string& value,
                                 bool logErrors) const {
    const int fd = ::open(path.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0) {
        if (logErrors) {
            std::cerr << "AmvideoRenderer: cannot open " << path << ": " << std::strerror(errno)
                      << "\n";
        }
        return false;
    }
    const bool ok = writeAll(fd, value.data(), value.size());
    const int savedErrno = errno;
    ::close(fd);
    if (!ok && logErrors) {
        std::cerr << "AmvideoRenderer: write failed for " << path << ": "
                  << std::strerror(savedErrno) << "\n";
    }
    return ok;
}

bool AmvideoRenderer::init(int viewportWidth, int viewportHeight) {
    shutdown();
#if !defined(AMLOGIC_AMCODEC)
    (void)viewportWidth;
    (void)viewportHeight;
    std::cerr << "AmvideoRenderer::init: requires GS-King X / CoreELEC "
                 "(built without AMLOGIC_AMCODEC)\n";
    return false;
#else
    if (viewportWidth <= 0 || viewportHeight <= 0 || viewportWidth > kMaxExtent ||
        viewportHeight > kMaxExtent) {
        std::cerr << "AmvideoRenderer::init: viewport must be 1.." << kMaxExtent << " (got "
                  << viewportWidth << "x" << viewportHeight << ")\n";
        return false;
    }

    const std::string axisPath = sysfsVideoRoot_ + "/axis";
    const int probeFd = ::open(axisPath.c_str(), O_WRONLY | O_CLOEXEC);
    if (probeFd < 0) {
        std::cerr << "AmvideoRenderer::init: cannot open " << axisPath << ": "
                  << std::strerror(errno) << " (requires GS-King X / CoreELEC amvideo)\n";
        return false;
    }
    ::close(probeFd);

    width_ = viewportWidth;
    height_ = viewportHeight;
    ready_ = true;
    videoEnabled_ = false;
    lastAxis_.clear();
    return true;
#endif
}

bool AmvideoRenderer::present(const DecodedFrame& frame, const LayoutEngine::Rect& dest) {
#if !defined(AMLOGIC_AMCODEC)
    (void)frame;
    (void)dest;
    return false;
#else
    if (!ready_) {
        return false;
    }
    if (frame.format != FramePixelFormat::SelfPresented || frame.width <= 0 || frame.height <= 0) {
        return false;
    }
    if (dest.width <= 0 || dest.height <= 0 || dest.x < 0 || dest.y < 0 ||
        dest.x + dest.width > width_ || dest.y + dest.height > height_) {
        return false;
    }

    const std::string axis = formatAxis(frame.width, frame.height, dest);
    if (axis.empty()) {
        return false;
    }
    if (axis != lastAxis_) {
        if (!writeSysfs(sysfsVideoRoot_ + "/axis", axis + "\n", true)) {
            return false;
        }
        lastAxis_ = axis;
    }
    if (!videoEnabled_) {
        writeSysfs(sysfsVideoRoot_ + "/disable_video", "0\n", false);
        videoEnabled_ = true;
    }
    ++framesPresented_;
    return true;
#endif
}

void AmvideoRenderer::clearViewport() {
#if defined(AMLOGIC_AMCODEC)
    if (!ready_) {
        return;
    }
    writeSysfs(sysfsVideoRoot_ + "/disable_video", "1\n", false);
    lastAxis_.clear();
    videoEnabled_ = false;
#endif
}

void AmvideoRenderer::shutdown() {
    clearViewport();
    ready_ = false;
    width_ = 0;
    height_ = 0;
    lastAxis_.clear();
    videoEnabled_ = false;
}
