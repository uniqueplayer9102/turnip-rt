"""On-device regression runner, not a hardware-required host gate test.

AI-generated test code. Each option value runs in a new process: driver environment
options are cached. Pixel equality is necessary but does not prove VSC selection.
"""
import argparse
from contextlib import nullcontext
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile


WIDTH, HEIGHT, RENDERS = 1024, 768, 4
OUTPUT_BYTES = WIDTH * HEIGHT * 4 * RENDERS
UNSUPPORTED = 'RADISH_HW_BINNING_UNSUPPORTED '
DEVICE = 'RADISH_HW_BINNING_DEVICE name=Radish '
TILES = re.compile(r'^radish gmem: bin=\d+x\d+ tiles=(\d+)x(\d+) cpp=4 ', re.MULTILINE)

DIAGNOSTIC = 'RADISH_GMEM_HW_BINNING '
DIAGNOSTIC_RE = re.compile(
    r'^RADISH_GMEM_HW_BINNING version=1 requested=([01]) selected=([01]) reason=([a-z_]+) '
    r'probe=([01]) counts_valid=([01]) active=(\d+) overflow=(\d+) missing=(\d+) '
    r'counts=(none|\d+(?:,\d+){15})$')


def parse_diagnostics(stderr, hw):
    records = []
    for line in stderr.splitlines():
        if not line.startswith(DIAGNOSTIC):
            continue
        match = DIAGNOSTIC_RE.fullmatch(line)
        if not match:
            raise RuntimeError('malformed/unsupported hardware binning diagnostic')
        requested, selected, reason, probe, valid, active, overflow, missing, raw = match.groups()
        requested, selected, probe, valid = map(int, (requested, selected, probe, valid))
        active, overflow, missing = map(int, (active, overflow, missing))
        if requested != hw or any(mask > 65535 for mask in (active, overflow, missing)):
            raise RuntimeError('inconsistent hardware binning request/pipe masks')
        counts = None if raw == 'none' else [int(value) for value in raw.split(',')]
        if bool(valid) != (counts is not None) or valid > probe:
            raise RuntimeError('inconsistent hardware binning count availability')
        if counts is None:
            if active or overflow or missing:
                raise RuntimeError('pipe masks without counts')
        else:
            if any(value > 0xffffffff for value in counts):
                raise RuntimeError('out-of-range VSC count')
            expected_missing = sum(1 << i for i, value in enumerate(counts)
                                   if active & (1 << i) and value == 0xffffffff)
            expected_overflow = sum(1 << i for i, value in enumerate(counts)
                                    if active & (1 << i) and 0x20000 - 32 <= value < 0xffffffff)
            if (overflow, missing) != (expected_overflow, expected_missing):
                raise RuntimeError('VSC counts disagree with overflow/missing masks')
        if selected and (not hw or not valid or not active or overflow or missing or reason != 'selected'):
            raise RuntimeError('unsafe/inconsistent selected hardware binning')
        if reason == 'selected' and not selected:
            raise RuntimeError('selected reason without selection')
        count_reason = ('overflow_missing_write' if overflow and missing else
                        'overflow' if overflow else 'missing_write' if missing else None)
        # Later consumer failure may supersede the count reason, but cannot select HW.
        if count_reason and (selected or reason != count_reason):
            raise RuntimeError('inconsistent overflow/missing-write reason')
        if reason in ('overflow', 'missing_write', 'overflow_missing_write') and not count_reason:
            raise RuntimeError('count fallback reason without observed counts')
        records.append(dict(selected=selected, reason=reason, probe=probe,
                            overflow=overflow, missing=missing))
    if len(records) > RENDERS:
        raise RuntimeError('duplicate/extra per-render hardware binning diagnostics')
    return records


class Unsupported(RuntimeError):
    pass


def validate_result(result, output, stress, hw=None):
    # Only the probe's explicit availability result is a skip. Device errors,
    # signals, timeouts, malformed output and pixel failures must remain failures.
    if result.returncode == 3 and any(line.startswith(UNSUPPORTED)
                                      for line in result.stdout.splitlines()):
        raise Unsupported(result.stdout.strip())
    result.check_returncode()
    completion = f'RADISH_HW_BINNING_GPU_READBACK PASS renders=4 stress_primitives={stress}'
    lines = result.stdout.splitlines()
    if not any(line.startswith(DEVICE) for line in lines) or completion not in lines:
        raise RuntimeError('missing Radish device or GPU readback completion')
    for trial in range(RENDERS):
        expected = (f'RADISH_HW_BINNING_PIXELS trial={trial} indexed={trial % 2} '
                    f'heavy={int(trial >= 2)} checked={WIDTH * HEIGHT} PASS')
        if lines.count(expected) != 1:
            raise RuntimeError(f'missing/duplicate pixel completion for trial {trial}')
    if not output.is_file() or output.stat().st_size != OUTPUT_BYTES:
        raise RuntimeError('missing or truncated raw GPU readback')
    if hw is not None:
        parse_diagnostics(result.stderr, hw)
    layouts = TILES.findall(result.stderr)
    if len(layouts) != RENDERS or any(int(x) * int(y) <= 2 for x, y in layouts):
        raise Unsupported('requested GMEM, but four >2-tile RGBA8 GMEM renders were not reported; '
                          'bypass/unsupported layout is not binning coverage')
    return output.read_bytes()


def compare_outputs(first, second):
    if len(first) != len(second):
        raise RuntimeError('hw=0/1 output lengths differ')
    if first != second:
        offset = next(i for i, (a, b) in enumerate(zip(first, second)) if a != b)
        pixel = offset // 4
        trial, pixel = divmod(pixel, WIDTH * HEIGHT)
        y, x = divmod(pixel, WIDTH)
        raise RuntimeError(f'hw=0/1 output mismatch trial={trial} x={x} y={y} channel={offset % 4}')


def run_gpu(binary, shaders, directory, environment, stress, timeout,
            require_hw_binning=False, require_overflow=False):
    outputs = []
    diagnostics = []
    # The caller has a private, empty marker path so a compositor's bypass marker
    # cannot silently turn GMEM off. Do not modify the user's actual marker file.
    for hw in (0, 1):
        output = directory / f'hw-{hw}.rgba'
        output.unlink(missing_ok=True)
        env = dict(environment, RADISH_GMEM_HW_BINNING=str(hw), RADISH_GMEM_HW_BINNING_DEBUG="1")
        print(f'RADISH_HW_BINNING_RUN hw={hw}', flush=True)
        result = subprocess.run([str(binary), *shaders, str(output), str(stress)],
                                env=env, text=True, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, timeout=timeout)
        print(result.stdout, end='', flush=True)
        print(result.stderr, end='', file=sys.stderr, flush=True)
        outputs.append(validate_result(result, output, stress, hw))
        diagnostics.append(parse_diagnostics(result.stderr, hw))
    compare_outputs(*outputs)
    print('RADISH_HW_BINNING PIXELS PASS: two fresh Radish processes; eight reference-checked '
          'renders; hw=0/1 raw pixels identical', flush=True)
    complete = all(len(records) == RENDERS for records in diagnostics)
    selected = sum(record['selected'] for record in diagnostics[1])
    overflow = sum(bool(record['overflow']) for record in diagnostics[1])
    missing = sum(bool(record['missing']) for record in diagnostics[1])
    print(f'RADISH_HW_BINNING COVERAGE diagnostics={"complete" if complete else "incomplete"} '
          f'hw_selected_renders={selected} overflow_renders={overflow} missing_write_renders={missing}',
          flush=True)
    if not complete:
        print('Pixel-only result: old driver or incomplete per-render diagnostics; '
              'unreported selection/overflow is unknown, not proven absent.', flush=True)
    elif not selected:
        print('Pixel-only result: HW requested but no render selected it. Fallback reasons: ' +
              ','.join(record['reason'] for record in diagnostics[1]), flush=True)
    if require_hw_binning and (not complete or not selected):
        raise RuntimeError('--require-hw-binning: complete diagnostics and actual HW selection required')
    if require_overflow and (not complete or not overflow):
        raise RuntimeError('--require-overflow: complete diagnostics and observed VSC overflow required')
    return dict(complete=complete, selected=selected, overflow=overflow, missing=missing)



def run(args, parser, directory):
    tests = Path(__file__).resolve().parent
    directory = Path(directory).resolve()
    directory.mkdir(parents=True, exist_ok=True)
    includes = ['-I', str(tests.parents[2] / 'include')]
    if args.include:
        includes = ['-I', str(args.include.resolve()), *includes]
    binary = directory / 'radish_hw_binning_probe'
    subprocess.run([*shlex.split(args.cc), '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2',
                    *includes, '-o', str(binary), str(tests / 'radish_hw_binning_probe.c'),
                    *shlex.split(args.vulkan_library)], check=True, timeout=30)
    shaders = []
    for stage in ('vert', 'frag'):
        shader = ((args.shader_directory / f'{stage}.spv') if args.shader_directory else
                  (directory / f'{stage}.spv')).resolve()
        if args.shader_directory:
            if not shader.is_file():
                parser.error(f'missing precompiled shader: {shader}')
        else:
            subprocess.run([*shlex.split(args.glslc), str(tests / f'radish_hw_binning_probe.{stage}'),
                            '-o', str(shader)], check=True, timeout=30)
        shaders.append(str(shader))
    print(f'RADISH_HW_BINNING_COMPILE PASS probe={binary}', flush=True)
    for shader in shaders:
        print(f'Shader: {shader}', flush=True)
    if args.compile_only:
        print('Compile-only: no device selected or GPU execution performed.', flush=True)
        return 0
    environment = dict(os.environ)
    # Avoid inherited debugging/early-stop toggles compromising this test.
    for option in ('RADISH_TRACE', 'RADISH_GMEM_STOP'):
        environment.pop(option, None)
    environment.update(RADISH_GRAPHICS='1', RADISH_GMEM='1', RADISH_GMEM_MIN_DRAWS='1',
                       RADISH_GMEM_DUMP='1', RADISH_PROFILE='0', RADISH_GMEM_DAMAGE_TILES='0',
                       RADISH_GMEM_ELIDE_CLEAR_LOAD='0')
    if args.icd_json:
        if not args.icd_json.is_file():
            parser.error(f'missing ICD JSON: {args.icd_json}')
        icd = str(args.icd_json.resolve())
        environment.update(VK_DRIVER_FILES=icd, VK_ICD_FILENAMES=icd)
    # Must not be under the retained output directory: a preexisting marker there
    # could silently force sysmem. TemporaryDirectory guarantees a fresh path.
    with tempfile.TemporaryDirectory(prefix='radish-binning-marker-') as marker:
        environment['RADISH_GMEM_DISABLE_FILE'] = str(Path(marker) / 'disabled')
        try:
            run_gpu(binary, shaders, directory, environment, args.stress_primitives, args.timeout,
                    args.require_hw_binning, args.require_overflow)
        except Unsupported as error:
            if args.require_hw_binning or args.require_overflow:
                raise RuntimeError(f"required hardware coverage unsupported: {error}") from error
            print(f'RADISH_HW_BINNING SKIP/UNSUPPORTED: {error}', flush=True)
            return 77
    return 0


def main():
    parser = argparse.ArgumentParser(
        description='Compile/run Radish GPU hw-binning off/on pixel regression (fresh processes). '
                    'Requires Radish graphics, multi-tile GMEM and GPU readback. '
                    'Primitive-heavy rendering stresses VSC; it does not prove overflow.',
        epilog='Exit 77: explicitly unsupported. Other nonzero exits: build/runtime/pixel failure. '
               'Compile-only is not a hardware correctness result.')
    parser.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    parser.add_argument('--glslc', default=os.environ.get('GLSLC', 'glslangValidator -V'))
    parser.add_argument('--include', type=Path)
    parser.add_argument('--vulkan-library', default='-lvulkan')
    parser.add_argument('--icd-json', type=Path, help='staged Radish ICD; another driver is never accepted')
    parser.add_argument('--shader-directory', type=Path, help='precompiled vert.spv and frag.spv')
    parser.add_argument('--output-directory', type=Path, help='retain binary, shaders and raw readbacks')
    parser.add_argument('--compile-only', action='store_true')
    parser.add_argument('--require-hw-binning', action='store_true',
                        help='fail unless complete diagnostics prove at least one HW-selected render')
    parser.add_argument('--require-overflow', action='store_true',
                        help='fail unless complete diagnostics prove at least one VSC pipe overflow')
    parser.add_argument('--stress-primitives', type=int, default=262144,
                        help='even triangle count per heavy render (2..2000000, default 262144)')
    parser.add_argument('--timeout', type=float, default=180.0, help='seconds per GPU process (default 180)')
    args = parser.parse_args()
    if args.compile_only and (args.require_hw_binning or args.require_overflow):
        parser.error("coverage requirements cannot be used with --compile-only")
    if args.stress_primitives < 2 or args.stress_primitives > 2000000 or args.stress_primitives % 2:
        parser.error('--stress-primitives must be even and in 2..2000000')
    if not 0 < args.timeout < float('inf'):
        parser.error('--timeout must be finite and positive')
    context = (nullcontext(args.output_directory) if args.output_directory else
               tempfile.TemporaryDirectory(prefix='radish-hw-binning-'))
    with context as directory:
        return run(args, parser, directory)


if __name__ == '__main__':
    sys.exit(main())
