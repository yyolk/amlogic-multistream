# Decode, layout, and render

How the current player chooses a grid, decodes streams, and presents frames. MQTT command control is in [mqtt.md](mqtt.md). The one-shot `--url` check is in [running.md](running.md).

## Status

Grid layout selection is implemented and unit-tested. MQTT command control keeps an in-memory stream table and, while `start` / `play` is set, decodes each visible `http://` or `https://` stream and presents it. The default decoder is `FfmpegDecoder`: it opens HLS, HTTP, or (on the `--url` path only) a file URL with libavformat/libavcodec, decodes on the CPU, and pulls 8-bit YUV420P frames through `DecoderBackend::readFrame`. `isHardware()` is false for this backend. An HLS master keeps the first video stream that is not an attached picture (`firstVideoStreamIndex`), in playlist or PMT order, not the highest bitrate, and sets `AVDISCARD_ALL` on the others so later segments of the remaining variants are not downloaded.

`--url` presents each decoded frame through the `Renderer` interface. The default implementation is `SoftwareRenderer`: it letterboxes one YUV420P frame into the `1x1` cell from `LayoutEngine`, keeps an RGB buffer, and can write PPM files with `--render-dir`. It does not open `/dev/dri`. The default MQTT path uses the same renderer for every cell in the grid. Plane pointers stay owned by the decoder until the next `readFrame()` or `close()`; the renderer copies them during `present()`. PPM dumps on the MQTT path are off unless `--render-dir` is set.

`DrmRenderer` is the DRM/KMS hook and **requires GS-King X / CoreELEC**. The default build does not open `/dev/dri`. `-DAMLOGIC_DRM_KMS=ON` compiles an open of `/dev/dri/card0` plus a resource query; atomic plane commit is not implemented, and `present()` does not scan out. Amlogic hwaccel stays a no-op in `prepareAmlogicHwaccel` (`src/ffmpeg_decoder.cpp`), also marked **requires GS-King X / CoreELEC**. It must not grow inside `FfmpegDecoder`; a hardware decoder is its own `DecoderBackend`.

## Stage-1 Amlogic path

`-DAMLOGIC_AMCODEC=ON` compiles `AmlogicAmcodecDecoder` and `AmvideoRenderer` into the player. The option defaults OFF, same as `AMLOGIC_DRM_KMS`. Both **require GS-King X / CoreELEC**. Device AppImages and the default build keep `AMLOGIC_AMCODEC=OFF` and `AMLOGIC_DRM_KMS=OFF`. The path has not been verified on a device.

`AmlogicAmcodecDecoder` reports `isHardware()` true and `outputFormat()` `SelfPresented`. Stage-1 supports one hardware stream, and H.264 or HEVC. `AmvideoRenderer` accepts `SelfPresented` frames and positions the video plane through `/sys/class/video/axis`. It does not open `/dev/dri`. `StreamPlayer` closes a decoder whose `outputFormat()` the current renderer does not accept: `SoftwareRenderer` accepts YUV420P, and `AmvideoRenderer` accepts `SelfPresented`.

`--url` accepts `--decoder software|amlogic` and `--renderer software|drm|amvideo`. MQTT accepts `--decoder software|amlogic` and `--renderer software|amvideo`. `--decoder amlogic` and `--renderer amvideo` need `-DAMLOGIC_AMCODEC=ON` on both paths. `--renderer drm` is only valid with `--url`. Without `AMLOGIC_AMCODEC`, `--decoder amlogic` and `--renderer amvideo` fail closed.

## Layouts

`LayoutEngine::suggestLayout(streamCount)` picks an equal-cell grid:

- 1 stream → `1x1` (a count below 1 also suggests `1x1`, and `compute` places no tiles)
- 2 → `1x2` side by side
- 3–4 → `2x2` (3 streams leave the bottom-right cell empty)
- 5–6 → `2x3` (5 streams leave the last cell empty)
- 7–9 → `3x3` (unused cells stay empty)
- above 9 → `3x3`, clamped; at most 9 tiles are placed

`LayoutEngine::compute(width, height, streamCount, layoutOverride)` returns one integer rectangle per stream, row-major (left to right, top to bottom). Leave `layoutOverride` empty to use the suggestion, or pass a name such as `"2x3"` to force a grid. Any `"RxC"` with rows and columns in 1..3 is accepted, including rotations the suggestion does not emit (`"2x1"`, `"3x2"`, …).

Tiles meet edge to edge and do not overlap. The full grid covers the viewport exactly; when a side does not divide evenly, neighboring cells differ by at most one pixel. Streams that do not fill the grid keep that cell size — empty cells stay empty and are not stretched over. Fitting a frame's aspect ratio inside a cell is left to the renderer.
