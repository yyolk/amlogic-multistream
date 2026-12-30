# Documentation

Start with the [project README](https://github.com/yyolk/amlogic-multistream/blob/main/README.md), then open the topic that matches the job.

These pages are published at [yyolk.github.io/amlogic-multistream](https://yyolk.github.io/amlogic-multistream/). To preview the site locally:

```bash
pip install -r docs/requirements.txt
mkdocs serve
```

| Page | What it covers |
| --- | --- |
| [overview.md](overview.md) | Goals, product floor, and milestone plan |
| [architecture.md](architecture.md) | Current decode, layout, and render behavior |
| [build.md](build.md) | Host build, tests, and Codespaces |
| [running.md](running.md) | Manual `--url` check and MQTT process behavior |
| [mqtt.md](mqtt.md) | MQTT topics, JSON commands, and `mosquitto_pub` examples |
| [appimage.md](appimage.md) | Host smoke AppImages and CoreELEC device AppImages |
| [coreelec.md](coreelec.md) | `scripts/launch-coreelec.sh` on GS-King X / CoreELEC |
| [kodi-addon.md](kodi-addon.md) | Kodi add-on install, settings, and host-only checks |

`docs/research/` holds Amlogic hardware-decode research notes. Those files are research, not user or developer docs.
