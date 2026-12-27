# AppImage packaging

There are two kinds of AppImage. The **host smoke** AppImages run on a normal x86_64 or aarch64 Linux machine and bundle Ubuntu's FFmpeg. The **device** AppImages are cross-built against a CoreELEC sysroot for the GS-King X. Only a device AppImage runs on the box.

| Artifact | Built by | Runs on |
| --- | --- | --- |
| `amlogic-multistream-appimage-x86_64` | `ci.yml`, `ubuntu-24.04` | x86_64 host and Codespaces (smoke build) |
| `amlogic-multistream-appimage-aarch64` | `ci.yml`, `ubuntu-24.04-arm` | aarch64 Ubuntu-like host (smoke build). **Not** a CoreELEC binary |
| `amlogic-multistream-appimage-coreelec21-ng-armv7hf` | `coreelec-appimage.yml` | GS-King X on **CoreELEC 21 Amlogic-ng** (32-bit ARM) |
| `amlogic-multistream-appimage-coreelec22-no-aarch64` | `coreelec-appimage.yml` | GS-King X on **CoreELEC 22 Amlogic-no** (64-bit ARM) |

Both workflows run on pull requests and on pushes to `main`. A push to any other branch is built when its pull request is opened. Download an artifact from the workflow run's Artifacts list. GitHub wraps it in a zip, so unzip it once to get the `.AppImage`.

Host build packages are listed in [build.md](build.md). Installing a device AppImage with the Kodi add-on is in [kodi-addon.md](kodi-addon.md).

## Host smoke AppImages

`ci.yml` is a two-runner matrix. Each runner installs the dev-container packages, runs `scripts/run-tests.sh`, then runs `scripts/build-appimage.sh`. linuxdeploy bundles the shared libraries it finds. The build is not statically linked. The file inside each artifact is `amlogic-multistream-<version>-<arch>.AppImage`, where `<arch>` is the runner architecture.

On your own machine the same script follows `uname -m`:

```bash
./scripts/build-appimage.sh
```

That needs the [build packages](build.md#build-dependencies) plus `curl`, `patchelf`, `binutils`, and `file`. `scripts/build-appimage.sh` also requires passwordless `sudo` (`sudo -n true`) for the minimal-chroot `--help` smoke test. An x86_64 host produces the smoke image. An aarch64 host produces another aarch64 smoke image. Neither is a GS-King X binary: the aarch64 one is linked against Ubuntu's FFmpeg (`libavcodec.so.60` plus the X11 stack below), which CoreELEC 22 does not ship.

Ubuntu's FFmpeg is linked with libX11, VAAPI, VDPAU, and OpenCL. linuxdeploy's excludelist would omit `libX11.so.6` and the libraries behind it (`libxcb`, fontconfig, freetype, harfbuzz, and the rest of that closure), so `--help` fails on a machine that does not have them. `scripts/build-appimage.sh` copies those libraries into the AppDir. The script then runs `--help` in a chroot that only offers glibc, libstdc++, libgcc_s, zlib, and libdrm.

## Device AppImages (GS-King X on CoreELEC)

The GS-King X (S922X, device tree `g12b_s922x_beelink_gs_king_x`) is supported by two CoreELEC lines with different userspaces. Each CoreELEC image only has the dynamic loader and libraries for its own userspace, so an aarch64 binary does not run on CoreELEC 21 and a 32-bit ARM binary does not run on CoreELEC 22. Pick the artifact for the line the box runs. `/etc/os-release` on the box says which: `COREELEC_ARCH="Amlogic-ng.arm"` on CoreELEC 21, `DISTRO_ARCH="Amlogic-no.aarch64"` on CoreELEC 22.

| Target | CoreELEC line | Userspace | Sysroot (official update archive) | Links CoreELEC's |
| --- | --- | --- | --- | --- |
| `coreelec21-ng-armv7hf` | CoreELEC 21 (Omega) Amlogic-ng | 32-bit ARM, armv7 hard-float | `CoreELEC-Amlogic-ng.arm-21.3-Omega.tar` | glibc 2.38, FFmpeg 6.0.1 (`libavcodec.so.60`), libdrm, libstdc++ |
| `coreelec22-no-aarch64` | CoreELEC 22 (Piers) Amlogic-no | 64-bit ARM | `CoreELEC-Amlogic-no.aarch64-22.0-Piers_rc1.tar` (pre-release) | glibc 2.44, FFmpeg 9.0.2 (`libavcodec.so.63`), libdrm, libstdc++ |

The file inside each artifact is `amlogic-multistream-<version>-<target>.AppImage`.

How a device AppImage is built (`scripts/build-coreelec-appimage.sh TARGET`, on an x86_64 host):

1. `scripts/fetch-coreelec-sysroot.sh TARGET` downloads the pinned CoreELEC update archive from [github.com/CoreELEC/CoreELEC/releases](https://github.com/CoreELEC/CoreELEC/releases), checks its sha256, and unpacks the shared libraries in `/usr/lib` plus `/etc/os-release` from its `target/SYSTEM` squashfs into `.cache/coreelec/TARGET/sysroot` (79 MB for CoreELEC 21, 120 MB for CoreELEC 22). No root is needed. The archive is deleted afterwards unless `--keep-archive` is given. `--check` only reports whether the sysroot is there and exits 1 with the fetch command when it is not.
2. The CoreELEC image has no headers, so FFmpeg's headers are generated from the upstream release that matches the image (`make install-headers`; nothing is compiled), and libdrm's headers come from libdrm 2.4.124. The script fails if the FFmpeg header major versions differ from the image's sonames.
3. CoreELEC does not ship libmosquitto. libmosquitto 2.0.22 is cross-built as a client library without TLS (the player does not use TLS).
4. The player is cross-compiled with Ubuntu's `g++-arm-linux-gnueabihf` or `g++-aarch64-linux-gnu` and linked against CoreELEC's own `libavformat`, `libavcodec`, `libavutil`, `libswscale`, and `libdrm`. glibc and libstdc++ symbols are linked through the cross toolchain (GCC 13, glibc 2.39) and then checked against CoreELEC's glibc and libstdc++, which are what load on the box. Only `libmosquitto.so.1` is bundled. Nothing from Ubuntu's FFmpeg, X11, VAAPI, VDPAU, or OpenCL stack is linked.
5. appimagetool packs the AppDir with the pinned armhf or aarch64 type-2 runtime. `usr/share/amlogic-multistream/coreelec-target` inside the AppImage records the target and CoreELEC release; `install-kodi-addon.sh` reads it.
6. `scripts/verify-coreelec-appimage.sh TARGET APPIMAGE` checks the result against the sysroot (below).

Every download (CoreELEC archive, FFmpeg, libdrm, libmosquitto, appimagetool, runtime) is pinned by version and sha256 in `scripts/coreelec-targets.sh`. Moving to another CoreELEC release means changing its archive digest there, and the FFmpeg version too if the image's `libavcodec` soname changed. CoreELEC 22 is pinned to `22.0-Piers_rc1` because no final 22.0 exists yet. A device AppImage relies on the box having the same FFmpeg sonames as the sysroot it was built against. A CoreELEC update that bumps FFmpeg's major version needs a rebuild.

Locally (x86_64 Ubuntu 24.04):

```bash
sudo apt-get install cmake make pkg-config curl xz-utils patchelf file squashfs-tools \
  qemu-user-static ffmpeg mosquitto \
  g++-arm-linux-gnueabihf g++-aarch64-linux-gnu
./scripts/build-coreelec-appimage.sh coreelec21-ng-armv7hf   # dist/coreelec21-ng-armv7hf/*.AppImage
./scripts/build-coreelec-appimage.sh coreelec22-no-aarch64   # dist/coreelec22-no-aarch64/*.AppImage
```

`--no-fetch` fails instead of downloading when the sysroot is missing. `COREELEC_CACHE` moves `.cache/coreelec`.

What CI checks for each device AppImage, under qemu-user with the CoreELEC sysroot as the library root, so the dynamic loader, glibc, libstdc++, and FFmpeg are CoreELEC's own files:

- The runtime and every ELF inside are the target architecture (`file` reports `ELF 32-bit LSB ... ARM, EABI5` or `ELF 64-bit LSB ... ARM aarch64`). The player's program interpreter is CoreELEC's (`/lib/ld-linux-armhf.so.3` or `/lib/ld-linux-aarch64.so.1`).
- Every `NEEDED` library is either bundled (`libmosquitto.so.1`) or present in the CoreELEC image. None is X11, VAAPI, VDPAU, OpenCL, or desktop GL.
- Every versioned symbol the player and libmosquitto use is defined by the CoreELEC library that provides it. Both builds need at most `GLIBC_2.38`.
- `--appimage-extract` through the bundled runtime, as `scripts/launch-coreelec.sh` does on the box.
- `AppRun --help`, `AppRun --url` software-decoding a local H.264 HLS fixture through CoreELEC's FFmpeg, and an MQTT connect, subscribe, and SIGTERM shutdown against a local mosquitto through the bundled libmosquitto.
- `install-kodi-addon.sh --target TARGET` accepts the artifact.

**Still requires a GS-King X / CoreELEC.** None of these has been run on a box yet:

- The AppImage runtime under the CoreELEC kernel, `launch-coreelec.sh` with that runtime, and the Kodi stop/start handover.
- Software decode speed on the S922X CPU, and MQTT against a real broker.
- DRM/KMS output and Amlogic hardware decode. The stage-1 `AmlogicAmcodecDecoder` / `AmvideoRenderer` path exists behind `-DAMLOGIC_AMCODEC=ON`, and `DrmRenderer` exists behind `-DAMLOGIC_DRM_KMS=ON`. Device AppImages are built with the default `AMLOGIC_AMCODEC=OFF` and `AMLOGIC_DRM_KMS=OFF`, do not open `/dev/dri` or Amlogic decoders, and decode on the CPU (`isHardware=0`), exactly like the default host build. Neither DRM/KMS output nor the stage-1 Amlogic path has been verified on a GS-King X.
