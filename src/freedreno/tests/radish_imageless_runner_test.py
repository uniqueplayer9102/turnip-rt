"""AI-generated GPU-free runner contract tests; not GPU validation."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from radish_imageless_probe import HEIGHT, RENDERS, WIDTH, validate_result


class RunnerTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.output = Path(self.temporary.name) / 'pixels.rgba'
        self.output.write_bytes(bytes(WIDTH * HEIGHT * 4 * RENDERS))
        self.stdout = 'RADISH_IMAGELESS_DEVICE name=Radish test\n' + ''.join(
            f'RADISH_IMAGELESS_PIXELS trial={i} image={i % 2} checked={WIDTH * HEIGHT} PASS\n'
            for i in range(RENDERS)) + (
                'RADISH_IMAGELESS_GPU_READBACK PASS renders=4 images=2 framebuffer=1\n')

    def result(self, code=0, stdout=None):
        return subprocess.CompletedProcess([], code, self.stdout if stdout is None else stdout, '')

    def test_complete(self):
        self.assertTrue(validate_result(self.result(), self.output))

    def test_explicit_unsupported(self):
        self.assertFalse(validate_result(self.result(3, 'RADISH_IMAGELESS_UNSUPPORTED feature absent\n'),
                                         self.output))

    def test_errors_are_not_skips(self):
        for code in (1, 3, 5, -11):
            with self.assertRaises(subprocess.CalledProcessError):
                validate_result(self.result(code), self.output)

    def test_missing_or_duplicate_completion(self):
        for text in ('', self.stdout.replace('trial=2', 'trial=1'), self.stdout + self.stdout):
            with self.assertRaises(RuntimeError):
                validate_result(self.result(stdout=text), self.output)

    def test_truncated_or_missing_readback(self):
        self.output.write_bytes(b'')
        with self.assertRaises(RuntimeError):
            validate_result(self.result(), self.output)
        self.output.unlink()
        with self.assertRaises(RuntimeError):
            validate_result(self.result(), self.output)


if __name__ == '__main__':
    unittest.main()
