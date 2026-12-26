"""tools/fsr3_sdk.py's downloads against a server that is busy, gone or right (none is asked: urlopen stands in)."""
import io
import sys
import tempfile
import unittest
import urllib.error
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import fsr3_sdk  # noqa: E402


def refused(code):
    return urllib.error.HTTPError("https://example.invalid/x", code, "no", {}, io.BytesIO())


class Downloads(unittest.TestCase):
    def run_with(self, answers, call):
        with mock.patch.object(fsr3_sdk.urllib.request, "urlopen", side_effect=answers) as asked, \
                mock.patch.object(fsr3_sdk.time, "sleep") as slept, mock.patch.object(sys, "stderr", io.StringIO()):
            try:
                return call(), asked.call_count, slept.call_count
            except OSError as error:
                return error, asked.call_count, slept.call_count

    def test_busy_then_right(self):
        got = self.run_with([refused(429), refused(503), urllib.error.URLError(ConnectionResetError()), io.BytesIO(b"yes")],
                            lambda: fsr3_sdk.download("https://example.invalid/x"))
        self.assertEqual(got, (b"yes", 4, 3))

    def test_gives_up(self):
        error, asked, slept = self.run_with([refused(503)] * 9, lambda: fsr3_sdk.download("https://example.invalid/x"))
        self.assertEqual((error.code, asked, slept), (503, 4, 3))
        error, asked, slept = self.run_with([refused(404)] * 9, lambda: fsr3_sdk.download("https://example.invalid/x"))
        self.assertEqual((error.code, asked, slept), (404, 1, 0))

    def test_another_server_after_two_refusals(self):
        raw = "https://raw.githubusercontent.com/owner/name/commit/a/file.h"
        got = self.run_with([refused(429), refused(429), io.BytesIO(b"yes")], lambda: fsr3_sdk.download(raw))
        self.assertEqual(got, (b"yes", 3, 2))
        got = self.run_with([refused(429), refused(429), refused(404), io.BytesIO(b"yes")], lambda: fsr3_sdk.download(raw))
        self.assertEqual(got, (b"yes", 4, 2))
        self.assertEqual(fsr3_sdk.second_address(raw), "https://cdn.jsdelivr.net/gh/owner/name@commit/a/file.h")
        self.assertIsNone(fsr3_sdk.second_address("https://example.invalid/x"))

    def test_only_404_is_missing(self):
        with tempfile.TemporaryDirectory() as folder:
            src = Path(folder)
            self.assertIs(self.run_with([refused(404)], lambda: fsr3_sdk.probe(src, "gone.h"))[0], False)
            self.assertEqual(self.run_with([refused(403)], lambda: fsr3_sdk.probe(src, "refused.h"))[0].code, 403)
            self.assertIs(self.run_with([io.BytesIO(b"x")], lambda: fsr3_sdk.probe(src, "there.h"))[0], True)
            self.assertEqual((src / "there.h").read_bytes(), b"x")


if __name__ == "__main__":
    unittest.main()
