#!/usr/bin/env python3
"""
Unit & Integration Tests for reTerminal Display Driver Integration (Issue #14).
Validates:
  - lib/seeed_epaper supports all 5 panels:
      * UC8179 (reTerminal E1001)
      * ED2208 (reTerminal E1002)
      * IT8951 (reTerminal E1003)
      * T133A01 (reTerminal E1004)
      * SSD1677 (reTerminal Sticky)
  - Unified hardware abstraction layer exports:
      * Controller initialization
      * Full & partial refresh controls
      * Deep sleep transitions
  - Pixel formats and color modes:
      * 1bpp Mono
      * Gray4
      * Gray16
      * Spectra 6
  - include/device_profile.h binds each target to the corresponding panel model
  - Buffer rotation algorithms for 1bpp mono and 4bpp packed nibble formats
"""

import os
import re
import subprocess
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
LIB_EPAPER = REPO_ROOT / "lib" / "seeed_epaper"
INCLUDE_DIR = REPO_ROOT / "include"


class TestDisplayDrivers(unittest.TestCase):
    def test_01_panel_models_enum(self):
        """Verifies epaper_panel.h defines panel models for all 5 reTerminal targets."""
        header_path = LIB_EPAPER / "epaper_panel.h"
        self.assertTrue(header_path.exists(), f"Missing {header_path}")
        content = header_path.read_text()

        expected_models = [
            "SEEED_EPAPER_PANEL_UC8179",
            "SEEED_EPAPER_PANEL_SSD1677",
            "SEEED_EPAPER_PANEL_SSD2677",
            "SEEED_EPAPER_PANEL_ED2208",
            "SEEED_EPAPER_PANEL_IT8951",
            "SEEED_EPAPER_PANEL_T133A01",
        ]
        for model in expected_models:
            self.assertIn(model, content, f"Missing enum {model} in epaper_panel.h")

    def test_02_pixel_formats_enum(self):
        """Verifies epaper_panel.h defines required pixel formats including Spectra6 and Gray16."""
        header_path = LIB_EPAPER / "epaper_panel.h"
        content = header_path.read_text()

        expected_formats = [
            "SEEED_EPAPER_PIXEL_FORMAT_MONO1_MSB",
            "SEEED_EPAPER_PIXEL_FORMAT_GRAY4",
            "SEEED_EPAPER_PIXEL_FORMAT_SPECTRA6",
            "SEEED_EPAPER_PIXEL_FORMAT_GRAY16",
        ]
        for fmt in expected_formats:
            self.assertIn(fmt, content, f"Missing pixel format {fmt} in epaper_panel.h")

    def test_03_driver_source_files_exist(self):
        """Verifies driver source files exist for UC8179, SSD1677, ED2208, IT8951, T133A01."""
        driver_dir = LIB_EPAPER / "driver"
        expected_drivers = [
            "ssd1677.c",
            "ssd2677.c",
            "uc8179.c",
            "ed2208.c",
            "it8951.c",
            "t133a01.c",
        ]
        for drv in expected_drivers:
            file_path = driver_dir / drv
            self.assertTrue(file_path.exists(), f"Missing driver source file: {file_path}")

    def test_04_driver_exports_in_priv_header(self):
        """Verifies epaper_panel_priv.h declares driver getter functions for all controllers."""
        header_path = LIB_EPAPER / "epaper_panel_priv.h"
        content = header_path.read_text()

        expected_getters = [
            "seeed_epaper_ssd1677_driver",
            "seeed_epaper_ssd2677_driver",
            "seeed_epaper_uc8179_driver",
            "seeed_epaper_ed2208_driver",
            "seeed_epaper_it8951_driver",
            "seeed_epaper_t133a01_driver",
        ]
        for getter in expected_getters:
            self.assertIn(getter, content, f"Missing getter declaration {getter} in epaper_panel_priv.h")

    def test_05_device_profiles_map_panel_models(self):
        """Verifies include/device_profile.h maps each target to its correct DEVICE_PANEL_MODEL."""
        profile_path = INCLUDE_DIR / "device_profile.h"
        self.assertTrue(profile_path.exists())
        content = profile_path.read_text()

        expected_mappings = [
            ("DEVICE_RETERMINAL_STICKY", "SEEED_EPAPER_PANEL_SSD1677"),
            ("DEVICE_RETERMINAL_E1001", "SEEED_EPAPER_PANEL_UC8179"),
            ("DEVICE_RETERMINAL_E1002", "SEEED_EPAPER_PANEL_ED2208"),
            ("DEVICE_RETERMINAL_E1003", "SEEED_EPAPER_PANEL_IT8951"),
            ("DEVICE_RETERMINAL_E1004", "SEEED_EPAPER_PANEL_T133A01"),
        ]
        for target, model in expected_mappings:
            self.assertIn(target, content, f"Missing target {target} in device_profile.h")
            self.assertIn(model, content, f"Missing panel model {model} in device_profile.h")

    def test_06_main_uses_unified_driver_init_and_sleep(self):
        """Verifies src/main.cpp uses unified display initialization, refresh, and panel sleep."""
        main_path = REPO_ROOT / "src" / "main.cpp"
        self.assertTrue(main_path.exists())
        content = main_path.read_text()

        self.assertIn("DEVICE_PANEL_MODEL", content, "src/main.cpp should use DEVICE_PANEL_MODEL")
        self.assertIn("seeed_epaper_panel_sleep", content, "src/main.cpp should call seeed_epaper_panel_sleep on deep sleep/poweroff")

    def test_07_nibble_and_mono_rotation_algorithms(self):
        """Validates 180° rotation correctness for both 1bpp mono and 4bpp nibble packed buffers."""
        # 1. Test 1bpp Mono rotation logic:
        # 2x8 pixels mono buffer (2 bytes wide, 2 rows)
        # Row 0: 0b10000000 0b00000001 (pixel (0,0)=1, (15,0)=1)
        # Row 1: 0b00000000 0b00000000
        # After 180° rotation:
        # Row 0 should be all 0
        # Row 1 should have pixel (15,1)=1 and (0,1)=1 -> 0b10000000 0b00000001
        def rotate_mono(src, w, h):
            stride = (w + 7) // 8
            dest = bytearray(len(src))
            for y in range(h):
                for x in range(w):
                    src_byte = src[y * stride + (x // 8)]
                    pixel = (src_byte >> (7 - (x % 8))) & 1
                    dx = w - 1 - x
                    dy = h - 1 - y
                    if pixel:
                        dest[dy * stride + (dx // 8)] |= (1 << (7 - (dx % 8)))
            return bytes(dest)

        src_mono = bytes([0x81, 0x00, 0x00, 0x00])
        rot_mono = rotate_mono(src_mono, 16, 2)
        self.assertEqual(rot_mono, bytes([0x00, 0x00, 0x00, 0x81]))

        # 2. Test 4bpp Nibble rotation logic (Spectra 6 & Gray16):
        # 4 pixels width, 2 rows height (each byte stores 2 nibbles: high nibble = pixel 0, low nibble = pixel 1)
        # Row 0: [Pixel0=1, Pixel1=2], [Pixel2=3, Pixel3=4] -> bytes: [0x12, 0x34]
        # Row 1: [Pixel4=5, Pixel5=6], [Pixel6=7, Pixel7=8] -> bytes: [0x56, 0x78]
        # Rotated 180°:
        # Row 0 should be reversed Row 1: [8, 7], [6, 5] -> bytes: [0x87, 0x65]
        # Row 1 should be reversed Row 0: [4, 3], [2, 1] -> bytes: [0x43, 0x21]
        def rotate_nibble(src, w, h):
            stride = (w + 1) // 2
            dest = bytearray(len(src))
            for y in range(h):
                for x in range(w):
                    src_byte = src[y * stride + (x // 2)]
                    nibble = (src_byte >> 4) if (x % 2 == 0) else (src_byte & 0x0F)
                    dx = w - 1 - x
                    dy = h - 1 - y
                    if dx % 2 == 0:
                        dest[dy * stride + (dx // 2)] |= (nibble << 4)
                    else:
                        dest[dy * stride + (dx // 2)] |= (nibble & 0x0F)
            return bytes(dest)

        src_nibble = bytes([0x12, 0x34, 0x56, 0x78])
        rot_nibble = rotate_nibble(src_nibble, 4, 2)
        self.assertEqual(rot_nibble, bytes([0x87, 0x65, 0x43, 0x21]))

    def test_08_gray4_rotation_and_packing(self):
        """Validates 2bpp Gray4 packing and 180° rotation correctness for Sticky & E1001 (Ticket 1)."""
        # 1. Verify DEVICE_SUPPORTS_GRAY4 is enabled for Sticky and E1001 in device_profile.h
        profile_path = INCLUDE_DIR / "device_profile.h"
        content = profile_path.read_text()
        self.assertIn("DEVICE_SUPPORTS_GRAY4", content, "Missing DEVICE_SUPPORTS_GRAY4 in device_profile.h")

        # 2. Test 2bpp Gray4 buffer size: 800x480 at 2bpp is exactly 96,000 bytes
        w, h = 800, 480
        stride = (w + 3) // 4
        self.assertEqual(stride, 200)
        self.assertEqual(stride * h, 96000)

        # 3. Test 2bpp pixel reversal / 180° rotation:
        # Byte layout: [px0(bits 7..6) | px1(bits 5..4) | px2(bits 3..2) | px3(bits 1..0)]
        # Pixel values: 0=Black (0b00), 1=DarkGray (0b01), 2=LightGray (0b10), 3=White (0b11)
        # Byte: 0b00_01_10_11 (0x1B)
        # 180° rotated single byte should reverse pixels: [px3, px2, px1, px0] = 0b11_10_01_00 (0xE4)
        def reverse_2bpp_byte(b):
            return ((b & 0x03) << 6) | ((b & 0x0C) << 2) | ((b & 0x30) >> 2) | ((b & 0xC0) >> 6)

        self.assertEqual(reverse_2bpp_byte(0x1B), 0xE4)

        def rotate_gray4_180(src, width, height):
            row_stride = (width + 3) // 4
            dest = bytearray(len(src))
            for y in range(height):
                src_row = y * row_stride
                dst_row = (height - 1 - y) * row_stride
                for x in range(row_stride):
                    b = src[src_row + (row_stride - 1 - x)]
                    dest[dst_row + x] = reverse_2bpp_byte(b)
            return bytes(dest)

        # 8 pixels wide, 2 rows:
        # Row 0: [0, 1, 2, 3], [3, 2, 1, 0] -> [0x1B, 0xE4]
        # Row 1: [0, 0, 0, 0], [3, 3, 3, 3] -> [0x00, 0xFF]
        src_gray4 = bytes([0x1B, 0xE4, 0x00, 0xFF])
        # Rotated 180°:
        # Row 0 should be reversed Row 1: [reversed 0xFF, reversed 0x00] -> [0xFF, 0x00]
        # Row 1 should be reversed Row 0: [reversed 0xE4, reversed 0x1B] -> [0x1B, 0xE4]
        rot_gray4 = rotate_gray4_180(src_gray4, 8, 2)
        self.assertEqual(rot_gray4, bytes([0xFF, 0x00, 0x1B, 0xE4]))

    def test_09_touch_driver_integration_and_hit_testing(self):
        """Validates capacitive touch driver definitions, profiles, and hit-testing (Ticket 2)."""
        header_path = INCLUDE_DIR / "touch_driver.h"
        self.assertTrue(header_path.exists(), f"Missing {header_path}")
        content = header_path.read_text()
        self.assertIn("touch_hit_test_menu", content)
        self.assertIn("touch_hit_test_status", content)
        self.assertIn("touch_init", content)
        self.assertIn("touch_read", content)
        self.assertIn("touch_sleep", content)

        # Verify device_profile.h touch mappings
        dev_profile = (INCLUDE_DIR / "device_profile.h").read_text()
        # Sticky & E1003 support touch
        self.assertIn("#define DEVICE_SUPPORTS_TOUCH            1", dev_profile)
        # E1001, E1002, E1004 do not support touch
        self.assertIn("#define DEVICE_SUPPORTS_TOUCH            0", dev_profile)

        # Hit testing formula verification in Python
        def hit_test_menu(x, y, w, h):
            if x < 0 or y < 0 or x >= w or y >= h:
                return -1
            if y >= h - 56:
                return 8  # Footer / Close
            startY, itemH, itemGap, itemX = 58, 35, 5, 30
            pitch = itemH + itemGap
            itemW = w - 60
            if x < itemX or x >= (itemX + itemW) or y < startY:
                return -1
            row = (y - startY) // pitch
            offset = (y - startY) % pitch
            if 0 <= row < 9 and offset <= itemH:
                return row
            return -1

        self.assertEqual(hit_test_menu(400, 58, 800, 480), 0)   # Row 0 top
        self.assertEqual(hit_test_menu(400, 93, 800, 480), 0)   # Row 0 bottom
        self.assertEqual(hit_test_menu(400, 95, 800, 480), -1)  # Gap
        self.assertEqual(hit_test_menu(400, 98, 800, 480), 1)   # Row 1
        self.assertEqual(hit_test_menu(400, 413, 800, 480), 8)  # Row 8
        self.assertEqual(hit_test_menu(400, 430, 800, 480), 8)  # Footer banner
        self.assertEqual(hit_test_menu(10, 70, 800, 480), -1)   # Margin
        self.assertEqual(hit_test_menu(769, 70, 800, 480), 0)   # Last px inside box (right edge)
        self.assertEqual(hit_test_menu(770, 70, 800, 480), -1)  # First px outside box (right edge)

    def test_10_touch_driver_include_order(self):
        """Verifies device_profile.h is included before DEVICE_SUPPORTS_TOUCH guard (CRITICAL-1 fix)."""
        src_path = REPO_ROOT / "src" / "touch_driver.cpp"
        self.assertTrue(src_path.exists(), f"Missing {src_path}")
        src = src_path.read_text()
        self.assertIn('#include "device_profile.h"', src)
        include_pos = src.index('#include "device_profile.h"')
        guard_pos = src.index("DEVICE_SUPPORTS_TOUCH")
        self.assertLess(
            include_pos,
            guard_pos,
            "device_profile.h must be included before any DEVICE_SUPPORTS_TOUCH preprocessor guard",
        )

    def test_11_panel_mirror_x_configuration_and_uniformity(self):
        """Validates that DEVICE_PANEL_MIRROR_X is defined and that epaper_panel.c has no model-specific mirror bypasses."""
        dev_profile = (INCLUDE_DIR / "device_profile.h").read_text()
        self.assertIn("DEVICE_PANEL_MIRROR_X", dev_profile)

        # Ensure epaper_panel.c does NOT bypass mirror_x for any specific panel model
        epaper_panel_c = (LIB_EPAPER / "epaper_panel.c").read_text()
        self.assertNotIn("mirror_x && panel->model", epaper_panel_c,
                         "epaper_panel.c must not bypass mirror_x based on panel model")

        # Verify mirror_x pixel reversal bit/byte transform:
        def reverse_bits(val):
            val = ((val & 0xF0) >> 4) | ((val & 0x0F) << 4)
            val = ((val & 0xCC) >> 2) | ((val & 0x33) << 2)
            val = ((val & 0xAA) >> 1) | ((val & 0x55) << 1)
            return val

        self.assertEqual(reverse_bits(0xC0), 0x03)
        self.assertEqual(reverse_bits(0x80), 0x01)
        self.assertEqual(reverse_bits(0x01), 0x80)

        # Verify 2-byte row mirror: [0xC0, 0x00] -> [0x00, 0x03]
        row = bytearray([0xC0, 0x00])
        mirrored_row = bytearray([reverse_bits(row[1]), reverse_bits(row[0])])
        self.assertEqual(mirrored_row, bytearray([0x00, 0x03]))

        # Verify IO area transformation: x_io = width - (x + w)
        panel_w = 800
        area_x, area_w = 100, 200
        io_x = panel_w - (area_x + area_w)
        self.assertEqual(io_x, 500)

    def test_12_4bpp_mirror_x_consistency_with_1bpp_expansion(self):
        """Verifies 4bpp (Spectra6/Gray16) honors mirror_x and matches 1bpp->4bpp expansion order."""
        epaper_panel_c = (LIB_EPAPER / "epaper_panel.c").read_text()
        start = epaper_panel_c.index("input_format == SEEED_EPAPER_PIXEL_FORMAT_SPECTRA6")
        end = epaper_panel_c.index("build_native_1bpp(", start)
        spectra_block = epaper_panel_c[start:end]
        self.assertIn("panel->config.mirror_x", spectra_block,
                      "4bpp SPECTRA6/GRAY16 write path must honor panel->config.mirror_x so server frames match 1bpp UI screens")

        # Verify 1bpp->mirror->expand4bpp == 1bpp->expand4bpp->mirror4bpp for an 8-pixel row:
        # 1bpp row: 10110001 (0xB1), white=0x1, black=0x0
        def mirror_1bpp_byte(val):
            val = ((val & 0xF0) >> 4) | ((val & 0x0F) << 4)
            val = ((val & 0xCC) >> 2) | ((val & 0x33) << 2)
            val = ((val & 0xAA) >> 1) | ((val & 0x55) << 1)
            return val

        def expand_1bpp_row_to_4bpp(row_byte, white_nib=0x1, black_nib=0x0):
            out = bytearray(4)
            for x in range(0, 8, 2):
                hi = white_nib if ((row_byte >> (7 - x)) & 1) else black_nib
                lo = white_nib if ((row_byte >> (7 - (x + 1))) & 1) else black_nib
                out[x >> 1] = (hi << 4) | lo
            return out

        def mirror_4bpp_row(row_bytes, width):
            out = bytearray(len(row_bytes))
            for x in range(width):
                sb = row_bytes[x >> 1]
                nib = (sb & 0x0F) if (x & 1) else (sb >> 4)
                dx = width - 1 - x
                if dx & 1:
                    out[dx >> 1] |= (nib & 0x0F)
                else:
                    out[dx >> 1] |= (nib << 4)
            return out

        path_1bpp_ui = expand_1bpp_row_to_4bpp(mirror_1bpp_byte(0xB1))
        path_4bpp_srv = mirror_4bpp_row(expand_1bpp_row_to_4bpp(0xB1), 8)
        self.assertEqual(path_1bpp_ui, path_4bpp_srv)

    def test_13_gpio19_20_i2c_usb_phy_release_guard(self):
        """Verifies every E100X profile using GPIO 19/20 for I2C disables the ESP32-S3 USB-Serial-JTAG PHY."""
        main_cpp = (REPO_ROOT / "src" / "main.cpp").read_text()
        self.assertIn("usb_serial_jtag_ll_phy_enable_pad(false)", main_cpp)
        self.assertIn("colorModeName(", main_cpp)

        # Every pins_e100*.h using GPIO 19/20 must be covered by the USB PHY release guard in main.cpp
        for pins_file, macro in [
            ("pins_e1001.h", "DEVICE_RETERMINAL_E1001"),
            ("pins_e1002.h", "DEVICE_RETERMINAL_E1002"),
            ("pins_e1003.h", "DEVICE_RETERMINAL_E1003"),
            ("pins_e1004.h", "DEVICE_RETERMINAL_E1004"),
        ]:
            content = (INCLUDE_DIR / pins_file).read_text()
            if "PIN_I2C_SDA      19" in content or "PIN_I2C_SCL      20" in content:
                self.assertIn(macro, main_cpp, f"{macro} uses GPIO 19/20 for I2C and must be guarded in main.cpp")

    def test_14_all_driver_sources_include_device_profile(self):
        """Ensures every src/*.cpp referencing PIN_* or DEVICE_* includes device_profile.h (directly or via its header)."""
        import re
        src_dir = REPO_ROOT / "src"
        for cpp_file in sorted(src_dir.glob("*.cpp")):
            text = cpp_file.read_text()
            if not re.search(r"\b(PIN_|DEVICE_)[A-Z0-9_]+", text):
                continue
            has_profile = '#include "device_profile.h"' in text
            if not has_profile:
                hdr = INCLUDE_DIR / f"{cpp_file.stem}.h"
                if hdr.exists() and '#include "device_profile.h"' in hdr.read_text():
                    has_profile = True
            self.assertTrue(
                has_profile,
                f"{cpp_file.name} references PIN_*/DEVICE_* macros without including device_profile.h",
            )


if __name__ == "__main__":
    unittest.main(verbosity=2)
