#include "mqtt_commands.h"
#include "mqtt_json.h"
#include "software_renderer.h"
#include "stream_manager.h"
#include "stream_player.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

int g_failed = 0;

void check(bool cond, const char* expr, const char* file, int line) {
    if (!cond) {
        std::cerr << "FAIL " << file << ":" << line << " " << expr << "\n";
        ++g_failed;
    }
}

#define CHECK(cond) check(static_cast<bool>(cond), #cond, __FILE__, __LINE__)

struct Stats {
    std::atomic<int> attempts{0};
    std::atomic<int> opened{0};
    std::atomic<int> closed{0};
    std::atomic<int> reads{0};
    std::atomic<int> failRemaining{0};
    std::atomic<bool> hardware{false};
};

class FakeDecoder : public DecoderBackend {
public:
    explicit FakeDecoder(std::shared_ptr<Stats> stats, int width = 16, int height = 16)
        : stats_(std::move(stats)), width_(width), height_(height) {
        const int chromaW = (width + 1) / 2;
        const int chromaH = (height + 1) / 2;
        y_.assign(static_cast<size_t>(width) * static_cast<size_t>(height), 235);
        u_.assign(static_cast<size_t>(chromaW) * static_cast<size_t>(chromaH), 128);
        v_.assign(static_cast<size_t>(chromaW) * static_cast<size_t>(chromaH), 128);
    }

    ~FakeDecoder() override { close(); }

    bool open(const std::string& url) override {
        stats_->attempts.fetch_add(1);
        int remaining = stats_->failRemaining.load();
        if (remaining > 0 && stats_->failRemaining.compare_exchange_strong(remaining, remaining - 1)) {
            return false;
        }
        if (url.find("right") != std::string::npos) {
            std::fill(y_.begin(), y_.end(), static_cast<uint8_t>(128));
            std::fill(u_.begin(), u_.end(), static_cast<uint8_t>(240));
            std::fill(v_.begin(), v_.end(), static_cast<uint8_t>(128));
        } else {
            std::fill(y_.begin(), y_.end(), static_cast<uint8_t>(235));
            std::fill(u_.begin(), u_.end(), static_cast<uint8_t>(128));
            std::fill(v_.begin(), v_.end(), static_cast<uint8_t>(128));
        }
        opened_ = true;
        stats_->opened.fetch_add(1);
        return true;
    }

    void close() override {
        if (!opened_) {
            return;
        }
        opened_ = false;
        stats_->closed.fetch_add(1);
    }

    bool isHardware() const override { return stats_->hardware.load(); }

    FramePixelFormat outputFormat() const override {
        return stats_->hardware.load() ? FramePixelFormat::DrmPrime : FramePixelFormat::Yuv420p;
    }

    bool readFrame(DecodedFrame& frame) override {
        if (!opened_) {
            return false;
        }
        frame = DecodedFrame{};
        frame.format = FramePixelFormat::Yuv420p;
        frame.width = width_;
        frame.height = height_;
        frame.data[0] = y_.data();
        frame.data[1] = u_.data();
        frame.data[2] = v_.data();
        frame.linesize[0] = width_;
        frame.linesize[1] = (width_ + 1) / 2;
        frame.linesize[2] = (width_ + 1) / 2;
        stats_->reads.fetch_add(1);
        return true;
    }

private:
    std::shared_ptr<Stats> stats_;
    int width_ = 16;
    int height_ = 16;
    bool opened_ = false;
    std::vector<uint8_t> y_;
    std::vector<uint8_t> u_;
    std::vector<uint8_t> v_;
};

struct Harness {
    std::shared_ptr<Stats> stats = std::make_shared<Stats>();
    StreamManager streams;
    SoftwareRenderer renderer;
    StreamPlayer player;

    Harness(std::string ppmDir, int width, int height)
        : renderer(std::move(ppmDir)),
          player(streams, renderer,
                 [this]() -> std::unique_ptr<DecoderBackend> {
                     return std::make_unique<FakeDecoder>(stats);
                 },
                 width, height) {}
};

Rgb8 at(const SoftwareRenderer& renderer, int x, int y) {
    const auto& pixels = renderer.pixels();
    const size_t i = (static_cast<size_t>(y) * static_cast<size_t>(renderer.viewportWidth()) +
                      static_cast<size_t>(x)) *
                     3;
    return Rgb8{pixels[i], pixels[i + 1], pixels[i + 2]};
}

bool same(Rgb8 a, Rgb8 b) {
    return a.r == b.r && a.g == b.g && a.b == b.b;
}

bool allZero(const SoftwareRenderer& renderer) {
    for (uint8_t byte : renderer.pixels()) {
        if (byte != 0) {
            return false;
        }
    }
    return true;
}

// Decode runs on a stream thread, so a single tick() can return before the
// fake decoder has published. Poll until the predicate holds.
template <typename Pred>
bool until(Pred pred, int timeoutMs = 2000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

int pump(StreamPlayer& player, int minPresented, int timeoutMs = 2000) {
    int last = 0;
    until([&] {
        last = player.tick(true);
        return last >= minPresented;
    }, timeoutMs);
    return last;
}

// SURVIVING4 T1: getaddrinfo ignores abort. This open() sleeps through
// abort() the same way. remove/stop/restart/layout-hide must keep presenting
// the other tile, and process exit must not sit out the sleep.
struct StallGate {
    std::atomic<int> entered{0};
    std::atomic<int> aborts{0};
    std::atomic<int> fastOpens{0};
    std::atomic<bool> release{false};
    std::chrono::milliseconds blockFor{1200};
    // open() calls in progress for stall URLs, and the high-water mark.
    std::atomic<int> inFlight{0};
    std::atomic<int> maxInFlight{0};
};

class StallingDecoder : public DecoderBackend {
public:
    explicit StallingDecoder(std::shared_ptr<StallGate> gate) : gate_(std::move(gate)) {
        y_.assign(16 * 16, 235);
        u_.assign(8 * 8, 128);
        v_.assign(8 * 8, 128);
    }

    bool open(const std::string& url) override {
        if (url.find("stall") == std::string::npos) {
            gate_->fastOpens.fetch_add(1);
            opened_ = true;
            return true;
        }
        gate_->entered.fetch_add(1);
        const int now = gate_->inFlight.fetch_add(1) + 1;
        int prevMax = gate_->maxInFlight.load();
        while (prevMax < now && !gate_->maxInFlight.compare_exchange_weak(prevMax, now)) {
        }
        struct InFlightGuard {
            StallGate* gate;
            ~InFlightGuard() { gate->inFlight.fetch_sub(1); }
        } guard{gate_.get()};
        const auto until = std::chrono::steady_clock::now() + gate_->blockFor;
        while (std::chrono::steady_clock::now() < until && !gate_->release.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }

    void close() override { opened_ = false; }

    bool isHardware() const override { return false; }

    void abort() override { gate_->aborts.fetch_add(1); }

    bool readFrame(DecodedFrame& frame) override {
        if (!opened_) {
            return false;
        }
        frame = DecodedFrame{};
        frame.format = FramePixelFormat::Yuv420p;
        frame.width = 16;
        frame.height = 16;
        frame.data[0] = y_.data();
        frame.data[1] = u_.data();
        frame.data[2] = v_.data();
        frame.linesize[0] = 16;
        frame.linesize[1] = 8;
        frame.linesize[2] = 8;
        return true;
    }

private:
    std::shared_ptr<StallGate> gate_;
    bool opened_ = false;
    std::vector<uint8_t> y_;
    std::vector<uint8_t> u_;
    std::vector<uint8_t> v_;
};

struct TickSample {
    int presents = 0;
    int maxTickMs = 0;
    int ticks = 0;
};

TickSample samplePlaying(StreamPlayer& player, int windowMs, int tickBoundMs) {
    TickSample sample;
    const auto start = std::chrono::steady_clock::now();
    const auto window = std::chrono::milliseconds(windowMs);
    while (std::chrono::steady_clock::now() - start < window) {
        const auto tickStart = std::chrono::steady_clock::now();
        sample.presents += player.tick(true);
        const int tickMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 std::chrono::steady_clock::now() - tickStart)
                                                 .count());
        if (tickMs > sample.maxTickMs) {
            sample.maxTickMs = tickMs;
        }
        ++sample.ticks;
        if (tickMs >= tickBoundMs) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return sample;
}

void checkSample(const TickSample& sample, int tickBoundMs, const char* what) {
    CHECK(sample.maxTickMs < tickBoundMs);
    CHECK(sample.presents >= 5);
    CHECK(sample.ticks >= 5);
    if (sample.maxTickMs >= tickBoundMs || sample.presents < 5) {
        std::cerr << "slow present during " << what << " maxTickMs=" << sample.maxTickMs
                  << " presents=" << sample.presents << " ticks=" << sample.ticks << "\n";
    }
}

// Child process: closeAll + bounded drain must return false while open() is
// still asleep, letting the finishProcess-style _exit(0) finish without
// running ~StreamPlayer.
[[noreturn]] void stuckExitChild() {
    auto gate = std::make_shared<StallGate>();
    gate->blockFor = std::chrono::milliseconds(5000);
    StreamManager streams;
    SoftwareRenderer renderer;
    StreamPlayer player(
        streams, renderer,
        [gate]() -> std::unique_ptr<DecoderBackend> { return std::make_unique<StallingDecoder>(gate); },
        32, 16);
    if (!player.init()) {
        _exit(4);
    }
    if (!streams.addStream("left", "http://example/left.ts") ||
        !streams.addStream("stall", "http://example/stall.ts")) {
        _exit(5);
    }
    const auto start = std::chrono::steady_clock::now();
    while (gate->entered.load() < 1 &&
           std::chrono::steady_clock::now() - start < std::chrono::seconds(2)) {
        player.tick(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (gate->entered.load() < 1) {
        _exit(3);
    }
    player.closeAll();
    if (player.drain(std::chrono::milliseconds(150))) {
        _exit(2);
    }
    std::cout.flush();
    std::cerr.flush();
    std::fflush(nullptr);
    _exit(0);
}

void testUninterruptibleOpen() {
    constexpr int kTickBoundMs = 250;
    constexpr int kWindowMs = 300;

    auto gate = std::make_shared<StallGate>();
    StreamManager streams;
    SoftwareRenderer renderer;
    StreamPlayer player(
        streams, renderer,
        [gate]() -> std::unique_ptr<DecoderBackend> { return std::make_unique<StallingDecoder>(gate); },
        32, 16);
    struct ReleaseGate {
        std::shared_ptr<StallGate> gate;
        ~ReleaseGate() {
            if (gate) {
                gate->release.store(true);
            }
        }
    } release{gate};

    CHECK(player.init());
    CHECK(streams.addStream("left", "http://example/left.ts"));
    CHECK(streams.addStream("stall", "http://example/stall.ts"));
    CHECK(until([&] {
        player.tick(true);
        return renderer.framesPresented() >= 1 && gate->entered.load() >= 1;
    }));
    CHECK(gate->entered.load() >= 1);

    const int presentedBeforeRemove = renderer.framesPresented();
    CHECK(streams.removeStream("stall"));
    const TickSample removed = samplePlaying(player, kWindowMs, kTickBoundMs);
    checkSample(removed, kTickBoundMs, "remove");
    CHECK(renderer.framesPresented() > presentedBeforeRemove);
    CHECK(gate->aborts.load() >= 1);
    CHECK(!gate->release.load());

    CHECK(streams.addStream("stall", "http://example/stall.ts"));
    const int enteredBeforeRestart = gate->entered.load();
    CHECK(until([&] {
        player.tick(true);
        return gate->entered.load() > enteredBeforeRestart;
    }));
    const int abortsBeforeRestart = gate->aborts.load();
    CHECK(streams.restartStream("stall"));
    checkSample(samplePlaying(player, kWindowMs, kTickBoundMs), kTickBoundMs, "restart");
    CHECK(gate->aborts.load() > abortsBeforeRestart);

    CHECK(streams.setLayout("1x1"));
    checkSample(samplePlaying(player, kWindowMs, kTickBoundMs), kTickBoundMs, "layout hide");

    const auto stopStart = std::chrono::steady_clock::now();
    CHECK(player.tick(false) == 0);
    const int stopMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::steady_clock::now() - stopStart)
                                             .count());
    CHECK(stopMs < kTickBoundMs);
    CHECK(allZero(renderer));
    if (stopMs >= kTickBoundMs) {
        std::cerr << "stop blocked for " << stopMs << " ms\n";
    }

    const int presentedBeforeResume = renderer.framesPresented();
    CHECK(until([&] {
        player.tick(true);
        return renderer.framesPresented() > presentedBeforeResume;
    }));
    checkSample(samplePlaying(player, kWindowMs, kTickBoundMs), kTickBoundMs, "resume after stop");

    CHECK(gate->maxInFlight.load() <= 1);
    CHECK(gate->inFlight.load() <= 1);
    gate->release.store(true);
    CHECK(player.drain(std::chrono::milliseconds(2000)));
    CHECK(player.drain(std::chrono::milliseconds(0)));

    const pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        stuckExitChild();
    }
    if (pid > 0) {
        int status = 0;
        bool exited = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            const pid_t got = waitpid(pid, &status, WNOHANG);
            if (got == pid) {
                exited = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!exited) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
        }
        CHECK(exited);
        CHECK(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == 0);
        if (!exited || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            std::cerr << "stuck open did not _exit promptly status=" << status << "\n";
        }
    }
}

// AUDIT4 A3: restart, and stop+start, while open() ignores abort must not
// stack another open for that id. One in-flight open per id. A different id
// still starts, and the pending restart runs after the stuck open returns.
void testRestartDoesNotStackUninterruptibleOpen() {
    constexpr int kRestarts = 50;
    constexpr int kStopStartCycles = 20;
    auto gate = std::make_shared<StallGate>();
    gate->blockFor = std::chrono::seconds(30);
    StreamManager streams;
    SoftwareRenderer renderer;
    StreamPlayer player(
        streams, renderer,
        [gate]() -> std::unique_ptr<DecoderBackend> { return std::make_unique<StallingDecoder>(gate); },
        32, 16);
    struct ReleaseGate {
        std::shared_ptr<StallGate> gate;
        ~ReleaseGate() {
            if (gate) {
                gate->release.store(true);
            }
        }
    } release{gate};

    CHECK(player.init());
    CHECK(streams.addStream("left", "http://example/left.ts"));
    CHECK(streams.addStream("stall", "http://example/stall.ts"));
    CHECK(until([&] {
        player.tick(true);
        return renderer.framesPresented() >= 1 && gate->entered.load() >= 1;
    }));
    const int enteredAtStall = gate->entered.load();
    const int fastAtStall = gate->fastOpens.load();
    CHECK(enteredAtStall == 1);
    CHECK(gate->inFlight.load() == 1);
    CHECK(fastAtStall >= 1);

    int presentsDuring = 0;
    int maxTickMs = 0;
    for (int i = 0; i < kRestarts; ++i) {
        CHECK(streams.restartStream("stall"));
        const auto tickStart = std::chrono::steady_clock::now();
        presentsDuring += player.tick(true);
        const int tickMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 std::chrono::steady_clock::now() - tickStart)
                                                 .count());
        if (tickMs > maxTickMs) {
            maxTickMs = tickMs;
        }
        // The player loop waits between ticks. A tight spin never lets the
        // healthy decode thread publish, which is not the churn under test.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(gate->entered.load() == enteredAtStall);
    CHECK(gate->inFlight.load() == 1);
    CHECK(gate->maxInFlight.load() <= 1);
    CHECK(presentsDuring >= 5);
    CHECK(maxTickMs < 250);
    CHECK(gate->aborts.load() >= 1);
    if (presentsDuring < 5 || maxTickMs >= 250) {
        std::cerr << "restart churn presents=" << presentsDuring << " maxTickMs=" << maxTickMs << "\n";
    }

    // The stalled id is on the reaper. A new id must still open.
    const int fastBeforeExtra = gate->fastOpens.load();
    CHECK(streams.addStream("extra", "http://example/extra.ts"));
    CHECK(until([&] {
        player.tick(true);
        return gate->fastOpens.load() > fastBeforeExtra;
    }));
    CHECK(gate->entered.load() == enteredAtStall);
    CHECK(gate->inFlight.load() == 1);
    CHECK(gate->maxInFlight.load() <= 1);

    for (int i = 0; i < kStopStartCycles; ++i) {
        CHECK(player.tick(false) == 0);
        player.tick(true);
    }
    CHECK(gate->entered.load() == enteredAtStall);
    CHECK(gate->inFlight.load() == 1);
    CHECK(gate->maxInFlight.load() <= 1);

    const int presentedAfterChurn = renderer.framesPresented();
    CHECK(until([&] {
        player.tick(true);
        return renderer.framesPresented() > presentedAfterChurn;
    }));
    CHECK(gate->entered.load() == enteredAtStall);
    CHECK(gate->inFlight.load() == 1);
    CHECK(gate->maxInFlight.load() <= 1);

    gate->release.store(true);
    CHECK(until([&] {
        player.tick(true);
        return gate->entered.load() >= enteredAtStall + 1;
    }));
    for (int i = 0; i < 15; ++i) {
        player.tick(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(gate->maxInFlight.load() <= 1);
    CHECK(gate->inFlight.load() <= 1);
    // N restarts collapse into the one open that was already in flight, plus
    // one replacement after it returns. They do not become N opens.
    CHECK(gate->entered.load() == enteredAtStall + 1);

    player.closeAll();
    CHECK(player.drain(std::chrono::milliseconds(2000)));
}

int threadCount() {
    std::error_code ec;
    std::filesystem::directory_iterator it("/proc/self/task", ec);
    if (ec) {
        return -1;
    }
    int n = 0;
    for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (ec) {
            return -1;
        }
        ++n;
    }
    return n;
}

// AUDIT5 F3: add/remove of a stuck stream under a new id each time must not
// stack one thread per id. At most kMaxBusyRetired stuck opens, the healthy
// tile keeps presenting, and a new id waits until a stuck open returns.
void testNewIdChurnDoesNotStackUninterruptibleOpen() {
    constexpr int kChurn = 40;
    constexpr int kCap = StreamPlayer::kMaxBusyRetired;
    auto gate = std::make_shared<StallGate>();
    gate->blockFor = std::chrono::seconds(30);
    StreamManager streams;
    SoftwareRenderer renderer;
    StreamPlayer player(
        streams, renderer,
        [gate]() -> std::unique_ptr<DecoderBackend> { return std::make_unique<StallingDecoder>(gate); },
        32, 16);
    struct ReleaseGate {
        std::shared_ptr<StallGate> gate;
        ~ReleaseGate() {
            if (gate) {
                gate->release.store(true);
            }
        }
    } release{gate};

    CHECK(player.init());
    CHECK(streams.addStream("left", "http://example/left.ts"));
    CHECK(until([&] {
        player.tick(true);
        return renderer.framesPresented() >= 1;
    }));
    const int baseThreads = threadCount();
    int maxThreads = baseThreads;
    int presentsDuring = 0;
    int maxTickMs = 0;
    auto timedTick = [&] {
        const auto tickStart = std::chrono::steady_clock::now();
        presentsDuring += player.tick(true);
        const int tickMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 std::chrono::steady_clock::now() - tickStart)
                                                 .count());
        maxTickMs = std::max(maxTickMs, tickMs);
        maxThreads = std::max(maxThreads, threadCount());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    };

    for (int i = 0; i < kChurn; ++i) {
        const std::string id = "stall-" + std::to_string(i);
        CHECK(streams.addStream(id, "http://example/" + id + ".ts"));
        for (int t = 0; t < 3; ++t) {
            timedTick();
        }
        if (i < kCap) {
            CHECK(until([&] { return gate->entered.load() == i + 1; }));
        }
        CHECK(streams.removeStream(id));
        timedTick();
    }
    CHECK(gate->entered.load() == kCap);
    CHECK(gate->inFlight.load() == kCap);
    CHECK(gate->maxInFlight.load() <= kCap);
    CHECK(presentsDuring >= 5);
    CHECK(maxTickMs < 250);
    if (baseThreads > 0) {
        CHECK(maxThreads - baseThreads <= kCap);
        CHECK(threadCount() - baseThreads <= kCap);
    }
    if (gate->entered.load() != kCap || maxTickMs >= 250 || maxThreads - baseThreads > kCap) {
        std::cerr << "new-id churn entered=" << gate->entered.load() << " presents=" << presentsDuring
                  << " maxTickMs=" << maxTickMs << " threads " << baseThreads << "->" << maxThreads
                  << "\n";
    }

    // At the limit a new id is listed but not opened. The open tile stays.
    const int fastBeforeExtra = gate->fastOpens.load();
    CHECK(streams.addStream("extra", "http://example/extra.ts"));
    const int presentedBeforeExtra = renderer.framesPresented();
    for (int t = 0; t < 10; ++t) {
        timedTick();
    }
    CHECK(gate->fastOpens.load() == fastBeforeExtra);
    CHECK(renderer.framesPresented() > presentedBeforeExtra);

    gate->release.store(true);
    CHECK(until([&] {
        player.tick(true);
        return gate->fastOpens.load() > fastBeforeExtra && gate->inFlight.load() == 0;
    }));
    CHECK(gate->entered.load() == kCap);

    player.closeAll();
    CHECK(player.drain(std::chrono::milliseconds(2000)));
}

int countNeedle(const std::string& hay, const std::string& needle) {
    int n = 0;
    for (size_t pos = 0; (pos = hay.find(needle, pos)) != std::string::npos; pos += needle.size()) {
        ++n;
    }
    return n;
}

// AUDIT8 P1: width in (8192, 65536] with height <= 8192 used to copy and then
// fail every present(). That must take the same 1s retry path as a tall frame.
void testWideFrameUsesRetryPath() {
    auto stats = std::make_shared<Stats>();
    StreamManager streams;
    SoftwareRenderer renderer;
    StreamPlayer player(
        streams, renderer,
        [stats]() -> std::unique_ptr<DecoderBackend> {
            return std::make_unique<FakeDecoder>(stats, 8224, 32);
        },
        640, 360);
    CHECK(player.init());
    CHECK(streams.addStream("wide", "http://example/wide.ts"));

    std::string err;
    {
        std::ostringstream captured;
        struct RestoreCerr {
            std::streambuf* old;
            ~RestoreCerr() { std::cerr.rdbuf(old); }
        } restore{std::cerr.rdbuf(captured.rdbuf())};
        CHECK(until([&] {
            player.tick(true);
            return stats->opened.load() >= 1 && stats->reads.load() >= 1;
        }));
        for (int i = 0; i < 20; ++i) {
            CHECK(player.tick(true) == 0);
        }
        CHECK(stats->opened.load() == 1);
        CHECK(renderer.framesPresented() == 0);
        CHECK(until(
            [&] {
                player.tick(true);
                return stats->opened.load() >= 2;
            },
            2000));
        err = captured.str();
    }
    CHECK(renderer.framesPresented() == 0);
    CHECK(stats->opened.load() >= 2);
    CHECK(countNeedle(err, "present failed") == 0);
    CHECK(countNeedle(err, "will retry") >= 1);
    if (countNeedle(err, "present failed") != 0 || countNeedle(err, "will retry") < 1) {
        std::cerr << "wide frame should retry without present spam:\n" << err;
    }

    player.closeAll();
    CHECK(player.drain(std::chrono::milliseconds(2000)));
}

// Deterministic per-attempt decoder for pinning StreamPlayer's implicit
// lifecycle transitions while a stream is still opening.
struct LifecycleControl {
    struct Plan {
        bool hold = false;
        bool wakeOnAbort = false;
        bool succeed = true;
    };

    std::mutex mu;
    std::condition_variable cv;
    std::vector<Plan> plans;
    int nextAttempt = 0;
    int entered = 0;
    int inFlight = 0;
    int maxInFlight = 0;
    int opened = 0;
    int closed = 0;
    int aborts = 0;
    int releasedUpTo = 0;
    bool releaseAll = false;

    void release(int count) {
        {
            std::lock_guard<std::mutex> lock(mu);
            if (count > releasedUpTo) {
                releasedUpTo = count;
            }
        }
        cv.notify_all();
    }

    void releaseEverything() {
        {
            std::lock_guard<std::mutex> lock(mu);
            releaseAll = true;
        }
        cv.notify_all();
    }

    int getEntered() {
        std::lock_guard<std::mutex> lock(mu);
        return entered;
    }

    int getInFlight() {
        std::lock_guard<std::mutex> lock(mu);
        return inFlight;
    }

    int getMaxInFlight() {
        std::lock_guard<std::mutex> lock(mu);
        return maxInFlight;
    }

    int getOpened() {
        std::lock_guard<std::mutex> lock(mu);
        return opened;
    }

    int getClosed() {
        std::lock_guard<std::mutex> lock(mu);
        return closed;
    }

    int getAborts() {
        std::lock_guard<std::mutex> lock(mu);
        return aborts;
    }
};

struct ReleaseLifecycleGuard {
    std::shared_ptr<LifecycleControl> ctrl;
    ~ReleaseLifecycleGuard() {
        if (ctrl) {
            ctrl->releaseEverything();
        }
    }
};

class LifecycleDecoder : public DecoderBackend {
public:
    explicit LifecycleDecoder(std::shared_ptr<LifecycleControl> ctrl,
                              std::string matchSubstring = {})
        : ctrl_(std::move(ctrl)), match_(std::move(matchSubstring)) {
        y_.assign(16 * 16, 235);
        u_.assign(8 * 8, 128);
        v_.assign(8 * 8, 128);
    }

    ~LifecycleDecoder() override { close(); }

    bool open(const std::string& url) override {
        if (!match_.empty() && url.find(match_) == std::string::npos) {
            if (url.find("right") != std::string::npos) {
                std::fill(y_.begin(), y_.end(), static_cast<uint8_t>(128));
                std::fill(u_.begin(), u_.end(), static_cast<uint8_t>(240));
            }
            opened_ = true;
            return true;
        }
        tracked_.store(true);
        LifecycleControl::Plan plan{};
        int attempt = 0;
        {
            std::unique_lock<std::mutex> lock(ctrl_->mu);
            attempt = ctrl_->nextAttempt++;
            if (attempt < static_cast<int>(ctrl_->plans.size())) {
                plan = ctrl_->plans[static_cast<size_t>(attempt)];
            }
            ++ctrl_->entered;
            ++ctrl_->inFlight;
            if (ctrl_->inFlight > ctrl_->maxInFlight) {
                ctrl_->maxInFlight = ctrl_->inFlight;
            }
            ctrl_->cv.notify_all();
            if (plan.hold) {
                ctrl_->cv.wait(lock, [&] {
                    return ctrl_->releaseAll || attempt < ctrl_->releasedUpTo ||
                           (plan.wakeOnAbort && aborted_);
                });
            }
            --ctrl_->inFlight;
            if (plan.succeed) {
                ++ctrl_->opened;
                opened_ = true;
            }
        }
        ctrl_->cv.notify_all();
        return plan.succeed;
    }

    void close() override {
        if (!opened_) {
            return;
        }
        opened_ = false;
        if (tracked_.load()) {
            std::lock_guard<std::mutex> lock(ctrl_->mu);
            ++ctrl_->closed;
            ctrl_->cv.notify_all();
        }
    }

    bool isHardware() const override { return false; }

    void abort() override {
        if (!tracked_.load()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(ctrl_->mu);
            aborted_ = true;
            ++ctrl_->aborts;
        }
        ctrl_->cv.notify_all();
    }

    bool readFrame(DecodedFrame& frame) override {
        if (!opened_) {
            return false;
        }
        frame = DecodedFrame{};
        frame.format = FramePixelFormat::Yuv420p;
        frame.width = 16;
        frame.height = 16;
        frame.data[0] = y_.data();
        frame.data[1] = u_.data();
        frame.data[2] = v_.data();
        frame.linesize[0] = 16;
        frame.linesize[1] = 8;
        frame.linesize[2] = 8;
        return true;
    }

private:
    std::shared_ptr<LifecycleControl> ctrl_;
    std::string match_;
    std::atomic<bool> tracked_{false};
    bool opened_ = false;
    bool aborted_ = false;
    std::vector<uint8_t> y_;
    std::vector<uint8_t> u_;
    std::vector<uint8_t> v_;
};

// Lifecycle 1: While a stream is opening, a restart retires the worker onto
// the reaper, the replacement waits while that id is still on the reaper, and
// appliedGeneration stays behind so the restart remains pending until reaped.
void testLifecycleRestartWaitsOnReaper() {
    const Rgb8 leftColor = yuv601ToRgb(235, 128, 128);
    auto ctrl = std::make_shared<LifecycleControl>();
    ctrl->plans = {
        {true, false, true},   // attempt 0: holds in open(), ignores abort()
        {false, false, true},  // attempt 1: replacement succeeds
    };
    ReleaseLifecycleGuard guard{ctrl};
    StreamManager streams;
    SoftwareRenderer renderer;
    StreamPlayer player(
        streams, renderer,
        [ctrl]() -> std::unique_ptr<DecoderBackend> { return std::make_unique<LifecycleDecoder>(ctrl); },
        32, 16);
    CHECK(player.init());
    CHECK(streams.addStream("cam", "http://example/cam.ts"));
    CHECK(until([&] {
        player.tick(true);
        return ctrl->getEntered() == 1 && ctrl->getInFlight() == 1;
    }));
    CHECK(renderer.framesPresented() == 0);

    CHECK(streams.restartStream("cam"));
    for (int i = 0; i < 10; ++i) {
        CHECK(player.tick(true) == 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(ctrl->getAborts() == 1);
    CHECK(ctrl->getEntered() == 1);
    CHECK(ctrl->getInFlight() == 1);
    CHECK(ctrl->getMaxInFlight() == 1);
    CHECK(renderer.framesPresented() == 0);

    // Releasing the retired worker lets reapFinished() join and close it; the
    // pending restart then starts the replacement without another restart call.
    ctrl->release(1);
    CHECK(until([&] {
        player.tick(true);
        return renderer.framesPresented() >= 1;
    }));
    for (int i = 0; i < 10; ++i) {
        player.tick(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(ctrl->getEntered() == 2);
    CHECK(ctrl->getOpened() == 2);
    CHECK(ctrl->getClosed() == 1);
    CHECK(ctrl->getMaxInFlight() == 1);
    CHECK(same(at(renderer, 8, 8), leftColor));

    player.closeAll();
    CHECK(player.drain(std::chrono::milliseconds(2000)));
    CHECK(ctrl->getClosed() == 2);
}

// Lifecycle 2: A generation change skips the 1s backoff wait after an open
// failure.
void testLifecycleGenerationSkipsBackoff() {
    const Rgb8 leftColor = yuv601ToRgb(235, 128, 128);
    auto ctrl = std::make_shared<LifecycleControl>();
    ctrl->plans = {
        {false, false, false},  // attempt 0: fails open -> enters 1s backoff
        {false, false, true},   // attempt 1: succeeds on restart
    };
    ReleaseLifecycleGuard guard{ctrl};
    StreamManager streams;
    SoftwareRenderer renderer;
    StreamPlayer player(
        streams, renderer,
        [ctrl]() -> std::unique_ptr<DecoderBackend> { return std::make_unique<LifecycleDecoder>(ctrl); },
        32, 16);
    CHECK(player.init());
    CHECK(streams.addStream("cam", "http://example/cam.ts"));
    CHECK(until([&] {
        player.tick(true);
        return ctrl->getEntered() == 1 && ctrl->getInFlight() == 0;
    }));
    const auto failedAt = std::chrono::steady_clock::now();
    for (int i = 0; i < 10; ++i) {
        CHECK(player.tick(true) == 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(ctrl->getEntered() == 1);
    CHECK(renderer.framesPresented() == 0);

    CHECK(streams.restartStream("cam"));
    CHECK(until([&] {
        player.tick(true);
        return renderer.framesPresented() >= 1;
    }));
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - failedAt)
                               .count();
    CHECK(elapsedMs < 500);
    CHECK(ctrl->getEntered() == 2);
    CHECK(ctrl->getOpened() == 1);
    CHECK(same(at(renderer, 8, 8), leftColor));

    player.closeAll();
    CHECK(player.drain(std::chrono::milliseconds(2000)));
}

// Lifecycle 3: An open that returns false after stop was requested does not
// record WorkerFail::Open or start backoff (checked both on layout-hide, where
// the Session persists with unchanged generation/url, and on stop/start).
void testLifecycleFailedOpenAfterStopNoBackoff() {
    // Path A: layout-hide retires the opening worker on the same Session.
    {
        auto ctrl = std::make_shared<LifecycleControl>();
        ctrl->plans = {
            {true, true, false},   // attempt 0: blocks until abort(), then fails open
            {false, false, true},  // attempt 1: opens immediately when unhidden
        };
        ReleaseLifecycleGuard guard{ctrl};
        StreamManager streams;
        SoftwareRenderer renderer;
        StreamPlayer player(
            streams, renderer,
            [ctrl]() -> std::unique_ptr<DecoderBackend> {
                return std::make_unique<LifecycleDecoder>(ctrl, "cam");
            },
            32, 16);
        CHECK(player.init());
        CHECK(streams.addStream("left", "http://example/left.ts"));
        CHECK(streams.addStream("cam", "http://example/cam.ts"));

        std::string err;
        int64_t reopenMs = -1;
        {
            std::ostringstream captured;
            struct RestoreCerr {
                std::streambuf* old;
                ~RestoreCerr() { std::cerr.rdbuf(old); }
            } restore{std::cerr.rdbuf(captured.rdbuf())};

            CHECK(until([&] {
                player.tick(true);
                return ctrl->getEntered() == 1 && ctrl->getInFlight() == 1;
            }));
            // Hide "cam" (index 1) with 1x1 layout -> requestStop + abort() while opening.
            CHECK(streams.setLayout("1x1"));
            player.tick(true);
            CHECK(until([&] {
                player.tick(true);
                return ctrl->getInFlight() == 0;
            }));
            CHECK(ctrl->getAborts() == 1);
            // Re-expose "cam" with unchanged restartGeneration (0) and URL.
            const auto unhidAt = std::chrono::steady_clock::now();
            CHECK(streams.setLayout("2x2"));
            CHECK(until([&] {
                player.tick(true);
                return ctrl->getEntered() == 2 && ctrl->getOpened() == 1;
            }));
            reopenMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - unhidAt)
                           .count();
            err = captured.str();
        }
        CHECK(reopenMs >= 0 && reopenMs < 500);
        CHECK(countNeedle(err, "open failed for cam") == 0);
        player.closeAll();
        CHECK(player.drain(std::chrono::milliseconds(2000)));
    }

    // Path B: tick(false) stops while opening, open() returns false, tick(true)
    // resumes immediately without backoff or an "open failed" log.
    {
        auto ctrl = std::make_shared<LifecycleControl>();
        ctrl->plans = {
            {true, true, false},   // attempt 0: blocks until abort(), then fails open
            {false, false, true},  // attempt 1: opens immediately on resume
        };
        ReleaseLifecycleGuard guard{ctrl};
        StreamManager streams;
        SoftwareRenderer renderer;
        StreamPlayer player(
            streams, renderer,
            [ctrl]() -> std::unique_ptr<DecoderBackend> {
                return std::make_unique<LifecycleDecoder>(ctrl);
            },
            32, 16);
        CHECK(player.init());
        CHECK(streams.addStream("cam", "http://example/cam.ts"));

        std::string err;
        int64_t resumeMs = -1;
        {
            std::ostringstream captured;
            struct RestoreCerr {
                std::streambuf* old;
                ~RestoreCerr() { std::cerr.rdbuf(old); }
            } restore{std::cerr.rdbuf(captured.rdbuf())};

            CHECK(until([&] {
                player.tick(true);
                return ctrl->getEntered() == 1 && ctrl->getInFlight() == 1;
            }));
            CHECK(player.tick(false) == 0);
            CHECK(until([&] {
                player.tick(false);
                return ctrl->getInFlight() == 0;
            }));
            CHECK(ctrl->getAborts() == 1);
            const auto resumedAt = std::chrono::steady_clock::now();
            CHECK(until([&] {
                player.tick(true);
                return renderer.framesPresented() >= 1;
            }));
            resumeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - resumedAt)
                           .count();
            err = captured.str();
        }
        CHECK(resumeMs >= 0 && resumeMs < 500);
        CHECK(ctrl->getEntered() == 2);
        CHECK(ctrl->getOpened() == 1);
        CHECK(countNeedle(err, "open failed for cam") == 0);
        player.closeAll();
        CHECK(player.drain(std::chrono::milliseconds(2000)));
    }
}

// Lifecycle 4: Several restarts while a worker is still opening collapse into
// a single pending generation and one replacement open once the reaper drains.
void testLifecycleMultipleRestartsCollapse() {
    const Rgb8 leftColor = yuv601ToRgb(235, 128, 128);
    auto ctrl = std::make_shared<LifecycleControl>();
    ctrl->plans = {
        {true, false, false},  // attempt 0: blocked in open()
        {false, false, true},  // attempt 1: single replacement succeeds
    };
    ReleaseLifecycleGuard guard{ctrl};
    StreamManager streams;
    SoftwareRenderer renderer;
    StreamPlayer player(
        streams, renderer,
        [ctrl]() -> std::unique_ptr<DecoderBackend> { return std::make_unique<LifecycleDecoder>(ctrl); },
        32, 16);
    CHECK(player.init());
    CHECK(streams.addStream("cam", "http://example/cam.ts"));
    CHECK(until([&] {
        player.tick(true);
        return ctrl->getEntered() == 1 && ctrl->getInFlight() == 1;
    }));

    for (int i = 0; i < 5; ++i) {
        CHECK(streams.restartStream("cam"));
        CHECK(player.tick(true) == 0);
    }
    CHECK(streams.list()[0].restartGeneration == 5);
    CHECK(ctrl->getEntered() == 1);
    CHECK(ctrl->getInFlight() == 1);
    CHECK(ctrl->getAborts() == 1);

    ctrl->release(1);
    CHECK(until([&] {
        player.tick(true);
        return renderer.framesPresented() >= 1;
    }));
    for (int i = 0; i < 15; ++i) {
        player.tick(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(ctrl->getEntered() == 2);
    CHECK(ctrl->getOpened() == 1);
    CHECK(ctrl->getMaxInFlight() == 1);
    CHECK(same(at(renderer, 8, 8), leftColor));

    player.closeAll();
    CHECK(player.drain(std::chrono::milliseconds(2000)));
}

// Lifecycle 5 (player side): MQTT stop (playing -> false) retires every decoder,
// both already-presenting and still-opening, clears the viewport, and drains
// cleanly once the opening worker returns.
void testLifecycleStopRetiresEveryDecoder() {
    auto readyCtrl = std::make_shared<LifecycleControl>();
    auto openCtrl = std::make_shared<LifecycleControl>();
    openCtrl->plans = {
        {true, false, true},  // still opening when stop arrives
    };
    ReleaseLifecycleGuard readyGuard{readyCtrl};
    ReleaseLifecycleGuard openGuard{openCtrl};

    StreamManager streams;
    SoftwareRenderer renderer;
    std::atomic<int> created{0};
    StreamPlayer player(
        streams, renderer,
        [&]() -> std::unique_ptr<DecoderBackend> {
            class RouterDecoder : public DecoderBackend {
            public:
                RouterDecoder(std::shared_ptr<LifecycleControl> r, std::shared_ptr<LifecycleControl> o)
                    : ready_(std::move(r)), opening_(std::move(o)) {}
                ~RouterDecoder() override { close(); }
                bool open(const std::string& url) override {
                    auto dec = std::make_shared<LifecycleDecoder>(
                        url.find("opening") != std::string::npos ? opening_ : ready_);
                    bool abortNow = false;
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        inner_ = dec;
                        abortNow = abortPending_;
                    }
                    if (abortNow) {
                        dec->abort();
                    }
                    return dec->open(url);
                }
                void close() override {
                    std::shared_ptr<LifecycleDecoder> dec;
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        dec = inner_;
                    }
                    if (dec) {
                        dec->close();
                    }
                }
                bool isHardware() const override {
                    std::lock_guard<std::mutex> lock(mu_);
                    return inner_ && inner_->isHardware();
                }
                void abort() override {
                    std::shared_ptr<LifecycleDecoder> dec;
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        abortPending_ = true;
                        dec = inner_;
                    }
                    if (dec) {
                        dec->abort();
                    }
                }
                bool readFrame(DecodedFrame& f) override {
                    std::shared_ptr<LifecycleDecoder> dec;
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        dec = inner_;
                    }
                    return dec && dec->readFrame(f);
                }

            private:
                std::shared_ptr<LifecycleControl> ready_;
                std::shared_ptr<LifecycleControl> opening_;
                mutable std::mutex mu_;
                bool abortPending_ = false;
                std::shared_ptr<LifecycleDecoder> inner_;
            };
            created.fetch_add(1);
            return std::make_unique<RouterDecoder>(readyCtrl, openCtrl);
        },
        32, 16);
    CHECK(player.init());

    bool playing = false;
    CHECK(executeCommand(streams, playing, "add",
                         parseFlatJsonObject(R"({"id":"ready","url":"http://example/ready.ts"})"))
              .ok);
    CHECK(executeCommand(streams, playing, "add",
                         parseFlatJsonObject(R"({"id":"opening","url":"http://example/opening.ts"})"))
              .ok);
    CHECK(executeCommand(streams, playing, "play", parseFlatJsonObject("{}")).ok);
    CHECK(playing);

    CHECK(until([&] {
        player.tick(playing);
        return renderer.framesPresented() >= 1 && openCtrl->getEntered() == 1 &&
               openCtrl->getInFlight() == 1;
    }));
    CHECK(readyCtrl->getOpened() == 1);
    CHECK(openCtrl->getInFlight() == 1);

    const auto stopCmd = executeCommand(streams, playing, "stop", parseFlatJsonObject("{}"));
    CHECK(stopCmd.ok && !playing);
    CHECK(player.tick(playing) == 0);
    CHECK(allZero(renderer));
    CHECK(readyCtrl->getAborts() == 1);
    CHECK(openCtrl->getAborts() == 1);
    CHECK(until([&] {
        player.tick(false);
        return readyCtrl->getClosed() == 1;
    }));
    // Opening worker is still on the reaper until its open() returns.
    CHECK(!player.drain(std::chrono::milliseconds(30)));
    CHECK(openCtrl->getInFlight() == 1);

    openCtrl->releaseEverything();
    CHECK(player.drain(std::chrono::milliseconds(2000)));
    CHECK(openCtrl->getClosed() == 1);
    CHECK(readyCtrl->getClosed() == 1);
    CHECK(created.load() == 2);
}

// Appendix A.1 / A.5: a decoder that opens and reads frames cleanly, honors
// abort(), and then wedges inside quiesce() (stand-in for a hung codec_close).
// The other tile must keep presenting on the tick thread, quiesce() must run
// on the worker thread (never tick), close() must wait for quiesce(), restart
// and churn must obey A3/F3 caps, and drain() must return false within its
// deadline so finishProcess-style _exit avoids blocking in ~StreamPlayer.
struct QuiesceGate {
    std::mutex mu;
    std::condition_variable cv;
    bool release = false;
    std::atomic<int> quiesceEntered{0};
    std::atomic<int> quiesceDone{0};
    std::atomic<int> quiesceOnTickThread{0};
    std::atomic<int> closeBeforeQuiesceDone{0};
    std::atomic<int> closed{0};
    std::atomic<int> opened{0};
    std::atomic<int> fastPresented{0};
    std::thread::id tickThreadId;

    void unblock() {
        {
            std::lock_guard<std::mutex> lock(mu);
            release = true;
        }
        cv.notify_all();
    }
};

class QuiescingStallDecoder : public DecoderBackend {
public:
    explicit QuiescingStallDecoder(std::shared_ptr<QuiesceGate> gate)
        : gate_(std::move(gate)) {
        y_.assign(16 * 16, 235);
        u_.assign(8 * 8, 128);
        v_.assign(8 * 8, 128);
    }

    bool open(const std::string& url) override {
        stallQuiesce_ = (url.find("quiesce-stall") != std::string::npos);
        opened_ = true;
        gate_->opened.fetch_add(1);
        return true;
    }

    void abort() override { aborted_.store(true, std::memory_order_release); }

    void quiesce() override {
        if (!opened_ || quiesced_) {
            return;
        }
        if (std::this_thread::get_id() == gate_->tickThreadId) {
            gate_->quiesceOnTickThread.fetch_add(1);
        }
        if (stallQuiesce_) {
            gate_->quiesceEntered.fetch_add(1);
            std::unique_lock<std::mutex> lock(gate_->mu);
            gate_->cv.wait(lock, [&] { return gate_->release; });
            gate_->quiesceDone.fetch_add(1);
        }
        quiesced_ = true;
    }

    void close() override {
        if (!opened_) {
            return;
        }
        if (stallQuiesce_ && !quiesced_) {
            gate_->closeBeforeQuiesceDone.fetch_add(1);
        }
        opened_ = false;
        gate_->closed.fetch_add(1);
    }

    bool isHardware() const override { return false; }

    bool readFrame(DecodedFrame& frame) override {
        if (!opened_ || aborted_.load(std::memory_order_acquire)) {
            return false;
        }
        frame = DecodedFrame{};
        frame.format = FramePixelFormat::Yuv420p;
        frame.width = 16;
        frame.height = 16;
        frame.data[0] = y_.data();
        frame.data[1] = u_.data();
        frame.data[2] = v_.data();
        frame.linesize[0] = 16;
        frame.linesize[1] = 8;
        frame.linesize[2] = 8;
        return true;
    }

private:
    std::shared_ptr<QuiesceGate> gate_;
    std::atomic<bool> aborted_{false};
    bool stallQuiesce_ = false;
    bool opened_ = false;
    bool quiesced_ = false;
    std::vector<uint8_t> y_;
    std::vector<uint8_t> u_;
    std::vector<uint8_t> v_;
};

void testQuiescingStallAndReaper() {
    // 1. Tile A wedges in quiesce() on restart/remove; tile B keeps presenting,
    //    quiesce() runs off tick thread, close() waits until quiesce() returns,
    //    A3 blocks same-id restart while retired worker is stuck in quiesce().
    {
        auto gate = std::make_shared<QuiesceGate>();
        gate->tickThreadId = std::this_thread::get_id();
        StreamManager streams;
        SoftwareRenderer renderer;
        StreamPlayer player(
            streams, renderer,
            [gate]() -> std::unique_ptr<DecoderBackend> {
                return std::make_unique<QuiescingStallDecoder>(gate);
            },
            32, 16);
        CHECK(player.init());
        CHECK(streams.addStream("a", "http://example/quiesce-stall"));
        CHECK(streams.addStream("b", "http://example/healthy"));
        CHECK(pump(player, 2) == 2);
        const int opensBefore = gate->opened.load();

        // Restart A -> retires A's worker -> enters quiesce() and wedges.
        CHECK(streams.restartStream("a"));
        CHECK(until([&] {
            player.tick(true);
            return gate->quiesceEntered.load() == 1;
        }));
        CHECK(gate->quiesceOnTickThread.load() == 0);
        CHECK(gate->closeBeforeQuiesceDone.load() == 0);
        CHECK(gate->closed.load() == 0);

        // Tile B must keep presenting while A is stuck in quiesce(), and A must
        // not spawn a replacement worker while its retired worker is busy (A3).
        const int presentedBefore = renderer.framesPresented();
        CHECK(until([&] {
            player.tick(true);
            return renderer.framesPresented() >= presentedBefore + 5;
        }));
        CHECK(gate->opened.load() == opensBefore);
        CHECK(!player.drain(std::chrono::milliseconds(40)));

        // Unblock quiesce(): worker finishes, reapFinished joins & calls close(),
        // then A's pending restart opens cleanly.
        gate->unblock();
        CHECK(until([&] {
            player.tick(true);
            return gate->closed.load() == 1 && gate->opened.load() == opensBefore + 1;
        }));
        CHECK(gate->quiesceOnTickThread.load() == 0);
        CHECK(gate->closeBeforeQuiesceDone.load() == 0);
        CHECK(gate->quiesceDone.load() == 1);
    }

    // 2. F3 cap: kMaxBusyRetired distinct ids stuck in quiesce() stop new opens
    //    while an already-open healthy tile keeps presenting.
    {
        auto gate = std::make_shared<QuiesceGate>();
        gate->tickThreadId = std::this_thread::get_id();
        StreamManager streams;
        SoftwareRenderer renderer;
        StreamPlayer player(
            streams, renderer,
            [gate]() -> std::unique_ptr<DecoderBackend> {
                return std::make_unique<QuiescingStallDecoder>(gate);
            },
            64, 64);
        CHECK(player.init());
        CHECK(streams.addStream("keep", "http://example/healthy"));
        CHECK(pump(player, 1) == 1);

        for (int i = 0; i < StreamPlayer::kMaxBusyRetired; ++i) {
            const std::string id = "q" + std::to_string(i);
            CHECK(streams.addStream(id, "http://example/quiesce-stall"));
            CHECK(until([&] {
                player.tick(true);
                return gate->opened.load() >= i + 2;
            }));
            CHECK(streams.removeStream(id));
            CHECK(until([&] {
                player.tick(true);
                return gate->quiesceEntered.load() >= i + 1;
            }));
        }
        const int opensAtCap = gate->opened.load();
        CHECK(streams.addStream("blocked-new", "http://example/healthy"));
        const int presentedBefore = renderer.framesPresented();
        CHECK(until([&] {
            player.tick(true);
            return renderer.framesPresented() >= presentedBefore + 5;
        }));
        CHECK(gate->opened.load() == opensAtCap);

        gate->unblock();
        CHECK(until([&] {
            player.tick(true);
            return gate->opened.load() == opensAtCap + 1;
        }));
    }

    // 3. Bounded drain() in a forked child with a worker stuck in quiesce()
    //    must return false within its deadline so _exit(0) finishes without
    //    blocking in ~StreamPlayer.
    {
        const auto start = std::chrono::steady_clock::now();
        const pid_t pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            auto gate = std::make_shared<QuiesceGate>();
            gate->tickThreadId = std::this_thread::get_id();
            StreamManager streams;
            SoftwareRenderer renderer;
            StreamPlayer player(
                streams, renderer,
                [gate]() -> std::unique_ptr<DecoderBackend> {
                    return std::make_unique<QuiescingStallDecoder>(gate);
                },
                32, 16);
            if (!player.init() || !streams.addStream("q", "http://example/quiesce-stall")) {
                _exit(2);
            }
            if (pump(player, 1) < 1) {
                _exit(3);
            }
            player.closeAll();
            until([&] { return gate->quiesceEntered.load() >= 1; }, 1000);
            if (player.drain(std::chrono::milliseconds(150))) {
                _exit(4);
            }
            std::cout.flush();
            std::cerr.flush();
            std::fflush(nullptr);
            _exit(0);
        }
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - start)
                                   .count();
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        CHECK(elapsedMs < 1500);
    }
}

class AcceptingRenderer : public Renderer {
public:
    explicit AcceptingRenderer(FramePixelFormat accepted) : accepted_(accepted) {}

    bool init(int viewportWidth, int viewportHeight) override {
        if (viewportWidth <= 0 || viewportHeight <= 0) {
            return false;
        }
        ready_ = true;
        return true;
    }

    bool accepts(FramePixelFormat format) const override { return format == accepted_; }

    bool present(const DecodedFrame& frame, const LayoutEngine::Rect& dest) override {
        if (!ready_ || frame.format != accepted_) {
            return false;
        }
        lastWidth_ = frame.width;
        lastHeight_ = frame.height;
        lastPts_ = frame.pts;
        lastDest_ = dest;
        if (frame.format == FramePixelFormat::DrmPrime) {
            if (!frame.hold || frame.hold.use_count() < 2) {
                return false;
            }
            retained_ = frame.hold;
        }
        ++presented_;
        return true;
    }

    void commit() override { ++commits_; }

    void clearViewport() override {
        retained_.reset();
        ++clears_;
    }

    void shutdown() override {
        retained_.reset();
        ready_ = false;
    }

    int presented() const { return presented_; }
    int commits() const { return commits_; }
    int clears() const { return clears_; }
    int lastWidth() const { return lastWidth_; }
    int lastHeight() const { return lastHeight_; }
    int64_t lastPts() const { return lastPts_; }
    LayoutEngine::Rect lastDest() const { return lastDest_; }

private:
    FramePixelFormat accepted_;
    bool ready_ = false;
    std::shared_ptr<const void> retained_;
    int presented_ = 0;
    int commits_ = 0;
    int clears_ = 0;
    int lastWidth_ = 0;
    int lastHeight_ = 0;
    int64_t lastPts_ = kDecodedFrameNoPts;
    LayoutEngine::Rect lastDest_{};
};

struct FormatDecoderStats {
    std::atomic<int> opened{0};
    std::atomic<int> quiesced{0};
    std::atomic<int> quiesceOnWorker{0};
    std::atomic<int> closed{0};
    std::atomic<int> closeAfterQuiesce{0};
    std::atomic<int> tokensCreated{0};
    std::atomic<int> tokensReleased{0};
    std::thread::id tickThreadId;
};

class FormatTestDecoder : public DecoderBackend {
public:
    FormatTestDecoder(FramePixelFormat fmt, std::shared_ptr<FormatDecoderStats> stats)
        : fmt_(fmt), stats_(std::move(stats)) {}

    bool open(const std::string&) override {
        opened_ = true;
        stats_->opened.fetch_add(1);
        return true;
    }

    void abort() override { aborted_.store(true, std::memory_order_release); }

    void quiesce() override {
        if (!opened_ || quiesced_) {
            return;
        }
        quiesced_ = true;
        stats_->quiesced.fetch_add(1);
        if (std::this_thread::get_id() != stats_->tickThreadId) {
            stats_->quiesceOnWorker.fetch_add(1);
        }
    }

    void close() override {
        if (!opened_) {
            return;
        }
        if (quiesced_) {
            stats_->closeAfterQuiesce.fetch_add(1);
        }
        opened_ = false;
        stats_->closed.fetch_add(1);
    }

    bool isHardware() const override { return true; }
    FramePixelFormat outputFormat() const override { return fmt_; }

    bool readFrame(DecodedFrame& frame) override {
        if (!opened_ || aborted_.load(std::memory_order_acquire)) {
            return false;
        }
        frame = DecodedFrame{};
        frame.format = fmt_;
        frame.width = 1920;
        frame.height = 1080;
        frame.pts = ++pts_;
        frame.time_base_num = 1;
        frame.time_base_den = 90000;
        if (fmt_ == FramePixelFormat::DrmPrime) {
            frame.drm.num_planes = 1;
            frame.drm.fd[0] = 42;
            frame.drm.pitch[0] = 1920;
            frame.drm.buffer_id = static_cast<uint64_t>(pts_);
            stats_->tokensCreated.fetch_add(1);
            auto stats = stats_;
            frame.hold = std::shared_ptr<const void>(
                new int(1), [stats](const void* p) {
                    delete static_cast<const int*>(p);
                    stats->tokensReleased.fetch_add(1);
                });
        }
        return true;
    }

private:
    FramePixelFormat fmt_;
    std::shared_ptr<FormatDecoderStats> stats_;
    std::atomic<bool> aborted_{false};
    bool opened_ = false;
    bool quiesced_ = false;
    int64_t pts_ = 0;
};

void testDrmPrimeAndSelfPresentedRendererContract() {
    // 1. DrmPrime accepted by AcceptingRenderer(DrmPrime): token moves without
    //    copy, present() sees use_count >= 2, commit() runs once per tick,
    //    quiesce() runs on worker before close() on tick, and stopping drops
    //    every token.
    {
        auto stats = std::make_shared<FormatDecoderStats>();
        stats->tickThreadId = std::this_thread::get_id();
        StreamManager streams;
        AcceptingRenderer renderer(FramePixelFormat::DrmPrime);
        StreamPlayer player(
            streams, renderer,
            [stats]() -> std::unique_ptr<DecoderBackend> {
                return std::make_unique<FormatTestDecoder>(FramePixelFormat::DrmPrime, stats);
            },
            1920, 1080);
        CHECK(player.init());
        CHECK(streams.addStream("hw", "http://example/hw.ts"));
        CHECK(pump(player, 1) == 1);
        CHECK(renderer.presented() >= 1);
        CHECK(renderer.commits() >= 1);
        CHECK(renderer.lastWidth() == 1920 && renderer.lastHeight() == 1080);

        // Stop playback: retires worker, clears viewport, drops all tokens.
        CHECK(player.tick(false) == 0);
        CHECK(player.drain(std::chrono::milliseconds(2000)));
        CHECK(stats->quiesced.load() == 1);
        CHECK(stats->quiesceOnWorker.load() == 1);
        CHECK(stats->closed.load() == 1);
        CHECK(stats->closeAfterQuiesce.load() == 1);
        CHECK(stats->tokensCreated.load() >= 1);
        CHECK(stats->tokensReleased.load() == stats->tokensCreated.load());
    }

    // 2. SelfPresented refused by SoftwareRenderer (default accepts() is
    //    Yuv420p only), accepted by AcceptingRenderer(SelfPresented).
    {
        auto stats = std::make_shared<FormatDecoderStats>();
        stats->tickThreadId = std::this_thread::get_id();
        StreamManager streams;
        SoftwareRenderer swRenderer;
        StreamPlayer player(
            streams, swRenderer,
            [stats]() -> std::unique_ptr<DecoderBackend> {
                return std::make_unique<FormatTestDecoder>(FramePixelFormat::SelfPresented, stats);
            },
            32, 16);
        CHECK(player.init());
        CHECK(streams.addStream("sp", "http://example/sp.ts"));
        CHECK(until([&] {
            player.tick(true);
            return stats->closed.load() == 1;
        }));
        CHECK(swRenderer.framesPresented() == 0);
        CHECK(stats->quiesced.load() == 1);
        CHECK(stats->quiesceOnWorker.load() == 1);
        CHECK(stats->closeAfterQuiesce.load() == 1);
    }

    {
        auto stats = std::make_shared<FormatDecoderStats>();
        stats->tickThreadId = std::this_thread::get_id();
        StreamManager streams;
        AcceptingRenderer renderer(FramePixelFormat::SelfPresented);
        StreamPlayer player(
            streams, renderer,
            [stats]() -> std::unique_ptr<DecoderBackend> {
                return std::make_unique<FormatTestDecoder>(FramePixelFormat::SelfPresented, stats);
            },
            1920, 1080);
        CHECK(player.init());
        CHECK(streams.addStream("sp", "http://example/sp.ts"));
        CHECK(pump(player, 1) == 1);
        CHECK(renderer.presented() >= 1);
        CHECK(renderer.commits() >= 1);
        CHECK(renderer.lastWidth() == 1920 && renderer.lastHeight() == 1080);
        CHECK(renderer.lastDest().x == 0 && renderer.lastDest().y == 0);
        CHECK(renderer.lastDest().width == 1920 && renderer.lastDest().height == 1080);

        player.closeAll();
        CHECK(player.drain(std::chrono::milliseconds(2000)));
        CHECK(stats->quiesced.load() == 1);
        CHECK(stats->quiesceOnWorker.load() == 1);
        CHECK(stats->closed.load() == 1);
        CHECK(stats->closeAfterQuiesce.load() == 1);
    }
}

// Nit E1 (#79): an exception thrown on the decode thread must mark the worker
// failed so tick() retires it, closes/destroys the decoder, and retries instead
// of leaving session.worker wedged forever.
struct ThrowStats {
    std::atomic<int> attempts{0};
    std::atomic<int> opened{0};
    std::atomic<int> closed{0};
    std::atomic<int> quiesced{0};
    std::atomic<int> destroyed{0};
};

class ThrowingDecoder : public DecoderBackend {
public:
    explicit ThrowingDecoder(std::shared_ptr<ThrowStats> stats) : stats_(std::move(stats)) {
        y_.assign(16 * 16, 235);
        u_.assign(8 * 8, 128);
        v_.assign(8 * 8, 128);
    }

    ~ThrowingDecoder() override {
        close();
        stats_->destroyed.fetch_add(1);
    }

    bool open(const std::string&) override {
        attempt_ = stats_->attempts.fetch_add(1);
        if (attempt_ == 0) {
            throw std::runtime_error("synthetic open throw");
        }
        opened_ = true;
        stats_->opened.fetch_add(1);
        return true;
    }

    void quiesce() override { stats_->quiesced.fetch_add(1); }

    void close() override {
        if (!opened_) {
            return;
        }
        opened_ = false;
        stats_->closed.fetch_add(1);
    }

    bool isHardware() const override { return false; }

    bool readFrame(DecodedFrame& frame) override {
        if (!opened_) {
            return false;
        }
        if (attempt_ == 1 && reads_ >= 1) {
            throw 42;
        }
        ++reads_;
        frame = DecodedFrame{};
        frame.format = FramePixelFormat::Yuv420p;
        frame.width = 16;
        frame.height = 16;
        frame.data[0] = y_.data();
        frame.data[1] = u_.data();
        frame.data[2] = v_.data();
        frame.linesize[0] = 16;
        frame.linesize[1] = 8;
        frame.linesize[2] = 8;
        return true;
    }

private:
    std::shared_ptr<ThrowStats> stats_;
    int attempt_ = -1;
    int reads_ = 0;
    bool opened_ = false;
    std::vector<uint8_t> y_;
    std::vector<uint8_t> u_;
    std::vector<uint8_t> v_;
};

void testWorkerExceptionMarksFailedAndRetries() {
    auto stats = std::make_shared<ThrowStats>();
    StreamManager streams;
    SoftwareRenderer renderer;
    StreamPlayer player(
        streams, renderer,
        [stats]() -> std::unique_ptr<DecoderBackend> { return std::make_unique<ThrowingDecoder>(stats); },
        32, 16);
    CHECK(player.init());
    CHECK(streams.addStream("thrower", "http://example/thrower.ts"));

    // Attempt 0 throws std::runtime_error in open(). Without a manual restart,
    // tick() must retire it and retry after backoff into attempt 1.
    CHECK(until(
        [&] {
            player.tick(true);
            return stats->destroyed.load() >= 1;
        },
        2000));
    CHECK(stats->attempts.load() == 1);
    CHECK(stats->quiesced.load() >= 1);

    // Attempt 1 opens, delivers 1 frame, then throws a non-std::exception in
    // readFrame(). tick() must retire it, close it, and retry into attempt 2.
    CHECK(until(
        [&] {
            player.tick(true);
            return stats->attempts.load() >= 3 && renderer.framesPresented() >= 3;
        },
        3500));
    CHECK(stats->opened.load() >= 2);
    CHECK(stats->closed.load() >= 1);
    CHECK(stats->destroyed.load() >= 2);
    CHECK(renderer.framesPresented() >= 3);

    player.closeAll();
    CHECK(player.drain(std::chrono::milliseconds(2000)));
    CHECK(stats->closed.load() == stats->opened.load());
}

}  // namespace

int main() {
    const Rgb8 leftColor = yuv601ToRgb(235, 128, 128);
    const Rgb8 rightColor = yuv601ToRgb(128, 240, 128);

    {
        SoftwareRenderer renderer;
        StreamManager streams;
        StreamPlayer player(streams, renderer, []() -> std::unique_ptr<DecoderBackend> {
            return std::make_unique<FakeDecoder>(std::make_shared<Stats>());
        }, 0, 16);
        CHECK(!player.init());
        CHECK(!player.ready());
        CHECK(player.tick(true) == 0);
    }

    {
        Harness harness({}, 32, 16);
        CHECK(harness.player.init());
        CHECK(harness.player.tick(false) == 0);
        CHECK(harness.stats->attempts.load() == 0);
        CHECK(harness.streams.addStream("left", "http://example/left.ts"));
        CHECK(harness.player.tick(false) == 0);
        CHECK(harness.stats->attempts.load() == 0);
        CHECK(harness.renderer.framesPresented() == 0);
        CHECK(harness.renderer.lastPpmPath().empty());

        CHECK(pump(harness.player, 1) == 1);
        CHECK(harness.stats->opened.load() == 1);
        CHECK(harness.stats->reads.load() >= 1);
        CHECK(harness.renderer.framesPresented() >= 1);
        CHECK(same(at(harness.renderer, 8, 8), leftColor));

        const int presentedAfterFirst = harness.renderer.framesPresented();
        CHECK(harness.streams.addStream("left", "http://example/left.ts"));
        CHECK(pump(harness.player, 1) == 1);
        CHECK(harness.stats->opened.load() == 1);
        CHECK(harness.renderer.framesPresented() > presentedAfterFirst);

        CHECK(harness.streams.addStream("right", "http://example/right.ts"));
        CHECK(pump(harness.player, 2) == 2);
        CHECK(harness.stats->opened.load() == 2);
        CHECK(same(at(harness.renderer, 8, 8), leftColor));
        CHECK(same(at(harness.renderer, 24, 8), rightColor));

        const int opens = harness.stats->opened.load();
        CHECK(!harness.streams.restartStream("typo"));
        CHECK(harness.streams.list()[0].restartGeneration == 0);
        CHECK(harness.streams.list()[1].restartGeneration == 0);
        CHECK(pump(harness.player, 2) == 2);
        CHECK(harness.stats->opened.load() == opens);

        CHECK(harness.streams.restartStream("left"));
        CHECK(harness.streams.list()[0].restartGeneration == 1);
        CHECK(harness.streams.list()[1].restartGeneration == 0);
        CHECK(until([&] {
            return pump(harness.player, 2) == 2 && harness.stats->opened.load() == opens + 1;
        }));
        CHECK(harness.stats->opened.load() == opens + 1);
        CHECK(same(at(harness.renderer, 8, 8), leftColor));
        CHECK(same(at(harness.renderer, 24, 8), rightColor));

        CHECK(harness.streams.restartAll() == 2);
        CHECK(until([&] {
            return pump(harness.player, 2) == 2 && harness.stats->opened.load() == opens + 1 + 2;
        }));
        CHECK(harness.stats->opened.load() == opens + 1 + 2);

        CHECK(harness.streams.removeStream("right"));
        CHECK(until([&] {
            harness.player.tick(true);
            return same(at(harness.renderer, 8, 8), leftColor) &&
                   same(at(harness.renderer, 24, 8), Rgb8{});
        }));
        CHECK(same(at(harness.renderer, 8, 8), leftColor));
        CHECK(same(at(harness.renderer, 24, 8), Rgb8{}));

        const int presented = harness.renderer.framesPresented();
        harness.player.tick(false);
        harness.player.tick(false);
        CHECK(harness.renderer.framesPresented() == presented);
        CHECK(allZero(harness.renderer));
        const int openedBeforeResume = harness.stats->opened.load();
        CHECK(pump(harness.player, 1) == 1);
        CHECK(harness.stats->opened.load() == openedBeforeResume + 1);
        CHECK(same(at(harness.renderer, 8, 8), leftColor));
    }

    {
        Harness harness({}, 32, 32);
        CHECK(harness.player.init());
        CHECK(harness.streams.addStream("left", "http://example/left.ts"));
        CHECK(harness.streams.addStream("right", "http://example/right.ts"));
        CHECK(harness.streams.setLayout("2x2"));
        CHECK(pump(harness.player, 2) == 2);
        CHECK(same(at(harness.renderer, 8, 8), leftColor));
        CHECK(same(at(harness.renderer, 24, 8), rightColor));
        CHECK(same(at(harness.renderer, 8, 24), Rgb8{}));
        CHECK(same(at(harness.renderer, 24, 24), Rgb8{}));

        CHECK(harness.streams.setLayout("1x1"));
        const int opened = harness.stats->opened.load();
        CHECK(until([&] {
            harness.player.tick(true);
            return same(at(harness.renderer, 8, 8), leftColor);
        }));
        CHECK(harness.stats->opened.load() == opened);
        CHECK(same(at(harness.renderer, 8, 8), leftColor));

        // An invalid token is not stored, so the next tick keeps the 1x1 wall.
        const int presented = harness.renderer.framesPresented();
        CHECK(!harness.streams.setLayout("nope"));
        CHECK(harness.streams.layout() == "1x1");
        CHECK(until([&] {
            harness.player.tick(true);
            return harness.renderer.framesPresented() > presented;
        }));
        CHECK(harness.renderer.framesPresented() > presented);
        CHECK(same(at(harness.renderer, 8, 8), leftColor));
        CHECK(!allZero(harness.renderer));
    }

    {
        Harness harness({}, 32, 16);
        CHECK(harness.player.init());
        harness.stats->failRemaining.store(1);
        CHECK(harness.streams.addStream("left", "https://example/left.ts"));
        CHECK(until([&] {
            harness.player.tick(true);
            return harness.stats->attempts.load() >= 1;
        }));
        for (int i = 0; i < 20; ++i) {
            CHECK(harness.player.tick(true) == 0);
        }
        CHECK(harness.stats->attempts.load() == 1);
        CHECK(harness.stats->opened.load() == 0);
        CHECK(harness.streams.restartStream("left"));
        CHECK(pump(harness.player, 1) == 1);
        CHECK(harness.stats->attempts.load() == 2);
        CHECK(harness.stats->opened.load() == 1);
    }

    {
        Harness harness({}, 32, 16);
        CHECK(harness.player.init());
        harness.stats->hardware.store(true);
        CHECK(harness.streams.addStream("left", "http://example/left.ts"));
        CHECK(until([&] {
            harness.player.tick(true);
            return harness.stats->closed.load() >= 1;
        }));
        CHECK(harness.stats->opened.load() == 1);
        CHECK(harness.stats->closed.load() == 1);
        CHECK(harness.renderer.framesPresented() == 0);
        for (int i = 0; i < 20; ++i) {
            CHECK(harness.player.tick(true) == 0);
        }
        CHECK(harness.stats->attempts.load() == 1);
    }

    {
        Harness harness({}, 32, 16);
        CHECK(harness.player.init());
        CHECK(harness.streams.addStream("bad", "file:///tmp/x.ts"));
        std::string nul = "http://example/a";
        nul.push_back('\0');
        CHECK(!harness.streams.addStream("nul", nul));
        CHECK(!harness.streams.addStream("lf", "http://example/a\nb"));
        CHECK(StreamPlayer::urlAllowed("http://example/a.ts"));
        CHECK(StreamPlayer::urlAllowed("https://example/a.ts"));
        CHECK(!StreamPlayer::urlAllowed("file:///tmp/x.ts"));
        CHECK(!StreamPlayer::urlAllowed(nul));
        CHECK(!StreamPlayer::urlAllowed("http://example/a\nb"));
        CHECK(!StreamPlayer::urlAllowed("http://example/a\rb"));
        CHECK(!StreamPlayer::urlAllowed("http://example/a\tb"));
        CHECK(!StreamPlayer::urlAllowed("http://example/a\x1f"));
        CHECK(!StreamPlayer::urlAllowed("http://example/a\x7f"));
        CHECK(harness.player.tick(true) == 0);
        CHECK(harness.stats->attempts.load() == 0);
        CHECK(harness.renderer.framesPresented() == 0);
    }

    {
        const auto dir = std::filesystem::temp_directory_path() /
                         ("amlogic-stream-player-" + std::to_string(static_cast<long long>(::getpid())));
        std::filesystem::remove_all(dir);
        Harness harness(dir.string(), 32, 16);
        CHECK(harness.player.init());
        CHECK(harness.streams.addStream("left", "http://example/left.ts"));
        CHECK(pump(harness.player, 1) == 1);
        CHECK(!harness.renderer.lastPpmPath().empty());
        CHECK(std::filesystem::exists(harness.renderer.lastPpmPath()));
        std::filesystem::remove_all(dir);
    }

    {
        // Command path used by the MQTT callback, with no broker socket.
        Harness harness({}, 32, 16);
        CHECK(harness.player.init());
        bool playing = false;
        const JsonObject fileUrl = parseFlatJsonObject(R"({"id":"left","url":"file:///tmp/x.ts"})");
        CHECK(fileUrl.valid);
        auto denied = executeCommand(harness.streams, playing, "add", fileUrl);
        CHECK(!denied.ok);
        CHECK(harness.player.tick(true) == 0);
        CHECK(harness.stats->attempts.load() == 0);
        CHECK(harness.streams.list().empty());

        const JsonObject httpUrl =
            parseFlatJsonObject(R"({"id":"left","url":"http://example/left.ts"})");
        CHECK(httpUrl.valid);
        auto added = executeCommand(harness.streams, playing, "add", httpUrl);
        CHECK(added.ok && added.message == "added");
        CHECK(harness.player.tick(false) == 0);
        CHECK(harness.stats->attempts.load() == 0);

        auto play = executeCommand(harness.streams, playing, "play", parseFlatJsonObject("{}"));
        CHECK(play.ok && playing);
        CHECK(pump(harness.player, 1) == 1);
        CHECK(same(at(harness.renderer, 8, 8), leftColor));

        auto missing = executeCommand(harness.streams, playing, "restart",
                                      parseFlatJsonObject(R"({"id":"nope"})"));
        CHECK(!missing.ok && missing.message == "stream not found");
        CHECK(harness.streams.list()[0].restartGeneration == 0);
        const int opened = harness.stats->opened.load();
        auto restart = executeCommand(harness.streams, playing, "restart",
                                      parseFlatJsonObject(R"({"id":"left"})"));
        CHECK(restart.ok && restart.message == "restart requested");
        CHECK(until([&] {
            return pump(harness.player, 1) == 1 && harness.stats->opened.load() == opened + 1;
        }));
        CHECK(harness.stats->opened.load() == opened + 1);
        CHECK(harness.streams.list()[0].restartGeneration == 1);

        auto stop = executeCommand(harness.streams, playing, "stop", parseFlatJsonObject("{}"));
        CHECK(stop.ok && !playing);
        const int presented = harness.renderer.framesPresented();
        CHECK(harness.player.tick(playing) == 0);
        CHECK(harness.renderer.framesPresented() == presented);
        CHECK(allZero(harness.renderer));
    }

    testUninterruptibleOpen();
    testRestartDoesNotStackUninterruptibleOpen();
    testNewIdChurnDoesNotStackUninterruptibleOpen();
    testWideFrameUsesRetryPath();
    testLifecycleRestartWaitsOnReaper();
    testLifecycleGenerationSkipsBackoff();
    testLifecycleFailedOpenAfterStopNoBackoff();
    testLifecycleMultipleRestartsCollapse();
    testLifecycleStopRetiresEveryDecoder();
    testQuiescingStallAndReaper();
    testDrmPrimeAndSelfPresentedRendererContract();
    testWorkerExceptionMarksFailedAndRetries();

    if (g_failed != 0) {
        std::cerr << g_failed << " check(s) failed\n";
        return 1;
    }
    std::cout << "stream player test passed\n";
    return 0;
}
