"""AI-generated extended imageless GPU runner; capability skips are not passes."""
import argparse
from contextlib import nullcontext
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

WIDTH, HEIGHT, RENDERS = 128, 96, 4
CASES = ('depth-stencil', 'msaa-resolve', 'array-layer', 'multiview')


def validate_result(result, output, case):
    lines = result.stdout.splitlines()
    unsupported = [line for line in lines if line.startswith(
        f'RADISH_IMAGELESS_EXTENDED_UNSUPPORTED case={case} reason=')]
    # Even explicit capability evidence cannot hide a pixel/API failure.
    if (result.returncode == 3 and len(unsupported) == 1 and
            not any('FAIL' in line for line in (result.stdout + result.stderr).splitlines()) and
            not any('RADISH_IMAGELESS_EXTENDED_PIXELS ' in line for line in lines)):
        return False
    result.check_returncode()
    if unsupported:
        raise RuntimeError('unsupported marker in successful process')
    if not any(line.startswith('RADISH_IMAGELESS_EXTENDED_DEVICE name=Radish ') for line in lines):
        raise RuntimeError('missing Radish device selection')
    layers = 2 if case in ('array-layer', 'multiview') else 1
    for trial in range(RENDERS):
        marker = (f'RADISH_IMAGELESS_EXTENDED_PIXELS case={case} trial={trial} '
                  f'image={trial % 2} layers={layers} checked={WIDTH * HEIGHT * layers} PASS')
        if lines.count(marker) != 1:
            raise RuntimeError(f'missing/duplicate pixel completion for {case} trial {trial}')
    marker = f'RADISH_IMAGELESS_EXTENDED_GPU_READBACK case={case} PASS renders=4 images=2 framebuffer=1'
    if lines.count(marker) != 1:
        raise RuntimeError('missing GPU readback completion')
    if not output.is_file() or output.stat().st_size != WIDTH * HEIGHT * 4 * RENDERS * layers:
        raise RuntimeError('missing or truncated raw readback')
    return True


def main():
    parser = argparse.ArgumentParser(description='Compile/run extended Radish imageless attachment probes.')
    parser.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    parser.add_argument('--glslc', default='glslangValidator -V')
    parser.add_argument('--include', type=Path)
    parser.add_argument('--vulkan-library', default='-lvulkan')
    parser.add_argument('--icd-json', type=Path)
    parser.add_argument('--shader-directory', type=Path)
    parser.add_argument('--output-directory', type=Path)
    parser.add_argument('--case', choices=CASES, action='append', dest='cases')
    parser.add_argument('--compile-only', action='store_true')
    parser.add_argument('--timeout', type=float, default=60)
    args = parser.parse_args()
    if not 0 < args.timeout < float('inf'):
        parser.error('--timeout must be finite and positive')
    tests = Path(__file__).resolve().parent
    context = (nullcontext(args.output_directory) if args.output_directory else
               tempfile.TemporaryDirectory(prefix='radish-imageless-extended-'))
    with context as temporary:
        directory = Path(temporary).resolve()
        directory.mkdir(parents=True, exist_ok=True)
        binary = directory / 'radish_imageless_extended'
        includes = ['-I', str(tests.parents[2] / 'include')]
        if args.include:
            includes = ['-I', str(args.include.resolve()), *includes]
        subprocess.run([*shlex.split(args.cc), '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2',
                        *includes, str(tests / 'radish_imageless_extended.c'), '-o', str(binary),
                        *shlex.split(args.vulkan_library)], check=True, timeout=30)
        shaders = []
        for stage in ('vert', 'frag'):
            shader = ((args.shader_directory / f'extended.{stage}.spv') if args.shader_directory else
                      (directory / f'extended.{stage}.spv')).resolve()
            if args.shader_directory:
                if not shader.is_file():
                    parser.error(f'missing precompiled shader: {shader}')
            else:
                subprocess.run([*shlex.split(args.glslc), str(tests / f'radish_imageless_extended.{stage}'),
                                '-o', str(shader)], check=True, timeout=30)
            shaders.append(str(shader))
        print(f'RADISH_IMAGELESS_EXTENDED_COMPILE PASS probe={binary}', flush=True)
        if args.compile_only:
            print('Compile-only: no GPU validation performed.', flush=True)
            return 0
        environment = dict(os.environ)
        for option in ('RADISH_TRACE', 'RADISH_GMEM_STOP'):
            environment.pop(option, None)
        environment.update(RADISH_GRAPHICS='1', RADISH_IMAGELESS_FRAMEBUFFER='1',
                           RADISH_GMEM_MIN_DRAWS='1', RADISH_GMEM_HW_BINNING='0',
                           RADISH_GMEM_DAMAGE_TILES='0', RADISH_GMEM_ELIDE_CLEAR_LOAD='0')
        if args.icd_json:
            if not args.icd_json.is_file():
                parser.error(f'missing ICD JSON: {args.icd_json}')
            icd = str(args.icd_json.resolve())
            environment.update(VK_DRIVER_FILES=icd, VK_ICD_FILENAMES=icd)
        skipped = []
        with tempfile.TemporaryDirectory(prefix='radish-imageless-extended-marker-') as marker:
            environment['RADISH_GMEM_DISABLE_FILE'] = str(Path(marker) / 'disabled')
            for case in args.cases or CASES:
                states = []
                for gmem in (0, 1):
                    output = directory / f'{case}-gmem-{gmem}.rgba'
                    output.unlink(missing_ok=True)
                    result = subprocess.run([str(binary), case, *shaders, str(output)],
                                            env=dict(environment, RADISH_GMEM=str(gmem)),
                                            text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                            timeout=args.timeout)
                    print(result.stdout, end='', flush=True)
                    print(result.stderr, end='', file=sys.stderr, flush=True)
                    states.append(validate_result(result, output, case))
                if states == [False, False]:
                    skipped.append(case)
                    print(f'RADISH_IMAGELESS_EXTENDED case={case} UNSUPPORTED (not GPU validation)', flush=True)
                    continue
                if states != [True, True]:
                    raise RuntimeError(f'{case}: inconsistent capability results across GMEM settings')
                if ((directory / f'{case}-gmem-0.rgba').read_bytes() !=
                        (directory / f'{case}-gmem-1.rgba').read_bytes()):
                    raise RuntimeError(f'{case}: GMEM option off/on readbacks differ')
                print(f'RADISH_IMAGELESS_EXTENDED case={case} PASS renders=8 exact_off_on_match', flush=True)
        # Any unsupported requested case makes the aggregate incomplete, not passing.
        return 77 if skipped else 0


if __name__ == '__main__':
    sys.exit(main())
