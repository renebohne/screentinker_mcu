# Seeed Studio reTerminal E1001–E1004 — Hardware Notes

## Overview
- **MCU**: Espressif ESP32-S3R8 (ESP32-S3-WROOM-1-N8R8: 8MB Flash, 8MB OPI PSRAM)
- **USB-C Interface**: External WCH **CH340** USB-to-UART bridge connected to **UART0 (`GPIO 43`/`GPIO 44`)**
- **I2C Bus (`I2C0`)**: `SDA = GPIO 19`, `SCL = GPIO 20` (Sensirion SHT40 at `0x44`, PCF8563 RTC at `0x51`, Goodix GT911 touch on E1003, and external expansion header)
- **Panels**:
  - **E1001**: 7.5" 800×480 B/W / Gray4 (`UC8179`)
  - **E1002**: 7.3" 800×480 6-Color Spectra 6 (`GDEP073E01` / `ED2208`)
  - **E1003**: 10.3" 1872×1404 Gray16 (`IT8951`)
  - **E1004**: 13.3" 1200×1600 6-Color Spectra 6 (`T133A01`)

---

## USB-C & I2C Sensors on GPIO 19/20 (Simultaneous Operation)

On ESP32-S3 silicon, **GPIO 19** (`USB_D−`) and **GPIO 20** (`USB_D+`) are connected to the chip's internal **USB-Serial-JTAG** peripheral at hardware reset. Depending on how a board is wired, this behaves very differently:

- **Native-USB boards (e.g., XIAO ESP32-S3):** USB-C `D−`/`D+` are wired directly to `GPIO 19`/`GPIO 20`, so those pins cannot be shared with I2C while USB is in use.
- **reTerminal Sticky:** I2C is routed to `GPIO 1` (`SDA`) and `GPIO 0` (`SCL`), completely separate from `GPIO 19`/`GPIO 20`.
- **reTerminal E1001–E1004:** USB-C is routed through an external **CH340** USB-to-UART bridge on **UART0 (`GPIO 43`/`GPIO 44`)**, not to `GPIO 19`/`GPIO 20`. Because `GPIO 19`/`GPIO 20` are not wired to the USB-C connector on the PCB, Seeed Studio reused them for the onboard **I2C0 bus**:

```text
USB-C port ──► CH340 bridge ──► ESP32-S3 UART0 (GPIO 43 / 44)   [flashing, logs, WebSerial]

SHT40 / RTC ─────────────────► ESP32-S3 I2C0  (GPIO 19 / 20)    [sensors]
                                    ▲
                         (unused internal USB PHY
                          is enabled here at reset!)
```

### Firmware Requirement
Even though nothing USB-related is physically wired to `GPIO 19`/`GPIO 20` on the E100X PCB, the ESP32-S3 powers on with its internal `USB_SERIAL_JTAG` PHY (`usb_pad_enable = 1`) and D+ pull-up enabled on those pads. Calling `gpio_reset_pin()` alone does not detach the internal USB PHY, which interferes with I2C communication (e.g., causing SHT40 detection to fail and `temp_c` / `humidity` to report `null`).

In `src/main.cpp` (`ensureI2C()`), E1001–E1004 builds explicitly disconnect the unused internal USB PHY before initializing `Wire`:
1. `usb_serial_jtag_ll_phy_enable_pad(false)`
2. `usb_serial_jtag_ll_phy_disable_pull_override()` and `USB_SERIAL_JTAG.conf0.dp_pullup = 0`
3. `gpio_reset_pin(19)` / `gpio_reset_pin(20)`
4. `Wire.begin(19, 20, 100000)`

### Practical Impact
- **USB and I2C sensors work at the same time** with no tradeoff: flashing, serial console logs, WebSerial configuration, and USB power all run over the CH340 bridge on UART0, while SHT40, RTC, and touch run cleanly on `GPIO 19`/`GPIO 20`.
- **reTerminal Sticky is unaffected**: these calls are compile-time guarded to `DEVICE_RETERMINAL_E1001`–`E1004` only.

---

## Display Orientation & Mirroring (`DEVICE_PANEL_REQUIRES_180` / `DEVICE_PANEL_MIRROR_X`)

| Target | Panel Controller | `DEVICE_PANEL_REQUIRES_180` | `DEVICE_PANEL_MIRROR_X` | Reason |
| :--- | :--- | :---: | :---: | :--- |
| **reTerminal Sticky** | `SSD1677` / `SSD2677` | `1` | `1` | Panel scan direction is inverted and horizontally mirrored relative to logical UI coordinates. |
| **reTerminal E1002** | `GDEP073E01` / `ED2208` | `0` | `0` | Panel is natively upright and unmirrored with `PSR 0x00 = {0x5F, 0x69}` (`ed2208.c`). |

- On **E1002**, inheriting Sticky's defaults (`1` / `1`) caused server-rendered 4bpp Spectra 6 frames to appear rotated 180° (because `epaper_panel.c` previously did a direct `memcpy` for 4bpp without `mirror_x`) and firmware-rendered 1bpp onboarding/pairing screens to appear flipped (180° rotation + `mirror_x`).
- Overriding both flags to `0` under `DEVICE_RETERMINAL_E1002` in `include/device_profile.h` fixes both paths on E1002 while leaving Sticky's behavior unchanged.
- `epaper_panel.c` now honors `panel->config.mirror_x` uniformly on 4bpp (`SPECTRA6` / `GRAY16`) frames as well as 1bpp UI frames, and `include/device_profile.h` enforces explicit `DEVICE_PANEL_REQUIRES_180` / `DEVICE_PANEL_MIRROR_X` declarations via `#error` guards so new board profiles cannot silently inherit Sticky's panel quirks.

---

## Sensor Driver Include Requirement (`SHT40` & `IMU`)
- Any driver translation unit guarded by `#if !defined(PIN_I2C_SDA) || !defined(PIN_I2C_SCL)` (such as `src/sht40_driver.cpp` and `src/imu_driver.cpp`) **must** `#include "device_profile.h"`.
- Omitting that include caused `PIN_I2C_SDA` / `PIN_I2C_SCL` to evaluate as undefined in those `.cpp` files, silently disabling SHT40 across all targets (`temp_c: null`) and IMU on Sticky.
- This invariant is enforced in `tests/test_display_drivers.py` (`test_14_all_driver_sources_include_device_profile`), and `src/main.cpp` logs an I2C bus scan (`0x08`–`0x77`) if `sht40_init()` fails at boot.
