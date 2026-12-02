import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

SCRIPT = pathlib.Path(__file__).resolve().parents[2] / "runtime/idf/tools/gen_lv_config.py"


def generate(sdkconfig):
    # TMPDIR decides where this lands, and the repo's rules keep that out of /tmp.
    with tempfile.TemporaryDirectory() as tmp:
        src = pathlib.Path(tmp) / "sdkconfig"
        dst = pathlib.Path(tmp) / "lv_conf.h"
        src.write_text(sdkconfig)
        subprocess.run([sys.executable, str(SCRIPT), str(src), str(dst)], check=True)
        return dst.read_text()


class GenLvConfigTest(unittest.TestCase):
    def test_freertos_becomes_pthread_for_both_lvgl_versions(self):
        out = generate(
            "CONFIG_LV_OS_FREERTOS=y\nCONFIG_LV_USE_OS=2\nCONFIG_LV_DRAW_SW_DRAW_UNIT_CNT=2\n"
        )
        self.assertIn("#define CONFIG_LV_OS_PTHREAD 1", out)
        self.assertIn("#define CONFIG_LV_USE_OS LV_OS_PTHREAD", out)
        self.assertIn("#define CONFIG_LV_DRAW_SW_DRAW_UNIT_CNT 2", out)
        self.assertNotIn("CONFIG_LV_USE_OS 2", out)
        self.assertNotIn("CONFIG_LV_OS_FREERTOS", out)

    def test_no_os_says_so_for_both_versions(self):
        out = generate("CONFIG_LV_OS_NONE=y\n")
        self.assertIn("#define CONFIG_LV_OS_NONE 1", out)
        self.assertIn("#define CONFIG_LV_USE_OS LV_OS_NONE", out)

    def test_options_pass_through(self):
        out = generate(
            "CONFIG_LV_USE_QRCODE=y\nCONFIG_LV_USE_LZ4_INTERNAL=y\n"
            "CONFIG_LV_BIN_DECODER_RAM_LOAD=y\nCONFIG_LV_CACHE_DEF_SIZE=2097152\n"
        )
        self.assertIn("#define CONFIG_LV_USE_QRCODE 1", out)
        self.assertIn("#define CONFIG_LV_USE_LZ4_INTERNAL 1", out)
        self.assertIn("#define CONFIG_LV_BIN_DECODER_RAM_LOAD 1", out)
        self.assertIn("#define CONFIG_LV_CACHE_DEF_SIZE 2097152", out)


if __name__ == "__main__":
    unittest.main()
