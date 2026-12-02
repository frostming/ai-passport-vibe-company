#!/usr/bin/env python3
"""Static architecture contracts for the Alma Pager app in main/.

These complement the C host tests: they pin down threading/UI rules that are hard
to exercise without hardware.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MAIN = ROOT / "main"


def read(name: str) -> str:
    return (MAIN / name).read_text(encoding="utf-8")


def strip_comments(source: str) -> str:
    source = re.sub(r"/\*.*?\*/", "", source, flags=re.S)
    return re.sub(r"//[^\n]*", "", source)


def function_body(source: str, name: str) -> str:
    match = re.search(rf"\b{re.escape(name)}\s*\([^;{{]*\)\s*\{{", source)
    if not match:
        raise AssertionError(f"function not found: {name}")
    depth = 0
    for index in range(match.end() - 1, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[match.end():index]
    raise AssertionError(f"function is unterminated: {name}")


class PagerContractsTest(unittest.TestCase):
    def test_baseline_demo_ui_is_not_shipped(self) -> None:
        # Mandatory UI redesign: the app must not boot into the baseline test menu/pages.
        names = {p.name for p in MAIN.iterdir()}
        self.assertFalse({n for n in names if n.startswith(("demo", "ui_pixel", "key_guard"))})
        cmake = read("CMakeLists.txt")
        self.assertNotIn("demo_", cmake)
        self.assertNotIn("ui_pixel", cmake)
        main_c = strip_comments(read("main.c"))
        self.assertNotIn("DEMOS", main_c)
        self.assertIn("pager_ui_init()", main_c)

    def test_pure_logic_has_no_platform_dependencies(self) -> None:
        for name in ("pager_app", "pager_proto", "pager_json", "pager_queue", "pager_utf8",
                     "pager_ring", "pager_adpcm"):
            for ext in (".c", ".h"):
                src = read(name + ext)
                for banned in ("esp_", "freertos", "lvgl.h", "lv_", "bsp_"):
                    self.assertNotIn(banned, strip_comments(src).replace("pager_", ""),
                                     f"{name}{ext} must stay host-testable ({banned})")

    def test_lvgl_is_only_touched_by_ui_modules(self) -> None:
        allowed = {"pager_ui.c", "pager_fonts.c", "pager_fonts.h", "main.c", "pager_ui.h"}
        for path in MAIN.glob("*.[ch]"):
            if path.name in allowed:
                continue
            self.assertIsNone(re.search(r"\blv_\w+\(", strip_comments(path.read_text(encoding="utf-8"))),
                              f"{path.name} calls LVGL directly")

    def test_main_renders_only_under_the_lvgl_lock(self) -> None:
        main_c = strip_comments(read("main.c"))
        for call in ("pager_ui_render(", "pager_ui_init("):
            for match in re.finditer(re.escape(call), main_c):
                before = main_c[:match.start()]
                self.assertGreater(before.rfind("bsp_lvgl_lock("), before.rfind("bsp_lvgl_unlock("),
                                   f"{call} outside bsp_lvgl_lock()")

    def test_key_callback_only_enqueues_without_blocking(self) -> None:
        body = strip_comments(function_body(read("main.c"), "on_key"))
        self.assertIn("pager_post(&e, 0)", body)
        for banned in ("lv_", "bsp_audio", "pager_ble_", "ble_", "nvs_", "vTaskDelay", "bsp_lvgl_lock"):
            self.assertNotIn(banned, body)

    def test_no_deep_sleep(self) -> None:
        # Deep sleep would drop the BLE link and miss approvals/questions (README).
        for path in MAIN.glob("*.c"):
            src = strip_comments(path.read_text(encoding="utf-8"))
            self.assertNotIn("esp_deep_sleep_start", src, path.name)

    def test_wifi_is_gone(self) -> None:
        # v2 is BLE-only: no Wi-Fi driver, sockets, mDNS, SoftAP portal or HTTP server.
        names = {p.name for p in MAIN.iterdir()}
        for gone in ("pager_net.c", "pager_net.h", "pager_portal.c", "pager_portal.h",
                     "pager_config.c", "pager_config.h", "idf_component.yml"):
            self.assertNotIn(gone, names)
        for path in MAIN.glob("*.[ch]"):
            src = strip_comments(path.read_text(encoding="utf-8"))
            for banned in ("esp_wifi", "esp_netif", "mdns", "httpd_", "lwip/", "WIFI_"):
                self.assertNotIn(banned, src, f"{path.name} still uses {banned}")
        cmake = read("CMakeLists.txt")
        for banned in ("esp_wifi", "esp_netif", "esp_http_server", "lwip"):
            self.assertNotIn(banned, cmake)
        self.assertRegex(cmake, r"REQUIRES[^)]*\bbt\b")
        lock = (ROOT / "dependencies.lock").read_text(encoding="utf-8")
        self.assertNotIn("espressif/mdns", lock)

    def test_sdkconfig_enables_secure_nimble_peripheral(self) -> None:
        lines = (ROOT / "sdkconfig.defaults").read_text(encoding="utf-8").splitlines()
        for line in (
            "CONFIG_BT_ENABLED=y",
            "CONFIG_BT_NIMBLE_ENABLED=y",
            "CONFIG_BT_NIMBLE_ROLE_PERIPHERAL=y",
            "CONFIG_BT_NIMBLE_MAX_CONNECTIONS=1",
            "CONFIG_BT_NIMBLE_SM_SC=y",
            "CONFIG_BT_NIMBLE_SM_LEGACY=n",
            "CONFIG_BT_NIMBLE_NVS_PERSIST=y",
            "CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU=247",
            "CONFIG_BT_CTRL_MODEM_SLEEP=y",
        ):
            self.assertIn(line, lines)

    def test_ble_security_and_gatt_contract(self) -> None:
        ble = strip_comments(read("pager_ble.c"))
        # LE Secure Connections + MITM, DisplayOnly passkey, bonding with key distribution.
        for needle in ("BLE_SM_IO_CAP_DISP_ONLY", "sm_mitm = 1", "sm_sc = 1", "sm_bonding = 1",
                       "BLE_SM_IOACT_DISP", "ble_sm_inject_io(", "BLE_GAP_REPEAT_PAIRING_RETRY",
                       "ble_store_config_init()", "ble_store_clear()"):
            self.assertIn(needle, ble)
        # RX: write + write-without-response, encrypted and authenticated; TX: notify,
        # CCCD encrypted and authenticated.
        self.assertRegex(ble, r"BLE_GATT_CHR_F_WRITE \| BLE_GATT_CHR_F_WRITE_NO_RSP \|\s*"
                              r"BLE_GATT_CHR_F_WRITE_ENC \| BLE_GATT_CHR_F_WRITE_AUTHEN")
        self.assertRegex(ble, r"BLE_GATT_CHR_F_NOTIFY \| BLE_GATT_CHR_F_NOTIFY_INDICATE_ENC \|\s*"
                              r"BLE_GATT_CHR_F_NOTIFY_INDICATE_AUTHEN")
        # UUID a1a7000X-5d8f-4c1e-9b7a-0a1a2a3a4a5a in little-endian byte order.
        self.assertIn("0x5a, 0x4a, 0x3a, 0x2a, 0x1a, 0x0a, 0x7a, 0x9b, 0x1e, 0x4c, 0x8f, 0x5d", ble)
        self.assertIn("(x), 0x00, 0xa7, 0xa1", ble)
        for n in ("0x01", "0x02", "0x03"):
            self.assertIn(f"PAGER_UUID({n})", ble)
        self.assertIn('"AlmaPager-%02X%02X", mac[4], mac[5]', ble)
        # Session timing from PROTOCOL.md.
        self.assertRegex(ble, r"PING_PERIOD_MS\s+15000")
        self.assertRegex(ble, r"RX_SILENCE_MS\s+45000")

    def test_ble_sends_never_block_ui_paths(self) -> None:
        ble = strip_comments(read("pager_ble.c"))
        # JSON sends only enqueue into the TX ring; the notify loop lives in pager_link.
        body = function_body(ble, "pager_ble_send_json")
        self.assertNotIn("vTaskDelay", body)
        self.assertNotIn("ble_gatts_notify", body)
        self.assertIn("ble_gatts_notify_custom(", function_body(ble, "pump_tx"))
        self.assertIn("os_msys_num_free()", function_body(ble, "pump_tx"))
        # The GATT write callback copies bytes without blocking the NimBLE host task.
        self.assertIn("xStreamBufferSend(s_rx, m->om_data, m->om_len, 0)", function_body(ble, "chr_access"))

    def test_backlight_policy(self) -> None:
        app_h = read("pager_app.h")
        self.assertRegex(app_h, r"PAGER_DIM_AFTER_MS\s+30000")
        self.assertRegex(app_h, r"PAGER_OFF_AFTER_MS\s+120000")

    def test_dots_labels_clamp_height_to_single_line(self) -> None:
        # LVGL's LV_LABEL_LONG_MODE_DOTS wraps onto multiple lines when height is
        # LV_SIZE_CONTENT; text() must clamp DOTS labels to the font's line height
        # so adjacent rows (e.g. home "recent" history) never overlap.
        body = strip_comments(function_body(read("pager_ui.c"), "text"))
        self.assertIn("LV_LABEL_LONG_MODE_DOTS", body)
        self.assertIn("lv_obj_set_height(l, lv_font_get_line_height(font))", body)

    def test_protocol_constants_match_contract(self) -> None:
        proto = read("pager_proto.h")
        self.assertRegex(proto, r"PAGER_PROTO_VERSION\s+2")
        self.assertRegex(proto, r"PAGER_FRAME_JSON\s+0x01")
        self.assertRegex(proto, r"PAGER_FRAME_AUDIO\s+0x02")
        self.assertRegex(proto, r"PAGER_FRAME_ADPCM\s+0x03")
        self.assertRegex(proto, r"PAGER_JSON_MAX\s+4096")
        self.assertRegex(proto, r"PAGER_AUDIO_MAX\s+2048")
        self.assertRegex(proto, r"PAGER_ADPCM_MAX\s+2048")
        self.assertIn('\\"v\\":2', read("pager_proto.c"))

    def test_audio_is_streamed_as_small_adpcm_frames(self) -> None:
        audio = strip_comments(read("pager_audio.c"))
        self.assertNotIn("malloc(", audio)
        self.assertIn("pager_adpcm_encode_frame(", audio)
        self.assertIn("pager_ble_send_audio(PAGER_FRAME_ADPCM", audio)
        self.assertIn("bsp_audio_set_format(AUDIO_RATE, 16, 1)", audio)
        self.assertRegex(audio, r"AUDIO_RATE\s+16000")
        # 256 samples per frame -> 132-byte payload: fits one notification at MTU 247.
        self.assertRegex(audio, r"ADPCM_FRAME_SAMPLES\s+256")
        self.assertIn("PAGER_VOICE_MAX_MS", audio)


if __name__ == "__main__":
    unittest.main()
