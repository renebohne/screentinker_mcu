#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_wifi.h>

#include "device_profile.h"
#include "menu_layout.h"

#if defined(DEVICE_IS_LED_STRIP)
#include "led_driver.h"
#include "led_config.h"
#include "anim_player.h"
#include "oled_status.h"
typedef void* seeed_epaper_panel_handle_t;
inline void seeed_epaper_panel_sleep(seeed_epaper_panel_handle_t) {}
#elif defined(DEVICE_IS_RGB_LCD)
#include "lcd_driver.h"
typedef void* seeed_epaper_panel_handle_t;
inline void seeed_epaper_panel_sleep(seeed_epaper_panel_handle_t) { lcd_driver_sleep(); }
#else
extern "C" {
#include "epaper_panel.h"
}
#endif
#include "config.h"
#include "setup_screen.h"
#include "imu_driver.h"
#include "sht40_driver.h"
#include "diag_logger.h"
#include "ota_updater.h"
#include "touch_driver.h"

#include <WebServer.h>
#include <DNSServer.h>
#include <Wire.h>
#if defined(DEVICE_RETERMINAL_E1001) || defined(DEVICE_RETERMINAL_E1002) || defined(DEVICE_RETERMINAL_E1003) || defined(DEVICE_RETERMINAL_E1004)
#include "hal/usb_serial_jtag_ll.h"
#endif

static const char* colorModeName(uint8_t mode) {
  switch (mode) {
    case COLOR_MODE_1BPP_MONO: return "mono";
    case COLOR_MODE_GRAY4:     return "gray4";
    case COLOR_MODE_GRAY16:    return "gray16";
    case COLOR_MODE_SPECTRA6:  return "spectra6";
    case COLOR_MODE_RGB888:    return "rgb888";
    case COLOR_MODE_RGB565:    return "rgb565";
    default:                   return "unknown";
  }
}

// ─── Hardware I2C & Fuel Gauge (TI BQ27220) ──────────────────────────────────
static bool s_wireInitialized = false;
static bool ensureI2C() {
#if defined(PIN_I2C_SDA) && defined(PIN_I2C_SCL)
  if (!s_wireInitialized) {
#if defined(DEVICE_RETERMINAL_E1001) || defined(DEVICE_RETERMINAL_E1002) || defined(DEVICE_RETERMINAL_E1003) || defined(DEVICE_RETERMINAL_E1004)
    // GPIO 19/20 are ESP32-S3 native USB D-/D+ at reset. E100X routes USB-C through an
    // external UART bridge, so disconnect the internal USB-Serial-JTAG PHY pads and D+
    // pull-up before resetting GPIO 19/20 for I2C0 (SHT40 / RTC / touch).
    usb_serial_jtag_ll_phy_enable_pad(false);
    usb_serial_jtag_ll_phy_disable_pull_override();
    USB_SERIAL_JTAG.conf0.dp_pullup = 0;
    gpio_reset_pin((gpio_num_t)PIN_I2C_SDA);
    gpio_reset_pin((gpio_num_t)PIN_I2C_SCL);
#endif
    s_wireInitialized = Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL, 100000);
    if (!s_wireInitialized) {
      Serial.printf("[I2C] Wire.begin(SDA=%d, SCL=%d) failed!\n", PIN_I2C_SDA, PIN_I2C_SCL);
    }
  }
  return s_wireInitialized;
#else
  return false;
#endif
}

static int16_t readBq27220Word(uint8_t cmd) {
#if defined(DEVICE_RETERMINAL_STICKY) && defined(PIN_I2C_SDA) && defined(PIN_I2C_SCL)
  if (!ensureI2C()) return -1;
  Wire.beginTransmission(0x55);
  Wire.write(cmd);
  if (Wire.endTransmission(false) != 0) {
    return -1;
  }
  if (Wire.requestFrom((uint8_t)0x55, (uint8_t)2) == 2) {
    uint8_t lsb = Wire.read();
    uint8_t msb = Wire.read();
    return (int16_t)((msb << 8) | lsb);
  }
#else
  (void)cmd;
#endif
  return -1;
}

static int readBatteryPercent() {
  int soc = readBq27220Word(0x2C);
  if (soc >= 0 && soc <= 100) {
    return soc;
  }
  return -1;
}

static bool isUsbPowerConnected() {
#if defined(PIN_EXT_POWER) && (PIN_EXT_POWER >= 0)
  pinMode(PIN_EXT_POWER, INPUT);
  return digitalRead(PIN_EXT_POWER) == HIGH;
#else
  return true;
#endif
}

static bool isBatteryCharging() {
#if defined(PIN_CHG_STAT) && (PIN_CHG_STAT >= 0)
  pinMode(PIN_CHG_STAT, INPUT_PULLUP);
  return isUsbPowerConnected() && (digitalRead(PIN_CHG_STAT) == LOW);
#else
  return false;
#endif
}

// ─── Persistent Storage (NVS) ────────────────────────────────────────────────
static Preferences s_prefs;

static String g_wifiSsid = "";
static String g_wifiPass = "";
static String g_serverUrl = "";
static String g_deviceId = "";
static String g_deviceToken = "";
static bool g_multiZone = DEFAULT_MULTI_ZONE;

// ─── Captive Portal State ────────────────────────────────────────────────────
static DNSServer s_dnsServer;
static WebServer* s_webServer = nullptr;
static bool s_apModeActive = false;

// ─── Hardware Handles & State ────────────────────────────────────────────────
static seeed_epaper_panel_handle_t s_panel = NULL;
static spi_device_handle_t s_spi_device = NULL;
static bool s_epdInitialized = false;

static int s_currentItemIndex = 0;
static int s_totalItems = 0;
static uint32_t s_lastSyncMillis = 0;
static uint32_t s_syncIntervalMs = DEFAULT_SLEEP_SEC * 1000;

// ─── EPD Refresh State ───────────────────────────────────────────────────────
RTC_DATA_ATTR int rtc_consecutivePartialCount = 0;

// ─── PSRAM Frame Buffers & Cache ─────────────────────────────────────────────
static uint8_t* s_rawBuffer = nullptr;       // Up to 96,000 bytes (Download buffer for Gray4 / Mono)
static uint8_t* s_rotatedBuffer = nullptr;   // Up to 96,000 bytes (Rotated E-Paper ready buffer)

struct CacheItem {
  int itemIndex;
  String etag;
  uint8_t* buffer;  // Up to 96,000 bytes in PSRAM
  size_t frameSize;
  uint8_t colorMode;
  bool valid;
};

static CacheItem s_cache[MAX_CACHED_ITEMS];

static void initPsramBuffers() {
  if (psramFound()) {
    Serial.printf("[PSRAM] PSRAM found! Total: %u KB, Free: %u KB\n",
                  ESP.getPsramSize() / 1024, ESP.getFreePsram() / 1024);

    s_rawBuffer = (uint8_t*)heap_caps_malloc(EPD_BUFFER_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_rotatedBuffer = (uint8_t*)heap_caps_malloc(EPD_BUFFER_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  } else {
    Serial.println("[PSRAM] WARNING: PSRAM not found, falling back to internal heap!");
    s_rawBuffer = (uint8_t*)malloc(EPD_BUFFER_SIZE);
    s_rotatedBuffer = (uint8_t*)malloc(EPD_BUFFER_SIZE);
  }

  if (!s_rawBuffer || !s_rotatedBuffer) {
    Serial.println("[PSRAM] ERROR: Failed to allocate working frame buffers!");
  } else {
    Serial.printf("[PSRAM] Working buffers allocated (2x %u bytes).\n", EPD_BUFFER_SIZE);
  }

  // Initialize cache entry pointers
  for (int i = 0; i < MAX_CACHED_ITEMS; i++) {
    s_cache[i].itemIndex = -1;
    s_cache[i].etag = "";
    s_cache[i].buffer = nullptr;
    s_cache[i].frameSize = 0;
    s_cache[i].colorMode = DEVICE_COLOR_MODE;
    s_cache[i].valid = false;
  }
}

static uint8_t* getOrAllocCacheBuffer(int slot) {
  if (slot < 0 || slot >= MAX_CACHED_ITEMS) return nullptr;
  if (s_cache[slot].buffer == nullptr) {
    if (psramFound()) {
      s_cache[slot].buffer = (uint8_t*)heap_caps_malloc(EPD_BUFFER_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    } else {
      s_cache[slot].buffer = (uint8_t*)malloc(EPD_BUFFER_SIZE);
    }
  }
  return s_cache[slot].buffer;
}

static int findCacheSlot(int itemIndex) {
  for (int i = 0; i < MAX_CACHED_ITEMS; i++) {
    if (s_cache[i].valid && s_cache[i].itemIndex == itemIndex) {
      return i;
    }
  }
  return -1;
}

static int findFreeOrLruSlot() {
  for (int i = 0; i < MAX_CACHED_ITEMS; i++) {
    if (!s_cache[i].valid) return i;
  }
  return 0; // Overwrite first slot if full
}

static bool cacheGet(int itemIndex, uint8_t* outRotatedBuffer, uint8_t* outColorMode = nullptr, size_t* outFrameSize = nullptr) {
  int slot = findCacheSlot(itemIndex);
  if (slot >= 0 && s_cache[slot].valid && s_cache[slot].buffer != nullptr) {
    size_t sz = s_cache[slot].frameSize > 0 ? s_cache[slot].frameSize : EPD_BUFFER_SIZE;
    memcpy(outRotatedBuffer, s_cache[slot].buffer, min(sz, (size_t)EPD_BUFFER_SIZE));
    if (outColorMode) *outColorMode = s_cache[slot].colorMode;
    if (outFrameSize) *outFrameSize = sz;
    return true;
  }
  return false;
}

static String cacheGetEtag(int itemIndex) {
  int slot = findCacheSlot(itemIndex);
  if (slot >= 0 && s_cache[slot].valid) {
    return s_cache[slot].etag;
  }
  return "";
}

static void cachePut(int itemIndex, const String& etag, const uint8_t* rotatedFrame, size_t frameSize = EPD_BUFFER_SIZE, uint8_t colorMode = DEVICE_COLOR_MODE) {
  int slot = findCacheSlot(itemIndex);
  if (slot < 0) {
    slot = findFreeOrLruSlot();
  }

  uint8_t* targetBuf = getOrAllocCacheBuffer(slot);
  if (targetBuf) {
    size_t toCopy = min(frameSize, (size_t)EPD_BUFFER_SIZE);
    memcpy(targetBuf, rotatedFrame, toCopy);
    s_cache[slot].itemIndex = itemIndex;
    s_cache[slot].etag = etag;
    s_cache[slot].frameSize = toCopy;
    s_cache[slot].colorMode = colorMode;
    s_cache[slot].valid = true;
    Serial.printf("[Cache] Stored item %d (ETag: %s, mode=%d, %u B) in slot %d\n", itemIndex, etag.c_str(), (int)colorMode, (unsigned)toCopy, slot);
  } else {
    Serial.printf("[Cache] Failed to allocate memory for cache slot %d!\n", slot);
  }
}

static void cacheClear() {
  for (int i = 0; i < MAX_CACHED_ITEMS; i++) {
    s_cache[i].valid = false;
    s_cache[i].itemIndex = -1;
    s_cache[i].etag = "";
    s_cache[i].frameSize = 0;
    s_cache[i].colorMode = DEVICE_COLOR_MODE;
  }
  Serial.println("[Cache] Playlist cache cleared.");
}

static int cacheValidCount() {
  int count = 0;
  for (int i = 0; i < MAX_CACHED_ITEMS; i++) {
    if (s_cache[i].valid) count++;
  }
  return count;
}

static int getNextCachedItemIndex(int currentIndex) {
  int lowest = -1;
  int nextHighest = -1;
  for (int i = 0; i < MAX_CACHED_ITEMS; i++) {
    if (s_cache[i].valid) {
      int idx = s_cache[i].itemIndex;
      if (lowest == -1 || idx < lowest) lowest = idx;
      if (idx > currentIndex) {
        if (nextHighest == -1 || idx < nextHighest) nextHighest = idx;
      }
    }
  }
  if (nextHighest != -1) return nextHighest;
  return (lowest != -1) ? lowest : currentIndex;
}

// ─── Board Power & GPIO Unhold ────────────────────────────────────────────────
void initBoardPowerAndPins() {
#if !defined(SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP) || !SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP
  gpio_deep_sleep_hold_dis();
#endif

#if defined(PIN_WIFI_ENABLE)
  pinMode(PIN_WIFI_ENABLE, OUTPUT);
  digitalWrite(PIN_WIFI_ENABLE, LOW); // Active LOW = enable RF circuitry on XIAO ESP32-C6
  Serial.println("[Radio] RF Switch power enabled (GPIO 3 = LOW).");
#endif
#if defined(PIN_WIFI_ANT_CONFIG)
  pinMode(PIN_WIFI_ANT_CONFIG, OUTPUT);
  s_prefs.begin("screentinker", true);
  uint8_t antMode = s_prefs.getUChar("wifi_ant", 0);
  s_prefs.end();
  digitalWrite(PIN_WIFI_ANT_CONFIG, antMode ? HIGH : LOW); // 0 = internal ceramic, 1 = external u.FL
  Serial.printf("[Radio] Antenna set to %s (GPIO 14 = %d).\n", antMode ? "external" : "internal ceramic", antMode ? 1 : 0);
#endif
#if defined(PIN_WIFI_ENABLE) || defined(PIN_WIFI_ANT_CONFIG)
  delay(100);
#endif

#if defined(PIN_PWR_HOLD) && (PIN_PWR_HOLD >= 0)
  gpio_hold_dis((gpio_num_t)PIN_PWR_HOLD);
  pinMode(PIN_PWR_HOLD, OUTPUT);
  digitalWrite(PIN_PWR_HOLD, HIGH);
#endif
#if defined(PIN_PWR_LOCK) && (PIN_PWR_LOCK >= 0)
  gpio_hold_dis((gpio_num_t)PIN_PWR_LOCK);
  pinMode(PIN_PWR_LOCK, OUTPUT);
  digitalWrite(PIN_PWR_LOCK, HIGH);
#endif
#if defined(PIN_CHG_EN) && (PIN_CHG_EN >= 0)
  gpio_hold_dis((gpio_num_t)PIN_CHG_EN);
  pinMode(PIN_CHG_EN, OUTPUT);
  digitalWrite(PIN_CHG_EN, LOW); // Active LOW: enables BQ25616 battery charging
#endif
#if defined(PIN_CHG_STAT) && (PIN_CHG_STAT >= 0)
  pinMode(PIN_CHG_STAT, INPUT_PULLUP);
#endif

#if defined(PIN_SD_CS) && (PIN_SD_CS >= 0)
  gpio_hold_dis((gpio_num_t)PIN_SD_CS);
  pinMode(PIN_SD_CS, OUTPUT);
  digitalWrite(PIN_SD_CS, HIGH);
#endif
#if defined(PIN_SD_EN) && (PIN_SD_EN >= 0)
  gpio_hold_dis((gpio_num_t)PIN_SD_EN);
  pinMode(PIN_SD_EN, OUTPUT);
  digitalWrite(PIN_SD_EN, HIGH);
#endif
#if defined(PIN_SD_DETECT) && (PIN_SD_DETECT >= 0)
  gpio_hold_dis((gpio_num_t)PIN_SD_DETECT);
#endif

#if defined(PIN_EPD_PWR_EN) && (PIN_EPD_PWR_EN >= 0)
  gpio_hold_dis((gpio_num_t)PIN_EPD_PWR_EN);
  pinMode(PIN_EPD_PWR_EN, OUTPUT);
  digitalWrite(PIN_EPD_PWR_EN, HIGH);
#endif
#if defined(PIN_EPD_TFT_EN) && (PIN_EPD_TFT_EN >= 0)
  gpio_hold_dis((gpio_num_t)PIN_EPD_TFT_EN);
  pinMode(PIN_EPD_TFT_EN, OUTPUT);
  digitalWrite(PIN_EPD_TFT_EN, HIGH);
#endif
#if defined(PIN_EPD_ITE_EN) && (PIN_EPD_ITE_EN >= 0)
  gpio_hold_dis((gpio_num_t)PIN_EPD_ITE_EN);
  pinMode(PIN_EPD_ITE_EN, OUTPUT);
  digitalWrite(PIN_EPD_ITE_EN, HIGH);
#endif
#if defined(PIN_EPD_ENABLE) && (PIN_EPD_ENABLE >= 0)
  gpio_hold_dis((gpio_num_t)PIN_EPD_ENABLE);
  pinMode(PIN_EPD_ENABLE, OUTPUT);
  digitalWrite(PIN_EPD_ENABLE, HIGH);
#endif
#if defined(PIN_BATT_EN) && (PIN_BATT_EN >= 0)
  gpio_hold_dis((gpio_num_t)PIN_BATT_EN);
  pinMode(PIN_BATT_EN, OUTPUT);
  digitalWrite(PIN_BATT_EN, HIGH);
#endif

#if defined(PIN_TOUCH_EN) && (PIN_TOUCH_EN >= 0)
  gpio_hold_dis((gpio_num_t)PIN_TOUCH_EN);
#endif
#if defined(PIN_TOUCH_RST) && (PIN_TOUCH_RST >= 0)
  gpio_hold_dis((gpio_num_t)PIN_TOUCH_RST);
#endif
#if defined(PIN_BUZZER) && (PIN_BUZZER >= 0)
  gpio_hold_dis((gpio_num_t)PIN_BUZZER);
#endif

  // Buttons (Active LOW with internal pullup)
#if defined(PIN_BTN_OK) && (PIN_BTN_OK >= 0)
  gpio_hold_dis((gpio_num_t)PIN_BTN_OK);
  pinMode(PIN_BTN_OK, INPUT_PULLUP);
#endif
#if defined(PIN_BTN_UP) && (PIN_BTN_UP >= 0)
  gpio_hold_dis((gpio_num_t)PIN_BTN_UP);
  pinMode(PIN_BTN_UP, INPUT_PULLUP);
#endif
#if defined(PIN_BTN_DOWN) && (PIN_BTN_DOWN >= 0)
  gpio_hold_dis((gpio_num_t)PIN_BTN_DOWN);
  pinMode(PIN_BTN_DOWN, INPUT_PULLUP);
#endif

  delay(50);
}

// ─── Display Driver HAL (Multi-Panel Unified Abstraction) ───────────────────
static bool initDisplayPanel() {
#if defined(DEVICE_IS_LED_STRIP)
  return true;
#elif defined(DEVICE_IS_RGB_LCD)
  if (s_epdInitialized) return true;
  if (!lcd_driver_init()) {
    Serial.println("[LCD] Failed to initialize CrowPanel RGB LCD!");
    return false;
  }
  s_epdInitialized = true;
  return true;
#else
  if (s_epdInitialized && s_panel != NULL) return true;

  spi_bus_config_t bus_config = {};
  bus_config.mosi_io_num = PIN_EPD_MOSI;
#ifdef PIN_EPD_MISO
  bus_config.miso_io_num = PIN_EPD_MISO;
#else
  bus_config.miso_io_num = -1;
#endif
  bus_config.sclk_io_num = PIN_EPD_SCK;
  bus_config.quadwp_io_num = -1;
  bus_config.quadhd_io_num = -1;
  bus_config.data4_io_num = -1;
  bus_config.data5_io_num = -1;
  bus_config.data6_io_num = -1;
  bus_config.data7_io_num = -1;
  bus_config.max_transfer_sz = EPD_BUFFER_SIZE;

  esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus_config, SPI_DMA_CH_AUTO);
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
    Serial.printf("[EPD] spi_bus_initialize error: %s\n", esp_err_to_name(err));
    return false;
  }

  spi_device_interface_config_t device_config = {};
  device_config.clock_speed_hz = 10 * 1000 * 1000;
  device_config.mode = 0;
  device_config.spics_io_num = PIN_EPD_CS;
  device_config.queue_size = 1;
#if defined(DEVICE_RETERMINAL_STICKY)
  device_config.flags = SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_3WIRE;
#endif

  err = spi_bus_add_device(SPI2_HOST, &device_config, &s_spi_device);
  if (err != ESP_OK) {
    Serial.printf("[EPD] spi_bus_add_device error: %s\n", esp_err_to_name(err));
    return false;
  }

  gpio_install_isr_service(0);

  seeed_epaper_panel_config_t panel_config = {};
  panel_config.spi_handle = s_spi_device;
#ifdef PIN_EPD_DC
  panel_config.pin_dc = (gpio_num_t)PIN_EPD_DC;
#else
  panel_config.pin_dc = GPIO_NUM_NC;
#endif
  panel_config.pin_cs = (gpio_num_t)PIN_EPD_CS;
  panel_config.pin_rst = (gpio_num_t)PIN_EPD_RST;
  panel_config.pin_busy = (gpio_num_t)PIN_EPD_BUSY;
#ifdef PIN_EPD_ENABLE
  panel_config.pin_enable = (gpio_num_t)PIN_EPD_ENABLE;
#else
  panel_config.pin_enable = GPIO_NUM_NC;
#endif
#ifdef PIN_EPD_CS1
  panel_config.pin_cs1 = (gpio_num_t)PIN_EPD_CS1;
#else
  panel_config.pin_cs1 = GPIO_NUM_NC;
#endif
  panel_config.busy_timeout_ms = DEVICE_FULL_REFRESH_TIME_MS + 2000;
  panel_config.reset_low_ms = 10;
  panel_config.reset_high_ms = 10;
  panel_config.busy_level = 1;
  panel_config.enable_level = 1;
  panel_config.mirror_x = (DEVICE_PANEL_MIRROR_X != 0);

  err = seeed_epaper_new_panel((seeed_epaper_panel_model_t)DEVICE_PANEL_MODEL, &panel_config, &s_panel);
  if (err != ESP_OK) {
    Serial.printf("[EPD] seeed_epaper_new_panel error: %s\n", esp_err_to_name(err));
    return false;
  }

  seeed_epaper_panel_model_t activeModel = (seeed_epaper_panel_model_t)DEVICE_PANEL_MODEL;
  seeed_epaper_panel_get_model(s_panel, &activeModel);
  const char* driverName = seeed_epaper_panel_get_driver_name(s_panel);

  s_epdInitialized = true;
  Serial.printf("[EPD] Display panel initialized (%s, driver: %s, model: %d).\n",
                DEVICE_PROFILE_NAME, driverName, (int)activeModel);
  Serial.printf("[EPD] Active display driver: %s\n", driverName);
  return true;
#endif
}

static size_t s_lastFrameBytes = 0;

static bool renderRotatedBuffer(const uint8_t* rotatedBuf, bool fastPartial = false, uint8_t colorMode = DEVICE_COLOR_MODE) {
#if defined(DEVICE_IS_LED_STRIP)
  if (!rotatedBuf) return false;
  size_t bytesToShow = (s_lastFrameBytes > 0) ? s_lastFrameBytes : (led_driver_get_count() * 3);
  anim_stop();   // a cached still or a status screen replaces any animation
  return led_driver_show_rgb(rotatedBuf, bytesToShow, led_config_color_order());
#elif defined(DEVICE_IS_RGB_LCD)
  if (!initDisplayPanel()) return false;
  if (!rotatedBuf) return false;
  if (colorMode == COLOR_MODE_1BPP_MONO) {
    return lcd_driver_draw_mono_buffer(rotatedBuf, EPD_WIDTH, EPD_HEIGHT, 0x0000, 0xFFFF);
  }
  size_t bytesToShow = (s_lastFrameBytes > 0) ? s_lastFrameBytes : EPD_BUFFER_SIZE;
  return lcd_driver_draw_rgb565(rotatedBuf, bytesToShow);
#else
  if (!initDisplayPanel()) return false;

  float ambientTemp = 0.0f, ambientHumidity = 0.0f;
  if (s_panel && sht40_read(&ambientTemp, &ambientHumidity)) {
    seeed_epaper_panel_set_external_temperature(s_panel, ambientTemp);
  }

  const seeed_epaper_area_t full_screen = {0, 0, (uint16_t)EPD_WIDTH, (uint16_t)EPD_HEIGHT};
  uint32_t refStart = millis();

  seeed_epaper_refresh_mode_t mode = SEEED_EPAPER_REFRESH_FULL;
  if (fastPartial && DEVICE_SUPPORTS_PARTIAL_REFRESH) {
    mode = SEEED_EPAPER_REFRESH_PARTIAL;
  }

  esp_err_t refErr = ESP_OK;
  if (colorMode == COLOR_MODE_GRAY4) {
    size_t stride = (EPD_WIDTH + 3) / 4;
    refErr = seeed_epaper_panel_write_bitmap_gray4(s_panel, &full_screen, rotatedBuf, stride);
    if (refErr == ESP_OK) {
      refErr = seeed_epaper_panel_commit(s_panel, &full_screen, SEEED_EPAPER_REFRESH_GRAY4);
      // Gray4 OTP waveform provides full-panel agitation, naturally resetting the ghosting cadence
      rtc_consecutivePartialCount = 0;
    }
  } else {
    seeed_epaper_pixel_format_t pixel_fmt = SEEED_EPAPER_PIXEL_FORMAT_MONO1_MSB;
    size_t stride = EPD_WIDTH / 8;
    if (colorMode == COLOR_MODE_GRAY16) {
      pixel_fmt = SEEED_EPAPER_PIXEL_FORMAT_GRAY16;
      stride = (EPD_WIDTH + 1) / 2;
    } else if (colorMode == COLOR_MODE_SPECTRA6) {
      pixel_fmt = SEEED_EPAPER_PIXEL_FORMAT_SPECTRA6;
      stride = (EPD_WIDTH + 1) / 2;
    }

    refErr = seeed_epaper_panel_refresh_area(
      s_panel,
      &full_screen,
      rotatedBuf,
      stride,
      pixel_fmt,
      mode
    );
  }

  uint32_t refElapsed = millis() - refStart;
  Serial.printf("[EPD] Refresh (%s, mode=%d) completed in %u ms (result: %s)%s\n",
                (colorMode == COLOR_MODE_GRAY4) ? "GRAY4" : ((mode == SEEED_EPAPER_REFRESH_PARTIAL) ? "PARTIAL" : "FULL"),
                (int)colorMode, refElapsed, esp_err_to_name(refErr),
                (colorMode == COLOR_MODE_GRAY4) ? " [OTP agitation waveform, clean cycle reset]" : "");
  return refErr == ESP_OK;
#endif
}

static Language s_currentLang = LANG_EN;
static uint8_t s_wifiTxPowerLevel = 0; // 0 = MAX (19.5 dBm), 1 = MED (15 dBm), 2 = LOW (11 dBm)

#if DEVICE_SUPPORTS_IMU
static bool s_hasImu = true;
#else
static bool s_hasImu = false;
#endif

#if !DEVICE_SUPPORTS_IMU && (EPD_HEIGHT > EPD_WIDTH)
static OrientationMode s_orientationMode = ORIENT_MODE_PORTRAIT;
static int s_activeOrientation = ORIENTATION_PORTRAIT_90;
#else
static OrientationMode s_orientationMode = ORIENT_MODE_LANDSCAPE;
static int s_activeOrientation = ORIENTATION_LANDSCAPE_0;
#endif
static int s_pendingOrientation = -1;
static uint32_t s_pendingOrientationStart = 0;
static uint32_t s_lastImuCheckMillis = 0;
static bool s_imuDebugScreen = false;

// ─── OTA Rollback & Verification Failure Tracking ────────────────────────────
static int s_otaVerifyFailures = 0;
static uint32_t s_bootMillis = 0;

static void checkOtaVerificationFailure(const char* reason) {
  OtaState st;
  ota_get_state(&st);
  if (!st.is_pending_verification) {
    return;
  }
  s_otaVerifyFailures++;
  uint32_t elapsed = (s_bootMillis > 0) ? (millis() - s_bootMillis) : 0;
  Serial.printf("[OTA] Verification failure #%d: %s (elapsed %u ms)\n", s_otaVerifyFailures, reason, elapsed);
  if (s_otaVerifyFailures >= 3 || elapsed > 90000) {
    Serial.println("[OTA] Critical: Pending verification failed (>=3 consecutive failures or >90s elapsed). Rolling back...");
    ota_rollback_and_reboot();
  }
}

void showImuDebugLetterScreen(int orient) {
  if (!s_rawBuffer || !s_rotatedBuffer) return;
  int16_t ax = 0, ay = 0, az = 0;
  imu_read_accel(&ax, &ay, &az);
  char letter = 'A' + (orient >= 0 && orient <= 3 ? orient : 0);

  Serial.println("\n************************************************************");
  Serial.printf(">>> [IMU DEBUG] DISPLAYING DEBUG SCREEN LETTER '%c'\n", letter);
  Serial.printf(">>> [IMU DEBUG] ID: %d, ax=%d, ay=%d, az=%d\n", orient, (int)ax, (int)ay, (int)az);
  Serial.println("************************************************************\n");

  // Sticky PCB axes / orientation mapping:
  // - USB port to the left:  ORIENTATION_LANDSCAPE_0 (0°) -> Letter A (upright)
  // - USB port pointing down: ORIENTATION_PORTRAIT_90 (90°) -> Letter B (upright)
  // - USB port to the right: ORIENTATION_LANDSCAPE_180 (180°) -> Letter C (upright)
  // - USB port pointing up:   ORIENTATION_PORTRAIT_270 (270°) -> Letter D (upright)
  if (orient == ORIENTATION_PORTRAIT_90 || orient == ORIENTATION_PORTRAIT_270) {
    gfx_set_screen_dimensions(EPD_HEIGHT, EPD_WIDTH); // 480 x 800
    renderImuDebugScreen(s_rawBuffer, orient, ax, ay, az);
    gfx_set_screen_dimensions(EPD_WIDTH, EPD_HEIGHT); // Restore 800 x 480
    bool flip = (orient == ORIENTATION_PORTRAIT_270);
    rotate_mono_portrait(s_rawBuffer, s_rotatedBuffer, EPD_HEIGHT, EPD_WIDTH, flip);
  } else {
    // Landscape 0 and Landscape 180 both use panel scan-direction rotation
    renderImuDebugScreen(s_rawBuffer, orient, ax, ay, az);
    rotate_mono_180(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT);
  }

  renderRotatedBuffer(s_rotatedBuffer, false, COLOR_MODE_1BPP_MONO);
}

void showSplashScreen(const char* version, const char* statusMsg) {
#if defined(DEVICE_IS_LED_STRIP)
  oled_show_status("ScreenTinker", 0, 0, 0, statusMsg ? statusMsg : "Starting...");
  led_driver_pulse_status(0.2f, 0, 150, 255);
#else
  if (!s_rawBuffer || !s_rotatedBuffer) return;
  Serial.printf("[Display] Rendering Splash Screen (v%s, %s)...\n", version ? version : FIRMWARE_VERSION, statusMsg ? statusMsg : "");
  renderSplashScreen(s_rawBuffer, version, statusMsg, s_currentLang);
  rotate_mono_180(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT);
  renderRotatedBuffer(s_rotatedBuffer, false, COLOR_MODE_1BPP_MONO);
#endif
}

void showOnboardingScreen(Language lang = LANG_EN) {
  s_currentLang = lang;
#if defined(DEVICE_IS_LED_STRIP)
  oled_show_wifi("ScreenTinker-Setup", "Connect via WiFi");
  led_driver_pulse_status(0.3f, 0, 150, 255);
#else
  if (!s_rawBuffer || !s_rotatedBuffer) return;
  Serial.println("[Display] Rendering Onboarding Screen on E-Paper...");
  renderOnboardingScreen(s_rawBuffer, lang);
  rotate_mono_180(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT);
  renderRotatedBuffer(s_rotatedBuffer, false, COLOR_MODE_1BPP_MONO);
#endif
}

void showNoWifiScreen(Language lang = LANG_EN) {
  s_currentLang = lang;
#if defined(DEVICE_IS_LED_STRIP)
  oled_show_wifi(g_wifiSsid.c_str(), "Connection Failed");
  led_driver_pulse_status(0.1f, 255, 0, 0);
#else
  if (!s_rawBuffer || !s_rotatedBuffer) return;
  Serial.println("[Display] Rendering No Wi-Fi Screen on E-Paper...");
  renderNoWifiScreen(s_rawBuffer, g_wifiSsid.c_str(), lang);
  rotate_mono_180(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT);
  renderRotatedBuffer(s_rotatedBuffer, false, COLOR_MODE_1BPP_MONO);
#endif
}

void showEmptyPlaylistScreen(const char* deviceName = "", Language lang = LANG_EN) {
  s_currentLang = lang;
#if defined(DEVICE_IS_LED_STRIP)
  oled_show_status(deviceName, 0, 0, WiFi.RSSI(), "Empty Playlist");
  anim_stop();
  led_driver_clear();
#else
  if (!s_rawBuffer || !s_rotatedBuffer) return;
  Serial.printf("[Display] Rendering Empty Playlist Screen for '%s' on E-Paper...\n", deviceName ? deviceName : "");
  renderEmptyPlaylistScreen(s_rawBuffer, deviceName, g_serverUrl.c_str(), lang);
  rotate_mono_180(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT);
  renderRotatedBuffer(s_rotatedBuffer, false, COLOR_MODE_1BPP_MONO);
#endif
}

void showOtaUpdateScreen(const char* statusMsg = nullptr, Language lang = LANG_EN) {
  s_currentLang = lang;
#if defined(DEVICE_IS_LED_STRIP)
  oled_show_status("ScreenTinker", 0, 0, WiFi.RSSI(), statusMsg ? statusMsg : "Updating OTA...");
  led_driver_pulse_status(0.5f, 255, 200, 0);
#else
  if (!s_rawBuffer || !s_rotatedBuffer) return;
  Serial.println("[Display] Rendering OTA Update Screen on E-Paper...");
  renderOtaUpdateScreen(s_rawBuffer, statusMsg, lang);
  rotate_mono_180(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT);
  renderRotatedBuffer(s_rotatedBuffer, false, COLOR_MODE_1BPP_MONO);
#endif
}

static String s_activePairingCode = "";
static String s_activePairingDeviceId = "";
static String s_activeClaimSecret = "";

void showPairingCodeScreen(const char* code, Language lang = LANG_EN) {
  s_currentLang = lang;
  Serial.println();
  Serial.println("====================================================");
  Serial.println("            SCREENTINKER PAIRING CODE");
  Serial.printf("                  >>> %s <<<\n", code ? code : "WAITING");
  Serial.println("  Enter this 6-digit code in your ScreenTinker UI");
  Serial.printf("  Server: %s\n", g_serverUrl.c_str());
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("  Device IP: %s\n", WiFi.localIP().toString().c_str());
  }
  Serial.println("====================================================");
  Serial.println();

#if defined(DEVICE_IS_LED_STRIP)
  oled_show_pairing(code, g_serverUrl.c_str(), (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString().c_str() : "No Wi-Fi");
  led_driver_pulse_status(0.5f, 255, 140, 0);
#else
  if (!s_rawBuffer || !s_rotatedBuffer) return;
  Serial.printf("[Display] Rendering Pairing Code Screen (Code: %s)...\n", code ? code : "");
  renderPairingCodeScreen(s_rawBuffer, code, g_serverUrl.c_str(), lang);
  rotate_mono_180(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT);
  renderRotatedBuffer(s_rotatedBuffer, false, COLOR_MODE_1BPP_MONO);
#endif
}

// ─── Refresh Mode Policy ──────────────────────────────────────────────────────
#define REFRESH_MODE_SMART_PARTIAL 0
#define REFRESH_MODE_ALWAYS_FULL   1

static uint8_t s_refreshMode = REFRESH_MODE_SMART_PARTIAL;
// Number of consecutive partial refreshes before a full clean cycle (6:1 ghosting mitigation)
static const uint8_t s_partialRefreshLimit = 6;

static uint8_t s_criticalBatteryPct = CRITICAL_BATTERY_SHUTDOWN_PCT;

#if defined(DEVICE_IS_LED_STRIP) || defined(DEVICE_IS_RGB_LCD)
const bool DEFAULT_WIFI_ALWAYS_ON = true;
#else
const bool DEFAULT_WIFI_ALWAYS_ON = false;
#endif

static bool s_wifiAlwaysOn = DEFAULT_WIFI_ALWAYS_ON;

static bool s_inSystemMenu = false;
static bool s_inStatusScreen = false;
static bool s_inWifiPowerMenu = false;
static bool s_inAdvancedResetMenu = false;
static uint8_t s_confirmAction = 0; // 0 = none, 1 = unpair, 2 = factory reset
static int s_menuSelection = 0;
static int s_wifiPowerSelection = 0;
static int s_advancedSelection = 0;
static uint32_t s_menuOpenMillis = 0;

void showSystemMenu(int selectedIndex, bool fastPartial = false) {
  if (!s_rawBuffer || !s_rotatedBuffer) return;
#if DEVICE_SUPPORTS_TOUCH
  touch_wake();
#endif
  int battPct = readBatteryPercent();
  bool charging = isBatteryCharging();
  bool usb = isUsbPowerConnected();
  Serial.printf("[Display] Rendering System Menu (Item: %d, Fast: %d, Lang: %s, TxPwr: %d, OrientMode: %d, RefreshMode: %d, Batt: %d%%)...\n",
                selectedIndex, fastPartial ? 1 : 0, (s_currentLang == LANG_DE) ? "DE" : "EN", s_wifiTxPowerLevel, (int)s_orientationMode, s_refreshMode, battPct);
  renderSystemMenu(s_rawBuffer, selectedIndex, s_currentLang, s_wifiTxPowerLevel, (uint8_t)s_orientationMode, s_hasImu, battPct, charging, usb, s_refreshMode, DEVICE_SUPPORTS_PARTIAL_REFRESH);
  rotate_mono_180(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT);
  renderRotatedBuffer(s_rotatedBuffer, fastPartial, COLOR_MODE_1BPP_MONO);
}

void showWifiPowerMenu(int selectedIndex, bool fastPartial = false) {
  if (!s_rawBuffer || !s_rotatedBuffer) return;
#if DEVICE_SUPPORTS_TOUCH
  touch_wake();
#endif
  int battPct = readBatteryPercent();
  bool charging = isBatteryCharging();
  bool usb = isUsbPowerConnected();
#if defined(DEVICE_IS_LED_STRIP) || defined(DEVICE_IS_RGB_LCD)
  bool hasBattery = false;
#else
  bool hasBattery = true;
#endif
  Serial.printf("[Display] Rendering Wi-Fi & Power Menu (Item: %d, TxPwr: %d, BattCutoff: %d%%)...\n",
                selectedIndex, s_wifiTxPowerLevel, s_criticalBatteryPct);
  renderWifiPowerMenu(s_rawBuffer, selectedIndex, s_currentLang, s_wifiTxPowerLevel, s_criticalBatteryPct, hasBattery, battPct, charging, usb);
  rotate_mono_180(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT);
  renderRotatedBuffer(s_rotatedBuffer, fastPartial, COLOR_MODE_1BPP_MONO);
}

void showAdvancedResetMenu(int selectedIndex, uint8_t confirmAction = 0, bool fastPartial = false) {
  if (!s_rawBuffer || !s_rotatedBuffer) return;
#if DEVICE_SUPPORTS_TOUCH
  touch_wake();
#endif
  int battPct = readBatteryPercent();
  bool charging = isBatteryCharging();
  bool usb = isUsbPowerConnected();
  Serial.printf("[Display] Rendering Advanced & Reset Menu (Item: %d, Confirm: %d)...\n", selectedIndex, confirmAction);
  renderAdvancedResetMenu(s_rawBuffer, selectedIndex, s_currentLang, confirmAction, battPct, charging, usb);
  rotate_mono_180(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT);
  renderRotatedBuffer(s_rotatedBuffer, fastPartial, COLOR_MODE_1BPP_MONO);
}

static String s_lastIp = "";
static int s_lastRssi = 0;

void showStatusInfoScreen() {
  if (!s_rawBuffer || !s_rotatedBuffer) return;
  Serial.println("[Display] Rendering Status & Info Screen...");
  String currentIp = s_lastIp;
  int currentRssi = s_lastRssi;
  if (WiFi.status() == WL_CONNECTED) {
    currentIp = WiFi.localIP().toString();
    currentRssi = WiFi.RSSI();
  }
  float curT = -999.0f;
  float curH = -1.0f;
  sht40_read(&curT, &curH);
  int battPct = readBatteryPercent();
  bool charging = isBatteryCharging();
  bool usb = isUsbPowerConnected();

  renderStatusInfoScreen(
    s_rawBuffer,
    currentIp.c_str(),
    g_wifiSsid.c_str(),
    currentRssi,
    g_serverUrl.c_str(),
    g_deviceId.c_str(),
    FIRMWARE_VERSION,
    s_currentLang,
    curT,
    curH,
    battPct,
    charging,
    usb
  );
  rotate_mono_180(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT);
  renderRotatedBuffer(s_rotatedBuffer, false, COLOR_MODE_1BPP_MONO);
}

// ─── Adaptive Deep Sleep & RTC State ──────────────────────────────────────────
RTC_DATA_ATTR int      rtc_unchangedCycles   = 0;
RTC_DATA_ATTR int      rtc_currentItemIndex  = 0;
RTC_DATA_ATTR uint32_t rtc_lastSyncIntervalS = 30;
// 66 chars: the server ETag is a quoted 64-hex SHA-256. At 64 it was truncated, never matched,
// and every poll downloaded the full frame again (no 304s ever).
RTC_DATA_ATTR char     rtc_lastEtag[80]      = {0};
#if defined(DEVICE_IS_LED_STRIP)
static size_t s_animBudgetSent = 0;   // X-ST-Animation-Budget on the request in flight
// Power schedule (X-ST-Power-State: scheduled_off). An e-paper panel keeps its picture unpowered,
// so it only sleeps; WS2812s keep showing their last colours, so an LED wall has to be blanked.
static bool s_ledScheduledOff = false;
#endif

static bool     s_inInteractiveMode      = false;
static uint32_t s_interactiveUntilMillis = 0;

void enterDeepSleepWithWakeup(uint32_t sleepSeconds) {
  if (sleepSeconds < 5) sleepSeconds = 5;

  Serial.printf("\n[Power] Entering Deep Sleep for %u seconds (Adaptive 304 Count: %d)...\n",
                sleepSeconds, rtc_unchangedCycles);
  Serial.println("[Power] Wakeup: RTC Timer OR Buttons (OK / UP / DOWN). Standby ~15 µA.");

  // Controller Deep Sleep
  if (s_panel) {
    seeed_epaper_panel_sleep(s_panel);
  }

  // Release display power boost circuit
#ifdef PIN_EPD_PWR_EN
  digitalWrite(PIN_EPD_PWR_EN, LOW);
#endif
#ifdef PIN_EPD_TFT_EN
  digitalWrite(PIN_EPD_TFT_EN, LOW);
#endif
#ifdef PIN_EPD_ITE_EN
  digitalWrite(PIN_EPD_ITE_EN, LOW);
#endif
#ifdef PIN_EPD_ENABLE
  digitalWrite(PIN_EPD_ENABLE, LOW);
#endif
  delay(10);

  // Maintain board power latches across deep sleep
#if defined(PIN_PWR_HOLD) && (PIN_PWR_HOLD >= 0)
  gpio_hold_en((gpio_num_t)PIN_PWR_HOLD);
#endif
#if defined(PIN_PWR_LOCK) && (PIN_PWR_LOCK >= 0)
  gpio_hold_en((gpio_num_t)PIN_PWR_LOCK);
#endif
#if defined(PIN_CHG_EN) && (PIN_CHG_EN >= 0)
  gpio_hold_en((gpio_num_t)PIN_CHG_EN);
#endif
#if !defined(SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP) || !SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP
  gpio_deep_sleep_hold_en();
#endif

  // 1. Timer Wakeup
  esp_sleep_enable_timer_wakeup((uint64_t)sleepSeconds * 1000000ULL);

  // 2. Button Wakeup (OK, UP, DOWN on active LOW pins)
  uint64_t btn_mask = 0;
#if defined(PIN_BTN_OK) && (PIN_BTN_OK >= 0)
  btn_mask |= (1ULL << PIN_BTN_OK);
#endif
#if defined(PIN_BTN_UP) && (PIN_BTN_UP >= 0)
  btn_mask |= (1ULL << PIN_BTN_UP);
#endif
#if defined(PIN_BTN_DOWN) && (PIN_BTN_DOWN >= 0)
  btn_mask |= (1ULL << PIN_BTN_DOWN);
#endif
  if (btn_mask != 0) {
#if defined(SOC_PM_SUPPORT_EXT1_WAKEUP) && SOC_PM_SUPPORT_EXT1_WAKEUP
    esp_sleep_enable_ext1_wakeup(btn_mask, ESP_EXT1_WAKEUP_ANY_LOW);
#elif defined(SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP) && SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
    esp_deep_sleep_enable_gpio_wakeup(btn_mask, ESP_GPIO_WAKEUP_GPIO_LOW);
#endif
  }

#if DEVICE_SUPPORTS_TOUCH
  touch_sleep();
#endif

  Serial.flush();
  esp_deep_sleep_start();
}

static uint32_t s_nextSyncMillis = 0;

void scheduleNextSync(uint32_t sleepSeconds) {
#if defined(DEVICE_IS_LED_STRIP) || defined(DEVICE_IS_RGB_LCD)
  Serial.printf("\n[Power] Mains/Continuous Mode (LED/LCD). Staying awake (Wi-Fi %s). Next sync in %u s.\n",
                s_wifiAlwaysOn ? "Always-On" : "Power-Save", sleepSeconds);
  s_nextSyncMillis = millis() + (sleepSeconds * 1000UL);
  return;
#else
  if (isUsbPowerConnected() || s_wifiAlwaysOn) {
    Serial.printf("\n[Power] Mains/Always-On Mode. Staying awake (Wi-Fi %s). Next sync in %u s.\n",
                  s_wifiAlwaysOn ? "Always-On" : "Power-Save", sleepSeconds);
    s_nextSyncMillis = millis() + (sleepSeconds * 1000UL);
    return;
  }
  enterDeepSleepWithWakeup(sleepSeconds);
#endif
}

void powerOffDevice(bool batteryDepleted = false) {
  Serial.println("\n=============================================");
  if (batteryDepleted) {
    Serial.printf("  [Power] CRITICAL: BATTERY DEPLETED (<= %d%%)\n", s_criticalBatteryPct);
    Serial.println("  [Power] RENDERING SHUTDOWN SCREEN & CUTTING POWER");
  } else {
    Serial.println("  [Power] RENDERING SHUTDOWN SCREEN & POWERING OFF");
  }
  Serial.println("=============================================");
  
  // Render dedicated Power Off / Battery Depleted screen on E-Paper so user knows the device is off
  if (s_rawBuffer && s_rotatedBuffer) {
    renderPowerOffScreen(s_rawBuffer, s_currentLang, batteryDepleted);
    rotate_mono_180(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT);
    renderRotatedBuffer(s_rotatedBuffer, false, COLOR_MODE_1BPP_MONO);
  }

  delay(200);

  // Controller Deep Sleep
  if (s_panel) {
    seeed_epaper_panel_sleep(s_panel);
  }

  // Release display power boost circuit
#ifdef PIN_EPD_PWR_EN
  digitalWrite(PIN_EPD_PWR_EN, LOW);
#endif
#ifdef PIN_EPD_TFT_EN
  digitalWrite(PIN_EPD_TFT_EN, LOW);
#endif
#ifdef PIN_EPD_ITE_EN
  digitalWrite(PIN_EPD_ITE_EN, LOW);
#endif
#ifdef PIN_EPD_ENABLE
  digitalWrite(PIN_EPD_ENABLE, LOW);
#endif
#ifdef PIN_BATT_EN
  digitalWrite(PIN_BATT_EN, LOW);
#endif
  delay(50);
  
  // Release hardware power latches (cuts battery power on battery mode)
#if defined(PIN_PWR_HOLD) && (PIN_PWR_HOLD >= 0)
  digitalWrite(PIN_PWR_HOLD, LOW);
#endif
#if defined(PIN_PWR_LOCK) && (PIN_PWR_LOCK >= 0)
  digitalWrite(PIN_PWR_LOCK, LOW);
#endif
#if defined(PIN_CHG_EN) && (PIN_CHG_EN >= 0)
  digitalWrite(PIN_CHG_EN, LOW);
  gpio_hold_en((gpio_num_t)PIN_CHG_EN);
#endif
  
  // If battery is depleted, do NOT enable OK button wakeup because waking with 0% battery drains the cell further
  // Only wake up when plugged into USB or external power!
  if (!batteryDepleted) {
#if defined(PIN_BTN_OK) && (PIN_BTN_OK >= 0)
#if defined(SOC_PM_SUPPORT_EXT0_WAKEUP) && SOC_PM_SUPPORT_EXT0_WAKEUP
    esp_sleep_enable_ext0_wakeup((gpio_num_t)PIN_BTN_OK, 0);
#elif defined(SOC_PM_SUPPORT_EXT1_WAKEUP) && SOC_PM_SUPPORT_EXT1_WAKEUP
    esp_sleep_enable_ext1_wakeup(1ULL << PIN_BTN_OK, ESP_EXT1_WAKEUP_ANY_LOW);
#elif defined(SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP) && SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
    esp_deep_sleep_enable_gpio_wakeup(1ULL << PIN_BTN_OK, ESP_GPIO_WAKEUP_GPIO_LOW);
#endif
#endif
    Serial.println("[Power] Power latch released. Entering Deep Sleep (Press OK to wake)...");
  } else {
    Serial.println("[Power] Power latch released. Entering Deep Sleep (Connect USB-C to charge & wake)...");
  }
  
  delay(100);
#if DEVICE_SUPPORTS_TOUCH
  touch_sleep();
#endif
  esp_deep_sleep_start();
}

static bool checkCriticalBatteryAndShutdown() {
  if (isUsbPowerConnected()) return false;
  int batt = readBatteryPercent();
  if (batt >= 0 && batt <= s_criticalBatteryPct) {
    Serial.printf("\n[Power] CRITICAL: Battery depleted (%d%% <= %d%%) and no USB power! Triggering shutdown...\n", batt, s_criticalBatteryPct);
    powerOffDevice(true);
    return true;
  }
  return false;
}

bool registerAndStartPairing();
bool checkPairingStatus();
void fetchAndRender(bool forceFreshFetch = false, int requestedItemIndex = -1);

void redrawCurrentState() {
  if (s_imuDebugScreen) {
    showImuDebugLetterScreen(s_activeOrientation);
    return;
  }
  bool isConfigured = (g_wifiSsid.length() > 0 && g_wifiSsid != "Your-WiFi-SSID");
  bool isPaired = (isConfigured && g_deviceId.length() > 0 && g_deviceToken.length() > 0 && g_deviceId != "your-device-uuid");
  if (!isConfigured) {
    showOnboardingScreen(s_currentLang);
  } else if (!isPaired) {
    showPairingCodeScreen(s_activePairingCode.c_str(), s_currentLang);
  } else {
    fetchAndRender(false, s_currentItemIndex);
  }
}

// ─── NVS Configuration Management ─────────────────────────────────────────────
void loadConfigFromNVS() {
  s_prefs.begin("screentinker", false);
  g_wifiSsid    = s_prefs.getString("wifi_ssid", WIFI_SSID);
  g_wifiPass    = s_prefs.getString("wifi_pass", WIFI_PASSWORD);
  g_serverUrl   = s_prefs.getString("server_url", SCREENTINKER_HOST);
  g_deviceId    = s_prefs.getString("device_id", DEVICE_ID);
  g_deviceToken = s_prefs.getString("device_token", DEVICE_TOKEN);
  g_multiZone   = s_prefs.getBool("multi_zone", DEFAULT_MULTI_ZONE);
  uint8_t langCode = s_prefs.getUChar("lang", (uint8_t)LANG_EN);
  s_currentLang = (langCode == 1) ? LANG_DE : LANG_EN;
  s_wifiTxPowerLevel = s_prefs.getUChar("wifi_tx_pwr", 0);
  if (s_wifiTxPowerLevel > 2) s_wifiTxPowerLevel = 0;
#if !DEVICE_SUPPORTS_IMU && (EPD_HEIGHT > EPD_WIDTH)
  uint8_t defOrient = (uint8_t)ORIENT_MODE_PORTRAIT;
#else
  uint8_t defOrient = s_hasImu ? (uint8_t)ORIENT_MODE_AUTO : (uint8_t)ORIENT_MODE_LANDSCAPE;
#endif
  uint8_t savedOrient = s_prefs.getUChar("orient_mode", defOrient);
  if (!s_hasImu && savedOrient == ORIENT_MODE_AUTO) {
#if (EPD_HEIGHT > EPD_WIDTH)
    savedOrient = ORIENT_MODE_PORTRAIT;
#else
    savedOrient = ORIENT_MODE_LANDSCAPE;
#endif
  }
  if (savedOrient > 2) savedOrient = defOrient;
  s_orientationMode = (OrientationMode)savedOrient;
  if (s_orientationMode == ORIENT_MODE_LANDSCAPE) {
    s_activeOrientation = ORIENTATION_LANDSCAPE_0;
  } else if (s_orientationMode == ORIENT_MODE_PORTRAIT) {
    s_activeOrientation = ORIENTATION_PORTRAIT_90;
  }
  s_refreshMode = s_prefs.getUChar("refresh_mode", REFRESH_MODE_SMART_PARTIAL);
  if (s_refreshMode > 1) s_refreshMode = REFRESH_MODE_SMART_PARTIAL;
  s_criticalBatteryPct = s_prefs.getUChar("batt_cutoff", CRITICAL_BATTERY_SHUTDOWN_PCT);
  if (s_criticalBatteryPct != 3 && s_criticalBatteryPct != 5 && s_criticalBatteryPct != 10 && s_criticalBatteryPct != 15) {
    s_criticalBatteryPct = CRITICAL_BATTERY_SHUTDOWN_PCT;
  }
  s_wifiAlwaysOn = s_prefs.getBool("wifi_always_on", DEFAULT_WIFI_ALWAYS_ON);
  s_prefs.end();

  Serial.println("[Config] Loaded configuration from NVS/Defaults:");
  Serial.printf("  SSID:        %s\n", g_wifiSsid.c_str());
  Serial.printf("  Server:      %s\n", g_serverUrl.c_str());
  Serial.printf("  Device ID:   %s\n", g_deviceId.c_str());
  Serial.printf("  Token set:   %s\n", g_deviceToken.length() > 0 ? "YES" : "NO");
  Serial.printf("  Multi-Zone:  %s\n", g_multiZone ? "ENABLED" : "DISABLED");
  Serial.printf("  Wi-Fi Mode:  %s\n", s_wifiAlwaysOn ? "Always-On (Fast Sync)" : "Power-Save (Disconnect when idle)");
  Serial.printf("  Batt Cutoff: %d%%\n", s_criticalBatteryPct);
  Serial.printf("  Language:    %s\n", (s_currentLang == LANG_DE) ? "Deutsch (DE)" : "English (EN)");
  Serial.printf("  Wi-Fi TX:    %s\n", (s_wifiTxPowerLevel == 1) ? "15.0 dBm" : (s_wifiTxPowerLevel == 2) ? "11.0 dBm" : "19.5 dBm (MAX)");
  Serial.printf("  Refresh:     %s (limit: %d)\n", (s_refreshMode == REFRESH_MODE_SMART_PARTIAL) ? "Smart Partial [6:1]" : "Always Full", s_partialRefreshLimit);
  Serial.printf("  Orientation: %s\n", (s_orientationMode == ORIENT_MODE_AUTO) ? "Auto (IMU)" : (s_orientationMode == ORIENT_MODE_PORTRAIT) ? "Portrait" : "Landscape");
}

void stopCaptivePortal();

void saveConfigToNVS(const String& ssid, const String& pass, const String& server, const String& devId, const String& token, bool multiZone = false) {
  stopCaptivePortal();
  s_prefs.begin("screentinker", false);
  s_prefs.putString("wifi_ssid", ssid);
  s_prefs.putString("wifi_pass", pass);
  s_prefs.putString("server_url", server);
  s_prefs.putString("device_id", devId);
  s_prefs.putString("device_token", token);
  s_prefs.putBool("multi_zone", multiZone);
  s_prefs.end();

  g_wifiSsid = ssid;
  g_wifiPass = pass;
  g_serverUrl = server;
  g_deviceId = devId;
  g_deviceToken = token;
  g_multiZone = multiZone;
  cacheClear();
  Serial.printf("[Config] Configuration saved: SSID='%s', Server='%s', DeviceID='%s', MultiZone=%d\n",
                g_wifiSsid.c_str(), g_serverUrl.c_str(), g_deviceId.c_str(), g_multiZone ? 1 : 0);
}

void factoryResetNVS() {
  stopCaptivePortal();
  s_prefs.begin("screentinker", false);
  s_prefs.clear();
  s_prefs.end();
  cacheClear();
  Serial.println("[Config] NVS wiped! Resetting device in 1 second...");
  delay(1000);
  ESP.restart();
}

// ─── Captive Portal Implementation ───────────────────────────────────────────
static const char CAPTIVE_PORTAL_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>ScreenTinker Setup</title>
  <style>
    * { box-sizing: border-box; }
    body { font-family: system-ui, -apple-system, sans-serif; background: #0f172a; color: #f8fafc; margin: 0; padding: 20px; display: flex; justify-content: center; }
    .card { background: #1e293b; border-radius: 12px; padding: 24px; max-width: 440px; width: 100%; border: 1px solid #334155; box-shadow: 0 10px 25px rgba(0,0,0,0.5); }
    h1 { margin: 0 0 4px; font-size: 22px; color: #38bdf8; display: flex; align-items: center; gap: 8px; }
    p.sub { margin: 0 0 20px; color: #94a3b8; font-size: 14px; }
    label { display: block; font-weight: 600; font-size: 13px; margin: 14px 0 4px; color: #cbd5e1; }
    input, select { width: 100%; padding: 12px; border-radius: 8px; border: 1px solid #475569; background: #0f172a; color: #fff; font-size: 15px; }
    input:focus, select:focus { outline: none; border-color: #38bdf8; }
    .btn { margin-top: 24px; width: 100%; padding: 14px; border: none; border-radius: 8px; background: #0284c7; color: #fff; font-size: 16px; font-weight: 600; cursor: pointer; }
    .btn:hover { background: #0369a1; }
    .footer { margin-top: 16px; font-size: 12px; color: #64748b; text-align: center; }
  </style>
</head>
<body>
  <div class="card">
    <h1>🖥️ ScreenTinker Setup</h1>
    <p class="sub">Seeed Studio reTerminal Sticky Configuration</p>
    <form action="/save" method="POST">
      <label>Wi-Fi Network (SSID)</label>
      <input type="text" name="ssid" placeholder="MyHomeNetwork" required>
      <label>Wi-Fi Password</label>
      <input type="password" name="pass" placeholder="••••••••">
      <label>ScreenTinker Server URL</label>
      <input type="text" name="server" value="http://192.168.1.100:3001" placeholder="http://192.168.1.100:3001" required>
      <label>Layout / Rendering Mode</label>
      <select name="multizone">
        <option value="0">Standard (Fullscreen Slides & Widgets)</option>
        <option value="1">Multi-Zone Layouts</option>
      </select>
      <label>Orientation / Ausrichtung</label>
      <select name="orientation">
        <option value="1">Landscape / Querformat</option>
        <option value="2">Portrait / Hochformat</option>
        <option value="0">Auto (IMU Sensor)</option>
      </select>
      <button class="btn" type="submit">💾 Save & Connect / Speichern</button>
    </form>
    <div class="footer">reTerminal Series • E-Paper Display</div>
  </div>
</body>
</html>
)rawliteral";

void stopCaptivePortal();

static void handleCaptivePortalRoot() {
  if (!s_webServer) return;
  s_webServer->send(200, "text/html", CAPTIVE_PORTAL_HTML);
}

static bool s_pendingConfigSave = false;
static uint32_t s_pendingSaveMillis = 0;
static String s_pendingSsid = "";
static String s_pendingPass = "";
static String s_pendingServer = "";
static bool s_pendingMultiZone = false;
static uint8_t s_pendingOrient = 1;

static void handleCaptivePortalSave() {
  if (!s_webServer) return;
  String ssid = s_webServer->arg("ssid");
  String pass = s_webServer->arg("pass");
  String server = s_webServer->arg("server");
  String mzStr = s_webServer->arg("multizone");
  String orientArg = s_webServer->arg("orientation");

  ssid.trim();
  pass.trim();
  server.trim();

  if (ssid.length() == 0 || server.length() == 0) {
    s_webServer->send(400, "text/plain", "SSID and Server URL are required.");
    return;
  }

  s_pendingSsid = ssid;
  s_pendingPass = pass;
  s_pendingServer = server;
  s_pendingMultiZone = (mzStr == "1" || mzStr == "true");
  if (orientArg.length() > 0) {
    s_pendingOrient = orientArg.toInt();
    if (!s_hasImu && s_pendingOrient == 0) s_pendingOrient = 1;
    if (s_pendingOrient > 2) s_pendingOrient = 1;
  }
  s_pendingConfigSave = true;
  s_pendingSaveMillis = millis();

  String successHtml = "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width, initial-scale=1'><title>Saving...</title><style>body{font-family:system-ui;background:#0f172a;color:#fff;padding:40px;text-align:center;}.card{background:#1e293b;padding:30px;border-radius:12px;max-width:400px;margin:auto;border:1px solid #334155;}</style></head><body><div class='card'><h2>✅ Settings Saved!</h2><p>Connecting to <b>" + ssid + "</b> and pairing with ScreenTinker...</p><p>Please check your E-Paper display for the 6-digit code!</p></div></body></html>";
  s_webServer->send(200, "text/html", successHtml);
  Serial.printf("[CaptivePortal] Credentials received for SSID '%s', scheduling save & pairing in loop...\n", ssid.c_str());
}

void stopCaptivePortal() {
  if (!s_apModeActive) return;
  Serial.println("[CaptivePortal] Stopping SoftAP and WebServer...");
  if (s_webServer) {
    s_webServer->stop();
    delete s_webServer;
    s_webServer = nullptr;
  }
  s_dnsServer.stop();
  WiFi.softAPdisconnect(true);
  s_apModeActive = false;
  Serial.println("[CaptivePortal] SoftAP stopped.");
}

void startCaptivePortal() {
  if (s_apModeActive) return;

  Serial.println("\n[CaptivePortal] Initializing SoftAP 'ScreenTinker-Setup'...");
  WiFi.persistent(false);
  WiFi.disconnect();
  delay(100);
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);

  IPAddress apIP(192, 168, 4, 1);
  WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
  bool apSuccess = WiFi.softAP("ScreenTinker-Setup", "", 1, 0, 4);
  Serial.printf("[CaptivePortal] SoftAP started: %s (IP: %s)\n",
                apSuccess ? "SUCCESS" : "FAILED", WiFi.softAPIP().toString().c_str());

  s_dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  s_dnsServer.start(53, "*", apIP);

  if (s_webServer) delete s_webServer;
  s_webServer = new WebServer(80);

  s_webServer->on("/", HTTP_GET, handleCaptivePortalRoot);
  s_webServer->on("/save", HTTP_POST, handleCaptivePortalSave);
  s_webServer->on("/generate_204", HTTP_GET, handleCaptivePortalRoot);
  s_webServer->on("/hotspot-detect.html", HTTP_GET, handleCaptivePortalRoot);
  s_webServer->on("/ncsi.txt", HTTP_GET, handleCaptivePortalRoot);
  s_webServer->on("/connecttest.txt", HTTP_GET, handleCaptivePortalRoot);
  s_webServer->onNotFound(handleCaptivePortalRoot);

  s_webServer->begin();
  s_apModeActive = true;
  Serial.println("[CaptivePortal] SoftAP & WebServer active at http://192.168.4.1 (SSID: ScreenTinker-Setup)");
}

// ─── Network & Power Management ───────────────────────────────────────────────
void processSerialLine(const String& line);

static void pollSerialInput() {
  while (Serial.available() > 0) {
    s_inInteractiveMode = true;
    s_interactiveUntilMillis = millis() + 30000;
    String line = Serial.readStringUntil('\n');
    line.trim();
    if (line.length() > 0) {
      processSerialLine(line);
    }
  }
}

bool connectWiFi(uint32_t timeoutMs = 15000) {
  if (WiFi.status() == WL_CONNECTED) return true;
  if (g_wifiSsid.length() == 0 || g_wifiSsid == "Your-WiFi-SSID") {
    Serial.println("[WiFi] No valid SSID configured. Use Serial / Web-Flasher to configure.");
    return false;
  }

  Serial.printf("[WiFi] Connecting to '%s'...\n", g_wifiSsid.c_str());
#if defined(PIN_WIFI_ENABLE)
  pinMode(PIN_WIFI_ENABLE, OUTPUT);
  digitalWrite(PIN_WIFI_ENABLE, LOW); // Active LOW: powers on RF frontend switch on XIAO ESP32-C6!
#endif
#if defined(PIN_WIFI_ANT_CONFIG)
  pinMode(PIN_WIFI_ANT_CONFIG, OUTPUT);
  s_prefs.begin("screentinker", true);
  uint8_t currentAnt = s_prefs.getUChar("wifi_ant", 0);
  s_prefs.end();
  digitalWrite(PIN_WIFI_ANT_CONFIG, currentAnt ? HIGH : LOW);
#endif
#if defined(PIN_WIFI_ENABLE) || defined(PIN_WIFI_ANT_CONFIG)
  delay(100);
#endif

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);

#if defined(CONFIG_IDF_TARGET_ESP32C6) || defined(ARDUINO_XIAO_ESP32C6)
  wifi_country_t country = {
      .cc = "DE",
      .schan = 1,
      .nchan = 13,
      .max_tx_power = 20,
      .policy = WIFI_COUNTRY_POLICY_MANUAL
  };
  esp_wifi_set_country(&country);
  esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N | WIFI_PROTOCOL_11AX);
#endif

  wifi_power_t pwrEnum = (s_wifiTxPowerLevel == 1) ? WIFI_POWER_15dBm :
                         (s_wifiTxPowerLevel == 2) ? WIFI_POWER_11dBm : WIFI_POWER_19_5dBm;
  WiFi.setTxPower(pwrEnum);
  WiFi.setSleep(false);

  if (g_wifiPass.length() > 0) {
    WiFi.begin(g_wifiSsid.c_str(), g_wifiPass.c_str());
  } else {
    WiFi.begin(g_wifiSsid.c_str());
  }

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED) {
    delay(300);
    pollSerialInput();
    Serial.print(".");
    if (millis() - start > timeoutMs) {
      Serial.printf("\n[WiFi] Connection timeout (Status: %d)\n", WiFi.status());

      WiFi.disconnect(true);
      delay(200);

      Serial.println("[WiFi] Performing diagnostic scan of nearby networks (Internal antenna)...");
#if defined(PIN_WIFI_ANT_CONFIG)
      digitalWrite(PIN_WIFI_ANT_CONFIG, LOW);
      delay(50);
#endif
      int n = WiFi.scanNetworks(false, true);
      Serial.printf("[WiFi] Found %d visible networks:\n", n);
      for (int i = 0; i < n; i++) {
        Serial.printf("  - '%s' (RSSI: %d dBm, Ch: %d)\n", WiFi.SSID(i).c_str(), WiFi.RSSI(i), WiFi.channel(i));
      }
      WiFi.scanDelete();

#if defined(PIN_WIFI_ANT_CONFIG)
      digitalWrite(PIN_WIFI_ANT_CONFIG, currentAnt ? HIGH : LOW);
#endif
      return false;
    }
  }

  Serial.printf("\n[WiFi] Connected! IP: %s (RSSI: %d dBm)\n",
                WiFi.localIP().toString().c_str(), WiFi.RSSI());
  s_lastIp = WiFi.localIP().toString();
  s_lastRssi = WiFi.RSSI();
  return true;
}

void disconnectWiFiIfPowerSave() {
  if (s_wifiAlwaysOn) return;
  if (ENABLE_WIFI_POWER_SAVE) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    Serial.println("[WiFi] Power save: Wi-Fi radio powered off.");
  }
}

// ─── Automatic 6-Digit Pairing Flow ───────────────────────────────────────────
bool registerAndStartPairing() {
#if defined(DEVICE_IS_LED_STRIP)
  anim_stop();   // the pairing pulse owns the LEDs now
#endif
  if (!connectWiFi()) return false;

  String url = g_serverUrl + "/api/embedded/pair/register";
  Serial.printf("[Pairing] Requesting pairing code from server at %s...\n", url.c_str());

  HTTPClient http;
  http.begin(url);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.addHeader("Content-Type", "application/json");

  JsonDocument doc;
  doc["screen_profile"] = DEVICE_SCREEN_PROFILE;
#if defined(DEVICE_IS_LED_STRIP)
  LedMatrixConfig mcfg = led_driver_get_matrix_config();
  doc["screen_width"] = mcfg.width;
  doc["screen_height"] = mcfg.height;
#else
  doc["screen_width"] = EPD_WIDTH;
  doc["screen_height"] = EPD_HEIGHT;
#endif

  String body;
  serializeJson(doc, body);

  int httpCode = http.POST(body);
  if (httpCode == 200) {
    String resp = http.getString();
    JsonDocument respDoc;
    deserializeJson(respDoc, resp);
    s_activePairingDeviceId = respDoc["device_id"].as<String>();
    s_activePairingCode     = respDoc["pairing_code"].as<String>();
    s_activeClaimSecret     = respDoc["claim_secret"].as<String>();
    Serial.printf("[Pairing] Successfully registered with server!\n");
    Serial.printf("  Device ID:    %s\n", s_activePairingDeviceId.c_str());
    Serial.printf("  Pairing Code: %s\n", s_activePairingCode.c_str());
    showPairingCodeScreen(s_activePairingCode.c_str(), s_currentLang);
    return true;
  } else {
    Serial.printf("[Pairing] Registration failed with HTTP %d\n", httpCode);
    return false;
  }
}

bool checkPairingStatus() {
  if (s_activePairingDeviceId.length() == 0 || s_activeClaimSecret.length() == 0) return false;
  if (!connectWiFi()) return false;

  String url = g_serverUrl + "/api/embedded/pair/status?device_id=" + s_activePairingDeviceId;
  HTTPClient http;
  http.begin(url);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.addHeader("Authorization", "Bearer " + s_activeClaimSecret);

  int httpCode = http.GET();
  if (httpCode == 200) {
    String resp = http.getString();
    JsonDocument doc;
    deserializeJson(doc, resp);
    if (doc["paired"].as<bool>() == true) {
      String newDevId = doc["device_id"].as<String>();
      String newToken = doc["device_token"].as<String>();
      Serial.printf("\n🎉 [Pairing] SUCCESS! Device claimed by user in ScreenTinker UI!\n");
      Serial.printf("  Device ID:    %s\n", newDevId.c_str());
      Serial.printf("  Device Token: %s\n", newToken.c_str());

      saveConfigToNVS(g_wifiSsid, g_wifiPass, g_serverUrl, newDevId, newToken);
      s_activePairingCode = "";
      s_activePairingDeviceId = "";
      s_activeClaimSecret = "";
      return true;
    }
  }
  return false;
}

// ─── Diagnostic Log Remote Upload ─────────────────────────────────────────────
bool uploadLogsToServer() {
  if (g_serverUrl.length() == 0 || g_deviceId.length() == 0) return false;
  if (WiFi.status() != WL_CONNECTED) {
    if (!connectWiFi()) return false;
  }

  diag_log_printf(DIAG_LOG_INFO, "Diag", "Uploading %zu diagnostic log entries to server...", diag_log_count());

  HTTPClient http;
  String url = g_serverUrl + "/api/embedded/logs?device_id=" + g_deviceId;
  http.begin(url);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.addHeader("Content-Type", "application/json");
  if (g_deviceToken.length() > 0) {
    http.addHeader("Authorization", "Bearer " + g_deviceToken);
  }
  http.addHeader("X-ST-Device-Id", g_deviceId);

  int bat = readBatteryPercent();
  int rssi = WiFi.RSSI();
  std::string payload = diag_log_to_json_string(g_deviceId.c_str(), FIRMWARE_VERSION, bat, rssi);

  int httpCode = http.POST((uint8_t*)payload.c_str(), payload.length());
  bool success = (httpCode >= 200 && httpCode < 300);
  if (success) {
    Serial.printf("[Diag] Logs successfully uploaded (HTTP %d). Clearing buffer.\n", httpCode);
    diag_log_clear();
  } else {
    Serial.printf("[Diag] Log upload failed with HTTP code %d\n", httpCode);
    diag_log_printf(DIAG_LOG_WARN, "Diag", "Log upload failed: HTTP %d", httpCode);
  }
  http.end();
  return success;
}

// ─── Refresh Policy Helper ───────────────────────────────────────────────────
static bool decideRefreshMode(bool forceRefresh, const String& serverRefreshMode) {
  if (!DEVICE_SUPPORTS_PARTIAL_REFRESH) {
    rtc_consecutivePartialCount = 0;
    return false;
  }
  if (forceRefresh || FORCE_REFRESH_ON_BOOT) {
    rtc_consecutivePartialCount = 0;
    Serial.println("[EPD] Force refresh active -> performing FULL screen refresh.");
    return false;
  }
  if (serverRefreshMode == "full") {
    rtc_consecutivePartialCount = 0;
    Serial.println("[EPD] Server header override (X-ST-Refresh-Mode: full) -> performing FULL screen refresh.");
    return false;
  }
  if (s_refreshMode == REFRESH_MODE_ALWAYS_FULL) {
    rtc_consecutivePartialCount = 0;
    return false;
  }
  if (rtc_consecutivePartialCount < s_partialRefreshLimit) {
    rtc_consecutivePartialCount++;
    Serial.printf("[EPD] Refresh policy: PARTIAL (%d/%d consecutive)\n", rtc_consecutivePartialCount, s_partialRefreshLimit);
    return true;
  }
  rtc_consecutivePartialCount = 0;
  Serial.printf("[EPD] Refresh policy: FULL (Clean cycle after %d partial refreshes)\n", s_partialRefreshLimit);
  return false;
}

// ─── Fetch & Render (with PSRAM Caching) ──────────────────────────────────────
void fetchAndRender(bool forceRefresh, int requestedItemIndex) {
  if (checkCriticalBatteryAndShutdown()) return;

  int targetIndex = (requestedItemIndex >= 0) ? requestedItemIndex : s_currentItemIndex;

  // 1. Fetch or re-validate from server over Wi-Fi
  if (!connectWiFi()) {
    checkOtaVerificationFailure("WiFi connection failed");
    int validCount = cacheValidCount();
    if (validCount == 0) {
      Serial.println("[Sync] Wi-Fi offline and cache is empty -> Showing No Wi-Fi screen.");
      showNoWifiScreen(s_currentLang);
    } else {
      int offlineTarget = (requestedItemIndex >= 0) ? requestedItemIndex : getNextCachedItemIndex(s_currentItemIndex);
      uint8_t cachedColorMode = DEVICE_COLOR_MODE;
      size_t cachedFrameSize = 0;
      if (cacheGet(offlineTarget, s_rotatedBuffer, &cachedColorMode, &cachedFrameSize)) {
        s_currentItemIndex = offlineTarget;
        s_lastFrameBytes = cachedFrameSize;
        Serial.printf("[Sync] Offline mode: Displaying cached item %d (mode=%d)...\n", offlineTarget, (int)cachedColorMode);
        int battPct = readBatteryPercent();
        bool charging = isBatteryCharging();
        bool usb = isUsbPowerConnected();
        if (cachedColorMode == COLOR_MODE_1BPP_MONO) {
          rotate_mono_180(s_rotatedBuffer, s_rawBuffer, EPD_WIDTH, EPD_HEIGHT);
          gfx_draw_offline_badge(s_rawBuffer);
          if (battPct >= 0 && battPct < 10 && !charging && !usb) {
            gfx_draw_low_battery_icon(s_rawBuffer, EPD_WIDTH - 210, 14, battPct);
          }
          rotate_mono_180(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT);
        } else if (battPct >= 0 && battPct < 10 && !charging && !usb) {
          rotate_buffer_180_mode(s_rotatedBuffer, s_rawBuffer, EPD_WIDTH, EPD_HEIGHT, cachedColorMode);
          gfx_draw_low_battery_icon_native(s_rawBuffer, EPD_WIDTH, EPD_HEIGHT, cachedColorMode, -1, -1, battPct);
          rotate_buffer_180_mode(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT, cachedColorMode);
        }
        renderRotatedBuffer(s_rotatedBuffer, false, cachedColorMode);
      }
    }
    disconnectWiFiIfPowerSave();
    return;
  }
  if (g_deviceId.length() == 0 || g_deviceToken.length() == 0 || g_deviceId == "your-device-uuid") {
    Serial.println("[Sync] Missing device_id or device_token. Please pair the device.");
    disconnectWiFiIfPowerSave();
    return;
  }

  const char* reqOrientStr = "landscape";
  int rotDeg = 0;
  if (s_orientationMode == ORIENT_MODE_LANDSCAPE) {
    reqOrientStr = "landscape";
    rotDeg = 0;
  } else if (s_orientationMode == ORIENT_MODE_PORTRAIT) {
    reqOrientStr = "portrait";
    rotDeg = 90;
  } else if (s_orientationMode == ORIENT_MODE_AUTO) {
    if (s_activeOrientation == ORIENTATION_PORTRAIT_90) {
      reqOrientStr = "portrait";
      rotDeg = 90;
    } else if (s_activeOrientation == ORIENTATION_LANDSCAPE_180) {
      reqOrientStr = "landscape-flipped";
      rotDeg = 180;
    } else if (s_activeOrientation == ORIENTATION_PORTRAIT_270) {
      reqOrientStr = "portrait-flipped";
      rotDeg = 270;
    } else {
      reqOrientStr = "landscape";
      rotDeg = 0;
    }
  }

  String url = g_serverUrl + "/api/embedded/render?device_id=" + g_deviceId;
  url += "&orientation=" + String(reqOrientStr);
  url += "&rotation=" + String(rotDeg);
  if (requestedItemIndex >= 0) {
    url += "&item=" + String(requestedItemIndex);
  }
  Serial.printf("[Sync] Fetching %s (orient=%s, rot=%d)\n", url.c_str(), reqOrientStr, rotDeg);

  HTTPClient http;
  http.begin(url);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.addHeader("Authorization", String("Bearer ") + g_deviceToken);
  http.addHeader("User-Agent", "ScreenTinker-Sticky/1.2 (ESP32-S3-PSRAM)");
  http.addHeader("X-ST-Firmware-Version", FIRMWARE_VERSION);
  http.addHeader("X-ST-Device-Orientation", reqOrientStr);
  http.addHeader("X-ST-Device-Rotation", String(rotDeg));

  int curRssi = WiFi.RSSI();
  if (curRssi != 0) {
    http.addHeader("X-ST-Device-RSSI", String(curRssi));
  }

  int batt = readBatteryPercent();
  if (batt >= 0) {
    http.addHeader("X-ST-Device-Battery", String(batt));
    Serial.printf("[Sync] Battery: %d%%\n", batt);
  }

  bool usbPower = isUsbPowerConnected();
  bool charging = isBatteryCharging();
  http.addHeader("X-ST-Power-Source", usbPower ? "usb" : "battery");
  http.addHeader("X-ST-Charging", charging ? "1" : "0");
  Serial.printf("[Sync] Power Source: %s (charging=%s)\n", usbPower ? "USB/Mains" : "Battery", charging ? "yes" : "no");

  float tempC = -999.0f;
  float humidityPct = -1.0f;
  if (sht40_read(&tempC, &humidityPct)) {
    http.addHeader("X-ST-Device-Temperature", String(tempC, 1));
    http.addHeader("X-ST-Device-Humidity", String(humidityPct, 1));
    Serial.printf("[Sync] Ambient SHT40: %.1f C, %.1f%% RH\n", tempC, humidityPct);
  }

#if defined(DEVICE_IS_LED_STRIP)
  // Remote LED settings report (led_config.h) and animation support (anim_player.h).
  http.addHeader("X-ST-Led-State", led_config_state_header());
  http.addHeader("X-ST-Animation", "1");
  // Remember what we promised: the heap shrinks while the request is in flight, so re-measuring
  // when the answer arrives rejected animations the server had sized to fit exactly this.
  s_animBudgetSent = anim_budget();
  http.addHeader("X-ST-Animation-Budget", String((unsigned)s_animBudgetSent));
  http.addHeader("X-ST-Animation-Max-Fps", "60");
#endif

  String cachedEtag = cacheGetEtag(targetIndex);
  if (cachedEtag.length() == 0 && strlen(rtc_lastEtag) > 0) {
    cachedEtag = String(rtc_lastEtag);
  }
  if (!forceRefresh && !FORCE_REFRESH_ON_BOOT && cachedEtag.length() > 0) {
    http.addHeader("If-None-Match", cachedEtag);
    Serial.printf("[Sync] Sent conditional ETag: %s\n", cachedEtag.c_str());
  }

  const char* headerKeys[] = {
    "ETag", "X-ST-Expires-In", "X-ST-Item-Index", "X-ST-Total-Items",
    "X-ST-Total-Zones", "X-ST-Layout-Fallback", "X-ST-Device-Name",
    "X-ST-Command", "X-ST-Power-State", "X-ST-Screen-Width",
    "X-ST-Screen-Height", "X-ST-Rotation", "X-ST-Orientation",
    "X-ST-Refresh-Mode", "X-ST-Color-Mode", "Content-Type", "X-ST-Led-Config"
  };
  http.collectHeaders(headerKeys, 17);

  int httpCode = http.GET();
  Serial.printf("[Sync] HTTP Response: %d\n", httpCode);

#if defined(DEVICE_IS_LED_STRIP)
  // Settings ride every answer (200 and 304 alike); applied only when their rev changed.
  if (http.hasHeader("X-ST-Led-Config") && led_config_apply_header(http.header("X-ST-Led-Config"))) {
    anim_set_color_order(led_config_color_order());
  }
#endif

  int serverW = 0, serverH = 0, serverRot = -1;
  String orientStr = "";
  if (http.hasHeader("X-ST-Screen-Width")) {
    serverW = http.header("X-ST-Screen-Width").toInt();
  }
  if (http.hasHeader("X-ST-Screen-Height")) {
    serverH = http.header("X-ST-Screen-Height").toInt();
  }
  if (http.hasHeader("X-ST-Rotation")) {
    serverRot = http.header("X-ST-Rotation").toInt();
  }
  if (http.hasHeader("X-ST-Orientation")) {
    orientStr = http.header("X-ST-Orientation");
  }

  bool isPortraitFrame = false;
  if (orientStr.length() > 0) {
    isPortraitFrame = orientStr.startsWith("portrait");
    Serial.printf("[Display] Server orientation: %s, rotation: %d deg (%dx%d)\n",
                  orientStr.c_str(),
                  serverRot,
                  serverW,
                  serverH);
  } else if (s_activeOrientation == ORIENTATION_PORTRAIT_90 || s_activeOrientation == ORIENTATION_PORTRAIT_270) {
    isPortraitFrame = true;
  }

  if (http.hasHeader("X-ST-Command")) {
    String cmd = http.header("X-ST-Command");
    cmd.trim();
    if (cmd.equalsIgnoreCase("reboot")) {
      diag_log_printf(DIAG_LOG_WARN, "Sync", "Remote reboot command received from server! Restarting ESP32...");
      Serial.println("[Sync] Remote reboot command received from server! Restarting ESP32...");
      http.end();
      delay(500);
      ESP.restart();
    } else if (cmd.equalsIgnoreCase("upload_logs") || cmd.equalsIgnoreCase("logs")) {
      diag_log_printf(DIAG_LOG_INFO, "Sync", "Remote upload_logs command received from server!");
      Serial.println("[Sync] Remote upload_logs command received from server!");
      uploadLogsToServer();
    } else if (cmd.startsWith("update") || cmd.startsWith("ota")) {
      int firstSpace = cmd.indexOf(' ');
      if (firstSpace > 0) {
        String rest = cmd.substring(firstSpace + 1);
        rest.trim();
        String url = rest;
        String sha = "";
        int secondSpace = rest.indexOf(' ');
        if (secondSpace > 0) {
          url = rest.substring(0, secondSpace);
          sha = rest.substring(secondSpace + 1);
          sha.trim();
        }
        if (url.startsWith("/")) {
          url = g_serverUrl + url;
        }
        diag_log_printf(DIAG_LOG_WARN, "Sync", "Remote update command received: url=%s", url.c_str());
        Serial.printf("[Sync] Remote update command received: url=%s\n", url.c_str());
        http.end();
        showOtaUpdateScreen("Updating Firmware...", s_currentLang);
        rtc_lastEtag[0] = '\0';
        ota_perform_update(url.c_str(), sha.length() > 0 ? sha.c_str() : nullptr);
        return;
      }
    }
  }

  if (http.hasHeader("X-ST-Power-State")) {
    String pState = http.header("X-ST-Power-State");
    if (pState.length() > 0) {
      Serial.printf("[Power] Server power state: %s\n", pState.c_str());
    }
#if defined(DEVICE_IS_LED_STRIP)
    if (pState == "scheduled_off" && !s_ledScheduledOff) {
      s_ledScheduledOff = true;
      anim_stop();
      led_driver_clear();
      Serial.println("[Power] Scheduled off: LEDs blanked until the schedule turns the screen back on.");
    } else if (pState != "scheduled_off" && s_ledScheduledOff) {
      s_ledScheduledOff = false;
      // The picture was blanked, so "unchanged" (304) would leave it dark: ask for a full frame.
      rtc_lastEtag[0] = '\0';
      for (int i = 0; i < MAX_CACHED_ITEMS; i++) s_cache[i].etag = "";
      scheduleNextSync(1);
      Serial.println("[Power] Schedule on again: fetching a full frame.");
    }
#endif
  }

  if (http.hasHeader("X-ST-Expires-In")) {
    int exp = http.header("X-ST-Expires-In").toInt();
    // Enforce minimum 10s sync interval to protect E-Paper display
    if (exp > 0) s_syncIntervalMs = max((uint32_t)10000, (uint32_t)(exp * 1000));
#if defined(DEVICE_IS_LED_STRIP)
    // Mains-powered and awake anyway: never go hours without asking, so the wall comes back within
    // minutes of its schedule turning it on (and sees a changed schedule).
    if (s_syncIntervalMs > 300000) s_syncIntervalMs = 300000;
#endif
  }
  int resolvedIndex = s_currentItemIndex;
  if (http.hasHeader("X-ST-Item-Index")) {
    resolvedIndex = http.header("X-ST-Item-Index").toInt();
  }
  if (http.hasHeader("X-ST-Total-Items")) {
    s_totalItems = http.header("X-ST-Total-Items").toInt();
  }
  if (http.hasHeader("X-ST-Power-State")) {
    String pState = http.header("X-ST-Power-State");
    if (pState.length() > 0) {
      Serial.printf("[Power] Server power state: %s\n", pState.c_str());
    }
  }

  String serverRefreshMode = "";
  if (http.hasHeader("X-ST-Refresh-Mode")) {
    serverRefreshMode = http.header("X-ST-Refresh-Mode");
    serverRefreshMode.toLowerCase();
    serverRefreshMode.trim();
  }

  if (httpCode == HTTP_CODE_NOT_MODIFIED) {
    rtc_unchangedCycles++;
    Serial.printf("[Sync] 304 Not Modified — Content for item %d unchanged (0 bytes download, consecutive 304s: %d).\n",
                  resolvedIndex, rtc_unchangedCycles);
    http.end();
    disconnectWiFiIfPowerSave();
    ota_confirm_running_partition();
#if defined(DEVICE_IS_LED_STRIP)
    oled_show_status("LED Strip", resolvedIndex, s_totalItems, curRssi, "304 Unchanged");
#endif
    // If playlist advanced to another item that is in cache, display it without re-downloading
    uint8_t cachedColorMode = DEVICE_COLOR_MODE;
    size_t cachedFrameSize = 0;
#if defined(DEVICE_IS_LED_STRIP)
    const bool mayDraw = !s_ledScheduledOff;   // scheduled off: stay dark even if the item moved on
#else
    const bool mayDraw = true;
#endif
    if (mayDraw && resolvedIndex != s_currentItemIndex && cacheGet(resolvedIndex, s_rotatedBuffer, &cachedColorMode, &cachedFrameSize)) {
      s_currentItemIndex = resolvedIndex;
      rtc_currentItemIndex = resolvedIndex;
      s_lastFrameBytes = s_cache[resolvedIndex].frameSize;
      Serial.printf("[Sync] Switched display to cached item %d (mode=%d).\n", resolvedIndex, (int)cachedColorMode);
      int battPct = readBatteryPercent();
      bool charging = isBatteryCharging();
      bool usb = isUsbPowerConnected();
      if (battPct >= 0 && battPct < 10 && !charging && !usb) {
        rotate_buffer_180_mode(s_rotatedBuffer, s_rawBuffer, EPD_WIDTH, EPD_HEIGHT, cachedColorMode);
        gfx_draw_low_battery_icon_native(s_rawBuffer, EPD_WIDTH, EPD_HEIGHT, cachedColorMode, -1, -1, battPct);
        rotate_buffer_180_mode(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT, cachedColorMode);
      }
      bool useFastPartial = decideRefreshMode(false, serverRefreshMode);
      renderRotatedBuffer(s_rotatedBuffer, useFastPartial, cachedColorMode);
    }
    return;
  }

  s_currentItemIndex = resolvedIndex;
  rtc_currentItemIndex = resolvedIndex;

  if (httpCode == HTTP_CODE_OK) {
    rtc_unchangedCycles = 0; // Reset adaptive backoff counter on content update
    String newEtag = http.header("ETag");
    if (newEtag.length() > 0) {
      strncpy(rtc_lastEtag, newEtag.c_str(), sizeof(rtc_lastEtag) - 1);
    }

    if (!s_rawBuffer || !s_rotatedBuffer) {
      Serial.println("[Sync] Buffers not initialized!");
      http.end();
      disconnectWiFiIfPowerSave();
      return;
    }

    String colorModeHdr = "";
    if (http.hasHeader("X-ST-Color-Mode")) {
      colorModeHdr = http.header("X-ST-Color-Mode");
      colorModeHdr.toLowerCase();
      colorModeHdr.trim();
    }

    uint8_t activeColorMode = DEVICE_COLOR_MODE;
    size_t expectedSize = EPD_BUFFER_SIZE;

#if defined(DEVICE_IS_LED_STRIP)
    int httpContentLen = http.getSize();
    if (httpContentLen > 0) {
      expectedSize = min((size_t)httpContentLen, (size_t)DEVICE_BUFFER_SIZE);
    } else {
      expectedSize = DEVICE_BUFFER_SIZE;
    }
#elif defined(DEVICE_IS_RGB_LCD)
    int httpContentLen = http.getSize();
    if (colorModeHdr == "rgb565" || colorModeHdr == "16bit-rgb565" || colorModeHdr == "16bpp") {
      activeColorMode = COLOR_MODE_RGB565;
      expectedSize = EPD_BUFFER_SIZE;
    } else if (colorModeHdr == "mono" || colorModeHdr == "1bpp" || colorModeHdr == "1bit") {
      activeColorMode = COLOR_MODE_1BPP_MONO;
      expectedSize = ((size_t)EPD_WIDTH * EPD_HEIGHT) / 8;
    } else if (httpContentLen > 0) {
      expectedSize = (size_t)httpContentLen;
      if (httpContentLen == (int)(((size_t)EPD_WIDTH * EPD_HEIGHT) / 8)) {
        activeColorMode = COLOR_MODE_1BPP_MONO;
      } else {
        activeColorMode = COLOR_MODE_RGB565;
      }
    } else {
      expectedSize = EPD_BUFFER_SIZE;
    }
#elif DEVICE_SUPPORTS_GRAY4
    const size_t monoExpectedSize = ((size_t)EPD_WIDTH * EPD_HEIGHT) / 8;
    const size_t gray4ExpectedSize = ((size_t)EPD_WIDTH * EPD_HEIGHT) / 4;
    int httpContentLen = http.getSize();
    if (colorModeHdr == "gray4" || colorModeHdr == "2bpp") {
      activeColorMode = COLOR_MODE_GRAY4;
      expectedSize = gray4ExpectedSize;
    } else if (colorModeHdr == "mono" || colorModeHdr == "1bpp" || colorModeHdr == "1bit") {
      activeColorMode = COLOR_MODE_1BPP_MONO;
      expectedSize = monoExpectedSize;
    } else if (httpContentLen == (int)gray4ExpectedSize) {
      activeColorMode = COLOR_MODE_GRAY4;
      expectedSize = gray4ExpectedSize;
    } else if (httpContentLen == (int)monoExpectedSize) {
      activeColorMode = COLOR_MODE_1BPP_MONO;
      expectedSize = monoExpectedSize;
    } else {
      Serial.printf("[Sync] Unknown or mismatched frame format (len=%d, hdr='%s') — aborting render.\n",
                    httpContentLen, colorModeHdr.c_str());
      http.end();
      disconnectWiFiIfPowerSave();
      return;
    }
#endif

#if defined(DEVICE_IS_LED_STRIP)
    // ── Animated GIF from the server (STA1, anim_player.h) ──
    String ctype = http.hasHeader("Content-Type") ? http.header("Content-Type") : "";
    if (ctype.startsWith("application/x-st-anim")) {
      int animLen = http.getSize();
      size_t budget = s_animBudgetSent;
      if (animLen <= 0 || (size_t)animLen > budget + 1024) {
        Serial.printf("[Anim] Animation of %d bytes does not fit (budget %u); keeping the current picture.\n", animLen, (unsigned)budget);
        http.end();
        disconnectWiFiIfPowerSave();
        return;
      }
      anim_stop();   // free the previous animation first: on a C3 (no PSRAM) that is most of the room
      uint8_t* animBuf = (uint8_t*)malloc((size_t)animLen);
      if (!animBuf) {
        Serial.println("[Anim] Out of memory for the animation; keeping the current picture.");
        http.end();
        disconnectWiFiIfPowerSave();
        return;
      }
      WiFiClient* astream = http.getStreamPtr();
      size_t got = 0;
      uint32_t t0 = millis();
      while (got < (size_t)animLen && (http.connected() || astream->available()) && millis() - t0 < 15000) {
        size_t avail = astream->available();
        if (avail) {
          int n = astream->readBytes((char*)animBuf + got, min(avail, (size_t)animLen - got));
          if (n > 0) got += n;
        } else {
          delay(2);
        }
      }
      String devName = http.hasHeader("X-ST-Device-Name") ? http.header("X-ST-Device-Name") : "LED Strip";
      http.end();
      if (s_ledScheduledOff) {
        free(animBuf);   // scheduled off: stay dark
      } else if (got == (size_t)animLen && anim_start(animBuf, got, led_config_color_order())) {
        oled_show_status(devName.c_str(), s_currentItemIndex, s_totalItems, curRssi, "Anim");
        ota_confirm_running_partition();
      } else if (got != (size_t)animLen) {
        Serial.printf("[Anim] Incomplete animation (%u / %d bytes); keeping the current picture.\n", (unsigned)got, animLen);
        free(animBuf);
      }
      disconnectWiFiIfPowerSave();
      return;
    }
#endif

    WiFiClient* stream = http.getStreamPtr();
    size_t totalReceived = 0;
    uint32_t streamStart = millis();
    static uint8_t s_netChunk[4096]; // Buffer network packets in fast internal SRAM to avoid PSRAM bus contention

    while (http.connected() && totalReceived < expectedSize) {
      size_t available = stream->available();
      if (available > 0) {
        size_t toRead = min(available, sizeof(s_netChunk));
        toRead = min(toRead, (size_t)(expectedSize - totalReceived));
        int readBytes = stream->readBytes((char*)s_netChunk, toRead);
        if (readBytes > 0) {
          memcpy(s_rawBuffer + totalReceived, s_netChunk, readBytes);
          totalReceived += readBytes;
        }
      } else {
        delay(2);
        if (millis() - streamStart > 10000) break;
      }
    }

    http.end();
    Serial.printf("[Sync] Received %u / %u bytes (colorMode=%s).\n",
                  totalReceived, expectedSize, colorModeName(activeColorMode));

#if defined(DEVICE_IS_LED_STRIP)
    if (totalReceived > 0) {
      String devName = http.hasHeader("X-ST-Device-Name") ? http.header("X-ST-Device-Name") : "LED Strip";
      anim_stop();   // a still frame replaces any animation that was playing
      if (!s_ledScheduledOff) led_driver_show_rgb(s_rawBuffer, totalReceived, led_config_color_order());
      led_config_note_frame_estimate(led_driver_last_estimate_ma());
      oled_show_status(devName.c_str(), s_currentItemIndex, s_totalItems, curRssi, "OK");
      ota_confirm_running_partition();
    } else {
      Serial.printf("[Sync] Incomplete LED frame received (%u bytes)! Refresh aborted.\n", totalReceived);
      checkOtaVerificationFailure("Incomplete frame received");
    }
#else
    if (totalReceived == expectedSize) {
      bool isSwapped = (serverW > 0 && serverH > 0 && (serverW != EPD_WIDTH || serverH != EPD_HEIGHT))
                       || (serverW == 0 && isPortraitFrame && EPD_WIDTH != EPD_HEIGHT);
      uint16_t src_w = (serverW > 0) ? (uint16_t)serverW : (uint16_t)(isPortraitFrame ? EPD_HEIGHT : EPD_WIDTH);
      uint16_t src_h = (serverH > 0) ? (uint16_t)serverH : (uint16_t)(isPortraitFrame ? EPD_WIDTH : EPD_HEIGHT);

      bool flip = false; // Fixed transpose; server handles 180 deg inversion for 270 deg

      int battPct = readBatteryPercent();
      bool charging = isBatteryCharging();
      bool usb = isUsbPowerConnected();
      if (battPct >= 0 && battPct < 10 && !charging && !usb) {
        Serial.printf("[Power] Low battery warning (%d%%)! Drawing low battery icon.\n", battPct);
        gfx_draw_low_battery_icon_native(s_rawBuffer, src_w, src_h, activeColorMode, -1, -1, battPct);
      }

      if (isSwapped) {
        rotate_buffer_portrait_mode(s_rawBuffer, s_rotatedBuffer, src_w, src_h, flip, activeColorMode);
      } else {
        rotate_buffer_180_mode(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT, activeColorMode);
      }
      s_lastFrameBytes = totalReceived;
      cachePut(s_currentItemIndex, newEtag, s_rotatedBuffer, totalReceived, activeColorMode);
      bool useFastPartial = decideRefreshMode(forceRefresh, serverRefreshMode);
      if (renderRotatedBuffer(s_rotatedBuffer, useFastPartial, activeColorMode)) {
        ota_confirm_running_partition();
      } else {
        checkOtaVerificationFailure("Display panel refresh failed");
      }
    } else {
      Serial.printf("[Sync] Incomplete frame received (%u / %u bytes)! Refresh aborted.\n", totalReceived, expectedSize);
      checkOtaVerificationFailure("Incomplete frame received");
    }
#endif

    disconnectWiFiIfPowerSave();
    return;
  }

  if (httpCode == 401) {
    checkOtaVerificationFailure("HTTP 401 Unauthorized");
    String errBody = http.getString();
    Serial.printf("[Sync] HTTP 401 Unauthorized (%s). Device unlinked from server.\n", errBody.c_str());
    Serial.println("[Sync] Resetting device pairing credentials and switching to Pairing Mode...");
    http.end();
    saveConfigToNVS(g_wifiSsid, g_wifiPass, g_serverUrl, "", "", g_multiZone);
    registerAndStartPairing();
    return;
  }

  if (httpCode == 404) {
    String devName = "";
    if (http.hasHeader("X-ST-Device-Name")) {
      devName = http.header("X-ST-Device-Name");
    }
    String errBody = http.getString();
    if (devName.length() == 0 && errBody.length() > 0) {
      JsonDocument errDoc;
      if (!deserializeJson(errDoc, errBody) && errDoc["device_name"].is<String>()) {
        devName = errDoc["device_name"].as<String>();
      }
    }

    Serial.printf("[Sync] HTTP 404 (%s). No playlist assigned to '%s'.\n", errBody.c_str(), devName.c_str());
    http.end();
#if defined(DEVICE_IS_LED_STRIP)
    anim_stop();   // nothing is assigned any more: do not keep playing the old animation
#endif
    disconnectWiFiIfPowerSave();

    // If cache is empty, display clear diagnostic message so screen is not stuck on pairing QR
    if (cacheValidCount() == 0) {
      showEmptyPlaylistScreen(devName.c_str(), s_currentLang);
    }
    ota_confirm_running_partition();
    return;
  }

  if (httpCode == 501) {
    String errBody = http.getString();
    String reason = "Widget rendering requires a browser (set CHROME_PATH).";
    if (errBody.length() > 0) {
      JsonDocument doc;
      if (!deserializeJson(doc, errBody)) {
        if (doc["detail"].is<String>()) reason = doc["detail"].as<String>();
        else if (doc["error"].is<String>()) reason = doc["error"].as<String>();
      }
    }
    Serial.printf("[Sync] HTTP 501 Unsupported Content: %s\n", reason.c_str());
    http.end();
    disconnectWiFiIfPowerSave();

    if (s_rawBuffer && s_rotatedBuffer) {
      renderUnsupportedContentScreen(s_rawBuffer, reason.c_str(), s_currentLang);
      rotate_mono_180(s_rawBuffer, s_rotatedBuffer, EPD_WIDTH, EPD_HEIGHT);
      renderRotatedBuffer(s_rotatedBuffer, false, COLOR_MODE_1BPP_MONO);
    }
    ota_confirm_running_partition();
    return;
  }

  String errBody = http.getString();
  Serial.printf("[Sync] HTTP Error %d: %s\n", httpCode, errBody.c_str());
  checkOtaVerificationFailure(httpCode <= 0 ? "HTTP connection failed" : "HTTP error response");
  http.end();
  disconnectWiFiIfPowerSave();
}

// ─── Human-Friendly Serial Command Line Interface (CLI) ──────────────────────
static String getCliArg(const String& str, int index) {
  int start = 0;
  int len = str.length();
  for (int i = 0; i <= index; i++) {
    while (start < len && str.charAt(start) == ' ') start++;
    if (start >= len) return "";
    int end = str.indexOf(' ', start);
    if (end < 0) end = len;
    if (i == index) return str.substring(start, end);
    start = end + 1;
  }
  return "";
}

static void printCliHelp() {
  Serial.println("\n=================================================================");
  Serial.printf ("  ScreenTinker MCU Serial Command Line Interface (CLI) v%s\n", FIRMWARE_VERSION);
  Serial.printf ("  Target Profile: %s (%s)\n", DEVICE_PROFILE_NAME, DEVICE_MODEL_NAME);
  Serial.println("=================================================================");
  Serial.println("Commands:");
  Serial.println("  help, ?                    Show this command reference");
  Serial.println("  status                     Show device status summary (JSON telemetry)");
  Serial.println("  get [key]                  Show config value (use 'get all' for all)");
  Serial.println("  set <key> <value>          Update configuration key in NVS");
  Serial.println("  export [pretty]            Export entire configuration as JSON (excluding Wi-Fi password)");
  Serial.println("  scan                       Scan and display visible Wi-Fi networks");
  Serial.println("  refresh                    Fetch and render active frame from server");
  Serial.println("  next / prev                Display next / previous playlist item");
  Serial.println("  pair                       Initiate 6-digit PIN pairing flow");
  Serial.println("  reboot, restart            Reboot microcontroller");
  Serial.println("  reset                      Factory reset (wipe NVS) and reboot");
#if defined(DEVICE_IS_LED_STRIP)
  Serial.println("  led_test                   Run RGBW test sequence on LEDs");
  Serial.println("  led_off                    Turn off all LEDs");
#endif
  Serial.println("\nConfiguration Keys for 'get' / 'set':");
  Serial.println("  ssid <name>                Wi-Fi network SSID");
  Serial.println("  pass <password>            Wi-Fi network password");
  Serial.println("  wifi <ssid> <pass>         Set Wi-Fi network and password at once");
  Serial.println("  server <url>               ScreenTinker server URL (e.g. http://192.168.1.10:3001)");
  Serial.println("  device_id <uuid>           Assigned device UUID");
  Serial.println("  token <token>              Device authentication bearer token");
  Serial.println("  wifi_always_on <on|off>    Keep Wi-Fi active between syncs (fast sync)");
  Serial.println("  tx_power <max|med|low>     Wi-Fi transmission power level");
  Serial.println("  multizone <on|off>         Multi-zone rendering mode");
  Serial.println("  lang <en|de>               System UI language");
  Serial.println("  orient <landscape|portrait|auto>  Display orientation");
  Serial.println("  batt_cutoff <3|5|10|15>    Battery shutdown threshold percent");
#if defined(DEVICE_IS_LED_STRIP)
  Serial.println("  matrix <w> <h> [wir] [ax] [orig]  Configure complete LED matrix geometry");
  Serial.println("  width <px>                 Matrix width (e.g. 32)");
  Serial.println("  height <px>                Matrix height (e.g. 8)");
  Serial.println("  wiring <serpentine|progressive>  Alternating zig-zag or linear raster");
  Serial.println("  axis <horizontal|vertical> Scanning axis (row-major vs column-major)");
  Serial.println("  origin <top_left|bottom_left|top_right|bottom_right>  DIN corner");
  Serial.println("  brightness <0..255>        Overall LED output brightness");
#endif
  Serial.println("=================================================================\n");
}

static void printCliExportJson(bool pretty = false) {
  JsonDocument doc;
  doc["version"] = FIRMWARE_VERSION;
  doc["profile"] = DEVICE_PROFILE_NAME;
  doc["model"] = DEVICE_MODEL_NAME;
  doc["ssid"] = g_wifiSsid;
  // Note: Wi-Fi password is intentionally excluded from export for security
  doc["server"] = g_serverUrl;
  doc["device_id"] = g_deviceId;
  doc["token"] = g_deviceToken;
  doc["wifi_always_on"] = s_wifiAlwaysOn;
  doc["tx_power"] = s_wifiTxPowerLevel;
  doc["multizone"] = g_multiZone;
  doc["lang"] = (s_currentLang == LANG_DE) ? "de" : "en";
  doc["orient"] = (s_orientationMode == ORIENT_MODE_AUTO) ? "auto" :
                  (s_orientationMode == ORIENT_MODE_PORTRAIT) ? "portrait" : "landscape";
  doc["batt_cutoff"] = s_criticalBatteryPct;
#if defined(DEVICE_IS_LED_STRIP)
  LedMatrixConfig cur = led_driver_get_matrix_config();
  const char* oName = (cur.origin == MATRIX_ORIGIN_TOP_RIGHT) ? "top_right" :
                      (cur.origin == MATRIX_ORIGIN_BOTTOM_LEFT) ? "bottom_left" :
                      (cur.origin == MATRIX_ORIGIN_BOTTOM_RIGHT) ? "bottom_right" : "top_left";
  JsonObject mat = doc["matrix"].to<JsonObject>();
  mat["width"] = cur.width;
  mat["height"] = cur.height;
  mat["wiring"] = (cur.wiring == MATRIX_WIRING_SERPENTINE) ? "serpentine" : "progressive";
  mat["axis"] = (cur.axis == MATRIX_AXIS_VERTICAL) ? "vertical" : "horizontal";
  mat["origin"] = oName;
  doc["brightness"] = led_driver_get_brightness();
#endif
  if (pretty) {
    serializeJsonPretty(doc, Serial);
  } else {
    serializeJson(doc, Serial);
  }
  Serial.println();
}

static void handleCliGet(const String& rawKey) {
  String key = rawKey;
  key.trim();
  key.toLowerCase();

  if (key.length() == 0 || key == "all" || key == "config") {
    Serial.println("\n--- Current Configuration ---");
    Serial.printf("  ssid            : %s\n", g_wifiSsid.length() ? g_wifiSsid.c_str() : "(not configured)");
    Serial.printf("  pass            : %s\n", g_wifiPass.length() ? "********" : "(empty)");
    Serial.printf("  server          : %s\n", g_serverUrl.c_str());
    Serial.printf("  device_id       : %s\n", g_deviceId.length() ? g_deviceId.c_str() : "(unpaired)");
    Serial.printf("  token           : %s\n", g_deviceToken.length() ? (g_deviceToken.substring(0, 10) + "...").c_str() : "(none)");
    Serial.printf("  wifi_always_on  : %s\n", s_wifiAlwaysOn ? "true (always connected)" : "false (power-save)");
    Serial.printf("  tx_power        : %s (level %d)\n", (s_wifiTxPowerLevel == 1) ? "15.0 dBm" : (s_wifiTxPowerLevel == 2) ? "11.0 dBm" : "19.5 dBm (MAX)", s_wifiTxPowerLevel);
    Serial.printf("  multizone       : %s\n", g_multiZone ? "true" : "false");
    Serial.printf("  lang            : %s\n", (s_currentLang == LANG_DE) ? "de" : "en");
    Serial.printf("  orient          : %s\n", (s_orientationMode == ORIENT_MODE_AUTO) ? "auto" : (s_orientationMode == ORIENT_MODE_PORTRAIT) ? "portrait" : "landscape");
    Serial.printf("  batt_cutoff     : %d%%\n", s_criticalBatteryPct);
#if defined(DEVICE_IS_LED_STRIP)
    LedMatrixConfig cur = led_driver_get_matrix_config();
    const char* oName = (cur.origin == MATRIX_ORIGIN_TOP_RIGHT) ? "top_right" :
                        (cur.origin == MATRIX_ORIGIN_BOTTOM_LEFT) ? "bottom_left" :
                        (cur.origin == MATRIX_ORIGIN_BOTTOM_RIGHT) ? "bottom_right" : "top_left";
    Serial.printf("  matrix          : %dx%d (total: %d LEDs)\n", cur.width, cur.height, cur.width * cur.height);
    Serial.printf("  wiring          : %s\n", (cur.wiring == MATRIX_WIRING_SERPENTINE) ? "serpentine" : "progressive");
    Serial.printf("  axis            : %s\n", (cur.axis == MATRIX_AXIS_VERTICAL) ? "vertical" : "horizontal");
    Serial.printf("  origin          : %s\n", oName);
    Serial.printf("  brightness      : %u/255\n", led_driver_get_brightness());
#endif
    Serial.println("-----------------------------\n");
    return;
  }

  if (key == "ssid" || key == "wifi_ssid") {
    Serial.printf("ssid = %s\n", g_wifiSsid.c_str());
  } else if (key == "pass" || key == "wifi_pass" || key == "password") {
    Serial.printf("pass = %s\n", g_wifiPass.length() ? "********" : "(empty)");
  } else if (key == "server" || key == "server_url" || key == "host") {
    Serial.printf("server = %s\n", g_serverUrl.c_str());
  } else if (key == "device_id" || key == "dev_id" || key == "id") {
    Serial.printf("device_id = %s\n", g_deviceId.c_str());
  } else if (key == "token" || key == "device_token") {
    Serial.printf("token = %s\n", g_deviceToken.c_str());
  } else if (key == "wifi_always_on" || key == "always_on" || key == "powersave" || key == "wifi_powersave") {
    Serial.printf("wifi_always_on = %s\n", s_wifiAlwaysOn ? "true" : "false");
  } else if (key == "tx_power" || key == "wifi_tx_pwr") {
    Serial.printf("tx_power = %s (level %d)\n", (s_wifiTxPowerLevel == 1) ? "15.0 dBm" : (s_wifiTxPowerLevel == 2) ? "11.0 dBm" : "19.5 dBm", s_wifiTxPowerLevel);
  } else if (key == "multizone" || key == "layout") {
    Serial.printf("multizone = %s\n", g_multiZone ? "true" : "false");
  } else if (key == "lang" || key == "language") {
    Serial.printf("lang = %s\n", (s_currentLang == LANG_DE) ? "de" : "en");
  } else if (key == "orient" || key == "orientation") {
    Serial.printf("orientation = %s\n", (s_orientationMode == ORIENT_MODE_AUTO) ? "auto" : (s_orientationMode == ORIENT_MODE_PORTRAIT) ? "portrait" : "landscape");
  } else if (key == "batt_cutoff" || key == "cutoff") {
    Serial.printf("batt_cutoff = %d%%\n", s_criticalBatteryPct);
#if defined(DEVICE_IS_LED_STRIP)
  } else if (key == "matrix") {
    LedMatrixConfig cur = led_driver_get_matrix_config();
    const char* origStr = (cur.origin == MATRIX_ORIGIN_TOP_RIGHT) ? "top_right" :
                          (cur.origin == MATRIX_ORIGIN_BOTTOM_LEFT) ? "bottom_left" :
                          (cur.origin == MATRIX_ORIGIN_BOTTOM_RIGHT) ? "bottom_right" : "top_left";
    Serial.printf("matrix = %dx%d (wiring: %s, axis: %s, origin: %s)\n",
                  cur.width, cur.height,
                  cur.wiring == MATRIX_WIRING_SERPENTINE ? "serpentine" : "progressive",
                  cur.axis == MATRIX_AXIS_VERTICAL ? "vertical" : "horizontal",
                  origStr);
  } else if (key == "width" || key == "mat_w") {
    Serial.printf("width = %d\n", led_driver_get_matrix_config().width);
  } else if (key == "height" || key == "mat_h") {
    Serial.printf("height = %d\n", led_driver_get_matrix_config().height);
  } else if (key == "wiring" || key == "mat_wir") {
    Serial.printf("wiring = %s\n", (led_driver_get_matrix_config().wiring == MATRIX_WIRING_SERPENTINE) ? "serpentine" : "progressive");
  } else if (key == "axis" || key == "mat_axis") {
    Serial.printf("axis = %s\n", (led_driver_get_matrix_config().axis == MATRIX_AXIS_VERTICAL) ? "vertical" : "horizontal");
  } else if (key == "origin" || key == "mat_orig") {
    MatrixOrigin orig = led_driver_get_matrix_config().origin;
    const char* origStr = (orig == MATRIX_ORIGIN_TOP_RIGHT) ? "top_right" :
                          (orig == MATRIX_ORIGIN_BOTTOM_LEFT) ? "bottom_left" :
                          (orig == MATRIX_ORIGIN_BOTTOM_RIGHT) ? "bottom_right" : "top_left";
    Serial.printf("origin = %s\n", origStr);
  } else if (key == "brightness" || key == "bright") {
    Serial.printf("brightness = %u/255\n", led_driver_get_brightness());
#endif
  } else {
    Serial.printf("[CLI] Unknown key '%s'. Type 'get all' or 'help' to see available keys.\n", key.c_str());
  }
}

static void handleCliSet(const String& args) {
  int firstSpace = args.indexOf(' ');
  if (firstSpace <= 0) {
    Serial.println("[CLI] Usage: set <key> <value>");
    Serial.println("Type 'help' to see all configurable keys.");
    return;
  }

  String key = args.substring(0, firstSpace);
  String val = args.substring(firstSpace + 1);
  key.trim();
  val.trim();
  String lowerKey = key;
  lowerKey.toLowerCase();
  String lowerVal = val;
  lowerVal.toLowerCase();

  if (lowerKey == "ssid" || lowerKey == "wifi_ssid") {
    g_wifiSsid = val;
    s_prefs.begin("screentinker", false);
    s_prefs.putString("wifi_ssid", g_wifiSsid);
    s_prefs.end();
    Serial.printf("[OK] Wi-Fi SSID set to '%s'\n", g_wifiSsid.c_str());
  } else if (lowerKey == "pass" || lowerKey == "wifi_pass" || lowerKey == "password") {
    g_wifiPass = val;
    s_prefs.begin("screentinker", false);
    s_prefs.putString("wifi_pass", g_wifiPass);
    s_prefs.end();
    Serial.println("[OK] Wi-Fi password updated.");
  } else if (lowerKey == "wifi") {
    String s = getCliArg(val, 0);
    String p = getCliArg(val, 1);
    if (s.length() > 0) {
      g_wifiSsid = s;
      g_wifiPass = p;
      s_prefs.begin("screentinker", false);
      s_prefs.putString("wifi_ssid", g_wifiSsid);
      s_prefs.putString("wifi_pass", g_wifiPass);
      s_prefs.end();
      Serial.printf("[OK] Wi-Fi credentials set: SSID '%s'\n", g_wifiSsid.c_str());
    } else {
      Serial.println("[CLI] Usage: set wifi <ssid> <password>");
    }
  } else if (lowerKey == "server" || lowerKey == "server_url" || lowerKey == "host") {
    g_serverUrl = val;
    s_prefs.begin("screentinker", false);
    s_prefs.putString("server_url", g_serverUrl);
    s_prefs.end();
    Serial.printf("[OK] Server URL set to '%s'\n", g_serverUrl.c_str());
  } else if (lowerKey == "device_id" || lowerKey == "dev_id" || lowerKey == "id") {
    g_deviceId = val;
    s_prefs.begin("screentinker", false);
    s_prefs.putString("device_id", g_deviceId);
    s_prefs.end();
    Serial.printf("[OK] Device ID set to '%s'\n", g_deviceId.c_str());
  } else if (lowerKey == "token" || lowerKey == "device_token") {
    g_deviceToken = val;
    s_prefs.begin("screentinker", false);
    s_prefs.putString("device_token", g_deviceToken);
    s_prefs.end();
    Serial.println("[OK] Device token updated.");
  } else if (lowerKey == "wifi_always_on" || lowerKey == "always_on" || lowerKey == "powersave" || lowerKey == "wifi_powersave") {
    bool en = (lowerVal == "1" || lowerVal == "true" || lowerVal == "on" || lowerVal == "yes");
    s_wifiAlwaysOn = en;
    s_prefs.begin("screentinker", false);
    s_prefs.putBool("wifi_always_on", s_wifiAlwaysOn);
    s_prefs.end();
    if (!s_wifiAlwaysOn) {
      disconnectWiFiIfPowerSave();
    } else if (WiFi.status() != WL_CONNECTED) {
      connectWiFi();
    }
    Serial.printf("[OK] wifi_always_on set to %s\n", s_wifiAlwaysOn ? "true" : "false");
  } else if (lowerKey == "tx_power" || lowerKey == "wifi_tx_pwr") {
    uint8_t lvl = (lowerVal == "1" || lowerVal == "med" || lowerVal == "medium") ? 1 :
                  (lowerVal == "2" || lowerVal == "low") ? 2 : 0;
    s_wifiTxPowerLevel = lvl;
    s_prefs.begin("screentinker", false);
    s_prefs.putUChar("wifi_tx_pwr", s_wifiTxPowerLevel);
    s_prefs.end();
    WiFi.setTxPower((lvl == 1) ? WIFI_POWER_15dBm : (lvl == 2) ? WIFI_POWER_11dBm : WIFI_POWER_19_5dBm);
    Serial.printf("[OK] tx_power set to level %d (%s)\n",
                  lvl, (lvl == 1) ? "15.0 dBm" : (lvl == 2) ? "11.0 dBm" : "19.5 dBm (MAX)");
  } else if (lowerKey == "multizone" || lowerKey == "layout") {
    g_multiZone = (lowerVal == "1" || lowerVal == "true" || lowerVal == "on" || lowerVal == "yes");
    s_prefs.begin("screentinker", false);
    s_prefs.putBool("multi_zone", g_multiZone);
    s_prefs.end();
    cacheClear();
    Serial.printf("[OK] multizone set to %s\n", g_multiZone ? "true" : "false");
  } else if (lowerKey == "lang" || lowerKey == "language") {
    s_currentLang = (lowerVal == "de") ? LANG_DE : LANG_EN;
    s_prefs.begin("screentinker", false);
    s_prefs.putUChar("lang", (uint8_t)s_currentLang);
    s_prefs.end();
    Serial.printf("[OK] language set to %s\n", (s_currentLang == LANG_DE) ? "Deutsch (de)" : "English (en)");
  } else if (lowerKey == "orient" || lowerKey == "orientation") {
    if (lowerVal == "portrait") s_orientationMode = ORIENT_MODE_PORTRAIT;
    else if (lowerVal == "auto" && s_hasImu) s_orientationMode = ORIENT_MODE_AUTO;
    else s_orientationMode = ORIENT_MODE_LANDSCAPE;
    s_prefs.begin("screentinker", false);
    s_prefs.putUChar("orient_mode", (uint8_t)s_orientationMode);
    s_prefs.end();
    Serial.printf("[OK] orientation set to %s\n", (s_orientationMode == ORIENT_MODE_PORTRAIT) ? "portrait" : (s_orientationMode == ORIENT_MODE_AUTO) ? "auto" : "landscape");
  } else if (lowerKey == "batt_cutoff" || lowerKey == "cutoff") {
    int pct = val.toInt();
    if (pct != 3 && pct != 5 && pct != 10 && pct != 15) pct = 5;
    s_criticalBatteryPct = pct;
    s_prefs.begin("screentinker", false);
    s_prefs.putUChar("batt_cutoff", s_criticalBatteryPct);
    s_prefs.end();
    Serial.printf("[OK] batt_cutoff set to %d%%\n", s_criticalBatteryPct);
#if defined(DEVICE_IS_LED_STRIP)
  } else if (lowerKey == "width" || lowerKey == "mat_w") {
    uint16_t w = val.toInt();
    if (w > 0) {
      LedMatrixConfig cur = led_driver_get_matrix_config();
      cur.width = w;
      s_prefs.begin("screentinker", false);
      s_prefs.putUShort("mat_w", cur.width);
      s_prefs.end();
      led_driver_set_count(cur.width * cur.height);
      led_driver_set_matrix_config(cur.width, cur.height, cur.wiring, cur.axis, cur.origin);
      Serial.printf("[OK] matrix width set to %d (total LEDs: %d)\n", cur.width, cur.width * cur.height);
    } else {
      Serial.println("[CLI] Invalid width. Must be > 0.");
    }
  } else if (lowerKey == "height" || lowerKey == "mat_h") {
    uint16_t h = val.toInt();
    if (h > 0) {
      LedMatrixConfig cur = led_driver_get_matrix_config();
      cur.height = h;
      s_prefs.begin("screentinker", false);
      s_prefs.putUShort("mat_h", cur.height);
      s_prefs.end();
      led_driver_set_count(cur.width * cur.height);
      led_driver_set_matrix_config(cur.width, cur.height, cur.wiring, cur.axis, cur.origin);
      Serial.printf("[OK] matrix height set to %d (total LEDs: %d)\n", cur.height, cur.width * cur.height);
    } else {
      Serial.println("[CLI] Invalid height. Must be > 0.");
    }
  } else if (lowerKey == "wiring" || lowerKey == "mat_wir") {
    LedMatrixConfig cur = led_driver_get_matrix_config();
    cur.wiring = (lowerVal == "progressive" || lowerVal == "linear") ? MATRIX_WIRING_PROGRESSIVE : MATRIX_WIRING_SERPENTINE;
    s_prefs.begin("screentinker", false);
    s_prefs.putUChar("mat_wir", (uint8_t)cur.wiring);
    s_prefs.end();
    led_driver_set_matrix_config(cur.width, cur.height, cur.wiring, cur.axis, cur.origin);
    Serial.printf("[OK] matrix wiring set to %s\n", (cur.wiring == MATRIX_WIRING_SERPENTINE) ? "serpentine" : "progressive");
  } else if (lowerKey == "axis" || lowerKey == "mat_axis") {
    LedMatrixConfig cur = led_driver_get_matrix_config();
    cur.axis = (lowerVal == "vertical" || lowerVal == "col") ? MATRIX_AXIS_VERTICAL : MATRIX_AXIS_HORIZONTAL;
    s_prefs.begin("screentinker", false);
    s_prefs.putUChar("mat_axis", (uint8_t)cur.axis);
    s_prefs.end();
    led_driver_set_matrix_config(cur.width, cur.height, cur.wiring, cur.axis, cur.origin);
    Serial.printf("[OK] matrix axis set to %s\n", (cur.axis == MATRIX_AXIS_VERTICAL) ? "vertical" : "horizontal");
  } else if (lowerKey == "origin" || lowerKey == "mat_orig") {
    LedMatrixConfig cur = led_driver_get_matrix_config();
    if (lowerVal == "top_right" || lowerVal == "top-right") cur.origin = MATRIX_ORIGIN_TOP_RIGHT;
    else if (lowerVal == "bottom_left" || lowerVal == "bottom-left") cur.origin = MATRIX_ORIGIN_BOTTOM_LEFT;
    else if (lowerVal == "bottom_right" || lowerVal == "bottom-right") cur.origin = MATRIX_ORIGIN_BOTTOM_RIGHT;
    else cur.origin = MATRIX_ORIGIN_TOP_LEFT;
    s_prefs.begin("screentinker", false);
    s_prefs.putUChar("mat_orig", (uint8_t)cur.origin);
    s_prefs.end();
    led_driver_set_matrix_config(cur.width, cur.height, cur.wiring, cur.axis, cur.origin);
    const char* oName = (cur.origin == MATRIX_ORIGIN_TOP_RIGHT) ? "top_right" :
                        (cur.origin == MATRIX_ORIGIN_BOTTOM_LEFT) ? "bottom_left" :
                        (cur.origin == MATRIX_ORIGIN_BOTTOM_RIGHT) ? "bottom_right" : "top_left";
    Serial.printf("[OK] matrix origin set to %s\n", oName);
  } else if (lowerKey == "brightness") {
    uint8_t b = val.toInt();
    led_driver_set_brightness(b);
    Serial.printf("[OK] LED brightness set to %d/255\n", b);
  } else if (lowerKey == "matrix") {
    String wStr = getCliArg(val, 0);
    String hStr = getCliArg(val, 1);
    if (wStr.length() > 0 && hStr.length() > 0) {
      uint16_t w = wStr.toInt();
      uint16_t h = hStr.toInt();
      if (w > 0 && h > 0) {
        LedMatrixConfig cur = led_driver_get_matrix_config();
        cur.width = w;
        cur.height = h;
        String wirStr = getCliArg(val, 2);
        wirStr.toLowerCase();
        if (wirStr.length() > 0) {
          cur.wiring = (wirStr == "progressive" || wirStr == "linear") ? MATRIX_WIRING_PROGRESSIVE : MATRIX_WIRING_SERPENTINE;
        }
        String axisStr = getCliArg(val, 3);
        axisStr.toLowerCase();
        if (axisStr.length() > 0) {
          cur.axis = (axisStr == "vertical" || axisStr == "col") ? MATRIX_AXIS_VERTICAL : MATRIX_AXIS_HORIZONTAL;
        }
        String origStr = getCliArg(val, 4);
        origStr.toLowerCase();
        if (origStr.length() > 0) {
          if (origStr == "top_right" || origStr == "top-right") cur.origin = MATRIX_ORIGIN_TOP_RIGHT;
          else if (origStr == "bottom_left" || origStr == "bottom-left") cur.origin = MATRIX_ORIGIN_BOTTOM_LEFT;
          else if (origStr == "bottom_right" || origStr == "bottom-right") cur.origin = MATRIX_ORIGIN_BOTTOM_RIGHT;
          else cur.origin = MATRIX_ORIGIN_TOP_LEFT;
        }
        s_prefs.begin("screentinker", false);
        s_prefs.putUShort("mat_w", cur.width);
        s_prefs.putUShort("mat_h", cur.height);
        s_prefs.putUChar("mat_wir", (uint8_t)cur.wiring);
        s_prefs.putUChar("mat_axis", (uint8_t)cur.axis);
        s_prefs.putUChar("mat_orig", (uint8_t)cur.origin);
        s_prefs.end();
        led_driver_set_count(cur.width * cur.height);
        led_driver_set_matrix_config(cur.width, cur.height, cur.wiring, cur.axis, cur.origin);
        const char* oName = (cur.origin == MATRIX_ORIGIN_TOP_RIGHT) ? "top_right" :
                            (cur.origin == MATRIX_ORIGIN_BOTTOM_LEFT) ? "bottom_left" :
                            (cur.origin == MATRIX_ORIGIN_BOTTOM_RIGHT) ? "bottom_right" : "top_left";
        Serial.printf("[OK] Matrix reconfigured: %dx%d (%d LEDs, wiring: %s, axis: %s, origin: %s)\n",
                      cur.width, cur.height, cur.width * cur.height,
                      cur.wiring == MATRIX_WIRING_SERPENTINE ? "serpentine" : "progressive",
                      cur.axis == MATRIX_AXIS_VERTICAL ? "vertical" : "horizontal",
                      oName);
      } else {
        Serial.println("[CLI] Invalid dimensions. Width and height must be > 0.");
      }
    } else {
      Serial.println("[CLI] Usage: set matrix <width> <height> [wiring] [axis] [origin]");
      Serial.println("  e.g.: set matrix 32 8 serpentine vertical top_left");
    }
#endif
  } else {
    Serial.printf("[CLI] Unknown key '%s'. Type 'help' to see configurable keys.\n", key.c_str());
  }
}

static void handleCliCommand(const String& rawLine) {
  String line = rawLine;
  line.trim();
  if (line.length() == 0) return;

  int sp = line.indexOf(' ');
  String cmd = (sp > 0) ? line.substring(0, sp) : line;
  String args = (sp > 0) ? line.substring(sp + 1) : "";
  cmd.trim();
  args.trim();
  String lowerCmd = cmd;
  lowerCmd.toLowerCase();

  if (lowerCmd == "help" || lowerCmd == "?") {
    printCliHelp();
    return;
  }
  if (lowerCmd == "get") {
    handleCliGet(args);
    return;
  }
  if (lowerCmd == "set") {
    handleCliSet(args);
    return;
  }
  if (lowerCmd == "export" || lowerCmd == "dump") {
    printCliExportJson(args == "pretty" || args == "-p");
    return;
  }
  if (lowerCmd == "reboot" || lowerCmd == "restart") {
    Serial.println("[CLI] Rebooting microcontroller...");
    delay(500);
    ESP.restart();
    return;
  }
  if (lowerCmd == "scan" || lowerCmd == "wifi_scan") {
    Serial.println("[WiFi] Scanning available networks...");
    WiFi.disconnect(true);
    delay(200);
    WiFi.mode(WIFI_STA);
    int n = WiFi.scanNetworks(false, true);
    Serial.printf("[WiFi] Found %d visible networks:\n", n);
    for (int i = 0; i < n; i++) {
      Serial.printf("  %2d. '%-24s' (RSSI: %3d dBm, Ch: %2d)\n",
                    i + 1, WiFi.SSID(i).c_str(), WiFi.RSSI(i), WiFi.channel(i));
    }
    WiFi.scanDelete();
    if (s_wifiAlwaysOn && g_wifiSsid.length() > 0) {
      connectWiFi();
    }
    return;
  }
  if (lowerCmd == "status") {
    Serial.printf("{\"status\":\"ok\",\"v\":1,\"version\":\"%s\",\"ip\":\"%s\",\"ssid\":\"%s\",\"connected\":%s,\"device_id\":\"%s\",\"multi_zone\":%s,\"wifi_always_on\":%s,\"psram_free\":%u,\"rssi\":%d}\n",
                  FIRMWARE_VERSION,
                  WiFi.localIP().toString().c_str(), g_wifiSsid.c_str(),
                  WiFi.status() == WL_CONNECTED ? "true" : "false",
                  g_deviceId.c_str(),
                  g_multiZone ? "true" : "false",
                  s_wifiAlwaysOn ? "true" : "false",
                  psramFound() ? ESP.getFreePsram() : 0,
                  WiFi.RSSI());
    return;
  }
  if (lowerCmd == "refresh") {
    fetchAndRender(true, s_currentItemIndex);
    return;
  }
  if (lowerCmd == "next") {
    int next = (s_totalItems > 0) ? ((s_currentItemIndex + 1) % s_totalItems) : (s_currentItemIndex + 1);
    fetchAndRender(true, next);
    return;
  }
  if (lowerCmd == "prev") {
    int prev = (s_totalItems > 0) ? ((s_currentItemIndex - 1 + s_totalItems) % s_totalItems) : max(0, s_currentItemIndex - 1);
    fetchAndRender(true, prev);
    return;
  }
  if (lowerCmd == "pair") {
    registerAndStartPairing();
    return;
  }
  if (lowerCmd == "reset") {
    Serial.println("[CLI] NVS wiped. Restarting device in 1 second...");
    delay(500);
    factoryResetNVS();
    return;
  }
  if (lowerCmd == "wifi_always_on" || lowerCmd == "always_on") {
    s_wifiAlwaysOn = true;
    s_prefs.begin("screentinker", false);
    s_prefs.putBool("wifi_always_on", s_wifiAlwaysOn);
    s_prefs.end();
    if (WiFi.status() != WL_CONNECTED) connectWiFi();
    Serial.println("[OK] Wi-Fi set to Always-On.");
    return;
  }
  if (lowerCmd == "wifi_powersave" || lowerCmd == "powersave") {
    s_wifiAlwaysOn = false;
    s_prefs.begin("screentinker", false);
    s_prefs.putBool("wifi_always_on", s_wifiAlwaysOn);
    s_prefs.end();
    disconnectWiFiIfPowerSave();
    Serial.println("[OK] Wi-Fi set to Power-Save.");
    return;
  }
  if (lowerCmd == "cache") {
    Serial.printf("--- PSRAM Cache Status ---\n");
    Serial.printf("PSRAM Free: %u KB / %u KB\n", ESP.getFreePsram() / 1024, ESP.getPsramSize() / 1024);
    for (int i = 0; i < MAX_CACHED_ITEMS; i++) {
      if (s_cache[i].valid) {
        Serial.printf("  Slot %d -> Item %d | ETag: %s\n", i, s_cache[i].itemIndex, s_cache[i].etag.c_str());
      }
    }
    return;
  }
#if defined(DEVICE_IS_LED_STRIP)
  if (lowerCmd == "led_test") {
    Serial.println("[LED] Running LED test sequence (Red, Green, Blue, White)...");
    led_driver_show_solid(255, 0, 0); delay(500);
    led_driver_show_solid(0, 255, 0); delay(500);
    led_driver_show_solid(0, 0, 255); delay(500);
    led_driver_show_solid(255, 255, 255); delay(500);
    led_driver_clear();
    Serial.println("[LED] Test sequence complete.");
    return;
  }
  if (lowerCmd == "led_off") {
    led_driver_clear();
    Serial.println("[LED] LEDs turned off.");
    return;
  }
  if (lowerCmd == "led_red") {
    led_driver_show_solid(255, 0, 0);
    Serial.println("[LED] Solid Red");
    return;
  }
  if (lowerCmd == "led_green") {
    led_driver_show_solid(0, 255, 0);
    Serial.println("[LED] Solid Green");
    return;
  }
  if (lowerCmd == "led_blue") {
    led_driver_show_solid(0, 0, 255);
    Serial.println("[LED] Solid Blue");
    return;
  }
  if (lowerCmd == "led_white") {
    led_driver_show_solid(255, 255, 255);
    Serial.println("[LED] Solid White");
    return;
  }
#endif
  if (lowerCmd == "poweroff" || lowerCmd == "shutdown" || lowerCmd == "off") {
    powerOffDevice();
    return;
  }
  if (lowerCmd == "menu") {
    s_inSystemMenu = true;
    s_inStatusScreen = false;
    s_inWifiPowerMenu = false;
    s_inAdvancedResetMenu = false;
    s_menuSelection = 0;
    s_menuOpenMillis = millis();
    showSystemMenu(0, false);
    return;
  }
  if (lowerCmd == "battery" || lowerCmd == "batt") {
    int soc = readBatteryPercent();
    int16_t volt = readBq27220Word(0x08);
    int16_t curr = readBq27220Word(0x0C);
    int16_t tempK = readBq27220Word(0x06);
    float tempC = (tempK > 0) ? (tempK / 10.0f - 273.15f) : -999.0f;
    bool chg = isBatteryCharging();
    bool usb = isUsbPowerConnected();
    Serial.printf("Battery: %d%% (%d mV, %d mA, %.1f C, charging=%s, usb=%s)\n",
                  soc, volt, curr, tempC, chg ? "yes" : "no", usb ? "yes" : "no");
    return;
  }
  if (lowerCmd == "ota_status" || lowerCmd == "ota") {
    OtaState st;
    ota_get_state(&st);
    Serial.printf("OTA: running='%s', next='%s', rollback=%s, pending=%s, status=%d\n",
                  st.running_partition ? st.running_partition : "unknown",
                  st.next_partition ? st.next_partition : "unknown",
                  st.is_rollback_possible ? "true" : "false",
                  st.is_pending_verification ? "true" : "false",
                  (int)st.status);
    return;
  }
  if (lowerCmd == "rollback") {
    ota_rollback_and_reboot();
    return;
  }
  if (lowerCmd.startsWith("update ") || lowerCmd.startsWith("ota ")) {
    int firstSpace = line.indexOf(' ');
    String rest = line.substring(firstSpace + 1);
    rest.trim();
    String url = rest;
    String sha = "";
    int secondSpace = rest.indexOf(' ');
    if (secondSpace > 0) {
      url = rest.substring(0, secondSpace);
      sha = rest.substring(secondSpace + 1);
      sha.trim();
    }
    if (url.startsWith("/")) {
      url = g_serverUrl + url;
    }
    showOtaUpdateScreen("Updating Firmware...", s_currentLang);
    ota_perform_update(url.c_str(), sha.length() > 0 ? sha.c_str() : nullptr);
    return;
  }

  Serial.printf("[CLI] Unknown command: '%s'. Type 'help' for command list.\n", cmd.c_str());
}

// ─── Serial Command Protocol (JSON & CLI) ────────────────────────────────────
void processSerialLine(const String& line) {
  if (line.length() == 0) return;

  // If not a JSON object, dispatch to Human-Friendly CLI
  if (!line.startsWith("{")) {
    handleCliCommand(line);
    return;
  }

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, line);
  if (err) {
    Serial.println("{\"status\":\"error\",\"v\":1,\"message\":\"Invalid JSON\"}");
    return;
  }

  int protoVersion = doc["v"] | 0;
  if (protoVersion == 0 || protoVersion > 1) {
    Serial.printf("{\"status\":\"error\",\"v\":1,\"message\":\"Unsupported protocol version: %d\"}\n", protoVersion);
    return;
  }

  const char* cmd = doc["cmd"];
  if (!cmd) return;

  if (strcmp(cmd, "config") == 0 || strcmp(cmd, "setup") == 0) {
    if (!doc["ssid"].is<String>() || doc["ssid"].as<String>().length() == 0) {
      Serial.println("{\"status\":\"error\",\"v\":1,\"message\":\"Missing required field: ssid\"}");
      return;
    }

    String ssid    = doc["ssid"] | "";
    String pass    = doc["pass"] | "";
    String server  = doc["server"] | g_serverUrl;
    String devId   = doc["device_id"] | "";
    String token   = doc["device_token"] | "";
    bool multiZone = !doc["multi_zone"].isNull() ? doc["multi_zone"].as<bool>() : (!doc["multizone"].isNull() ? doc["multizone"].as<bool>() : g_multiZone);
    if (!doc["wifi_always_on"].isNull()) {
      s_wifiAlwaysOn = doc["wifi_always_on"].as<bool>();
      s_prefs.begin("screentinker", false);
      s_prefs.putBool("wifi_always_on", s_wifiAlwaysOn);
      s_prefs.end();
    }

    saveConfigToNVS(ssid, pass, server, devId, token, multiZone);
    Serial.println("{\"status\":\"ok\",\"v\":1,\"message\":\"Configuration saved.\"}");

    if (devId.length() > 0 && token.length() > 0) {
      fetchAndRender(true);
    } else {
      registerAndStartPairing();
    }
  } else if (strcmp(cmd, "status") == 0) {
    float curT = -999.0f, curH = -1.0f;
    bool hasEnv = sht40_read(&curT, &curH);
    Serial.printf("{\"status\":\"ok\",\"v\":1,\"version\":\"%s\",\"ip\":\"%s\",\"connected\":%s,\"ssid\":\"%s\",\"antenna\":\"%s\",\"device_id\":\"%s\",\"multi_zone\":%s,\"wifi_always_on\":%s,\"orient_mode\":%d,\"active_orient\":%d,\"temp_c\":%s,\"humidity\":%s,\"psram_free\":%u,\"rssi\":%d}\n",
                  FIRMWARE_VERSION,
                  WiFi.localIP().toString().c_str(),
                  WiFi.status() == WL_CONNECTED ? "true" : "false",
                  g_wifiSsid.c_str(),
#if defined(PIN_WIFI_ANT_CONFIG)
                  digitalRead(PIN_WIFI_ANT_CONFIG) ? "external" : "internal",
#else
                  "default",
#endif
                  g_deviceId.c_str(),
                  g_multiZone ? "true" : "false",
                  s_wifiAlwaysOn ? "true" : "false",
                  (int)s_orientationMode,
                  s_activeOrientation,
                  hasEnv ? String(curT, 1).c_str() : "null",
                  hasEnv ? String(curH, 1).c_str() : "null",
                  psramFound() ? ESP.getFreePsram() : 0,
                  WiFi.RSSI());
  } else if (strcmp(cmd, "export") == 0 || strcmp(cmd, "export_config") == 0) {
    printCliExportJson(doc["pretty"] | false);
  } else if (strcmp(cmd, "sht40") == 0 || strcmp(cmd, "sensors") == 0) {
    float t = 0.0f, h = 0.0f;
    if (sht40_read(&t, &h)) {
      Serial.printf("{\"status\":\"ok\",\"v\":1,\"sensor\":\"SHT40\",\"temp_c\":%.2f,\"humidity\":%.2f}\n", t, h);
    } else {
      Serial.println("{\"status\":\"error\",\"v\":1,\"message\":\"SHT40 read failed or sensor not available\"}");
    }
  } else if (strcmp(cmd, "imu") == 0 || strcmp(cmd, "accel") == 0) {
    int16_t ax = 0, ay = 0, az = 0;
    bool ok = imu_read_accel(&ax, &ay, &az);
    int detected = imu_detect_orientation(s_activeOrientation);
    char letter = 'A' + (s_activeOrientation >= 0 && s_activeOrientation <= 3 ? s_activeOrientation : 0);
    char detLetter = 'A' + (detected >= 0 && detected <= 3 ? detected : 0);
    Serial.printf("{\"status\":\"ok\",\"v\":1,\"sensor\":\"LSM6DS3\",\"ok\":%s,\"ax\":%d,\"ay\":%d,\"az\":%d,\"detected\":%d,\"detected_letter\":\"%c\",\"active\":%d,\"active_letter\":\"%c\",\"mode\":%d,\"debug_screen\":%s}\n",
                  ok ? "true" : "false", ax, ay, az, detected, detLetter, s_activeOrientation, letter, (int)s_orientationMode, s_imuDebugScreen ? "true" : "false");
  } else if (strcmp(cmd, "imu_debug") == 0 || strcmp(cmd, "debug") == 0) {
    if (doc.containsKey("screen")) {
      s_imuDebugScreen = doc["screen"].as<bool>();
    } else {
      s_imuDebugScreen = !s_imuDebugScreen;
    }
    Serial.printf("{\"status\":\"ok\",\"v\":1,\"imu_debug_screen\":%s,\"active_letter\":\"%c\",\"orient\":%d}\n",
                  s_imuDebugScreen ? "true" : "false", 'A' + (s_activeOrientation >= 0 && s_activeOrientation <= 3 ? s_activeOrientation : 0), s_activeOrientation);
    if (s_imuDebugScreen) {
      showImuDebugLetterScreen(s_activeOrientation);
    } else {
      fetchAndRender(true);
    }
  } else if (strcmp(cmd, "logs") == 0 || strcmp(cmd, "dump_logs") == 0) {
    diag_log_dump_stdout();
  } else if (strcmp(cmd, "clear_logs") == 0) {
    diag_log_clear();
    Serial.println("{\"status\":\"ok\",\"v\":1,\"message\":\"Diagnostic logs cleared\"}");
  } else if (strcmp(cmd, "upload_logs") == 0) {
    bool ok = uploadLogsToServer();
    Serial.printf("{\"status\":\"%s\",\"v\":1}\n", ok ? "ok" : "error");
  } else if (strcmp(cmd, "ota_status") == 0) {
    OtaState st;
    ota_get_state(&st);
    Serial.printf("{\"status\":\"ok\",\"v\":1,\"running\":\"%s\",\"next\":\"%s\",\"rollback_possible\":%s,\"pending_verify\":%s,\"ota_status\":%d}\n",
                  st.running_partition ? st.running_partition : "unknown",
                  st.next_partition ? st.next_partition : "unknown",
                  st.is_rollback_possible ? "true" : "false",
                  st.is_pending_verification ? "true" : "false",
                  (int)st.status);
  } else if (strcmp(cmd, "rollback") == 0) {
    ota_rollback_and_reboot();
  } else if (strcmp(cmd, "update") == 0 || strcmp(cmd, "ota") == 0) {
    String url = doc["url"] | "";
    String sha = doc["sha256"] | "";
    if (url.length() > 0) {
      if (url.startsWith("/")) {
        url = g_serverUrl + url;
      }
      showOtaUpdateScreen("Updating Firmware...", s_currentLang);
      bool ok = ota_perform_update(url.c_str(), sha.length() > 0 ? sha.c_str() : nullptr);
      Serial.printf("{\"status\":\"%s\",\"v\":1}\n", ok ? "ok" : "error");
    } else {
      Serial.println("{\"status\":\"error\",\"v\":1,\"message\":\"Missing required field: url\"}");
    }
  } else if (strcmp(cmd, "set_orientation") == 0 || strcmp(cmd, "orientation") == 0) {
    if (!doc["mode"].isNull()) {
      const char* m = doc["mode"].as<const char*>();
      if (strcasecmp(m, "auto") == 0 && s_hasImu) s_orientationMode = ORIENT_MODE_AUTO;
      else if (strcasecmp(m, "portrait") == 0) s_orientationMode = ORIENT_MODE_PORTRAIT;
      else if (strcasecmp(m, "landscape") == 0) s_orientationMode = ORIENT_MODE_LANDSCAPE;
    } else {
      if (s_hasImu) {
        s_orientationMode = (OrientationMode)(((int)s_orientationMode + 1) % 3);
      } else {
        s_orientationMode = (s_orientationMode == ORIENT_MODE_LANDSCAPE) ? ORIENT_MODE_PORTRAIT : ORIENT_MODE_LANDSCAPE;
      }
    }
    s_prefs.begin("screentinker", false);
    s_prefs.putUChar("orient_mode", (uint8_t)s_orientationMode);
    s_prefs.end();
    if (s_orientationMode == ORIENT_MODE_LANDSCAPE) s_activeOrientation = ORIENTATION_LANDSCAPE_0;
    else if (s_orientationMode == ORIENT_MODE_PORTRAIT) s_activeOrientation = ORIENTATION_PORTRAIT_90;
    else if (s_orientationMode == ORIENT_MODE_AUTO && s_hasImu) {
      int detected = imu_detect_orientation(s_activeOrientation);
      if (detected >= 0) s_activeOrientation = detected;
    }
    Serial.printf("{\"status\":\"ok\",\"v\":1,\"orientation_mode\":%d,\"active_orient\":%d}\n", (int)s_orientationMode, s_activeOrientation);
    fetchAndRender(true);
  } else if (strcmp(cmd, "set_multizone") == 0 || strcmp(cmd, "multizone") == 0) {
    if (!doc["enabled"].isNull()) {
      g_multiZone = doc["enabled"].as<bool>();
    } else if (!doc["multi_zone"].isNull()) {
      g_multiZone = doc["multi_zone"].as<bool>();
    } else {
      g_multiZone = !g_multiZone;
    }
    s_prefs.begin("screentinker", false);
    s_prefs.putBool("multi_zone", g_multiZone);
    s_prefs.end();
    cacheClear();
    Serial.printf("{\"status\":\"ok\",\"v\":1,\"multi_zone\":%s}\n", g_multiZone ? "true" : "false");
    fetchAndRender(true);
  } else if (strcmp(cmd, "scan") == 0 || strcmp(cmd, "wifi_scan") == 0) {
    Serial.println("[WiFi] Scanning available networks...");
    WiFi.disconnect(true);
    delay(200);
    WiFi.mode(WIFI_STA);
#if defined(CONFIG_IDF_TARGET_ESP32C6) || defined(ARDUINO_XIAO_ESP32C6)
    wifi_country_t country = {
        .cc = "DE",
        .schan = 1,
        .nchan = 13,
        .max_tx_power = 20,
        .policy = WIFI_COUNTRY_POLICY_MANUAL
    };
    esp_wifi_set_country(&country);
#endif
    int n = WiFi.scanNetworks(false, true);
    Serial.printf("{\"status\":\"ok\",\"v\":1,\"count\":%d,\"networks\":[", n);
    for (int i = 0; i < n; i++) {
      Serial.printf("{\"ssid\":\"%s\",\"rssi\":%d,\"channel\":%d}%s",
                    WiFi.SSID(i).c_str(), WiFi.RSSI(i), WiFi.channel(i), (i == n - 1) ? "" : ",");
    }
    Serial.println("]}");
    WiFi.scanDelete();
  } else if (strcmp(cmd, "wifi_always_on") == 0 || strcmp(cmd, "wifi_mode") == 0 || strcmp(cmd, "powersave") == 0) {
    if (!doc["enabled"].isNull()) {
      s_wifiAlwaysOn = doc["enabled"].as<bool>();
    } else if (!doc["always_on"].isNull()) {
      s_wifiAlwaysOn = doc["always_on"].as<bool>();
    } else {
      s_wifiAlwaysOn = !s_wifiAlwaysOn;
    }
    s_prefs.begin("screentinker", false);
    s_prefs.putBool("wifi_always_on", s_wifiAlwaysOn);
    s_prefs.end();
    if (!s_wifiAlwaysOn) {
      disconnectWiFiIfPowerSave();
    } else if (WiFi.status() != WL_CONNECTED) {
      connectWiFi();
    }
    Serial.printf("{\"status\":\"ok\",\"v\":1,\"wifi_always_on\":%s}\n", s_wifiAlwaysOn ? "true" : "false");
  } else if (strcmp(cmd, "antenna") == 0) {
#if defined(PIN_WIFI_ANT_CONFIG)
    if (!doc["mode"].isNull()) {
      int mode = doc["mode"].as<int>();
      pinMode(PIN_WIFI_ANT_CONFIG, OUTPUT);
      digitalWrite(PIN_WIFI_ANT_CONFIG, mode ? HIGH : LOW);
      s_prefs.begin("screentinker", false);
      s_prefs.putUChar("wifi_ant", (uint8_t)mode);
      s_prefs.end();
    }
    Serial.printf("{\"status\":\"ok\",\"v\":1,\"antenna\":\"%s\"}\n", digitalRead(PIN_WIFI_ANT_CONFIG) ? "external" : "internal");
#else
    Serial.println("{\"status\":\"error\",\"v\":1,\"message\":\"Antenna switching not supported on this board\"}");
#endif
  } else if (strcmp(cmd, "reset") == 0) {
    Serial.println("{\"status\":\"ok\",\"v\":1,\"message\":\"NVS wiped. Restarting device.\"}");
    delay(500);
    factoryResetNVS();
  } else if (strcmp(cmd, "refresh") == 0) {
    fetchAndRender(true, s_currentItemIndex);
  } else if (strcmp(cmd, "instructions") == 0) {
    showOnboardingScreen(s_currentLang);
#if defined(DEVICE_IS_LED_STRIP)
  } else if (strcmp(cmd, "led") == 0) {
    uint8_t r = doc["r"] | 0;
    uint8_t g = doc["g"] | 0;
    uint8_t b = doc["b"] | 0;
    if (doc.containsKey("brightness")) {
      led_driver_set_brightness(doc["brightness"].as<uint8_t>());
    }
    led_driver_show_solid(r, g, b);
    Serial.printf("{\"status\":\"ok\",\"v\":1,\"r\":%d,\"g\":%d,\"b\":%d}\n", r, g, b);
  } else if (strcmp(cmd, "matrix") == 0 || strcmp(cmd, "set_matrix") == 0) {
    LedMatrixConfig cur = led_driver_get_matrix_config();
    if (doc["wiring"].is<const char*>()) {
      const char* w = doc["wiring"].as<const char*>();
      cur.wiring = (strcasecmp(w, "progressive") == 0 || strcasecmp(w, "linear") == 0)
                     ? MATRIX_WIRING_PROGRESSIVE : MATRIX_WIRING_SERPENTINE;
    }
    if (doc["origin"].is<const char*>()) {
      const char* o = doc["origin"].as<const char*>();
      if (strcasecmp(o, "top_right") == 0 || strcasecmp(o, "top-right") == 0) cur.origin = MATRIX_ORIGIN_TOP_RIGHT;
      else if (strcasecmp(o, "bottom_left") == 0 || strcasecmp(o, "bottom-left") == 0) cur.origin = MATRIX_ORIGIN_BOTTOM_LEFT;
      else if (strcasecmp(o, "bottom_right") == 0 || strcasecmp(o, "bottom-right") == 0) cur.origin = MATRIX_ORIGIN_BOTTOM_RIGHT;
      else cur.origin = MATRIX_ORIGIN_TOP_LEFT;
    }
    if (doc["axis"].is<const char*>()) {
      const char* a = doc["axis"].as<const char*>();
      cur.axis = (strcasecmp(a, "vertical") == 0 || strcasecmp(a, "col") == 0)
                   ? MATRIX_AXIS_VERTICAL : MATRIX_AXIS_HORIZONTAL;
    }
    if (doc["width"].is<int>()) cur.width = doc["width"].as<int>();
    if (doc["height"].is<int>()) cur.height = doc["height"].as<int>();

    s_prefs.begin("screentinker", false);
    s_prefs.putUShort("mat_w", cur.width);
    s_prefs.putUShort("mat_h", cur.height);
    s_prefs.putUChar("mat_wir", (uint8_t)cur.wiring);
    s_prefs.putUChar("mat_orig", (uint8_t)cur.origin);
    s_prefs.putUChar("mat_axis", (uint8_t)cur.axis);
    s_prefs.end();

    led_driver_set_matrix_config(cur.width, cur.height, cur.wiring, cur.axis, cur.origin);
    Serial.printf("{\"status\":\"ok\",\"v\":1,\"width\":%d,\"height\":%d,\"wiring\":\"%s\",\"origin\":%d,\"axis\":\"%s\"}\n",
                  cur.width, cur.height,
                  cur.wiring == MATRIX_WIRING_SERPENTINE ? "serpentine" : "progressive",
                  (int)cur.origin,
                  cur.axis == MATRIX_AXIS_VERTICAL ? "vertical" : "horizontal");
#endif
  } else if (strcmp(cmd, "nowifi") == 0) {
    showNoWifiScreen(s_currentLang);
  } else if (strcmp(cmd, "pair") == 0) {
    registerAndStartPairing();
  } else if (strcmp(cmd, "poweroff") == 0 || strcmp(cmd, "shutdown") == 0) {
    powerOffDevice();
  } else if (strcmp(cmd, "menu") == 0) {
    s_inSystemMenu = true;
    s_inStatusScreen = false;
    s_inWifiPowerMenu = false;
    s_inAdvancedResetMenu = false;
    s_menuSelection = 0;
    s_menuOpenMillis = millis();
    showSystemMenu(0, false);
  } else {
    Serial.printf("{\"status\":\"error\",\"v\":1,\"message\":\"Unknown command: %s\"}\n", cmd);
  }
}

// ─── Arduino Setup & Main Loop ────────────────────────────────────────────────
void setup() {
  s_bootMillis = millis();
  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT && ARDUINO_USB_MODE
  // Native USB serial (XIAO C3/C6/S3): with a cable plugged in but no terminal reading, every write
  // waits out the 100 ms default timeout once the buffer is full, so a poll's ~15 log lines froze the
  // loop for over a second and animations stalled ("works while we watch it"). Drop output instead.
  Serial.setTxTimeoutMs(0);
#endif
  delay(50);
  initBoardPowerAndPins();

  diag_log_init();
  diag_log_printf(DIAG_LOG_INFO, "Boot", "ScreenTinker MCU v%s (%s) booting...", FIRMWARE_VERSION, DEVICE_PROFILE_NAME);
  ota_init();

  OtaState otaState;
  ota_get_state(&otaState);
  if (otaState.is_pending_verification) {
    rtc_lastEtag[0] = '\0';
    Serial.println("[OTA] Firmware pending verification: cleared rtc_lastEtag to enforce full frame HTTP 200 refresh.");
  }

  esp_sleep_wakeup_cause_t wakeup_cause = esp_sleep_get_wakeup_cause();
  if (wakeup_cause == ESP_SLEEP_WAKEUP_UNDEFINED) {
    rtc_consecutivePartialCount = 0;
  }

  initPsramBuffers();

  ensureI2C();
#if defined(DEVICE_IS_LED_STRIP)
  s_prefs.begin("screentinker", true);
  uint16_t matW = s_prefs.getUShort("mat_w", (uint16_t)DEVICE_DISPLAY_WIDTH);
  uint16_t matH = s_prefs.getUShort("mat_h", (uint16_t)DEVICE_DISPLAY_HEIGHT);
  uint8_t matWir = s_prefs.getUChar("mat_wir", (uint8_t)MATRIX_WIRING_SERPENTINE);
  uint8_t matAxis = s_prefs.getUChar("mat_axis", (uint8_t)MATRIX_AXIS_HORIZONTAL);
  uint8_t matOrig = s_prefs.getUChar("mat_orig", (uint8_t)MATRIX_ORIGIN_TOP_LEFT);
  s_prefs.end();

  uint16_t totalLeds = (matW > 0 && matH > 0) ? (matW * matH) : 5;
  led_driver_init(totalLeds);
  led_driver_set_matrix_config(matW, matH, (MatrixWiring)matWir, (MatrixAxis)matAxis, (MatrixOrigin)matOrig);
  // Saved server settings (brightness, power limit, colour order), and brownout learning.
  led_config_begin();
  oled_status_init();
#elif defined(DEVICE_IS_RGB_LCD)
  lcd_driver_init();
  lcd_driver_set_backlight(255);
#endif
  if (sht40_init()) {
    Serial.println("[SHT40] Sensirion SHT40 temperature & humidity sensor initialized.");
  } else {
    String foundAddrs = "";
#if defined(PIN_I2C_SDA) && defined(PIN_I2C_SCL)
    if (s_wireInitialized) {
      for (uint8_t addr = 0x08; addr <= 0x77; ++addr) {
        Wire.beginTransmission(addr);
        if (Wire.endTransmission() == 0) {
          char hexBuf[8];
          snprintf(hexBuf, sizeof(hexBuf), "0x%02X", addr);
          if (foundAddrs.length() > 0) foundAddrs += ",";
          foundAddrs += hexBuf;
        }
      }
    }
#endif
    Serial.printf("[SHT40] Sensor not detected on I2C bus (scan: %s).\n",
                  foundAddrs.length() > 0 ? foundAddrs.c_str() : "none");
  }

#if DEVICE_SUPPORTS_IMU
  if (imu_init()) {
    s_hasImu = true;
    Serial.println("[IMU] LSM6DS3TR-C 6-axis IMU detected & initialized.");
  } else {
    s_hasImu = false;
    Serial.println("[IMU] LSM6DS3TR-C not detected on I2C bus.");
  }
#else
  s_hasImu = false;
#endif

#if DEVICE_SUPPORTS_TOUCH
  if (touch_init()) {
    Serial.println("[Touch] Capacitive touch digitizer initialized.");
    touch_sleep();
  } else {
    Serial.println("[Touch] Capacitive touch digitizer not detected.");
  }
#endif

  loadConfigFromNVS();

  if (checkCriticalBatteryAndShutdown()) {
    return;
  }

  if (s_hasImu && (s_orientationMode == ORIENT_MODE_AUTO || s_imuDebugScreen)) {
    int detected = imu_detect_orientation(s_activeOrientation);
    if (detected >= 0) {
      s_activeOrientation = detected;
      Serial.printf("[Orientation] Initial IMU orientation detected: %d ('%c')\n",
                    s_activeOrientation, 'A' + (s_activeOrientation >= 0 && s_activeOrientation <= 3 ? s_activeOrientation : 0));
    }
  }

  if (s_imuDebugScreen) {
    s_orientationMode = ORIENT_MODE_AUTO;
    Serial.println("\n[IMU DEBUG] Debug Screen Mode ACTIVE — displaying Letter Screen (A, B, C, D)...");
    showImuDebugLetterScreen(s_activeOrientation);
    return;
  }

  bool isConfigured = (g_wifiSsid.length() > 0 && g_wifiSsid != "Your-WiFi-SSID");
  bool isPaired = (isConfigured && g_deviceId.length() > 0 && g_deviceToken.length() > 0 && g_deviceId != "your-device-uuid");

#if defined(DEVICE_IS_LED_STRIP)
  static uint32_t lastPulseMillis = 0;
  if (!isPaired && (millis() - lastPulseMillis > 30)) {
    lastPulseMillis = millis();
    float phase = (millis() % 3000) / 3000.0f;
    led_driver_pulse_status(phase, 255, 140, 0); // Gentle amber breathing while awaiting pairing
  }
#endif

  if (wakeup_cause == ESP_SLEEP_WAKEUP_EXT1 || wakeup_cause == ESP_SLEEP_WAKEUP_EXT0) {
    // ─── Button Wakeup: Instant Responsiveness & Open System Menu ───
    Serial.println("\n>>> [Wakeup] Woken by Button Press! Opening System Menu in Interactive Mode...");
    rtc_unchangedCycles = 0; // Reset adaptive backoff on user action
    s_inInteractiveMode = true;
    s_interactiveUntilMillis = millis() + 30000;
    s_inSystemMenu = true;
    s_inStatusScreen = false;
    s_inWifiPowerMenu = false;
    s_inAdvancedResetMenu = false;
    s_menuSelection = 0;
    s_menuOpenMillis = millis();
    showSystemMenu(0, false);
    return;
  }

  if (wakeup_cause == ESP_SLEEP_WAKEUP_TIMER) {
    // ─── Scheduled Background Timer Wakeup ───
    Serial.printf("\n>>> [Wakeup] Woken by RTC Timer (Adaptive 304 Count: %d). Running background sync...\n", rtc_unchangedCycles);
    s_inInteractiveMode = false;
    if (isConfigured && isPaired) {
      s_currentItemIndex = rtc_currentItemIndex;
      fetchAndRender(false);

      // Adaptive Sleep Calculation
      uint32_t baseSec = max((uint32_t)10, (uint32_t)(s_syncIntervalMs / 1000));
      uint32_t sleepSec = baseSec;

      // Only apply the 5m-30m adaptive multiplier when the server's base interval is short (< 30 min).
      // When the server explicitly instructed a long sleep (e.g. overnight power schedule or long dwell),
      // obey the server's instructed sleep interval directly instead of clamping it down.
      if (baseSec < 1800) {
        if (rtc_unchangedCycles >= 10) {
          sleepSec = min((uint32_t)1800, baseSec * 10); // up to 30 min
        } else if (rtc_unchangedCycles >= 6) {
          sleepSec = min((uint32_t)600, baseSec * 4);  // up to 10 min
        } else if (rtc_unchangedCycles >= 3) {
          sleepSec = min((uint32_t)300, baseSec * 2);  // up to 5 min
        }
      }
      rtc_lastSyncIntervalS = sleepSec;
      scheduleNextSync(sleepSec);
      return;
    }
  }

  // ─── Cold Boot / Reset ───
  Serial.println("\n=============================================");
  Serial.printf("  ScreenTinker v%s — %s\n", FIRMWARE_VERSION, DEVICE_MODEL_NAME);
  Serial.println("  Adaptive Deep Sleep & Ultra-Low-Power Engine");
  Serial.println("=============================================");

  rtc_unchangedCycles = 0;
  rtc_consecutivePartialCount = 0;
  s_inInteractiveMode = false;

  if (isConfigured) {
    showSplashScreen(FIRMWARE_VERSION, (s_currentLang == LANG_DE) ? "Verbinde mit WLAN & Server..." : "Connecting to network...");
    if (isPaired) {
      Serial.println("[Setup] Device configured and paired. Syncing content...");
      fetchAndRender(true);

      // Enter initial deep sleep for slide interval
      uint32_t baseSec = max((uint32_t)10, (uint32_t)(s_syncIntervalMs / 1000));
      rtc_lastSyncIntervalS = baseSec;
      scheduleNextSync(baseSec);
      if (!isUsbPowerConnected()) return;
    } else {
      Serial.println("\n[Setup] Wi-Fi configured, but device not paired. Starting 6-digit Pairing flow...");
      registerAndStartPairing();
    }
  } else {
    Serial.println("\n[Setup] No Wi-Fi credentials configured.");
#if defined(DEVICE_IS_LED_STRIP)
    Serial.println("[Setup] Displaying Onboarding instructions on OLED / status LED...");
#else
    Serial.println("[Setup] Displaying Onboarding instructions on E-Paper...");
#endif
    showOnboardingScreen(s_currentLang);
    startCaptivePortal();
    Serial.println("[Setup] Options: Connect to Wi-Fi 'ScreenTinker-Setup' OR send JSON via Web-Flasher.");
  }

  s_lastSyncMillis = millis();
}

static void handleWifiPowerAction(int selection) {
  s_menuOpenMillis = millis();
  s_interactiveUntilMillis = millis() + 30000;
  if (selection == 0) {
    // 0: Wi-Fi TX Power Toggle (MAX -> MED -> LOW -> MAX)
    s_wifiTxPowerLevel = (s_wifiTxPowerLevel + 1) % 3;
    s_prefs.begin("screentinker", false);
    s_prefs.putUChar("wifi_tx_pwr", s_wifiTxPowerLevel);
    s_prefs.end();
    wifi_power_t pwrEnum = (s_wifiTxPowerLevel == 1) ? WIFI_POWER_15dBm :
                           (s_wifiTxPowerLevel == 2) ? WIFI_POWER_11dBm : WIFI_POWER_19_5dBm;
    WiFi.setTxPower(pwrEnum);
    Serial.printf("\n>>> [WifiPowerMenu] Wi-Fi TX Power switched to level %d (%s)!\n",
                  s_wifiTxPowerLevel, (s_wifiTxPowerLevel == 1) ? "15 dBm" : (s_wifiTxPowerLevel == 2) ? "11 dBm" : "19.5 dBm");
    showWifiPowerMenu(0, true);
  } else if (selection == 1) {
#if defined(DEVICE_IS_LED_STRIP) || defined(DEVICE_IS_RGB_LCD)
    s_wifiAlwaysOn = !s_wifiAlwaysOn;
    s_prefs.begin("screentinker", false);
    s_prefs.putBool("wifi_always_on", s_wifiAlwaysOn);
    s_prefs.end();
    if (!s_wifiAlwaysOn) {
      disconnectWiFiIfPowerSave();
    } else if (WiFi.status() != WL_CONNECTED) {
      connectWiFi();
    }
    Serial.printf("\n>>> [WifiPowerMenu] Wi-Fi Mode switched to: %s\n", s_wifiAlwaysOn ? "Always-On" : "Power-Save");
#else
    // 1: Battery Cutoff Toggle (5% -> 10% -> 15% -> 3% -> 5%)
    if (s_criticalBatteryPct == 3) s_criticalBatteryPct = 5;
    else if (s_criticalBatteryPct == 5) s_criticalBatteryPct = 10;
    else if (s_criticalBatteryPct == 10) s_criticalBatteryPct = 15;
    else s_criticalBatteryPct = 3;
    s_prefs.begin("screentinker", false);
    s_prefs.putUChar("batt_cutoff", s_criticalBatteryPct);
    s_prefs.end();
    Serial.printf("\n>>> [WifiPowerMenu] Battery cutoff threshold changed to: %d%%\n", s_criticalBatteryPct);
#endif
    showWifiPowerMenu(1, true);
  } else if (selection == 2) {
    // 2: Back to Main Menu
    s_inWifiPowerMenu = false;
    s_inSystemMenu = true;
    s_menuSelection = 3; // Focus 4. WI-FI & POWER ->
    s_menuOpenMillis = millis();
    Serial.println("\n>>> [WifiPowerMenu] Returning to System Menu...");
    showSystemMenu(s_menuSelection, false);
  }
}

static void handleAdvancedResetAction(int selection) {
  s_menuOpenMillis = millis();
  s_interactiveUntilMillis = millis() + 30000;
  if (selection == 0) {
    // Ask for unpair confirmation
    s_confirmAction = 1;
    Serial.println("\n>>> [AdvancedMenu] Requesting Unpair confirmation...");
    showAdvancedResetMenu(0, 1, true);
  } else if (selection == 1) {
    // Ask for factory reset confirmation
    s_confirmAction = 2;
    Serial.println("\n>>> [AdvancedMenu] Requesting Factory Reset confirmation...");
    showAdvancedResetMenu(1, 2, true);
  } else if (selection == 2) {
    // Back to Main Menu
    s_inAdvancedResetMenu = false;
    s_confirmAction = 0;
    s_inSystemMenu = true;
    s_menuSelection = 5; // Focus 6. ADVANCED & RESET ->
    s_menuOpenMillis = millis();
    Serial.println("\n>>> [AdvancedMenu] Returning to System Menu...");
    showSystemMenu(s_menuSelection, false);
  }
}

static void executeConfirmedAdvancedAction(uint8_t action) {
  s_confirmAction = 0;
  if (action == 1) {
    // Unpair Device
    s_inAdvancedResetMenu = false;
#if DEVICE_SUPPORTS_TOUCH
    touch_sleep();
#endif
    Serial.println("\n>>> [AdvancedMenu] UNPAIR CONFIRMED! Generating new pairing code...");
    saveConfigToNVS(g_wifiSsid, g_wifiPass, g_serverUrl, "", "");
    registerAndStartPairing();
  } else if (action == 2) {
    // Factory Reset
    s_inAdvancedResetMenu = false;
#if DEVICE_SUPPORTS_TOUCH
    touch_sleep();
#endif
    Serial.println("\n>>> [AdvancedMenu] FACTORY RESET CONFIRMED! Erasing NVS...");
    factoryResetNVS();
  }
}

static void executeMenuAction(int selection) {
  s_menuOpenMillis = millis();
  s_interactiveUntilMillis = millis() + 30000;
  bool isConfigured = (g_wifiSsid.length() > 0 && g_wifiSsid != "Your-WiFi-SSID");
  bool isPaired = (isConfigured && g_deviceId.length() > 0 && g_deviceToken.length() > 0 && g_deviceId != "your-device-uuid");

#if defined(DEVICE_IS_LED_STRIP)
  static uint32_t lastPulseMillis = 0;
  if (!isPaired && (millis() - lastPulseMillis > 30)) {
    lastPulseMillis = millis();
    float phase = (millis() % 3000) / 3000.0f;
    led_driver_pulse_status(phase, 255, 140, 0); // Gentle amber breathing while awaiting pairing
  }
#endif
  if (selection == 0) {
    // 0: Status & Info
    s_inSystemMenu = false;
    s_inStatusScreen = true;
    showStatusInfoScreen();
  } else if (selection == 1) {
    // 1: Orientation Mode Cycle
    if (s_hasImu) {
      s_orientationMode = (OrientationMode)(((int)s_orientationMode + 1) % 3);
    } else {
      s_orientationMode = (s_orientationMode == ORIENT_MODE_LANDSCAPE) ? ORIENT_MODE_PORTRAIT : ORIENT_MODE_LANDSCAPE;
    }
    s_prefs.begin("screentinker", false);
    s_prefs.putUChar("orient_mode", (uint8_t)s_orientationMode);
    s_prefs.end();
    rtc_consecutivePartialCount = 0;

    if (s_orientationMode == ORIENT_MODE_LANDSCAPE) {
      s_activeOrientation = ORIENTATION_LANDSCAPE_0;
    } else if (s_orientationMode == ORIENT_MODE_PORTRAIT) {
      s_activeOrientation = ORIENTATION_PORTRAIT_90;
    } else if (s_orientationMode == ORIENT_MODE_AUTO && s_hasImu) {
      int detected = imu_detect_orientation(s_activeOrientation);
      if (detected >= 0) s_activeOrientation = detected;
    }

    Serial.printf("\n>>> [SystemMenu] Orientation mode changed to: %d (%s)!\n",
                  (int)s_orientationMode,
                  (s_orientationMode == ORIENT_MODE_AUTO) ? "Auto (IMU)" : (s_orientationMode == ORIENT_MODE_PORTRAIT) ? "Portrait" : "Landscape");
    showSystemMenu(s_menuSelection, true); // Fast Partial Refresh!
  } else if (selection == 2) {
    // 2: Refresh Mode Toggle (Smart Partial [6:1] <-> Always Full)
    if (DEVICE_SUPPORTS_PARTIAL_REFRESH) {
      s_refreshMode = (s_refreshMode == REFRESH_MODE_SMART_PARTIAL) ? REFRESH_MODE_ALWAYS_FULL : REFRESH_MODE_SMART_PARTIAL;
      s_prefs.begin("screentinker", false);
      s_prefs.putUChar("refresh_mode", s_refreshMode);
      s_prefs.end();
      rtc_consecutivePartialCount = 0;
      Serial.printf("\n>>> [SystemMenu] Refresh Mode changed to: %s\n",
                    (s_refreshMode == REFRESH_MODE_SMART_PARTIAL) ? "Smart Partial [6:1]" : "Always Full");
    } else {
      Serial.println("\n>>> [SystemMenu] This device target only supports Full Refresh (Spectra 6).");
    }
    showSystemMenu(s_menuSelection, true); // Fast Partial Refresh!
  } else if (selection == 3) {
    // 3: Wi-Fi & Power Subpage
    s_inSystemMenu = false;
    s_inWifiPowerMenu = true;
    s_wifiPowerSelection = 0;
    s_menuOpenMillis = millis();
    Serial.println("\n>>> [SystemMenu] Opening Wi-Fi & Power Subpage...");
    showWifiPowerMenu(0, false);
  } else if (selection == 4) {
    // 4: Language Toggle (EN <-> DE)
    s_currentLang = (s_currentLang == LANG_EN) ? LANG_DE : LANG_EN;
    s_prefs.begin("screentinker", false);
    s_prefs.putUChar("lang", (uint8_t)s_currentLang);
    s_prefs.end();
    Serial.printf("\n>>> [SystemMenu] Language changed to: %s\n", (s_currentLang == LANG_DE) ? "DE" : "EN");
    showSystemMenu(s_menuSelection, true); // Fast Partial Refresh!
  } else if (selection == 5) {
    // 5: Advanced & Reset Subpage
    s_inSystemMenu = false;
    s_inAdvancedResetMenu = true;
    s_advancedSelection = 0;
    s_confirmAction = 0;
    s_menuOpenMillis = millis();
    Serial.println("\n>>> [SystemMenu] Opening Advanced & Reset Subpage...");
    showAdvancedResetMenu(0, 0, false);
  } else if (selection == 6) {
    // 6: Ausschalten / Standby
#if DEVICE_SUPPORTS_TOUCH
    touch_sleep();
#endif
    powerOffDevice();
  } else if (selection == 7) {
    // 7: Zurück / Schließen -> Deep Sleep
    s_inSystemMenu = false;
    s_inInteractiveMode = false;
#if DEVICE_SUPPORTS_TOUCH
    touch_sleep();
#endif
    redrawCurrentState();
    if (isConfigured && isPaired) {
      uint32_t baseSec = max((uint32_t)10, (uint32_t)(s_syncIntervalMs / 1000));
      scheduleNextSync(baseSec);
    }
  }
}

void loop() {
#if defined(DEVICE_IS_LED_STRIP)
  anim_tick();   // shows the next animation frame when it is due
#endif
  if (checkCriticalBatteryAndShutdown()) return;

  if (!s_apModeActive) {
    OtaState otaCheck;
    ota_get_state(&otaCheck);
    if (otaCheck.is_pending_verification && (s_otaVerifyFailures >= 3 || ((millis() - s_bootMillis > 90000) && s_otaVerifyFailures > 0))) {
      Serial.println("[OTA] Critical: Pending verification failed (>=3 failures or >90s elapsed on USB). Rolling back...");
      ota_rollback_and_reboot();
    }
  }

  // Handle Captive Portal DNS & Web requests in AP mode
  if (s_apModeActive) {
    s_dnsServer.processNextRequest();
    if (s_webServer) s_webServer->handleClient();
  }

  // Handle pending config save from Captive Portal
  if (s_pendingConfigSave && (millis() - s_pendingSaveMillis > 800)) {
    s_pendingConfigSave = false;
    Serial.println("[CaptivePortal] Applying pending configuration...");
    s_orientationMode = (OrientationMode)s_pendingOrient;
    if (s_orientationMode == ORIENT_MODE_LANDSCAPE) {
      s_activeOrientation = ORIENTATION_LANDSCAPE_0;
    } else if (s_orientationMode == ORIENT_MODE_PORTRAIT) {
      s_activeOrientation = ORIENTATION_PORTRAIT_90;
    } else if (s_orientationMode == ORIENT_MODE_AUTO && s_hasImu) {
      int detected = imu_detect_orientation(s_activeOrientation);
      if (detected >= 0) s_activeOrientation = detected;
    }
    s_prefs.begin("screentinker", false);
    s_prefs.putUChar("orient_mode", (uint8_t)s_orientationMode);
    s_prefs.end();
    saveConfigToNVS(s_pendingSsid, s_pendingPass, s_pendingServer, "", "", s_pendingMultiZone);
    registerAndStartPairing();
  }

  // Check for incoming serial configuration commands
  pollSerialInput();

  bool isConfigured = (g_wifiSsid.length() > 0 && g_wifiSsid != "Your-WiFi-SSID");
  bool isPaired = (isConfigured && g_deviceId.length() > 0 && g_deviceToken.length() > 0 && g_deviceId != "your-device-uuid");

#if defined(DEVICE_IS_LED_STRIP)
  static uint32_t lastPulseMillis = 0;
  if (!isPaired && (millis() - lastPulseMillis > 30)) {
    lastPulseMillis = millis();
    float phase = (millis() % 3000) / 3000.0f;
    led_driver_pulse_status(phase, 255, 140, 0); // Gentle amber breathing while awaiting pairing
  }
#endif

  // If Wi-Fi is configured but device is not paired yet, poll pairing status periodically (NOT in menu)
  static uint32_t lastPairCheckMillis = 0;
  if (!s_inSystemMenu && !s_inStatusScreen && isConfigured && !isPaired) {
    if (s_activePairingDeviceId.length() == 0 && (millis() - lastPairCheckMillis > 6000)) {
      lastPairCheckMillis = millis();
      registerAndStartPairing();
    } else if (s_activePairingDeviceId.length() > 0 && (millis() - lastPairCheckMillis > 3500)) {
      lastPairCheckMillis = millis();
      if (checkPairingStatus()) {
        fetchAndRender(true);
        if (isConfigured && isPaired) {
          uint32_t baseSec = max((uint32_t)10, (uint32_t)(s_syncIntervalMs / 1000));
          scheduleNextSync(baseSec);
        }
      }
    }
  }

  // ─── USB Active Mains Mode: Background sync without deep sleep ───────────────
  if (!s_imuDebugScreen && isUsbPowerConnected() && isConfigured && isPaired && !s_inSystemMenu && !s_inStatusScreen && !s_inInteractiveMode) {
    if (s_nextSyncMillis > 0 && millis() >= s_nextSyncMillis) {
      Serial.println("\n>>> [Power] USB Connected: Triggering active periodic frame sync...");
      s_nextSyncMillis = 0;
      fetchAndRender(false);
      uint32_t baseSec = max((uint32_t)10, (uint32_t)(s_syncIntervalMs / 1000));
      scheduleNextSync(baseSec);
    }
  }

  // ─── IMU Orientation Debounced Auto-Detection ───────────────────────────────
  if (s_hasImu && (s_orientationMode == ORIENT_MODE_AUTO || s_imuDebugScreen) && !s_inSystemMenu && !s_inStatusScreen) {
    if (millis() - s_lastImuCheckMillis >= 250) {
      s_lastImuCheckMillis = millis();
      int detected = imu_detect_orientation(s_activeOrientation);
      if (detected >= 0 && detected != s_activeOrientation) {
        if (s_pendingOrientation != detected) {
          s_pendingOrientation = detected;
          s_pendingOrientationStart = millis();
        } else if (millis() - s_pendingOrientationStart >= 350) {
          s_activeOrientation = s_pendingOrientation;
          s_pendingOrientation = -1;

          char letter = 'A' + (s_activeOrientation >= 0 && s_activeOrientation <= 3 ? s_activeOrientation : 0);
          int16_t dax = 0, day = 0, daz = 0;
          imu_read_accel(&dax, &day, &daz);
          Serial.println("\n************************************************************");
          Serial.printf(">>> [IMU DEBUG] ACTIVE ORIENTATION CHANGED -> LETTER '%c'\n", letter);
          Serial.printf(">>> [IMU DEBUG] ID: %d, ax=%d, ay=%d, az=%d\n", s_activeOrientation, (int)dax, (int)day, (int)daz);
          Serial.println("************************************************************\n");

          if (s_imuDebugScreen) {
            showImuDebugLetterScreen(s_activeOrientation);
          } else if (isConfigured && isPaired) {
            fetchAndRender(true);
          }
        }
      } else {
        s_pendingOrientation = -1;
      }
    }
  }

  // ─── Button Handling (Instant Responsiveness) ─────────────────────────────────
  static uint32_t lastBtnUp = 0;
  static uint32_t lastBtnDown = 0;
  static uint32_t okPressStart = 0;

#if defined(PIN_BTN_OK) && (PIN_BTN_OK >= 0)
  // Track OK / BOOT Button state
  if (digitalRead(PIN_BTN_OK) == LOW) {
    if (okPressStart == 0) okPressStart = millis();

    // If held for 1 second while outside menu -> Open System Menu immediately!
    if (!s_inSystemMenu && !s_inStatusScreen && !s_inWifiPowerMenu && !s_inAdvancedResetMenu && okPressStart > 0 && (millis() - okPressStart >= 1000)) {
      Serial.println("\n>>> [Button] BOOT button held -> Opening System Menu!");
      okPressStart = 0; // Reset so it doesn't re-trigger while held
      s_inInteractiveMode = true;
      s_interactiveUntilMillis = millis() + 30000;
      s_inSystemMenu = true;
      s_inStatusScreen = false;
      s_inWifiPowerMenu = false;
      s_inAdvancedResetMenu = false;
      s_menuSelection = 0; // Default: 1. Status & Info
      s_menuOpenMillis = millis();
      showSystemMenu(s_menuSelection, false);
    } else if (okPressStart > 0 && (millis() - okPressStart >= 1200)) {
#if (!defined(PIN_BTN_UP) || PIN_BTN_UP < 0) && (!defined(PIN_BTN_DOWN) || PIN_BTN_DOWN < 0)
      if (s_inSystemMenu) {
        Serial.printf("\n>>> [SystemMenu] Long press on BOOT button -> Executing selection %d!\n", s_menuSelection);
        okPressStart = 0;
        executeMenuAction(s_menuSelection);
      } else if (s_inWifiPowerMenu) {
        Serial.printf("\n>>> [WifiPowerMenu] Long press on BOOT button -> Executing selection %d!\n", s_wifiPowerSelection);
        okPressStart = 0;
        handleWifiPowerAction(s_wifiPowerSelection);
      } else if (s_inAdvancedResetMenu) {
        okPressStart = 0;
        if (s_confirmAction != 0) {
          executeConfirmedAdvancedAction(s_confirmAction);
        } else {
          handleAdvancedResetAction(s_advancedSelection);
        }
      }
#endif
    }
  } else {
    // Button released
    if (okPressStart > 0) {
      uint32_t duration = millis() - okPressStart;
      okPressStart = 0;

      // Valid Short Press (between 40ms and 1000ms)
      if (duration > 40 && duration < 1000) {
        s_inInteractiveMode = true;
        s_interactiveUntilMillis = millis() + 30000;

        if (s_inStatusScreen) {
          // Inside Status Screen: Return to Menu
          Serial.println("\n>>> [StatusScreen] Return to System Menu");
          s_inStatusScreen = false;
          s_inSystemMenu = true;
          s_menuOpenMillis = millis();
          showSystemMenu(s_menuSelection, false);
        } else if (s_inWifiPowerMenu) {
#if (!defined(PIN_BTN_UP) || PIN_BTN_UP < 0) && (!defined(PIN_BTN_DOWN) || PIN_BTN_DOWN < 0)
          s_wifiPowerSelection = (s_wifiPowerSelection + 1) % SUBMENU_WIFI_POWER_COUNT;
          s_menuOpenMillis = millis();
          showWifiPowerMenu(s_wifiPowerSelection, true);
#else
          handleWifiPowerAction(s_wifiPowerSelection);
#endif
        } else if (s_inAdvancedResetMenu) {
          if (s_confirmAction != 0) {
            executeConfirmedAdvancedAction(s_confirmAction);
          } else {
#if (!defined(PIN_BTN_UP) || PIN_BTN_UP < 0) && (!defined(PIN_BTN_DOWN) || PIN_BTN_DOWN < 0)
            s_advancedSelection = (s_advancedSelection + 1) % SUBMENU_ADVANCED_COUNT;
            s_menuOpenMillis = millis();
            showAdvancedResetMenu(s_advancedSelection, 0, true);
#else
            handleAdvancedResetAction(s_advancedSelection);
#endif
          }
        } else if (s_inSystemMenu) {
#if (!defined(PIN_BTN_UP) || PIN_BTN_UP < 0) && (!defined(PIN_BTN_DOWN) || PIN_BTN_DOWN < 0)
          // Single-button device (like CrowPanel): short press cycles through menu items
          s_menuSelection = (s_menuSelection + 1) % MENU_ITEM_COUNT;
          s_menuOpenMillis = millis();
          Serial.printf("\n>>> [SystemMenu] BOOT pressed -> Selection: %d\n", s_menuSelection);
          showSystemMenu(s_menuSelection, true);
#else
          // Multi-button device: short press executes selection!
          Serial.printf("\n>>> [SystemMenu] Selection %d confirmed!\n", s_menuSelection);
          executeMenuAction(s_menuSelection);
#endif
        } else {
          // Outside Menu: Normal Short Press -> Open System Menu!
          Serial.println("\n>>> [Button] BOOT button pressed -> Opening System Menu!");
          s_inSystemMenu = true;
          s_inStatusScreen = false;
          s_inWifiPowerMenu = false;
          s_inAdvancedResetMenu = false;
          s_menuSelection = 0;
          s_menuOpenMillis = millis();
          showSystemMenu(s_menuSelection, false);
        }
      }
    }
  }
#endif

  // Interactive / Menu Inactivity Timeout: auto-exit to Deep Sleep after 30 seconds
  if (s_inInteractiveMode && (millis() > s_interactiveUntilMillis || ((s_inSystemMenu || s_inStatusScreen || s_inWifiPowerMenu || s_inAdvancedResetMenu) && (millis() - s_menuOpenMillis > 30000)))) {
    Serial.println("\n>>> [Interactive] Inactivity timeout (30s) -> Exiting interactive mode to Deep Sleep.");
    s_inInteractiveMode = false;
    s_inSystemMenu = false;
    s_inStatusScreen = false;
    s_inWifiPowerMenu = false;
    s_inAdvancedResetMenu = false;
#if DEVICE_SUPPORTS_TOUCH
    touch_sleep();
#endif
    redrawCurrentState();
    if (isConfigured && isPaired) {
      uint32_t baseSec = max((uint32_t)10, (uint32_t)(s_syncIntervalMs / 1000));
      scheduleNextSync(baseSec);
    }
  }

#if DEVICE_SUPPORTS_TOUCH
  // Touch Digitizer Handling: only active while inside System Menu or Status Screen
  if (s_inSystemMenu || s_inStatusScreen || s_inWifiPowerMenu || s_inAdvancedResetMenu) {
    touch_point_t tp;
    if (touch_read(&tp)) {
      static bool s_touchWasPressed = false;
      static uint32_t s_lastTouchActionMillis = 0;

      if (tp.pressed && !s_touchWasPressed && (millis() - s_lastTouchActionMillis > 250)) {
        s_touchWasPressed = true;
        s_lastTouchActionMillis = millis();

        if (s_inStatusScreen) {
          Serial.printf("\n>>> [Touch] Status Screen tapped at (%d, %d) -> Returning to System Menu\n", tp.x, tp.y);
          s_inStatusScreen = false;
          s_inSystemMenu = true;
          s_menuOpenMillis = millis();
          s_interactiveUntilMillis = millis() + 30000;
          showSystemMenu(s_menuSelection, false);
        } else if (s_inWifiPowerMenu) {
          int hit = touch_hit_test_menu_items(tp.x, tp.y, EPD_WIDTH, EPD_HEIGHT, SUBMENU_WIFI_POWER_COUNT);
          if (hit >= 0 && hit < SUBMENU_WIFI_POWER_COUNT) {
            Serial.printf("\n>>> [Touch] Wi-Fi & Power item %d tapped at (%d, %d)!\n", hit, tp.x, tp.y);
            s_wifiPowerSelection = hit;
            handleWifiPowerAction(hit);
          }
        } else if (s_inAdvancedResetMenu) {
          if (s_confirmAction != 0) {
            const bool isCompact = (EPD_HEIGHT < 400);
            const int footerH = isCompact ? MENU_COMPACT_FOOTER_HEIGHT : MENU_FOOTER_HEIGHT;
            if (tp.y >= EPD_HEIGHT - footerH) {
              s_confirmAction = 0;
              showAdvancedResetMenu(s_advancedSelection, 0, true);
            } else {
              executeConfirmedAdvancedAction(s_confirmAction);
            }
          } else {
            int hit = touch_hit_test_menu_items(tp.x, tp.y, EPD_WIDTH, EPD_HEIGHT, SUBMENU_ADVANCED_COUNT);
            if (hit >= 0 && hit < SUBMENU_ADVANCED_COUNT) {
              Serial.printf("\n>>> [Touch] Advanced & Reset item %d tapped at (%d, %d)!\n", hit, tp.x, tp.y);
              s_advancedSelection = hit;
              handleAdvancedResetAction(hit);
            }
          }
        } else if (s_inSystemMenu) {
          int hit = touch_hit_test_menu(tp.x, tp.y, EPD_WIDTH, EPD_HEIGHT);
          if (hit >= 0 && hit < MENU_ITEM_COUNT) {
            Serial.printf("\n>>> [Touch] Menu item %d tapped at (%d, %d)!\n", hit, tp.x, tp.y);
            s_menuSelection = hit;
            executeMenuAction(s_menuSelection);
          }
        }
      } else if (!tp.pressed) {
        s_touchWasPressed = false;
      }
    }
  }
#endif

#if defined(PIN_BTN_UP) && (PIN_BTN_UP >= 0)
  // UP Button (GPIO 5)
  if (digitalRead(PIN_BTN_UP) == LOW && millis() - lastBtnUp > 200) {
    lastBtnUp = millis();
    s_inInteractiveMode = true;
    s_interactiveUntilMillis = millis() + 30000;

    if (s_inStatusScreen) {
      s_inStatusScreen = false;
      s_inSystemMenu = true;
      s_menuOpenMillis = millis();
      showSystemMenu(s_menuSelection, false);
    } else if (s_inWifiPowerMenu) {
      s_wifiPowerSelection = (s_wifiPowerSelection - 1 + SUBMENU_WIFI_POWER_COUNT) % SUBMENU_WIFI_POWER_COUNT;
      s_menuOpenMillis = millis();
      showWifiPowerMenu(s_wifiPowerSelection, true);
    } else if (s_inAdvancedResetMenu) {
      if (s_confirmAction != 0) {
        s_confirmAction = 0;
        showAdvancedResetMenu(s_advancedSelection, 0, true);
      } else {
        s_advancedSelection = (s_advancedSelection - 1 + SUBMENU_ADVANCED_COUNT) % SUBMENU_ADVANCED_COUNT;
        s_menuOpenMillis = millis();
        showAdvancedResetMenu(s_advancedSelection, 0, true);
      }
    } else if (s_inSystemMenu) {
      s_menuSelection = (s_menuSelection - 1 + MENU_ITEM_COUNT) % MENU_ITEM_COUNT;
      s_menuOpenMillis = millis();
      Serial.printf("\n>>> [SystemMenu] UP pressed -> Selection: %d\n", s_menuSelection);
      showSystemMenu(s_menuSelection, true); // Fast Partial Refresh!
    } else if (isPaired) {
      int prev = (s_totalItems > 0) ? ((s_currentItemIndex - 1 + s_totalItems) % s_totalItems) : max(0, s_currentItemIndex - 1);
      Serial.printf("\n>>> [Button] UP pressed -> Switching to previous slide %d...\n", prev);
      fetchAndRender(true, prev);
    }
  }
#endif

#if defined(PIN_BTN_DOWN) && (PIN_BTN_DOWN >= 0)
  // DOWN Button (GPIO 6)
  if (digitalRead(PIN_BTN_DOWN) == LOW && millis() - lastBtnDown > 200) {
    lastBtnDown = millis();
    s_inInteractiveMode = true;
    s_interactiveUntilMillis = millis() + 30000;

    if (s_inStatusScreen) {
      s_inStatusScreen = false;
      s_inSystemMenu = true;
      s_menuOpenMillis = millis();
      showSystemMenu(s_menuSelection, false);
    } else if (s_inWifiPowerMenu) {
      s_wifiPowerSelection = (s_wifiPowerSelection + 1) % SUBMENU_WIFI_POWER_COUNT;
      s_menuOpenMillis = millis();
      showWifiPowerMenu(s_wifiPowerSelection, true);
    } else if (s_inAdvancedResetMenu) {
      if (s_confirmAction != 0) {
        s_confirmAction = 0;
        showAdvancedResetMenu(s_advancedSelection, 0, true);
      } else {
        s_advancedSelection = (s_advancedSelection + 1) % SUBMENU_ADVANCED_COUNT;
        s_menuOpenMillis = millis();
        showAdvancedResetMenu(s_advancedSelection, 0, true);
      }
    } else if (s_inSystemMenu) {
      s_menuSelection = (s_menuSelection + 1) % MENU_ITEM_COUNT;
      s_menuOpenMillis = millis();
      Serial.printf("\n>>> [SystemMenu] DOWN pressed -> Selection: %d\n", s_menuSelection);
      showSystemMenu(s_menuSelection, true); // Fast Partial Refresh!
    } else if (isPaired) {
      int next = (s_totalItems > 0) ? ((s_currentItemIndex + 1) % s_totalItems) : (s_currentItemIndex + 1);
      Serial.printf("\n>>> [Button] DOWN pressed -> Switching to next slide %d...\n", next);
      fetchAndRender(true, next);
    }
  }
#endif

  // Periodic Auto-Sync (Fallback if active in loop)
  if (!s_imuDebugScreen && !s_inSystemMenu && !s_inStatusScreen && !s_inWifiPowerMenu && !s_inAdvancedResetMenu && isPaired && (millis() - s_lastSyncMillis > s_syncIntervalMs)) {
    s_lastSyncMillis = millis();
    Serial.println("\n[AutoSync] Periodic sync triggered...");
    fetchAndRender(false);
  }

  delay(20);
}
