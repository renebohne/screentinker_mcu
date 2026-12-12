# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [1.6.1] - 2026-12-12

### Added
- **CrowPanel 4.3" External I2C Expansion (`GPIO_D`)**: Mapped `PIN_I2C_SDA = 37` and `PIN_I2C_SCL = 38` in `include/pins_crowpanel_43.h` so users can attach optional Grove/HY2.0 I2C sensors (such as SHT40) on `GPIO_D`.
- **Hardware Documentation**: Added `docs/reterminal_e100x_hardware_notes.md` (covering E100X CH340 USB vs. GPIO 19/20 I2C, panel orientation flags, and driver include invariants) and updated `docs/crowpanel_43_hardware_notes.md` with `GPIO_D` I2C details.
- **Guardrail Unit Tests**: Added `test_07_profile_xiao_led_and_crowpanel_43`, `test_08_explicit_orientation_flags_enforced`, `test_12_4bpp_mirror_x_consistency_with_1bpp_expansion`, `test_13_gpio19_20_i2c_usb_phy_release_guard`, and `test_14_all_driver_sources_include_device_profile`.

### Fixed
- **reTerminal E1002 Orientation & Mirroring** ([screentinker#1144](https://github.com/screentinker/screentinker/issues/1144)):
  - Set `DEVICE_PANEL_REQUIRES_180 = 0` and `DEVICE_PANEL_MIRROR_X = 0` for `DEVICE_RETERMINAL_E1002` in `include/device_profile.h`, fixing both mirrored local onboarding/pairing screens and 180°-rotated Spectra 6 server frames.
  - Updated `seeed_epaper_panel_write_bitmap()` (`lib/seeed_epaper/epaper_panel.c`) to honor `panel->config.mirror_x` uniformly on 4bpp (`SPECTRA6` / `GRAY16`) frames as well as 1bpp UI frames.
  - Replaced silent Sticky orientation fallbacks in `include/device_profile.h` with explicit per-board declarations and `#error` guards.
- **SHT40 & IMU Sensor Initialization Across All Targets** ([screentinker#1144](https://github.com/screentinker/screentinker/issues/1144)):
  - Added missing `#include "device_profile.h"` to `src/sht40_driver.cpp` and `src/imu_driver.cpp` (previously `PIN_I2C_SDA`/`PIN_I2C_SCL` were undefined in those translation units, silently disabling SHT40 on all boards and IMU on Sticky since `0f44c86f`). Verified live on reTerminal Sticky (`SHT40` + `LSM6DS3TR-C` IMU).
  - Explicitly disconnected the ESP32-S3 internal `USB_SERIAL_JTAG` PHY (`usb_serial_jtag_ll_phy_enable_pad(false)`, `dp_pullup = 0`) on E1001–E1004 GPIO 19/20 in `ensureI2C()` before `Wire.begin()`, and added an I2C bus scan diagnostic log when `sht40_init()` fails at boot.
- **Sync Log Color Mode Label**: Replaced inline ternary with `colorModeName()` in `src/main.cpp` so Spectra 6 and Gray16 frames log `colorMode=spectra6` / `gray16` instead of `mono`.

## [1.6.0] - 2026-12-10

### Fixed
- **reTerminal E1002 (`ED2208` / `GDEP073E01`) Display Timeout & Init Sequence** ([screentinker#1144](https://github.com/screentinker/screentinker/issues/1144)):
  - Fixed inverted `BUSY` pin polarity (`busy_level = 0` active-LOW) in `apply_panel_model_config()` (`lib/seeed_epaper/epaper_panel.c`) for `ED2208`, `UC8179` (E1001), `IT8951` (E1003), and `T133A01` (E1004), while keeping `SSD1677` / `SSD2677` (reTerminal Sticky) unchanged.
  - Updated `lib/seeed_epaper/driver/ed2208.c` to the verified `GDEP073E01` / Spectra 6 init sequence (`0x06`, `0x08`, `0x13`, `0x30`, `0x41`, `0x50`, `0x60`, `0x61` `TRES`, `0x82`, `0x84`, `0x86`, `0xE3`, `0xE0`, `0xE6`) and added the required `0x00` parameter byte to `DRF (0x12)` and `POF (0x02)`.
  - Fixed `lib/seeed_epaper/driver/t133a01.c` resolution register (`0x13` → `0x61`) and `0x00` parameter bytes for `0x12` / `0x02`.
  - Added 1bpp→4bpp expansion in `seeed_epaper_panel_write_bitmap()` so 1bpp onboarding, pairing, and setup screens render properly on 4bpp Spectra 6 (`ED2208`, `T133A01`) and Gray16 (`IT8951`) panels.
  - Increased `DEVICE_FULL_REFRESH_TIME_MS` in `include/device_profile.h` for E1001 (`6000 ms`), E1002 (`35000 ms`), E1003 (`5000 ms`), and E1004 (`35000 ms`) so full refreshes do not prematurely time out.
- **reTerminal E1001–E1004 I2C / SHT40 & Pinout Fixes**:
  - Released ESP32-S3 native USB D-/D+ pins (`GPIO 19` / `GPIO 20`) via `gpio_reset_pin()` before `Wire.begin()` in `ensureI2C()` and checked `Wire.begin()`'s return value so SHT40 does not fail with `ESP_ERR_INVALID_STATE`.
  - Guarded TI BQ27220 I2C fuel-gauge reads (`0x55`) with `DEVICE_RETERMINAL_STICKY` so E1001–E1004 do not send repeated-START probes to a non-existent fuel gauge.
  - Corrected button, touch, and buzzer pin definitions in `include/pins_e1001.h`, `include/pins_e1002.h`, `include/pins_e1003.h`, and `include/pins_e1004.h` to match Seeed Studio's official `SenseCraft_HMI` hardware configs (removing the GPIO 6 button/LED collision on E1001/E1002 and the GPIO 1 touch/ADC collision on E1003).
- **Build & CI Reproducibility**:
  - Pinned `platform` in `platformio.ini` to `pioarduino/platform-espressif32` `55.03.35` (Arduino-ESP32 `3.3.5` / ESP-IDF `5.5.0`) across all ESP32 targets for 1:1 local/CI parity.
  - Added a built-in SHA-256 fallback in `src/ota_updater.cpp` via `__has_include(<mbedtls/sha256.h>)` for forward compatibility with MbedTLS 4.x toolchains.

## [1.5.0] - 2026-11-18

*Contributors: [@screentinker](https://github.com/screentinker) (PR [#23](https://github.com/renebohne/screentinker_mcu/pull/23))*

### Added
- **Remote LED Settings & Dynamic Matrix Configuration** ([#23](https://github.com/renebohne/screentinker_mcu/pull/23)):
  - Parses `X-ST-Led-Config` header on render responses: brightness, color order, matrix wiring/axis/origin, frame size, power limit, and brownout protection.
  - Automatically updates and saves layout and color order to NVS when revision changes.
  - Reports active telemetry and hardware state to server via `X-ST-Led-State`.
- **Dynamic LED Power Limiter with Brownout Learning** ([#23](https://github.com/renebohne/screentinker_mcu/pull/23)):
  - Estimates frame current consumption per frame (20 mA per channel, 1 mA idle per LED).
  - Dynamically throttles brightness to stay within power limit (default 3A).
  - Automatically adapts: on `ESP_RST_BROWNOUT` resets, reduces the learned power limit to 85% of the failure estimate across reboots.
- **STA1 Animation Player for LED Matrices** ([#23](https://github.com/renebohne/screentinker_mcu/pull/23)):
  - Requests animations via `X-ST-Animation: 1` with memory budget and max fps.
  - Plays differential `application/x-st-anim` (STA1) animations non-blockingly from `loop()`.
- **Scheduled-Off Handling for LED Strips** ([#23](https://github.com/renebohne/screentinker_mcu/pull/23)):
  - Blanks LEDs and ceases drawing during `scheduled_off` windows instead of leaving previous frames illuminated.

### Fixed
- **Universal ETag Cache Fix for All Boards** ([#23](https://github.com/renebohne/screentinker_mcu/pull/23)):
  - Expanded `rtc_lastEtag` from 64 to 80 bytes, properly accommodating full quoted 64-hex server ETags (~66 chars) and restoring HTTP 304 conditional fetches and adaptive sleep backoff across all hardware profiles.
- **Native USB Serial CDC Blocking** ([#23](https://github.com/renebohne/screentinker_mcu/pull/23)):
  - Configured `Serial.setTxTimeoutMs(0)` on USB CDC boards (XIAO C3/C6/S3) to eliminate 100 ms per-line write blocking when running without an attached serial terminal.

## [1.4.4] - 2026-11-18

### Added
- **Dual Display Controller Support for reTerminal Sticky (SSD1677 & SSD2677)**:
  - Full driver integration for the newer **SSD2677** e-paper controller in `lib/seeed_epaper` (`driver/ssd2677.c`).
  - Seamless automatic runtime chip detection: probes Device ID register `0x70` over half-duplex 3-wire SPI to differentiate between SSD2677 (`chip_id = 0x07`) and legacy SSD1677.
  - Dynamic BUSY line polarity handling: automatically adapts between Active HIGH (SSD1677, `busy_level = 1`) and Active LOW (SSD2677, `busy_level = 0`).
  - Serial terminal telemetry reporting the active controller at boot: `[EPD] Active display driver: SSD2677` (or `SSD1677`).
  - Supports 2bpp bit-interleaved full mono updates, differential partial refreshes, and 4-level grayscale (Gray4).

### Fixed
- **Display Driver & HAL Stability Refinements**:
  - Fixed `mirror_x` mismatch in `update_framebuffer_region_from_gray4` during SSD2677 Gray4-to-Partial transitions.
  - Restored 50 ms BUSY assertion settle delay in `seeed_epaper_panel_wait_ready` along with polling fallback to avoid premature ready returns across all controllers (SSD1677, UC8179, ED2208, SSD2677).
  - Restricted `previous_framebuffer` allocation to SSD2677 only in `ensure_framebuffer`, preventing unnecessary memory doubling on large panels (IT8951, T133A01).
  - Restored 1bpp baseline sync and `partial_ready = true` after Gray4 updates on UC8179 (reTerminal E1001).
  - Unified waveform latch helpers (`ssd2677_latch_waveform`) and cleaned up commented-out debug code in `driver/ssd2677.c`.
  - Fixed horizontal mirroring on SSD1677 reTerminal Sticky panels by removing hardware RAM entry mode inversion bypass, standardizing software mirror transformation across all display models.

## [1.4.3] - 2026-11-02

### Added
- **Human-Friendly Serial Command Line Interface (CLI)**:
  - Terminal-friendly interactive interface over 115200 baud USB serial without requiring JSON formatting.
  - Commands: `help` / `?`, `status`, `get [key]` / `get all`, `set <key> <value>`, `scan`, `refresh`, `next`, `prev`, `pair`, `reboot`, `reset`.
  - Configurable keys: `ssid`, `pass` (automatically masked in output), `wifi <ssid> <pass>`, `server`, `device_id`, `token`, `wifi_always_on`, `tx_power`, `multizone`, `lang`, `orient`, `batt_cutoff`, and LED-specific matrix geometry (`matrix`, `width`, `height`, `wiring`, `axis`, `origin`, `brightness`).
  - LED hardware test utilities: `led_test`, `led_off`, `led_red`, `led_green`, `led_blue`, `led_white`.
- **JSON Configuration Export (`export` / `export pretty`)**:
  - Full active device configuration dump as clean JSON for diagnostics and backup.
  - Security hardening: Wi-Fi password is intentionally excluded from exported JSON payloads.
  - Supported via both human CLI (`export`) and JSON protocol (`{"cmd":"export"}`).
- **Simulator Serial CLI via Standard I/O (stdio)**:
  - Non-blocking stdin monitoring in host simulator (`simulator/sim_serial.cpp`, `simulator/sim_serial.h`).
  - Enables interactive terminal commands, shell pipes (`echo "export" | ./screentinker_sim`), and automated scripting.
  - Full parity with microcontroller CLI and JSON RPC commands.
- **Configurable Wi-Fi Always-On Mode (`wifi_always_on`)**:
  - Eliminates reconnect overhead between sync intervals for line-powered devices (LED drivers, USB-powered screens).
  - Defaults to enabled on LED and LCD profiles, with runtime toggling via serial (`wifi_always_on` / `wifi_powersave`) and NVS persistence.
- **Enhanced Power & Battery Protection**:
  - Raised critical battery shutdown threshold to 5% with multi-level battery cutoff configuration to safeguard against brownout resets on depleted LiPo cells.
  - Subpage menu architecture for System Menu to comfortably navigate battery and Wi-Fi options.

## [1.4.2] - 2026-10-30

### Added
- **Elecrow CrowPanel 4.3" HMI Support (`elecrow_crowpanel_43`)**:
  - 480×272 RGB LCD support with NV3047 controller over 16-bit parallel RGB interface.
  - ESP-IDF RGB bounce-buffer driver in internal SRAM (19.2 KB bounce buffer @ 6 MHz PCLK) to prevent PSRAM bandwidth starvation and visual tearing during Wi-Fi and TLS transfers.
  - On-the-fly promotion of 1bpp local system UI (setup screen, System Menu, Status Screen) to RGB565.
  - Physical BOOT button single-button navigation (Short Press: cycle menu, Long Press: select, Very Long Press: factory reset).
  - Compact adaptive UI layout for displays with height < 350px.
  - Web Flasher manifest and precompiled binaries for 1-click browser flashing (`tools/manifest_crowpanel_43.json`).
- **Web Flasher Target Expansion (`tools/index.html`, `tools/sticky-installer.html`)**:
  - Added RGB LCD Display target group featuring the Elecrow CrowPanel 4.3".

### Fixed
- **Multi-bit Offline Fallback Badge Safety (`src/main.cpp`)**:
  - Gated 1-bit monochrome offline badge drawing and rotation strictly to `COLOR_MODE_1BPP_MONO`, preventing visual buffer scrambling when multi-bit displays (RGB565, Spectra 6, Gray16) are offline.

## [1.4.1] - 2026-10-30

### Added
- **Bilingual Web Flasher UI (`tools/index.html`, `tools/sticky-installer.html`)**:
  - English as default UI language with an instant `[ 🇬🇧 English | 🇩🇪 Deutsch ]` language toggle persisted in `localStorage`.

### Fixed
- **Dynamic Matrix Pairing Dimensions (`src/main.cpp`)**:
  - `registerAndStartPairing()` now transmits the runtime-configured LED matrix `width` and `height` (`led_driver_get_matrix_config()`) instead of the compile-time `5×1` fallback during `POST /api/embedded/pair/register`.
- **Web Flasher Provisioning Order (`tools/index.html`, `tools/sticky-installer.html`)**:
  - WebSerial provisioning now sends `matrix` and `led` configuration commands *before* `config`, ensuring NVS matrix dimensions are updated before the device connects to Wi-Fi and registers for pairing.
- **Linux GCC CI Build Compatibility (`src/led_driver.cpp`)**:
  - Added `<cmath>` include for `sinf` on Linux host/CI builds.

## [1.4.0] - 2026-10-30

### Added
- **Smart LED Strip & Matrix Support (WS2812 / SK6812 RGB888)**:
  - Universal physical LED matrix coordinate mapping engine (`include/led_matrix_map.h`) supporting serpentine (zig-zag) and progressive (linear) wiring, row-major and column-major axes, and arbitrary starting origins (`TOP_LEFT`, `TOP_RIGHT`, `BOTTOM_LEFT`, `BOTTOM_RIGHT`).
  - Runtime matrix topology configuration via USB/WebSerial JSON command `matrix`, ESP32 NVS persistence across reboots, and dynamic server pairing profiles.
  - Comprehensive documentation guides in `docs/led_mode_guide.md` and `docs/led_matrix_wiring_guide.md` covering physical wiring, power injection, commercial matrix standards, and content fit modes (`cover`, `contain`, `fill`).
  - Arbitrary matrix and strip dimension support via `--width <px>` and `--height <px>` (e.g. 5×1 strips, 32×8 banners, 64×64 matrices).
  - Authentic SMD LED package renderer in SDL2 simulator: rounded-square diode beads, dark bezels, unlit emitter chips, and glowing lens center highlights.
  - Parametric pairing registration: transmits custom matrix dimensions within the `screen_profile` object (`{"preset":"seeed-xiao-led","width":W,"height":H,...}`) so the server persists arbitrary resolutions without needing dedicated preset entries.
  - Sample LED test patterns and pixel art in `examples/media/5x1/` and `examples/pixel_art_64x64/`.

### Fixed
- **Simulator Dimension Persistence**:
  - `SimConfig::load` and `SimConfig::save` now parse and persist custom `width` and `height` in JSON configs, preventing accidental reversion to 5×1 on restarts.
- **Physical ESP32-C6 LED Strip**:
  - Restored pin configurations (`PIN_NEOPIXEL = 20`, `NUM_LEDS = 5`) and initialized WS2812 RMT driver for real Seeed Studio XIAO hardware.
- **Unit Test Modularization**:
  - Separated `test_matrix` into its own isolated test environment under `test/test_matrix/`, resolving duplicate symbol link collisions with `test_imu`.

## [1.3.1] - 2026-10-29

### Added
- **Capacitive Touchscreen Navigation for System Menu & Status**:
  - GT911 hardware initialization sequence with 50 ms `INT` LOW synchronization hold and 100 kHz I2C mode for reliable capacitive scanning engine startup.
  - Direct touch hit-testing for System Menu items 0–8 and tap-to-return from Status screen.

### Changed
- **Touch Interaction Scope**:
  - Restricted touchscreen processing exclusively to the on-screen System Menu and Status Screen; touching the active image / slide no longer opens settings.
  - System Menu can only be opened via the physical hardware OK button (`PIN_BTN_OK`, GPIO 4) or serial command.
  - Placed touch controller in low-power sleep mode during slide display to conserve battery and eliminate unnecessary I2C polling.
- Bumped firmware version from `1.3.0` to `1.3.1`.

### Fixed
- **Battery Charging**: Enabled TI BQ25616 charger IC via `PIN_CHG_EN` (GPIO 7) and held low across deep sleep so connected batteries charge while running or in deep sleep.

## [1.3.0] - 2026-10-13

### Added
- **Seeed Studio reTerminal E-Series Multi-Device Platform**:
  - Modular hardware abstraction and pinout definitions for reTerminal Sticky (3.97" 800×480 mono SSD1677), E1001 (7.5" 800×480 1bpp mono UC8179), E1002 (7.3" 800×480 6-color Spectra 6 ED2208), E1003 (10.3" 1872×1404 16-level grayscale IT8951), and E1004 (13.3" 1200×1600 6-color Spectra 6 T133A01) ([#18](https://github.com/renebohne/screentinker_mcu/pull/18), [#20](https://github.com/renebohne/screentinker_mcu/pull/20)).
  - PlatformIO multi-target build environments in `platformio.ini` (`seeed_reterminal_sticky`, `seeed_reterminal_e1001`, `seeed_reterminal_e1002`, `seeed_reterminal_e1003`, `seeed_reterminal_e1004`) ([#19](https://github.com/renebohne/screentinker_mcu/pull/19)).
  - Responsive setup, splash, pairing, and status screens adapting to all resolutions and color formats ([#17](https://github.com/renebohne/screentinker_mcu/pull/17)).
  - Desktop simulator multi-device support with dynamic SDL2 window sizing and `--device <profile>` flag ([#16](https://github.com/renebohne/screentinker_mcu/pull/16)).
- **Display Orientation Control & IMU Auto-Rotation**:
  - STMicroelectronics LSM6DS3TR-C 6-axis IMU driver over I2C with hardware axis detection and 350ms hysteresis debouncing ([#21](https://github.com/renebohne/screentinker_mcu/commit/19a93bc)).
  - On-device System Menu setting for Orientation mode: `Auto (IMU)`, `Landscape`, and `Portrait`.
  - Serial commands and JSON API for orientation control (`set_orientation`, `orientation`, `imu`, `imu_debug`).
  - Dedicated IMU calibration test screen mode with large orientation cards (A, B, C, D) and raw accelerometer readouts.
- **Environmental Sensor Telemetry**:
  - Sensirion SHT40 high-accuracy relative humidity and temperature sensor I2C driver ([#22](https://github.com/renebohne/screentinker_mcu/commit/2c7abdb)).
  - Telemetry headers `X-ST-Device-Temperature` and `X-ST-Device-Humidity` reported on every server sync.
  - SHT40 temperature and humidity metrics displayed on the on-device E-Paper Status Screen and in serial JSON status output.
- **Dual-Partition Over-The-Air (OTA) Updates**:
  - Robust A/B dual-partition HTTP firmware update engine (`ota_updater.h`, `ota_updater.cpp`) with SHA-256 chunked stream validation ([#8](https://github.com/renebohne/screentinker_mcu/commit/7af2c7f)).
  - Automated boot rollback protection: new firmware is verified upon successful server connection and frame sync; failed boots or network drops trigger automatic rollback to the previous partition.
  - Remote OTA update triggering via `X-ST-Command: update <url> [sha256]` or serial commands (`update`, `rollback`).
  - On-screen bilingual "Updating Firmware..." E-Paper splash screen during transfer.
- **Rolling Diagnostic Log Buffer**:
  - In-memory 100-entry circular diagnostic log ring buffer with level filtering (`diag_logger.h`, `diag_logger.cpp`) ([#9](https://github.com/renebohne/screentinker_mcu/commit/4ab18bd)).
  - Remote log buffer upload via `X-ST-Command: upload_logs` header dispatched to `POST /api/embedded/logs`.
  - Serial CLI command `logs` and JSON export for troubleshooting without USB debugging.

### Changed
- Bumped firmware version from `1.2.0` to `1.3.0` across configuration headers, onboarding screens, and telemetry headers.
- Fixed portrait display buffer stride and rotation mapping to align perfectly with server-rendered frames without double-inversion.

## [1.2.0] - 2026-10-10


### Added
- **Cross-Platform Host Simulator & Emulator**:
  - Native host execution with SDL2 display rendering and libcurl network transport for macOS, Linux, and NixOS ([#7](https://github.com/renebohne/screentinker_mcu/pull/7)).
  - Interactive 6-digit PIN device pairing flow (`--pair`) with local or remote ScreenTinker servers.
  - Interactive runtime controls: space/enter manual trigger, battery level adjustment, low-battery toggle, and headless mode.
  - Unified PlatformIO native build environment (`pio run -e simulator`).
- **Device Telemetry & Remote Control**:
  - Real-time Wi-Fi signal strength reporting via `X-ST-Device-RSSI` header ([#4](https://github.com/renebohne/screentinker_mcu/pull/4), [#5](https://github.com/renebohne/screentinker_mcu/pull/5)).
  - Firmware version reporting via `X-ST-Firmware-Version` header ([#4](https://github.com/renebohne/screentinker_mcu/pull/4)).
  - Texas Instruments BQ27220 fuel gauge I2C driver reporting battery State-of-Charge via `X-ST-Device-Battery` ([#5](https://github.com/renebohne/screentinker_mcu/pull/5)).
  - Hardware USB power presence (`X-ST-Device-USB-Power`) and charging state (`X-ST-Device-Charging`) headers ([#7](https://github.com/renebohne/screentinker_mcu/pull/7)).
  - Remote device reboot command support via `X-ST-Command: reboot` header ([#7](https://github.com/renebohne/screentinker_mcu/pull/7)).
- **Diagnostics & Error Handling**:
  - Informative Empty Playlist diagnostic screen on HTTP 404 (`NO PLAYLIST ASSIGNED` / `KEINE PLAYLIST ZUGEWIESEN`) with paired display name, QR code, and bilingual layout ([#5](https://github.com/renebohne/screentinker_mcu/pull/5)).
  - HTTP 501 Unsupported Content fallback diagnostic screen ([#7](https://github.com/renebohne/screentinker_mcu/pull/7)).
  - Offline screen rendering harness (`tools/screen_renderer/`) for generating PNG snapshots of all system screens ([#5](https://github.com/renebohne/screentinker_mcu/pull/5)).
- **Power Management & Server Coordination**:
  - Support for server-coordinated power schedules and deep sleep via `X-ST-Power-State` and `X-ST-Sleep-Seconds` headers ([#2](https://github.com/renebohne/screentinker_mcu/pull/2)).
  - Serial logging for server power states (`on` vs. `scheduled_off`) ([#2](https://github.com/renebohne/screentinker_mcu/pull/2)).
- **Build & Platform Support**:
  - Custom board definition `boards/esp32-s3-devkitc1-n8r8.json` for PlatformIO ESP32-S3-WROOM-1-N8R8 build targets ([#7](https://github.com/renebohne/screentinker_mcu/pull/7)).
  - WebSerial Flasher manifest updated for version 1.2.0 ([#6](https://github.com/renebohne/screentinker_mcu/pull/6)).
  - 1-Click Browser Web Flasher hosted live at [https://www.rene-bohne.de/screentinker_mcu/tools/sticky-installer.html](https://www.rene-bohne.de/screentinker_mcu/tools/sticky-installer.html) (mirror: [GitHub Pages](https://renebohne.github.io/screentinker_mcu/tools/sticky-installer.html)).

### Changed
- **Guarded Adaptive Sleep Backoff**: When the server requests long sleep intervals ($\ge 1800\,\text{s}$, such as night-time or inactive power schedules), consecutive HTTP 304 responses will no longer clamp the sleep down to 300 s (5 min) or 1800 s (30 min) ([#2](https://github.com/renebohne/screentinker_mcu/pull/2)).
- Bumped firmware version string from `1.1.0` to `1.2.0` across configuration headers, onboarding screens, WebSerial manifest, and telemetry headers ([#6](https://github.com/renebohne/screentinker_mcu/pull/6)).

## [1.1.0] - 2024-09-04

### Added
- Seamless 6-digit PIN pairing mechanism with ScreenTinker server.
- Multi-zone and fullscreen layout rendering options (`/api/embedded/render-layout`).
- On-device system menu (hold OK for 1.5 s).
- Bilingual onboarding support (English and German).
- WebSerial installer and captive portal provisioning.
- 8 MB PSRAM in-memory frame cache supporting up to 32 frames.
