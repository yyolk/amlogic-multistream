# amlogic-multistream

Multi-stream HLS viewer for Amlogic S922X (GS-King X / CoreELEC).

The player lays concurrent HLS streams out on a grid, accepts MQTT commands for Home Assistant, and is packaged as an AppImage. On the box the intended launch is RetroArch-style: stop Kodi, run the app, then restart Kodi.

## Product floor

The minimum product floor is at least **2×2 (4 concurrent hardware-accelerated streams)** on GS-King X / CoreELEC 22. Prefer tile-sized HLS **480/720**; allow **1080p** when Mpx/s and `codec_mm` admit. The UI may still target up to **9** on CE22; 9 is aspirational, not the floor. CE21 stays limited (instance cap 2). Goals, the full floor wording, and the milestone plan are in [docs/overview.md](docs/overview.md).

## Status

Grid layout selection is implemented and unit-tested. Without `--url`, the process connects to an MQTT broker, keeps an in-memory stream table, and while `start` / `play` is set decodes each visible `http://` or `https://` stream. The default decoder is `FfmpegDecoder` on the CPU (`isHardware()` false). The default presenter is `SoftwareRenderer`: it letterboxes frames into layout cells and does not open `/dev/dri`.

A stage-1 Amlogic path exists behind CMake option `AMLOGIC_AMCODEC` (default OFF): `AmlogicAmcodecDecoder` and `AmvideoRenderer`. `--url` accepts `--decoder software|amlogic` and `--renderer software|drm|amvideo`. MQTT accepts `--decoder software|amlogic` and `--renderer software|amvideo`. `--decoder amlogic` and `--renderer amvideo` need `-DAMLOGIC_AMCODEC=ON` on both paths. `DrmRenderer` stays behind `AMLOGIC_DRM_KMS` (default OFF). Device AppImages and the default build keep both options off. The Amlogic path **requires GS-King X / CoreELEC** and has not been verified on a device. Software mode does not drive HDMI, so a CoreELEC launch currently stops Kodi and shows no player picture until a display backend exists. Decode, layout, and render detail is in [docs/architecture.md](docs/architecture.md).

## Build and try

Debian/Ubuntu packages, CMake, CTest, and Codespaces are in [docs/build.md](docs/build.md). A short host build:

```bash
sudo apt-get install cmake g++ pkg-config ffmpeg \
  libavformat-dev libavcodec-dev libavutil-dev libswscale-dev \
  libmosquitto-dev libdrm-dev

cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

`--url` demuxes and, by default, software-decodes one input, presents each frame with `SoftwareRenderer`, and exits. It does not start MQTT and does not open `/dev/dri`. The fixture command below needs the `ffmpeg` CLI. A generated local playlist:

```bash
mkdir -p /tmp/hls-poc
ffmpeg -y -f lavfi -i testsrc=size=320x240:rate=10:duration=2 \
  -c:v libx264 -pix_fmt yuv420p -hls_time 1 -hls_list_size 0 \
  /tmp/hls-poc/index.m3u8

./build/amlogic-multistream --url /tmp/hls-poc/index.m3u8 --frames 5 \
  --render-dir /tmp/hls-poc/frames
```

Expect exit status 0, `isHardware=0`, and `Presenter software`. The full manual check, MQTT process behavior, and flags are in [docs/running.md](docs/running.md).

## Documentation

The docs are published at [yyolk.github.io/amlogic-multistream](https://yyolk.github.io/amlogic-multistream/).

| Topic | Page |
| --- | --- |
| Goals and milestones | [docs/overview.md](docs/overview.md) |
| Decode, layout, and render | [docs/architecture.md](docs/architecture.md) |
| Build, tests, Codespaces | [docs/build.md](docs/build.md) |
| Run and check the player | [docs/running.md](docs/running.md) |
| MQTT commands | [docs/mqtt.md](docs/mqtt.md) |
| AppImage packaging | [docs/appimage.md](docs/appimage.md) |
| Launch on CoreELEC | [docs/coreelec.md](docs/coreelec.md) |
| Kodi add-on | [docs/kodi-addon.md](docs/kodi-addon.md) |
| Docs index | [docs/README.md](docs/README.md) |

`docs/research/` holds Amlogic hardware-decode research notes.

## License

This project is licensed under the [MIT License](LICENSE).
