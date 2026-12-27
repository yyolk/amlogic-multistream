# Kodi plugin install

`kodi-addon/plugin.program.amlogic-multistream/` is a Kodi launcher add-on. It **requires GS-King X / CoreELEC** to run. Its **Launch** entry starts the bundled copy of `scripts/launch-coreelec.sh` as a transient systemd unit (`systemd-run --unit=amlogic-multistream-launch`). That is one remote click. It stops Kodi, and software MQTT mode has no display until DRM/KMS, so the player puts no picture on screen. The unit lets the script survive its own `systemctl stop kodi`, run the player, and start Kodi again. To return to Kodi early, run `systemctl stop amlogic-multistream-launch`.

**The add-on does not bundle or download the player AppImage/binary; it is only a thin `systemd-run` launcher, so you must install `PLAYER_BIN` separately** (see [The player binary is not included](kodi-addon.md#the-player-binary-is-not-included), tracking issue [#14](https://github.com/yyolk/amlogic-multistream/issues/14)).

```bash
./scripts/package-kodi-addon.sh   # dist/plugin.program.amlogic-multistream-<version>.zip

# CoreELEC 21 Amlogic-ng (default --target)
./scripts/install-kodi-addon.sh --host root@coreelec \
  --player amlogic-multistream-0.1.0-coreelec21-ng-armv7hf.AppImage

# CoreELEC 22 Amlogic-no
./scripts/install-kodi-addon.sh --host root@coreelec --target coreelec22-no-aarch64 \
  --player amlogic-multistream-0.1.0-coreelec22-no-aarch64.AppImage
```

Or install the zip from Kodi (Add-ons → Install from zip file) and copy the device AppImage to `/storage/amlogic-multistream` yourself. The add-on does not contain the player; **Player binary** (`PLAYER_BIN`) in the add-on settings points at it.

`install-kodi-addon.sh` checks the player against `--target` (default `coreelec21-ng-armv7hf`). For CoreELEC 21 it refuses anything that is not 32-bit ARM, which includes both host smoke AppImages. For CoreELEC 22 it refuses anything that is not aarch64. An AppImage must also carry the device marker for that target, so the Ubuntu aarch64 smoke AppImage is refused for CoreELEC 22 even though its architecture matches (reading the marker needs `unsquashfs`). With `--host`, the box's `/etc/os-release` architecture must match `--target` before anything is copied. `--allow-target-mismatch` (or the older `--allow-non-arm32`) overrides these checks. CI uploads the zip as the `plugin.program.amlogic-multistream` artifact. Install steps, settings, and the list of host-only checks are in [kodi-addon.md](kodi-addon.md). Loading the add-on in Kodi and the display handover have not been verified on a device.

The launch script itself is documented in [coreelec.md](coreelec.md). Device AppImages are in [appimage.md](appimage.md).
