from pathlib import Path
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[3]
PATCH = "tools/randomizer/patches/dswt-fvx.patch"


class PatchCheckoutTests(unittest.TestCase):
    def test_a_windows_checkout_keeps_the_source_patch_byte_for_byte(self):
        """git apply needs the patch's LF lines: the pinned FVX source has LF."""
        stored = subprocess.run(["git", "cat-file", "blob", f"HEAD:{PATCH}"],
                                cwd=ROOT, capture_output=True, check=True).stdout
        windows = subprocess.run(["git", "-c", "core.autocrlf=true", "-c", "core.eol=crlf",
                                  "cat-file", "--filters", f"HEAD:{PATCH}"],
                                 cwd=ROOT, capture_output=True, check=True).stdout
        self.assertNotIn(b"\r", stored)
        self.assertEqual(windows, stored)


if __name__ == "__main__":
    unittest.main()
