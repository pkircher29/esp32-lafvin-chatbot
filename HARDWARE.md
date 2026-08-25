# Hardware notes — LAFVIN ESP32-S3 AI chatbot

What this board's pins actually do, and the two conflicts that cost the most
time. Most of this was previously recorded only in a commit message.

## The bootloop, and its cause

**Symptom.** Continuous reboot during board construction. The last log line was
from `InitializeI2c`, which is why the fault was initially attributed there.

**Cause.** I2C port 1 was registered twice.

`InitializeI2c()` calls `i2c_new_master_bus()` for port 1 on GPIO 17/18 and
stores the handle in `i2c_bus_`. Later in the *same* constructor,
`chuck_i2c_init()` called `i2c_new_master_bus()` again — with
`GROVE_I2C_NUM = I2C_NUM_1` and `GROVE_SDA/SCL = 17/18`, the same port and the
same pins.

The second registration returns `ESP_ERR_INVALID_STATE`. That path logged the
error and returned, leaving `grove_i2c_bus == NULL` — but `chuck_mqtt_init()`
then started `chuck_i2c_task` unconditionally, and the task called
`i2c_master_probe(grove_i2c_bus, ...)` on the NULL handle. Panic, reboot,
repeat.

The 2-second `vTaskDelay` at the top of the task is why the crash appeared to
trail the I2C logs by a suspicious margin.

**Fix.** There is one physical bus on GPIO 17/18, so the Grove device shares the
handle the board already owns. `chuck_i2c_init()` takes the bus as a parameter,
starts the reader task only after it has a valid handle, and the task checks for
NULL before touching it.

**The general rule:** one `i2c_new_master_bus()` per port, ever. Additional
devices attach with `i2c_master_bus_add_device()`.

## GPIO map

### OPI PSRAM reserves GPIO 47/48

On ESP32-S3 modules with octal PSRAM, GPIO 47 and 48 are PSRAM CS and CLK. They
are not general-purpose pins, and driving them corrupts memory access.

| Function      | Was     | Now     | Why                       |
| ------------- | ------- | ------- | ------------------------- |
| LCD CS        | GPIO 47 | GPIO 26 | 47 = PSRAM CS             |
| PA enable     | GPIO 48 | GPIO 27 | 48 = PSRAM CLK            |
| Built-in LED  | GPIO 48 | `NC`    | unavailable, no substitute |

### Audio codec I2C

| Signal | GPIO | Note                          |
| ------ | ---- | ----------------------------- |
| SDA    | 17   | silkscreen-confirmed          |
| SCL    | 18   | silkscreen-confirmed          |

Registered once, on I2C port 1, in `InitializeI2c()`. Devices: ES8311 codec,
ES7210 ADC (`0x82`), Grove Vision AI V2 (`0x50`).

The vendor tree had these on GPIO 1/2, which the board does not match.

### I2S audio

| Signal | GPIO |
| ------ | ---- |
| MCLK   | 38   |
| WS     | 13   |
| BCLK   | 14   |
| DIN    | 12   |
| DOUT   | 45   |

### Display (ST7789, SPI3)

| Signal    | GPIO |
| --------- | ---- |
| MOSI      | 40   |
| SCLK      | 41   |
| DC        | 39   |
| CS        | 26   |
| RESET     | 4    |
| Backlight | 42   |

320×240, `swap_xy`, `mirror_x`, inverted colour.

## Unresolved: camera vs. codec I2C

`config.h` assigns the camera data lines as `D3 = GPIO 17` and `D1 = GPIO 18` —
the two pads the codec I2C bus uses. It also puts SIOD/SIOC on GPIO 1/2, where
the codec bus used to be.

`InitializeCamera()` is commented out, so nothing drives these today and the
conflict is latent. Enabling it unchanged would put two peripherals on one pad,
which is the same class of failure as the bootloop above.

Before bringing the camera up, either move the camera data lines to free pins,
or move the codec bus and re-check it against the silkscreen. GPIO 47/48 are not
available as escape hatches on this module.

## Debugging technique that worked

The `ESP_LOGI(TAG, "DEBUG: ...")` breadcrumbs through the board constructor are
kept deliberately. On a bootloop the serial log is the only instrument you have,
and knowing which init step was last to complete is what narrows the search —
bearing in mind, as here, that a crash in a *task started* by a step will look
like a crash *in* that step.
