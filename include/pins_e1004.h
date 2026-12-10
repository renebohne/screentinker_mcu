#pragma once
#ifdef ARDUINO
#include <Arduino.h>
#endif

/*
 * Pinout Definitions for Seeed Studio reTerminal E1004
 * MCU: ESP32-S3R8 (ESP32-S3-WROOM-1)
 * Display: 13.3" Spectra 6 Full-Color E-Paper (1200x1600)
 */

// ─── Dual-Driver SPI & Control ───────────────────────────────────────────────
#define PIN_EPD_SCK      7
#define PIN_EPD_MISO     8
#define PIN_EPD_MOSI     9
#define PIN_EPD_CS       10
#define PIN_EPD_DC       11
#define PIN_EPD_CS1      2
#define PIN_EPD_RST      38
#define PIN_EPD_BUSY     13
#define PIN_EPD_ENABLE   12

// ─── Peripherals & Power ─────────────────────────────────────────────────────
#define PIN_LED          48
#define PIN_BUZZER       45
#define PIN_BATT_EN      21

// ─── User Buttons ────────────────────────────────────────────────────────────
#define PIN_BTN_OK       5
#define PIN_BTN_UP       3
#define PIN_BTN_DOWN     4

// ─── I2C Sensors ─────────────────────────────────────────────────────────────
#define PIN_I2C_SDA      19
#define PIN_I2C_SCL      20
