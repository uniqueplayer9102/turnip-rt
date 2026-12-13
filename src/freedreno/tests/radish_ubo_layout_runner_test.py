"""GPU-free UBO runner contracts; AI-generated."""
import contextlib
import io
import subprocess
import unittest
from unittest.mock import patch
import radish_ubo_layout_probe as runner

class Contracts(unittest.TestCase):
    def result(self, code=0, stdout=None):
        if stdout is None:
            stdout = ('RADISH_UBO_DEVICE name=Radish Adreno 506\n' +
                      ''.join(f'RADISH_UBO_READBACK PASS layout={l} dynamic={d} words=30 guards=2\n'
                              for d in (0, 1) for l in (140, 430)) +
                      'RADISH_UBO_GPU_READBACK PASS cases=4\n')
        return subprocess.CompletedProcess(['probe'], code, stdout, '')
    def test_complete(self):
        runner.validate(self.result())
    def test_missing_wrong_duplicate_device_or_completion_fail(self):
        text = self.result().stdout
        for output in (text.replace('name=Radish ', 'name=llvmpipe '),
                       text.replace('layout=430 dynamic=1', 'layout=430 dynamic=0'),
                       text.replace('GPU_READBACK PASS', 'GPU_READBACK FAIL'),
                       text + 'RADISH_UBO_GPU_READBACK PASS cases=4\n'):
            with self.subTest(output=output), self.assertRaises(RuntimeError):
                runner.validate(self.result(stdout=output))
    def test_only_explicit_availability_skips(self):
        with self.assertRaises(runner.Unsupported):
            runner.validate(self.result(3, 'RADISH_UBO_UNSUPPORTED extension absent\n'))
        for code in (1, 3, -11):
            with self.subTest(code=code), self.assertRaises(subprocess.CalledProcessError):
                runner.validate(self.result(code, 'runtime failure\n'))
        with self.assertRaises(subprocess.CalledProcessError):
            runner.validate(self.result(1, 'RADISH_UBO_UNSUPPORTED not skip\n'))
    def test_environment_and_timeout(self):
        with patch.object(runner.subprocess, 'run', return_value=self.result()) as run, \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            runner.run_gpu('probe', ['a', 'b'], {'RADISH_TRACE':'bad', 'RADISH_UNIFORM_BUFFER_STANDARD_LAYOUT':'0'}, 12)
        kwargs = run.call_args.kwargs
        self.assertEqual(kwargs['env']['RADISH_UNIFORM_BUFFER_STANDARD_LAYOUT'], '1')
        self.assertNotIn('RADISH_TRACE', kwargs['env'])
        self.assertEqual(kwargs['timeout'], 12)
        with patch.object(runner.subprocess, 'run', side_effect=subprocess.TimeoutExpired('probe', 1)), self.assertRaises(subprocess.TimeoutExpired):
            runner.run_gpu('probe', [], {}, 1)

if __name__ == '__main__': unittest.main()
