# esp32-lafvin-chatbot

A LAFVIN ESP32-S3 AI chatbot board running [xiaozhi-esp32][xiaozhi], with local
modifications: Home Assistant MQTT integration, a Grove Vision AI V2 sensor on
the codec I2C bus, and a corrected GPIO map for OPI-PSRAM boards.

> **The working branch is `src`, not `main`.** That is this repository's default
> branch and where all history lives.

## What this repository actually is

It is a copy of LAFVINTECH's distribution of [xiaozhi-esp32][xiaozhi] — the
vendor tree, its history, and its authors are preserved in the log — with a
small number of commits on top. Upstream's MIT `LICENSE` and READMEs are in
`xiaozhi-esp32-main/`.

Because it was cloned and pushed rather than forked, GitHub does not display the
upstream link. Credit for effectively all of the code here belongs to the
[xiaozhi-esp32][xiaozhi] project and to [LAFVINTECH][lafvin].

Local changes live almost entirely in one directory:

```
xiaozhi-esp32-main/main/boards/lafvin-aichatbot/
├── config.h                GPIO map for this board
├── config.json             build target + sdkconfig overrides
└── lafvin-aichatbot.cc     board bring-up, MQTT, Grove Vision
```

`Xiaozhi.bin` at the repository root is a vendor-supplied prebuilt firmware
image (~16 MB), useful for restoring the board to stock.

## Status

The board now completes bring-up. It previously bootlooped; see
[HARDWARE.md](HARDWARE.md) for the cause and the fix.

| Subsystem            | State                                                   |
| -------------------- | ------------------------------------------------------- |
| ST7789 display (SPI) | working                                                 |
| ES8311 / ES7210 audio| working                                                 |
| Boot button          | working                                                 |
| Wi-Fi + xiaozhi      | working                                                 |
| MQTT → Home Assistant| working, opt-in — disabled unless a broker is configured |
| Grove Vision AI V2   | bus scan + raw read; frame protocol not yet decoded      |
| Camera               | disabled — unresolved pin conflict, see HARDWARE.md      |

## Building

Requires [ESP-IDF][idf] v5.x and an ESP32-S3 with OPI PSRAM.

```bash
cd xiaozhi-esp32-main
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

The board is selected through `config.json` (`lafvin-aichatbot`).

### Configuring MQTT

MQTT is **off by default** and no credentials are stored in source. Supply them
at build time:

```bash
idf.py build \
  -DCHUCK_MQTT_URI='"mqtt://192.168.1.2:1883"' \
  -DCHUCK_MQTT_USER='"your-user"' \
  -DCHUCK_MQTT_PASS='"your-password"'
```

With `CHUCK_MQTT_URI` unset the client is never started, so the firmware builds
and runs without a broker.

On connect the device publishes a retained Home Assistant discovery message to
`homeassistant/sensor/chuck/config`, availability to `home/chuck/presence`, and
state to `home/chuck/state`. It subscribes to `home/chuck/command`; payloads
arrive on-screen as alerts.

> **Security note.** Earlier commits on this branch contained a hardcoded MQTT
> username and password. They have been removed from the current tree, but they
> remain reachable in git history. Treat that credential as compromised and
> rotate it.

## Flashing stock firmware

```bash
esptool.py -p /dev/ttyUSB0 -b 460800 write_flash 0x0 Xiaozhi.bin
```

## Licence

Upstream xiaozhi-esp32 is MIT; see `xiaozhi-esp32-main/LICENSE`. Local
modifications are offered under the same terms.

[xiaozhi]: https://github.com/78/xiaozhi-esp32
[lafvin]: https://github.com/lafvintech
[idf]: https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/get-started/
