# Build and test

Host build, CTest, and Codespaces. Packaging is in [appimage.md](appimage.md). Running the player is in [running.md](running.md).

## Build dependencies

Debian/Ubuntu:

```bash
sudo apt-get install cmake g++ pkg-config \
  libavformat-dev libavcodec-dev libavutil-dev libswscale-dev \
  libmosquitto-dev libdrm-dev
```

The `ffmpeg` CLI is not linked into the player. It is used by `ffmpeg_decoder_tests`, `stream_player_http`, `present_smoke_test`, and by the manual `--url` check in [running.md](running.md) to synthesize a local media fixture. The player target also needs libmosquitto and libdrm. `--url` does not start MQTT. It presents through `SoftwareRenderer` unless `--renderer drm` is set, and the default build does not open DRM.

## Build

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

`layout_engine_tests`, `stream_manager_test`, `mqtt_smoke_test`, and `stream_player_test` do not need a broker. Layout, stream-table, and player-loop tests also do not need FFmpeg, libmosquitto, or libdrm. `mqtt_smoke_test` parses commands in-process and does not link libmosquitto. `stream_player_test` presents fake YUV frames through `SoftwareRenderer`.

`software_renderer_tests` does not need FFmpeg, libmosquitto, libdrm, or a GPU. It checks BT.601 conversion, a fake `Renderer` fed by a one-stream `LayoutEngine` rect, RGB checksums, letterboxing into one cell, and a PPM dump.

`ffmpeg_decoder_tests` is added when libavformat, libavcodec, libavutil, and libswscale are present. It does not need libmosquitto, libdrm, or a network. The test runs the `ffmpeg` CLI to write a tiny local MPEG-4 MP4 and, when libx264 is available, an HLS playlist, then opens each with `FfmpegDecoder` and checks `isHardware() == false` plus at least one YUV420P frame. With libx264 it also serves a two-variant master on `127.0.0.1` and fails if the last segment of the variant that was not selected is still requested. If the CLI is missing, the test exits 77 and ctest marks it skipped. If the dev libraries are missing, CMake skips that target and still builds the other tests. `AMS_REQUIRE_DECODER_TESTS=1` turns a skipped HLS section (no libx264) into a failure.

`stream_player_http` is added with the FFmpeg libraries. It serves one local MPEG-TS file on `127.0.0.1` (no broker) and checks that `StreamPlayer` plus `FfmpegDecoder` present at least one frame, that an unknown restart id does not reopen it, and that `stop` clears the viewport. `stream_player_stall` checks that a blackhole or trickle URL, and a live HLS edge when libx264 is available, does not freeze a healthy neighbor and that closing those decoders returns within 2s.

The `amlogic-multistream` player target is configured only when libavformat, libavcodec, libavutil, libswscale, libmosquitto, and libdrm are all present. `present_smoke_test` is registered with that target. It decodes a local fixture through `--url --render-dir` and checks that `--renderer drm` fails without a GS-King X. `-DAMLOGIC_DRM_KMS=ON` is off in CI.

Pass `-DCMAKE_CXX_COMPILER=g++` when `c++` on the PATH is not g++.

The manual `--url` check that synthesizes the local HLS fixture is in [running.md](running.md).

## Tests

`layout_engine_tests` is the layout unit-test binary. CTest registers it as `layout_engine`. The same `ctest` run also executes `stream_manager_test`, `mqtt_smoke_test`, `software_renderer_tests`, `stream_player_test`, `scripts/test-ctest-require.sh` (the CI guard that rejects a run where `ffmpeg_decoder`, `present_smoke`, or `stream_player_http` was omitted or skipped), `scripts/test-launch-coreelec.sh` (a stand-in for the CoreELEC launch script: bash, dash, and busybox ash when busybox is installed), and `tests/kodi_addon_test.py` (the Kodi add-on against stub Kodi modules, when `python3` is found). When the FFmpeg libraries are present it also runs `ffmpeg_decoder_tests`, `stream_player_http`, and `stream_player_stall`, and when the player dependencies are present it runs `present_smoke_test`, `mqtt_reconnect`, and `mqtt_exit_test`.

```bash
cmake -S . -B build -DCMAKE_CXX_COMPILER=g++
cmake --build build
ctest --test-dir build --output-on-failure
```

`./scripts/run-tests.sh` is those three steps. It fails if `layout_engine_tests` is missing from the CTest list, or if any test fails. GitHub Actions sets `AMS_REQUIRE_DECODER_TESTS=1` and runs the script on both the x86_64 and aarch64 runners before packaging. With that variable, the script also fails when `ffmpeg_decoder`, `present_smoke`, or `stream_player_http` is absent from the CTest list or finishes as skipped. Those runners install the dev packages and the `ffmpeg` CLI, then execute the tests natively. A machine without those packages can leave the variable unset and still run whatever CMake registered.

## Codespaces

`.devcontainer/` is an Ubuntu container with g++, CMake, pkg-config, the FFmpeg development libraries, the `ffmpeg` CLI, libmosquitto, and libdrm. A codespace is the host smoke environment (usually x86_64).

1. On GitHub, choose **Code → Codespaces → Create codespace** on `main` or on a pull request.
2. After the container is created, `postCreateCommand` runs `scripts/run-tests.sh`. The creation log includes the CTest result, and `build/` is ready.
3. Run the tests again with:

```bash
ctest --test-dir build --output-on-failure
```

Rebuild after source changes with `cmake --build build`. The CMake Tools extension uses this `build/` directory, so its test runner calls the same CTest list.

`./scripts/build-appimage.sh` in the codespace packages the codespace's own architecture. `scripts/launch-coreelec.sh` **requires GS-King X / CoreELEC** and is unused here.
