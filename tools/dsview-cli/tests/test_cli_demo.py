import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[3]
CLI = ROOT / "build.dir" / "dsview-cli.exe"


class DsviewCliDemoTest(unittest.TestCase):
    def setUp(self):
        if not CLI.exists():
            self.skipTest(f"missing {CLI}; build dsview-cli first")
        self.env = os.environ.copy()
        self.env["DSVIEW_RESOURCE_DIR"] = str(ROOT / "DSView" / "res")

    def test_list_and_capture(self):
        listed = subprocess.run(
            [str(CLI), "list", "--demo"],
            check=True,
            capture_output=True,
            text=True,
            env=self.env,
        )
        devices = json.loads(listed.stdout)
        self.assertEqual(devices["count"], 1)
        self.assertTrue(devices["devices"][0]["demo"])

        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "nested" / "demo.vcd"
            log = Path(directory) / "nested" / "demo.log"
            captured = subprocess.run(
                [
                    str(CLI),
                    "capture",
                    "--demo",
                    "--duration",
                    "0.2",
                    "--output",
                    str(output),
                    "--log-output",
                    str(log),
                ],
                check=True,
                capture_output=True,
                text=True,
                env=self.env,
            )
            result = json.loads(captured.stdout)
            self.assertGreater(result["samples"], 0)
            self.assertGreater(result["packets"], 0)
            self.assertFalse(result["interrupted"])
            self.assertEqual(output.stat().st_size, result["output_bytes"])
            self.assertEqual(log.stat().st_size, result["log_bytes"])

            vcd = output.read_text(errors="replace")
            self.assertIn("Acquisition with 16/16 channels", vcd)
            self.assertIn("$enddefinitions $end", vcd)
            self.assertIn("type=LOGIC", log.read_text(errors="replace"))


if __name__ == "__main__":
    unittest.main()
