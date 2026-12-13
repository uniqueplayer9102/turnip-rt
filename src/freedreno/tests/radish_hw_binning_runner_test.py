"""GPU-free runner contract tests; no Vulkan calls and no hardware coverage."""
import contextlib
import io
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import radish_hw_binning_test as runner


class RunnerTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='radish-binning-runner-test-')
        self.addCleanup(self.temporary.cleanup)
        self.directory = Path(self.temporary.name)
        self.output = self.directory / 'pixels.rgba'
        self.output.write_bytes(bytes(runner.OUTPUT_BYTES))
        self.stdout = (runner.DEVICE + 'Adreno 506 (experimental compute)\n' +
                       ''.join(f'RADISH_HW_BINNING_PIXELS trial={i} indexed={i % 2} '
                               f'heavy={int(i >= 2)} checked={runner.WIDTH * runner.HEIGHT} PASS\n'
                               for i in range(4)) +
                       'RADISH_HW_BINNING_GPU_READBACK PASS renders=4 stress_primitives=262144\n')
        self.stderr = 'radish gmem: bin=256x128 tiles=4x6 cpp=4 base=0x100000 load=0 store=1\n' * 4

    def result(self, code=0, stdout=None, stderr=None):
        return subprocess.CompletedProcess(['fake-probe'], code,
                                           self.stdout if stdout is None else stdout,
                                           self.stderr if stderr is None else stderr)

    def validate(self, result):
        return runner.validate_result(result, self.output, 262144)

    def test_complete_result(self):
        self.assertEqual(len(self.validate(self.result())), runner.OUTPUT_BYTES)

    def test_wrong_device_and_missing_completion_fail(self):
        for stdout in (self.stdout.replace('name=Radish ', 'name=llvmpipe '),
                       self.stdout.replace('GPU_READBACK PASS', 'GPU_READBACK FAIL'),
                       self.stdout.replace('trial=2', 'trial=3')):
            with self.subTest(stdout=stdout), self.assertRaises(RuntimeError):
                self.validate(self.result(stdout=stdout))

    def test_only_explicit_probe_availability_is_skip(self):
        with self.assertRaises(runner.Unsupported):
            self.validate(self.result(3, runner.UNSUPPORTED + 'requires Radish graphics\n'))
        for code in (1, 3, 5, -11):
            with self.subTest(code=code), self.assertRaises(subprocess.CalledProcessError):
                self.validate(self.result(code, 'PIXEL_FAIL or device error\n'))
        with self.assertRaises(subprocess.CalledProcessError):
            self.validate(self.result(1, runner.UNSUPPORTED + 'not a valid skip\n'))

    def test_missing_or_small_gmem_is_unsupported(self):
        for stderr in ('', self.stderr.replace('tiles=4x6', 'tiles=1x2'),
                       self.stderr.splitlines()[0]):
            with self.subTest(stderr=stderr), self.assertRaises(runner.Unsupported):
                self.validate(self.result(stderr=stderr))

    def test_missing_and_truncated_output_fail(self):
        self.output.write_bytes(b'\x00')
        with self.assertRaises(RuntimeError):
            self.validate(self.result())
        self.output.unlink()
        with self.assertRaises(RuntimeError):
            self.validate(self.result())

    def test_pixel_difference_fails_with_location(self):
        runner.compare_outputs(b'\x00\x01', b'\x00\x01')
        with self.assertRaisesRegex(RuntimeError, 'lengths differ'):
            runner.compare_outputs(b'\x00', b'\x00\x01')
        with self.assertRaisesRegex(RuntimeError, 'trial=0 x=0 y=0 channel=1'):
            runner.compare_outputs(b'\x00\x01', b'\x00\x02')

    def test_two_fresh_processes_and_environment(self):
        calls = []

        def fake_run(command, **kwargs):
            calls.append((command, kwargs))
            self.assertFalse(Path(command[-2]).exists(), 'stale output must be removed')
            Path(command[-2]).write_bytes(bytes(runner.OUTPUT_BYTES))
            return self.result()

        for hw in (0, 1):
            (self.directory / f'hw-{hw}.rgba').write_bytes(b'stale')
        with patch.object(runner.subprocess, 'run', side_effect=fake_run), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            runner.run_gpu(Path('/fake/probe'), ['vert.spv', 'frag.spv'], self.directory,
                           {'RADISH_GMEM': '1', 'VK_DRIVER_FILES': '/fake/radish.json'}, 262144, 180)
        self.assertEqual(len(calls), 2)
        for hw, (command, kwargs) in enumerate(calls):
            self.assertEqual(kwargs['env']['RADISH_GMEM_HW_BINNING'], str(hw))
            self.assertEqual(kwargs['env']['RADISH_GMEM_HW_BINNING_DEBUG'], '1')
            self.assertEqual(kwargs['env']['RADISH_GMEM'], '1')
            self.assertEqual(kwargs['env']['VK_DRIVER_FILES'], '/fake/radish.json')
            self.assertEqual(kwargs['timeout'], 180)
            self.assertEqual(command[-1], '262144')
        self.assertIsNot(calls[0][1]['env'], calls[1][1]['env'])

    def diagnostic(self, hw=1, selected=1, reason='selected', active=1,
                   overflow=0, missing=0, count=0, probe=1, valid=1):
        counts = ','.join(map(str, [count] + [0] * 15)) if valid else 'none'
        return (f'RADISH_GMEM_HW_BINNING version=1 requested={hw} selected={selected} '
                f'reason={reason} probe={probe} counts_valid={valid} active={active} '
                f'overflow={overflow} missing={missing} counts={counts}\n')

    def test_diagnostic_selection_overflow_missing_and_inactive(self):
        records = runner.parse_diagnostics(self.diagnostic(), 1)
        self.assertEqual(records[0]['selected'], 1)
        for count, reason, overflow, missing in (
                (0x20000 - 32, 'overflow', 1, 0),
                (0xffffffff, 'missing_write', 0, 1)):
            line = self.diagnostic(selected=0, count=count, reason=reason,
                                   overflow=overflow, missing=missing)
            record = runner.parse_diagnostics(line, 1)[0]
            self.assertEqual((record['overflow'], record['missing']), (overflow, missing))
        line = self.diagnostic(selected=0, reason='consumer_alloc_failed', active=0,
                               count=0xffffffff)
        self.assertEqual(runner.parse_diagnostics(line, 1)[0]['overflow'], 0)
        both = self.diagnostic(selected=0, reason='overflow_missing_write', active=3,
                                overflow=2, missing=1, count=0xffffffff).replace(
                                    '4294967295,0,', '4294967295,131040,')
        self.assertEqual(runner.parse_diagnostics(both, 1)[0]['missing'], 1)

    def test_malformed_unsafe_or_duplicate_diagnostics_fail(self):
        lines = (self.diagnostic(hw=0), self.diagnostic(count=0xffffffff),
                 self.diagnostic(overflow=1), self.diagnostic(valid=0, active=0),
                 self.diagnostic(selected=0), self.diagnostic(active=65536),
                 self.diagnostic(count=0x100000000),
                 self.diagnostic().replace('version=1', 'version=2'),
                 self.diagnostic() * 5,
                 self.diagnostic(selected=0, reason='overflow'))
        for line in lines:
            with self.subTest(line=line), self.assertRaises(RuntimeError):
                runner.parse_diagnostics(line, 1)

    def test_coverage_requirements_and_old_driver(self):
        def run(lines, require_hw=False, require_overflow=False):
            def fake_run(command, **kwargs):
                Path(command[-2]).write_bytes(bytes(runner.OUTPUT_BYTES))
                hw = int(kwargs['env']['RADISH_GMEM_HW_BINNING'])
                return self.result(stderr=self.stderr + lines[hw])
            with patch.object(runner.subprocess, 'run', side_effect=fake_run), \
                    contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                return runner.run_gpu(Path('/fake/probe'), [], self.directory, {}, 262144, 180,
                                      require_hw, require_overflow)
        disabled = self.diagnostic(hw=0, selected=0, reason='disabled', active=0,
                                    probe=0, valid=0) * 4
        selected = self.diagnostic() * 4
        overflow = self.diagnostic(selected=0, reason='overflow', overflow=1,
                                   count=0x20000 - 32) * 4
        missing = self.diagnostic(selected=0, reason='missing_write', missing=1,
                                  count=0xffffffff) * 4
        self.assertEqual(run([disabled, selected], True)['selected'], 4)
        self.assertEqual(run([disabled, overflow], False, True)['overflow'], 4)
        self.assertFalse(run(['', ''])['complete'])
        self.assertFalse(run([disabled, self.diagnostic()])['complete'])
        for lines, hw, ov in ((['', ''], True, False), ([disabled, overflow], True, False),
                              ([disabled, selected], False, True), ([disabled, missing], False, True),
                              ([disabled, self.diagnostic()], True, False)):
            with self.subTest(lines=lines, hw=hw, ov=ov), self.assertRaises(RuntimeError):
                run(lines, hw, ov)

    def test_truncated_readback_is_failure_even_without_gmem(self):
        self.output.write_bytes(b'x')
        with self.assertRaises(RuntimeError):
            self.validate(self.result(stderr=''))

    def test_malformed_diagnostics_are_not_hidden_by_bypass(self):
        with self.assertRaises(RuntimeError):
            runner.validate_result(self.result(stderr='RADISH_GMEM_HW_BINNING broken\n'),
                                   self.output, 262144, 1)

    def test_timeout_is_not_skip(self):
        with patch.object(runner.subprocess, 'run', side_effect=subprocess.TimeoutExpired('fake', 1)), \
                contextlib.redirect_stdout(io.StringIO()), self.assertRaises(subprocess.TimeoutExpired):
            runner.run_gpu(Path('/fake/probe'), [], self.directory, {}, 262144, 1)


if __name__ == '__main__':
    unittest.main()
