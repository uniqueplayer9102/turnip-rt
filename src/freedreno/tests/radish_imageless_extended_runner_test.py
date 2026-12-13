"""AI-generated host-only extended runner contract tests, not GPU validation."""
from pathlib import Path
import subprocess
import tempfile
import unittest
from radish_imageless_extended import CASES, WIDTH, HEIGHT, RENDERS, validate_result


class ExtendedRunnerTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.output = Path(self.temporary.name) / 'pixels.rgba'

    def complete(self, case):
        layers = 2 if case in ('array-layer', 'multiview') else 1
        self.output.write_bytes(bytes(WIDTH * HEIGHT * 4 * RENDERS * layers))
        return 'RADISH_IMAGELESS_EXTENDED_DEVICE name=Radish test\n' + ''.join(
            f'RADISH_IMAGELESS_EXTENDED_PIXELS case={case} trial={i} image={i % 2} '
            f'layers={layers} checked={WIDTH * HEIGHT * layers} PASS\n' for i in range(RENDERS)) + (
            f'RADISH_IMAGELESS_EXTENDED_GPU_READBACK case={case} PASS renders=4 images=2 framebuffer=1\n')

    def result(self, text, code=0, stderr=''):
        return subprocess.CompletedProcess([], code, text, stderr)

    def test_all_cases(self):
        for case in CASES:
            self.assertTrue(validate_result(self.result(self.complete(case)), self.output, case))

    def test_only_explicit_pre_render_unsupported(self):
        case = CASES[0]
        marker = f'RADISH_IMAGELESS_EXTENDED_UNSUPPORTED case={case} reason=no combined format\n'
        self.assertFalse(validate_result(self.result(marker, 3), self.output, case))
        for text, code, err in ((marker, 0, ''), (marker, 5, 'PIXEL_FAIL'),
                                (marker, 3, 'PIXEL_FAIL'), (marker, 3, 'API_FAIL'),
                                (marker + marker, 3, ''), ('', 3, ''),
                                (marker + self.complete(case), 3, '')):
            with self.assertRaises((RuntimeError, subprocess.CalledProcessError)):
                validate_result(self.result(text, code, err), self.output, case)

    def test_errors_not_skips(self):
        for code in (1, 2, 3, 5, -11):
            with self.assertRaises(subprocess.CalledProcessError):
                validate_result(self.result(self.complete(CASES[0]), code), self.output, CASES[0])

    def test_missing_duplicate_wrong_case(self):
        text = self.complete(CASES[0])
        for bad in ('', text + text, text.replace('trial=2', 'trial=1'),
                    text.replace(CASES[0], CASES[1]), text.replace('layers=1', 'layers=2')):
            with self.assertRaises(RuntimeError):
                validate_result(self.result(bad), self.output, CASES[0])

    def test_output_exact_size(self):
        text = self.complete('multiview')
        for size in (0, WIDTH * HEIGHT * 4 * RENDERS, WIDTH * HEIGHT * 4 * RENDERS * 2 + 1):
            self.output.write_bytes(bytes(size))
            with self.assertRaises(RuntimeError):
                validate_result(self.result(text), self.output, 'multiview')
        self.output.unlink()
        with self.assertRaises(RuntimeError):
            validate_result(self.result(text), self.output, 'multiview')


if __name__ == '__main__':
    unittest.main()
