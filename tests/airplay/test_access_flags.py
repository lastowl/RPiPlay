import pathlib, subprocess, tempfile, unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


class AccessFlags(unittest.TestCase):
    def test_record_says_when_a_code_is_needed(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = pathlib.Path(tmp) / "t"
            subprocess.run(["cc", "-std=gnu11", "-Wno-everything", "-I", str(ROOT / "lib"),
                            str(ROOT / "tests/airplay/access_flags.c"), str(ROOT / "lib/utils.c"),
                            "-o", str(exe)], check=True)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout.split()
        # open, AirPlay 1 code, password, code once, code every time: first the default flags, then 0x244
        self.assertEqual(out, ["0x4", "0x4", "0x84", "0x204", "0x20c",
                               "0x244", "0x244", "0x2c4", "0x244", "0x24c"])


if __name__ == "__main__":
    unittest.main()
