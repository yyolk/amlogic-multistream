#include "app.h"

#include "drm_renderer.h"
#include "ffmpeg_decoder.h"
#include "layout_engine.h"
#include "mqtt_controller.h"
#include "software_renderer.h"
#include "stream_manager.h"

#if defined(AMLOGIC_AMCODEC)
#include "amlogic_amcodec_decoder.h"
#include "amvideo_renderer.h"
#endif

#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {

#if defined(AMLOGIC_AMCODEC)
std::atomic<AmlogicAmcodecDecoder*> gSignalAmcodec{nullptr};
volatile sig_atomic_t gDecodeSignalReceived = 0;

void handleDecodeSignal(int) {
    gDecodeSignalReceived = 1;
    AmlogicAmcodecDecoder* dec = gSignalAmcodec.load(std::memory_order_acquire);
    if (dec != nullptr) {
        dec->abortFromSignal();
    }
}
#endif

const char* programName(int argc, char* argv[]) {
    if (argc > 0 && argv != nullptr && argv[0] != nullptr && argv[0][0] != '\0') {
        return argv[0];
    }
    return "amlogic-multistream";
}

enum class DecoderKind { Software, Amlogic };
enum class PresenterKind { Software, Drm, Amvideo };

void printDecodeUsage(const char* argv0) {
    std::cerr
        << "Usage:\n"
        << "  " << argv0 << " [--mqtt-host HOST ...]\n"
        << "      Connect to MQTT and run until SIGINT/SIGTERM. See docs/mqtt.md.\n"
        << "  " << argv0 << " --url <hls-or-media-url> [--frames N]\n"
        << "      [--decoder software|amlogic] [--renderer software|drm|amvideo] [--render-dir DIR]\n"
        << "      Decode one HLS, HTTP, or file URL and present N frames\n"
        << "      (default 5). MQTT is not started.\n"
        << "      The default decoder/renderer is software: CPU FFmpeg decode into an\n"
        << "      RGB buffer, optional PPM files in DIR, and no /dev/dri.\n"
        << "      --renderer drm requires GS-King X / CoreELEC and -DAMLOGIC_DRM_KMS=ON.\n"
        << "      --decoder amlogic and --renderer amvideo require GS-King X / CoreELEC\n"
        << "      and a build with -DAMLOGIC_AMCODEC=ON.\n";
}

// Decode mode is selected when a decode flag is present. Other arguments are
// left for MqttController::start(), which owns --help and the --mqtt-* flags.
bool parseDecodeArgs(int argc,
                     char* argv[],
                     std::string& url,
                     int& frames,
                     std::string& renderDir,
                     DecoderKind& decoderKind,
                     PresenterKind& presenter,
                     bool& help) {
    frames = 5;
    help = false;
    decoderKind = DecoderKind::Software;
    presenter = PresenterKind::Software;
    bool frames_set = false;
    bool decoder_set = false;
    bool presenter_set = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i] != nullptr ? argv[i] : "";
        if (arg == "--help" || arg == "-h") {
            help = true;
            continue;
        }
        if (arg == "--url") {
            if (i + 1 >= argc || argv[i + 1] == nullptr) {
                return false;
            }
            url = argv[++i];
            continue;
        }
        if (arg == "--frames") {
            if (i + 1 >= argc || argv[i + 1] == nullptr) {
                return false;
            }
            try {
                size_t used = 0;
                const int value = std::stoi(argv[++i], &used);
                if (argv[i][used] != '\0' || value < 1) {
                    return false;
                }
                frames = value;
                frames_set = true;
            } catch (const std::exception&) {
                return false;
            }
            continue;
        }
        if (arg == "--render-dir") {
            if (i + 1 >= argc || argv[i + 1] == nullptr) {
                return false;
            }
            renderDir = argv[++i];
            if (renderDir.empty()) {
                std::cerr << "--render-dir requires a directory\n";
                return false;
            }
            continue;
        }
        if (arg == "--decoder") {
            if (i + 1 >= argc || argv[i + 1] == nullptr) {
                return false;
            }
            const std::string value = argv[++i];
            if (value == "software") {
                decoderKind = DecoderKind::Software;
            } else if (value == "amlogic") {
                decoderKind = DecoderKind::Amlogic;
            } else {
                std::cerr << "Unknown decoder '" << value << "' (expected software or amlogic)\n";
                return false;
            }
            decoder_set = true;
            continue;
        }
        if (arg == "--renderer") {
            if (i + 1 >= argc || argv[i + 1] == nullptr) {
                return false;
            }
            const std::string value = argv[++i];
            if (value == "software") {
                presenter = PresenterKind::Software;
            } else if (value == "drm") {
                presenter = PresenterKind::Drm;
            } else if (value == "amvideo") {
                presenter = PresenterKind::Amvideo;
            } else {
                std::cerr << "Unknown renderer '" << value
                          << "' (expected software, drm, or amvideo)\n";
                return false;
            }
            presenter_set = true;
            continue;
        }
        std::cerr << "Unexpected argument in --url mode: " << arg << "\n";
        return false;
    }
    if (presenter != PresenterKind::Software && !renderDir.empty()) {
        std::cerr << "--render-dir is only valid with --renderer software\n";
        return false;
    }
    if (frames_set && url.empty() && !help) {
        std::cerr << "--frames requires --url\n";
        return false;
    }
    if ((decoder_set || presenter_set || !renderDir.empty()) && url.empty() && !help) {
        std::cerr << "renderer/decoder flags require --url\n";
        return false;
    }
    return true;
}

bool wantsDecodeMode(int argc, char* argv[]) {
    bool hasMqttFlag = false;
    bool hasDecodeHint = false;
    for (int i = 1; i < argc; ++i) {
        if (argv[i] == nullptr) {
            continue;
        }
        const std::string arg = argv[i];
        if (arg == "--url" || arg == "--frames") {
            return true;
        }
        if (arg == "--mqtt-host" || arg == "--mqtt-port" || arg == "--mqtt-prefix" ||
            arg == "--mqtt-user" || arg == "--mqtt-pass" || arg == "--mqtt-client-id" ||
            arg == "--viewport") {
            hasMqttFlag = true;
        }
        if (arg == "--renderer" || arg == "--decoder") {
            hasDecodeHint = true;
        }
    }
    // Without --url/--frames, --renderer/--decoder stay on decode mode unless
    // MQTT flags explicitly select MQTT mode.
    return hasDecodeHint && !hasMqttFlag;
}

uint32_t sampleChecksum(const DecodedFrame& frame) {
    uint32_t checksum = 2166136261u;
    const int step_y = frame.height > 16 ? frame.height / 16 : 1;
    const int step_x = frame.width > 16 ? frame.width / 16 : 1;
    for (int y = 0; y < frame.height; y += step_y) {
        const auto* row = frame.data[0] +
            static_cast<std::size_t>(y) * static_cast<std::size_t>(frame.linesize[0]);
        for (int x = 0; x < frame.width; x += step_x) {
            checksum ^= row[x];
            checksum *= 16777619u;
        }
    }
    return checksum;
}

bool frameLooksComplete(const DecodedFrame& frame) {
    return SoftwareRenderer::frameAcceptable(frame);
}

// FFmpeg opens a scheme-less path and file: / file:// as the file protocol.
// Only those --url forms may enable that protocol. Inverting the MQTT
// http(s) prefix check is wrong: hls+http:// is already on the whitelist
// and is not a local file source (AUDIT7 B2).
bool urlIsLocalFileSource(const std::string& url) {
    if (url.compare(0, 5, "file:") == 0) {
        return true;
    }
    const auto colon = url.find(':');
    if (colon == std::string::npos) {
        return true;
    }
    const auto slash = url.find('/');
    return slash != std::string::npos && slash < colon;
}

// Single-stream decode, then one Renderer::present() per frame.
// The default decoder/presenter is software (no /dev/dri, no libamcodec).
// --renderer drm requires -DAMLOGIC_DRM_KMS=ON; --decoder amlogic and
// --renderer amvideo require -DAMLOGIC_AMCODEC=ON and GS-King X / CoreELEC.
// MQTT is not started on this path.
int decodeUrl(const std::string& url,
              int frames,
              DecoderKind decoderKind,
              PresenterKind presenter,
              const std::string& renderDir) {
    if (decoderKind == DecoderKind::Amlogic) {
#if !defined(AMLOGIC_AMCODEC)
        std::cerr << "AmlogicAmcodecDecoder: requires GS-King X / CoreELEC "
                     "(built without AMLOGIC_AMCODEC)\n";
        return 1;
#endif
    }
    if (presenter == PresenterKind::Amvideo) {
#if !defined(AMLOGIC_AMCODEC)
        std::cerr << "AmvideoRenderer: requires GS-King X / CoreELEC "
                     "(built without AMLOGIC_AMCODEC)\n";
        return 1;
#endif
    }

    std::unique_ptr<DecoderBackend> decoder;
#if defined(AMLOGIC_AMCODEC)
    AmlogicAmcodecDecoder* amcodecDecoder = nullptr;
#endif
    if (decoderKind == DecoderKind::Amlogic) {
#if defined(AMLOGIC_AMCODEC)
        std::cout << "Amlogic amcodec decode isHardware=1 url=" << url << "\n";
        auto owned = std::make_unique<AmlogicAmcodecDecoder>();
        if (urlIsLocalFileSource(url)) {
            owned->setAllowLocalFile(true);
        }
        amcodecDecoder = owned.get();
        decoder = std::move(owned);
#endif
    } else {
        std::cout << "Software decode isHardware=0 url=" << url << "\n";
        auto owned = std::make_unique<FfmpegDecoder>();
        // CLI --url is the local-file allowance only for a scheme-less path or
        // file: / file:// (fixture tests, a path on disk). Nested remote forms
        // such as hls+http:// leave the flag off so a playlist file:// segment
        // stays rejected, same as MQTT add.
        if (urlIsLocalFileSource(url)) {
            owned->setAllowLocalFile(true);
        }
        decoder = std::move(owned);
    }

    std::unique_ptr<Renderer> renderer;
    SoftwareRenderer* software = nullptr;
    if (presenter == PresenterKind::Drm) {
        std::cout << "Presenter drm requires GS-King X / CoreELEC\n";
        renderer = std::make_unique<DrmRenderer>();
    } else if (presenter == PresenterKind::Amvideo) {
#if defined(AMLOGIC_AMCODEC)
        std::cout << "Presenter amvideo (/sys/class/video/axis)\n";
        renderer = std::make_unique<AmvideoRenderer>();
#endif
    } else {
        auto owned = std::make_unique<SoftwareRenderer>(renderDir);
        software = owned.get();
        renderer = std::move(owned);
        std::cout << "Presenter software (no /dev/dri)\n";
    }

    if (!renderer->accepts(decoder->outputFormat())) {
        std::cerr << "Selected renderer does not accept decoder output format\n";
        return 1;
    }

    if (!decoder->open(url)) {
        return 1;
    }
    if (decoderKind == DecoderKind::Software && decoder->isHardware()) {
        std::cerr << "FfmpegDecoder reported hardware; the software path must not\n";
        decoder->close();
        return 1;
    }

#if defined(AMLOGIC_AMCODEC)
    struct sigaction prevInt {};
    struct sigaction prevTerm {};
    bool signalInstalled = false;
    if (amcodecDecoder != nullptr) {
        gDecodeSignalReceived = 0;
        gSignalAmcodec.store(amcodecDecoder, std::memory_order_release);
        struct sigaction sa {};
        sa.sa_handler = &handleDecodeSignal;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGINT, &sa, &prevInt) == 0 && sigaction(SIGTERM, &sa, &prevTerm) == 0) {
            signalInstalled = true;
        }
    }
    auto restoreSignals = [&]() {
        if (amcodecDecoder != nullptr) {
            gSignalAmcodec.store(nullptr, std::memory_order_release);
            if (signalInstalled) {
                sigaction(SIGINT, &prevInt, nullptr);
                sigaction(SIGTERM, &prevTerm, nullptr);
                signalInstalled = false;
            }
        }
    };
#else
    auto restoreSignals = []() {};
#endif

    DecodedFrame frame;
    LayoutEngine::Rect tile;
    bool rendererReady = false;
    int got = 0;
    for (int i = 0; i < frames; ++i) {
        if (!decoder->readFrame(frame)) {
            break;
        }
        if (frame.format == FramePixelFormat::Yuv420p) {
            if (!frameLooksComplete(frame)) {
                std::cerr << "Decoded frame " << i << " " << frame.width << "x" << frame.height
                          << " cannot be presented\n";
                restoreSignals();
                renderer->shutdown();
                decoder->close();
                return 1;
            }
            std::cout << "frame " << got << " " << frame.width << "x" << frame.height
                      << " fmt=yuv420p pts=";
            if (frame.pts == kDecodedFrameNoPts) {
                std::cout << "none";
            } else {
                std::cout << frame.pts;
            }
            std::cout << " tb=" << frame.time_base_num << "/" << frame.time_base_den
                      << " ysum=" << sampleChecksum(frame) << "\n";
        } else if (frame.format == FramePixelFormat::SelfPresented) {
            if (frame.width <= 0 || frame.height <= 0) {
                std::cerr << "Decoded frame " << i << " has invalid dimensions\n";
                restoreSignals();
                renderer->shutdown();
                decoder->close();
                return 1;
            }
            std::cout << "frame " << got << " " << frame.width << "x" << frame.height
                      << " fmt=self-presented pts=";
            if (frame.pts == kDecodedFrameNoPts) {
                std::cout << "none";
            } else {
                std::cout << frame.pts;
            }
            std::cout << " tb=" << frame.time_base_num << "/" << frame.time_base_den << "\n";
        } else {
            std::cerr << "Decoded frame " << i << " has unsupported pixel format\n";
            restoreSignals();
            renderer->shutdown();
            decoder->close();
            return 1;
        }

        if (!rendererReady) {
            if (!renderer->init(frame.width, frame.height)) {
                restoreSignals();
                renderer->shutdown();
                decoder->close();
                return 1;
            }
            const LayoutEngine::Result layout = LayoutEngine::compute(frame.width, frame.height, 1);
            if (!layout.ok || layout.tiles.size() != 1) {
                std::cerr << "LayoutEngine failed for one stream\n";
                restoreSignals();
                renderer->shutdown();
                decoder->close();
                return 1;
            }
            tile = layout.tiles[0].rect;
            rendererReady = true;
            std::cout << "layout " << layout.name << " tile " << tile.x << "," << tile.y << "+"
                      << tile.width << "x" << tile.height << "\n";
        }
        if (!renderer->present(frame, tile)) {
            std::cerr << "present failed for frame " << got << "\n";
            restoreSignals();
            renderer->shutdown();
            decoder->close();
            return 1;
        }
        renderer->commit();
        std::cout << "presented " << got << " tile=" << tile.x << "," << tile.y << "+" << tile.width
                  << "x" << tile.height;
        if (software != nullptr) {
            std::cout << " rgbsum=" << software->checksum();
            if (!software->lastPpmPath().empty()) {
                std::cout << " ppm=" << software->lastPpmPath();
            }
        }
        std::cout << "\n";
        ++got;
    }
    restoreSignals();
    renderer->shutdown();
    decoder->close();
#if defined(AMLOGIC_AMCODEC)
    if (gDecodeSignalReceived != 0) {
        std::cout << "Stopped on signal after " << got << " frame(s)\n";
        return 0;
    }
#endif
    if (got < 1) {
        std::cerr << "Opened but decoded 0 frames from " << url << "\n";
        return 1;
    }
    std::cout << "Decoded " << got << " frame(s)\n";
    return 0;
}

}  // namespace

int App::run(int argc, char* argv[]) {
    if (wantsDecodeMode(argc, argv)) {
        std::string url;
        int frames = 5;
        std::string renderDir;
        DecoderKind decoderKind = DecoderKind::Software;
        PresenterKind presenter = PresenterKind::Software;
        bool help = false;
        if (!parseDecodeArgs(argc, argv, url, frames, renderDir, decoderKind, presenter, help)) {
            printDecodeUsage(programName(argc, argv));
            return 2;
        }
        if (help) {
            printDecodeUsage(programName(argc, argv));
            return 0;
        }
        if (url.empty()) {
            std::cerr << "Empty URL after --url\n";
            printDecodeUsage(programName(argc, argv));
            return 2;
        }
        return decodeUrl(url, frames, decoderKind, presenter, renderDir);
    }

    std::cout << "App::run\n";
    StreamManager manager;
    MqttController mqtt(manager);
    return mqtt.start(argc, argv);
}
