"""Exercise both cache writers through their public GStreamer entry points."""
import errno
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


CACHE_WRITE_WARNINGS = r"WARN[^\n]*(?:Feature cache could not be generated|Could not (?:write|rename) introspection cache)"


class CacheContract(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.cache = self.root / "gstpylon"
        self.env = dict(os.environ, XDG_CACHE_HOME=tmp.name, PYLON_CAMEMU="1",
                        GST_REGISTRY_1_0=str(self.root / "registry.bin"),
                        PYLONSRC_SKIP_TRANSPORT_LAYERS="usb,gige,cxp,cameralink",
                        GST_DEBUG="pylonsrc:2", GST_DEBUG_NO_COLOR="1", LC_ALL="C")

    def invoke(self, *args):
        result = subprocess.run(args, env=self.env, capture_output=True,
                                text=True, timeout=45)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result

    def capture(self):
        output = self.root / "frame.raw"
        result = self.invoke("gst-launch-1.0", "pylonsrc", "num-buffers=2",
                             "stream::MaxNumBuffer=10", "!",
                             "video/x-raw,format=GRAY8,width=640,height=480",
                             "!", "filesink", f"location={output}")
        self.assertIn("EOS", result.stdout)
        self.assertEqual(output.stat().st_size, 2 * 640 * 480)
        return result.stderr

    def inspect(self):
        result = self.invoke("gst-inspect-1.0", "pylonsrc")
        camera, stream = re.split(r"^  stream +:", result.stdout, flags=re.M)
        self.assertRegex(camera, r"\bSensorWidth +:")
        self.assertNotRegex(camera, r"\bMaxNumBuffer +:")
        self.assertRegex(stream, r"\bMaxNumBuffer +:")
        self.assertNotRegex(stream, r"\bSensorWidth +:")
        return result.stderr

    def verify_failure(self, reason):
        for logs, suffix in [(self.capture(), "config"), (self.inspect(), "introspection")]:
            lines = [line for line in logs.splitlines() if "WARN" in line
                     and str(self.cache) in line and "." + suffix in line
                     and reason in line]
            self.assertTrue(lines, f"missing .{suffix} write warning: {logs}")

    def test_denied(self):
        self.cache.mkdir(mode=0o555)
        self.addCleanup(self.cache.chmod, 0o700)
        try:
            (self.cache / "probe").touch()
        except PermissionError:
            self.verify_failure(os.strerror(errno.EACCES))
        else:
            self.skipTest("runner can write to a mode-0555 directory")

    def test_blocked_then_writable(self):
        self.cache.touch()
        self.verify_failure(os.strerror(errno.ENOTDIR))
        self.cache.unlink()
        self.cache.mkdir()
        legacy = set(self.invoke(legacy_keys_program).stdout.splitlines())
        for key in legacy:
            self.assertRegex(key, r"^[a-f0-9]{64}$")
            (self.cache / (key + ".introspection")).write_text(
                "gstpylon-introspection-cache-v1\ncontent-length=5\n\nmixed")
            (self.cache / (key + ".config")).write_text("[mixed]\nmin=1\n")
        self.assertTrue(legacy)
        for run in range(2):
            logs = self.capture() + self.inspect()
            self.assertNotRegex(logs, CACHE_WRITE_WARNINGS)
            for ext in ("config", "introspection"):
                self.assertEqual(len(list(self.cache.glob("*." + ext))), len(legacy) + 2)
            times = {p: p.stat().st_mtime_ns for p in self.cache.iterdir()}
            if run == 0:
                cold = times
            else:
                self.assertEqual(times, cold)


if __name__ == "__main__":
    legacy_keys_program = sys.argv.pop(1)
    unittest.main()
