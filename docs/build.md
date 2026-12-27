# Build and test

Host build, CTest, and Codespaces. Packaging is in [appimage.md](appimage.md). Running the player is in [running.md](running.md).

## Build dependencies

Debian/Ubuntu:

```bash
sudo apt-get install cmake g++ pkg-config \
  libavformat-dev libavcodec-dev libavutil-dev libswscale-dev \
  libmosquitto-dev libdrm-dev
```

The `ffmpeg` CLI is not linked into the player. It is used by `ffmpeg_decoder_tests` (CTest name `ffmpeg_decoder`), `stream_player_http_test` (CTest name `stream_player_http`), `stream_player_stall_test` (CTest name `stream_player_stall`), and `amlogic_amcodec_test` (CTest name `amlogic_amcodec`) when the FFmpeg libraries are present; by `present_smoke_test` (CTest name `present_smoke`) when the player dependencies are present; and by the manual `--url` check in [running.md](running.md) to synthesize a local media fixture. The player target also needs libmosquitto and libdrm. `--url` does not start MQTT. The default `--url` path presents through `SoftwareRenderer`. `--renderer drm` selects `DrmRenderer`, and the default build does not open DRM. `--decoder amlogic` and `--renderer amvideo` need `-DAMLOGIC_AMCODEC=ON`.

CI and `.devcontainer/` also install `ffmpeg`, `mosquitto`, `busybox-static`, and `squashfs-tools`. `.devcontainer/devcontainer.json` sets `AMS_REQUIRE_DECODER_TESTS=1`.

## Build

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

`layout_engine_tests`, `stream_manager_test`, `mqtt_smoke_test`, and `stream_player_test` do not need a broker. Layout, stream-table, and player-loop tests also do not need FFmpeg, libmosquitto, or libdrm. `mqtt_smoke_test` parses commands in-process and does not link libmosquitto. `stream_player_test` presents fake YUV frames through `SoftwareRenderer`.

`software_renderer_tests` does not need FFmpeg, libmosquitto, libdrm, or a GPU. It checks BT.601 conversion, a fake `Renderer` fed by a one-stream `LayoutEngine` rect, RGB checksums, letterboxing into one cell, and a PPM dump.

`ffmpeg_decoder_tests` is added when libavformat, libavcodec, libavutil, and libswscale are present. It does not need libmosquitto, libdrm, or a network. The test runs the `ffmpeg` CLI to write a tiny local MPEG-4 MP4 and, when libx264 is available, an HLS playlist, then opens each with `FfmpegDecoder` and checks `isHardware() == false` plus at least one YUV420P frame. With libx264 it also serves a two-variant master on `127.0.0.1` and fails if the last segment of the variant that was not selected is still requested. If the CLI is missing, the test exits 77 and ctest marks it skipped. If the dev libraries are missing, CMake skips that target and still builds the other tests. `AMS_REQUIRE_DECODER_TESTS=1` turns a skipped HLS section (no libx264) into a failure.

`stream_player_http_test` (CTest name `stream_player_http`) is added with the FFmpeg libraries. It serves one local MPEG-TS file on `127.0.0.1` (no broker) and checks that `StreamPlayer` plus `FfmpegDecoder` present at least one frame, that an unknown restart id does not reopen it, and that `stop` clears the viewport. `stream_player_stall_test` (CTest name `stream_player_stall`) checks that a blackhole or trickle URL, and a live HLS edge when libx264 is available, does not freeze a healthy neighbor and that closing those decoders returns within 2s.

When the FFmpeg libraries are present, CMake also adds `amlogic_amcodec_test` (CTest name `amlogic_amcodec`). That binary is compiled with `AMLOGIC_AMCODEC=1` so host CI can exercise `AmlogicAmcodecDecoder` and `AmvideoRenderer` while the player binary keeps `AMLOGIC_AMCODEC=OFF`. `amvideo_renderer_test` (CTest name `amvideo_renderer`) is always registered and does not need FFmpeg.

The `amlogic-multistream` player target is configured only when libavformat, libavcodec, libavutil, libswscale, libmosquitto, and libdrm are all present. `present_smoke_test` is registered with that target. It decodes a local fixture through `--url --render-dir` and checks that `--renderer drm` fails without a GS-King X, and that `--decoder amlogic` and `--renderer amvideo` fail closed when the player was built without `AMLOGIC_AMCODEC`. `-DAMLOGIC_DRM_KMS=ON` and `-DAMLOGIC_AMCODEC=ON` are off in CI.

Pass `-DCMAKE_CXX_COMPILER=g++` when `c++` on the PATH is not g++.

## Tests

`layout_engine_tests` is the layout unit-test binary. CTest registers it as `layout_engine`. The same `ctest` run also executes `stream_manager_test`, `mqtt_smoke_test`, `software_renderer_tests` (CTest name `software_renderer`), `stream_player_test`, `amvideo_renderer_test` (CTest name `amvideo_renderer`), `scripts/test-ctest-require.sh` (CTest name `ctest_require`; the CI guard that rejects a run where `ffmpeg_decoder`, `present_smoke`, `stream_player_http`, `mqtt_exit_test`, or `mqtt_reconnect` was omitted or skipped), `scripts/test-launch-coreelec.sh` (CTest name `launch_coreelec`; a stand-in for the CoreELEC launch script: bash, dash, and busybox ash when busybox is installed), and `tests/kodi_addon_test.py` (CTest name `kodi_addon`; the Kodi add-on against stub Kodi modules, when `python3` is found). When the FFmpeg libraries are present it also runs `ffmpeg_decoder_tests` (CTest name `ffmpeg_decoder`), `stream_player_http`, `stream_player_stall`, and `amlogic_amcodec_test` (CTest name `amlogic_amcodec`), and when the player dependencies are present it runs `present_smoke_test` (CTest name `present_smoke`), `mqtt_reconnect`, and `mqtt_exit_test`.

```bash
cmake -S . -B build -DCMAKE_CXX_COMPILER=g++
cmake --build build
ctest --test-dir build --output-on-failure
```

`./scripts/run-tests.sh` is those three steps. It fails if `layout_engine_tests` is missing from the CTest list, or if any test fails. GitHub Actions sets `AMS_REQUIRE_DECODER_TESTS=1` and runs the script on both the x86_64 and aarch64 runners before packaging. With that variable, the script also fails when `ffmpeg_decoder`, `present_smoke`, `stream_player_http`, `mqtt_exit_test`, or `mqtt_reconnect` is absent from the CTest list or finishes as skipped. Those runners install the dev packages and the `ffmpeg` CLI, then execute the tests natively. A machine without those packages can leave the variable unset and still run whatever CMake registered.

## Codespaces

`.devcontainer/` is an Ubuntu container with g++, CMake, pkg-config, the FFmpeg development libraries, the `ffmpeg` CLI, libmosquitto, libdrm, `mosquitto`, `busybox-static`, and `squashfs-tools`. A codespace is the host smoke environment (usually x86_64). `AMS_REQUIRE_DECODER_TESTS=1` is set in the container environment.

1. On GitHub, choose **Code → Codespaces → Create codespace** on `main` or on a pull request.
2. After the container is created, `postCreateCommand` runs `scripts/run-tests.sh`. The creation log includes the CTest result, and `build/` is ready.
3. Run the tests again with:

```bash
ctest --test-dir build --output-on-failure
```

Rebuild after source changes with `cmake --build build`. The CMake Tools extension uses this `build/` directory, so its test runner calls the same CTest list.

`./scripts/build-appimage.sh` in the codespace packages the codespace's own architecture. `scripts/launch-coreelec.sh` **requires GS-King X / CoreELEC** and is unused here.
