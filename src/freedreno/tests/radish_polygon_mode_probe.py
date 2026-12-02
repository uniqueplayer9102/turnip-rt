import argparse
from contextlib import nullcontext
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description='Compile or run Radish polygon-mode pixel checks.')
    parser.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    parser.add_argument('--glslc', default='glslangValidator -V')
    parser.add_argument('--vulkan-library', default='-lvulkan')
    parser.add_argument('--icd-json', type=Path)
    parser.add_argument('--shader-directory', type=Path)
    parser.add_argument('--output-directory', type=Path)
    parser.add_argument('--compile-only', action='store_true')
    args = parser.parse_args()
    tests = Path(__file__).resolve().parent
    context = (nullcontext(args.output_directory) if args.output_directory else
               tempfile.TemporaryDirectory(prefix='radish-polygon-probe-'))
    with context as temporary:
        directory = Path(temporary).resolve()
        directory.mkdir(parents=True, exist_ok=True)
        binary = directory / 'radish_polygon_mode_probe'
        subprocess.run([*shlex.split(args.cc), '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2',
                        '-I', str(tests.parents[2] / 'include'), '-o', str(binary),
                        str(tests / 'radish_polygon_mode_probe.c'),
                        *shlex.split(args.vulkan_library)], check=True, timeout=20)
        shaders = []
        for stage in ('vert', 'frag'):
            shader = (args.shader_directory / f'{stage}.spv' if args.shader_directory else
                      directory / f'{stage}.spv').resolve()
            if args.shader_directory:
                if not shader.is_file():
                    parser.error(f'missing shader: {shader}')
            else:
                subprocess.run([*shlex.split(args.glslc),
                                str(tests / f'radish_polygon_mode_probe.{stage}'),
                                '-o', str(shader)], check=True, timeout=20)
            shaders.append(str(shader))
        print('RADISH_POLYGON_PROBE_COMPILE PASS', flush=True)
        if args.compile_only:
            print('Compile-only; no GPU execution or hardware validation.', flush=True)
            return
        environment = dict(os.environ)
        if args.icd_json:
            icd = str(args.icd_json.resolve())
            if not args.icd_json.is_file():
                parser.error(f'missing ICD: {icd}')
            environment.update(VK_DRIVER_FILES=icd, VK_ICD_FILENAMES=icd)
        results = []
        for gmem in ('0', '1'):
            print(f'RADISH_POLYGON_RUN gmem={gmem}', flush=True)
            env = dict(environment, RADISH_GMEM=gmem, RADISH_GMEM_MIN_DRAWS='1',
                       RADISH_GMEM_DUMP='1', RADISH_PROFILE='0')
            env.pop('RADISH_TRACE', None)
            result = subprocess.run([str(binary), *shaders], env=env, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    check=True, timeout=30)
            print(result.stdout, end='', flush=True)
            print(result.stderr, end='', flush=True)
            if ('RADISH_POLYGON_DEVICE name=Radish ' not in result.stdout or
                    'RADISH_POLYGON_GPU_READBACK PASS:' not in result.stdout):
                raise RuntimeError('missing Radish pixel-readback completion')
            results.append(result)
        # A bypass marker or unsupported render must not masquerade as GMEM coverage.
        if 'radish gmem: bin=' not in results[1].stderr:
            raise RuntimeError('GMEM was requested but no GMEM execution was reported')
        print('RADISH_POLYGON_MODE PASS: sysmem and GMEM pixel checks', flush=True)


if __name__ == '__main__':
    main()
