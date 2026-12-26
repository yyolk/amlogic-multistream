#include "amvideo_renderer.h"

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

namespace {

int g_failed = 0;

void check(bool cond, const char* expr, const char* file, int line) {
    if (!cond) {
        std::cerr << "FAIL " << file << ":" << line << " " << expr << "\n";
        ++g_failed;
    }
}

#define CHECK(cond) check(static_cast<bool>(cond), #cond, __FILE__, __LINE__)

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

class TempDir {
public:
    TempDir()
        : path_(std::filesystem::temp_directory_path() /
                ("amlogic-amvideo-test-" + std::to_string(static_cast<long long>(::getpid())))) {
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

}  // namespace

int main() {
    // 1. Format acceptance gate: SelfPresented only.
    {
        AmvideoRenderer renderer("/nonexistent/sys/class/video");
        CHECK(renderer.accepts(FramePixelFormat::SelfPresented));
        CHECK(!renderer.accepts(FramePixelFormat::Yuv420p));
        CHECK(!renderer.accepts(FramePixelFormat::DrmPrime));
        CHECK(!renderer.accepts(FramePixelFormat::Unknown));
    }

    // 2. Missing /sys/class/video/axis fails closed cleanly on host.
    {
        AmvideoRenderer renderer("/nonexistent/sys/class/video");
        CHECK(!renderer.init(1920, 1080));
        CHECK(!renderer.ready());
        DecodedFrame frame;
        frame.format = FramePixelFormat::SelfPresented;
        frame.width = 1920;
        frame.height = 1080;
        CHECK(!renderer.present(frame, LayoutEngine::Rect{0, 0, 1920, 1080}));
        renderer.clearViewport();
        renderer.shutdown();
    }

    // 3. Axis formatting: full-screen 16:9, 4:3 pillarbox, wide letterbox,
    //    offset tile, invalid inputs.
    {
        CHECK(AmvideoRenderer::formatAxis(1920, 1080, LayoutEngine::Rect{0, 0, 1920, 1080}) ==
              "0 0 1919 1079");
        CHECK(AmvideoRenderer::formatAxis(1920, 1080, LayoutEngine::Rect{0, 0, 1280, 720}) ==
              "0 0 1279 719");
        CHECK(AmvideoRenderer::formatAxis(640, 480, LayoutEngine::Rect{0, 0, 1920, 1080}) ==
              "240 0 1679 1079");
        CHECK(AmvideoRenderer::formatAxis(1920, 800, LayoutEngine::Rect{0, 0, 1920, 1080}) ==
              "0 140 1919 939");
        CHECK(AmvideoRenderer::formatAxis(1280, 720, LayoutEngine::Rect{100, 50, 640, 360}) ==
              "100 50 739 409");
        CHECK(AmvideoRenderer::formatAxis(0, 1080, LayoutEngine::Rect{0, 0, 1920, 1080}).empty());
        CHECK(AmvideoRenderer::formatAxis(1920, 1080, LayoutEngine::Rect{-1, 0, 100, 100}).empty());
    }

    // 4. Temp sysfs directory seam: init, present writes axis + enables video,
    //    rejects bad frames/rects, clearViewport and shutdown disable video.
    {
        TempDir tmp;
        const auto axisFile = tmp.path() / "axis";
        const auto disableFile = tmp.path() / "disable_video";
        writeFile(axisFile, "0 0 0 0\n");
        writeFile(disableFile, "1\n");

        AmvideoRenderer renderer(tmp.path().string());
        CHECK(!renderer.init(0, 1080));
        CHECK(!renderer.init(1920, 0));
        CHECK(!renderer.init(AmvideoRenderer::kMaxExtent + 1, 1080));
        CHECK(renderer.init(1920, 1080));
        CHECK(renderer.ready());
        CHECK(renderer.viewportWidth() == 1920);
        CHECK(renderer.viewportHeight() == 1080);

        // Wrong format rejected.
        DecodedFrame yuv;
        yuv.format = FramePixelFormat::Yuv420p;
        yuv.width = 1920;
        yuv.height = 1080;
        CHECK(!renderer.present(yuv, LayoutEngine::Rect{0, 0, 1920, 1080}));

        // Out-of-bounds dest rejected.
        DecodedFrame sp;
        sp.format = FramePixelFormat::SelfPresented;
        sp.width = 1920;
        sp.height = 1080;
        CHECK(!renderer.present(sp, LayoutEngine::Rect{0, 0, 1921, 1080}));
        CHECK(!renderer.present(sp, LayoutEngine::Rect{-1, 0, 1920, 1080}));
        CHECK(renderer.framesPresented() == 0);

        // Valid 1x1 SelfPresented frame writes axis and clears disable_video.
        CHECK(renderer.present(sp, LayoutEngine::Rect{0, 0, 1920, 1080}));
        renderer.commit();
        CHECK(renderer.framesPresented() == 1);
        CHECK(renderer.lastAxis() == "0 0 1919 1079");
        CHECK(readFile(axisFile) == "0 0 1919 1079\n");
        CHECK(readFile(disableFile) == "0\n");

        // Second present with same axis does not fail and increments counter.
        CHECK(renderer.present(sp, LayoutEngine::Rect{0, 0, 1920, 1080}));
        CHECK(renderer.framesPresented() == 2);

        // Pillarboxed 4:3 updates axis.
        sp.width = 640;
        sp.height = 480;
        CHECK(renderer.present(sp, LayoutEngine::Rect{0, 0, 1920, 1080}));
        CHECK(renderer.lastAxis() == "240 0 1679 1079");
        CHECK(readFile(axisFile) == "240 0 1679 1079\n");

        // clearViewport disables video and clears cached axis.
        renderer.clearViewport();
        CHECK(readFile(disableFile) == "1\n");
        CHECK(renderer.lastAxis().empty());

        // Presenting again re-enables video and rewrites axis.
        CHECK(renderer.present(sp, LayoutEngine::Rect{0, 0, 1920, 1080}));
        CHECK(readFile(disableFile) == "0\n");
        CHECK(readFile(axisFile) == "240 0 1679 1079\n");

        // shutdown disables video and marks not ready; safe to call twice.
        renderer.shutdown();
        CHECK(!renderer.ready());
        CHECK(readFile(disableFile) == "1\n");
        renderer.shutdown();
    }

    if (g_failed != 0) {
        std::cerr << g_failed << " check(s) failed\n";
        return 1;
    }
    std::cout << "amvideo_renderer_test passed\n";
    return 0;
}
