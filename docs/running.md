# Running the player

Two host paths: a one-shot `--url` decode, and MQTT command control. Build first with [build.md](build.md). Command topics, JSON fields, and `mosquitto_pub` examples are in [mqtt.md](mqtt.md). Device launch is in [coreelec.md](coreelec.md).

## MQTT

Without `--url`, the process connects to a broker and, on the default software path, software-decodes added streams until SIGINT, SIGTERM, or SIGHUP. If the broker is unreachable it retries with backoff from 1s to 30s instead of exiting. An authentication refusal ("not authorised" or "bad user name or password") exits non-zero after three attempts so the launch script can start Kodi. Software mode does not drive HDMI: **Launch** in the Kodi add-on `plugin.program.amlogic-multistream` stops Kodi and shows no player picture until a DRM/KMS backend exists.

Broker I/O runs on a background thread. Each stream is decoded on its own thread, and the main thread presents already-decoded frames, so one stalled read does not freeze the wall or the signal wait. `remove`, `stop`, `restart`, and shutdown abort a decoder and do not join it while `open` or `read` is still running.

On SIGINT, SIGTERM, or SIGHUP the process publishes offline status before that wait and stops applying commands, so a `list` during the wait cannot republish it as online. If a worker is still blocked after 2s it stops waiting. It sends DISCONNECT (capped at 500ms) only when that publish was queued on a live broker, so the broker does not replace the retained stream table with the empty startup will, and then it flushes and exits without joining the MQTT network thread. That keeps the exit inside the launch script's poll when the broker is down, drops during the wait, or silently drops packets. The first broker lookup also runs on a helper, so a hostname whose nameserver never answers does not hold SIGTERM either: if the signal arrives before the MQTT loop starts, the process flushes and exits without joining that helper. Authentication give-up uses the same 2s bound and still exits non-zero.

`start` / `play` opens a decoder per visible `http://` or `https://` stream and presents into the selected renderer cells. The default decoder is `FfmpegDecoder` and the default presenter is `SoftwareRenderer`. When the player is built with `-DAMLOGIC_AMCODEC=ON`, MQTT also accepts `--decoder amlogic` and `--renderer amvideo`. MQTT use of `--decoder` or `--renderer` needs at least one MQTT flag (`--mqtt-host`, `--mqtt-port`, `--mqtt-prefix`, `--mqtt-user`, `--mqtt-pass`, `--mqtt-client-id`, or `--viewport`). Without `--url` and without one of those flags, `--decoder` or `--renderer` selects decode mode and the process exits 2 with `renderer/decoder flags require --url`. `--renderer drm` is not valid on this path. `stop` retires those decoders and clears the viewport. `restart` with an id reopens that decoder; an unknown id fails and does not restart the others. `add` accepts at most 9 streams. A further add fails and does not publish status. `layout` accepts `auto` or `<rows>x<cols>` with each side in 1..3 and a lowercase `x`. `banana`, `4`, and `2X2` fail the command, leave the previous grid stored, and do not clear the wall.

Defaults are `localhost:1883`, topic prefix `amlogic-multistream`, and a `1280x720` viewport (`MQTT_HOST`, `MQTT_PORT`, `MQTT_TOPIC_PREFIX`, `--viewport`, `--render-dir`). PPM output is off unless `--render-dir` is set.

The default build does not open DRM/KMS devices or Amlogic decoders. `scripts/launch-coreelec.sh` **requires GS-King X / CoreELEC**. It stops Kodi, runs the player, and starts Kodi again. Details are in [coreelec.md](coreelec.md). SIGHUP, SIGTERM, and EXIT stop the player and start Kodi if the SSH session drops or the script is killed. A type-2 AppImage is unpacked once and `AppRun` is what the trap signals, so the AppImage runtime cannot keep the player alive. Ctrl+C before the player starts also starts Kodi, including under dash and busybox ash. After the player is running, Ctrl+C belongs to the player.

## Manual player check

`--url` demuxes and, by default, software-decodes one input, presents each frame with `SoftwareRenderer`, prints a line per frame, and exits. It does not start MQTT and does not open `/dev/dri`. A generated local playlist needs no network. A live HLS URL does. `--render-dir DIR` also writes `frame-NNNNNN.ppm` (P6 RGB of the viewport). `--decoder software|amlogic` and `--renderer software|drm|amvideo` select the backend. `--decoder amlogic` and `--renderer amvideo` **require GS-King X / CoreELEC** and a build with `-DAMLOGIC_AMCODEC=ON`.

```bash
mkdir -p /tmp/hls-poc
ffmpeg -y -f lavfi -i testsrc=size=320x240:rate=10:duration=2 \
  -c:v libx264 -pix_fmt yuv420p -hls_time 1 -hls_list_size 0 \
  /tmp/hls-poc/index.m3u8

./build/amlogic-multistream --url /tmp/hls-poc/index.m3u8 --frames 5 \
  --render-dir /tmp/hls-poc/frames
```

Expect exit status 0, `isHardware=0`, `Presenter software`, lines like `frame 0 320x240 fmt=yuv420p`, and `presented 0 ... rgbsum=`. With `--render-dir`, also expect `/tmp/hls-poc/frames/frame-000000.ppm`. Exit status 1 means open, decode, or present failed. Exit status 2 means bad arguments (`--help` with `--url` prints decode usage and exits 0; `--help` alone prints MQTT usage).

`--renderer drm` selects `DrmRenderer`. It **requires GS-King X / CoreELEC**. Without `-DAMLOGIC_DRM_KMS=ON` the process exits 1 and does not open `/dev/dri`.

Public HLS (network required), for example:

```bash
./build/amlogic-multistream --url https://test-streams.mux.dev/x36xhzz/x36xhzz.m3u8 --frames 5
```

Network opens use a 15s socket read timeout (`rw_timeout`). On the MQTT wall each stream decodes on its own thread, and `abort()` unblocks a stuck open or read on stop and shutdown. CI that cannot reach that host should use the local fixture or `ffmpeg_decoder_tests` instead.
