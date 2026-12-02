import argparse
from contextlib import nullcontext
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


SHADERS = (
    ('radish_native_draw_indirect.vert', 'vertex.spv'),
    ('radish_native_draw_indirect.frag', 'fragment.spv'),
    ('radish_native_draw_indirect.comp', 'compute.spv'),
)
CASES = 18
INDIRECT_DRAWS = CASES * 5


def run(args, parser, directory):
    tests = Path(__file__).resolve().parent
    repository = tests.parents[2]
    directory = Path(directory).resolve()
    directory.mkdir(parents=True, exist_ok=True)
    includes = ['-I', str(repository / 'include')]
    if args.include:
        includes = ['-I', str(args.include.resolve()), *includes]
    shaders = []
    for source, staged in SHADERS:
        if args.shader_directory:
            shader = (args.shader_directory / staged).resolve()
            if not shader.is_file():
                parser.error(f'missing precompiled shader: {shader}')
        else:
            shader = directory / staged
            subprocess.run([*shlex.split(args.glslc), str(tests / source),
                            '-o', str(shader)], check=True, timeout=30)
        shaders.append(str(shader))
    binary = directory / 'radish_native_draw_indirect_probe'
    subprocess.run([*shlex.split(args.cc), '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-O2', *includes, '-o', str(binary),
                    str(tests / 'radish_native_draw_indirect_probe.c'),
                    *shlex.split(args.vulkan_library)], check=True, timeout=30)
    print('RADISH_NATIVE_DRAW_INDIRECT_COMPILE PASS: C probe; ' +
          ('using precompiled shaders' if args.shader_directory else 'three GLSL shaders compiled'),
          flush=True)
    print(f'Probe: {binary}', flush=True)
    for shader in shaders:
        print(f'Shader: {shader}', flush=True)
    if args.compile_only:
        print('Compile-only: no Vulkan device selected and no GPU execution performed.', flush=True)
        return
    environment = dict(os.environ, RADISH_PROFILE='0', RADISH_DRAW_INDIRECT_DEBUG='1',
                       RADISH_GMEM='0')
    environment.pop('RADISH_TRACE', None)
    if args.icd_json:
        icd = str(args.icd_json.resolve())
        if not args.icd_json.is_file():
            parser.error(f'missing ICD JSON: {icd}')
        environment.update(VK_DRIVER_FILES=icd, VK_ICD_FILENAMES=icd)
    completion = (f'RADISH_NATIVE_DRAW_INDIRECT_GPU_READBACK PASS cases={CASES} '
                  f'indirect_draws={INDIRECT_DRAWS}')
    for native in (0, 1):
        for asynchronous in (0, 1):
            env = dict(environment, RADISH_NATIVE_DRAW_INDIRECT=str(native),
                       RADISH_ASYNC_QUEUE_SYNC=str(asynchronous))
            label = f'native={native} async={asynchronous}'
            print(f'RADISH_NATIVE_DRAW_INDIRECT_RUN {label}', flush=True)
            result = subprocess.run([str(binary), *shaders], env=env, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    timeout=args.timeout)
            print(result.stdout, end='', flush=True)
            if result.stderr:
                print(result.stderr, end='', file=sys.stderr, flush=True)
            result.check_returncode()
            if ('RADISH_NATIVE_DRAW_INDIRECT_DEVICE name=Radish ' not in result.stdout or
                    completion not in result.stdout):
                raise RuntimeError(f'{label}: missing Radish GPU readback completion')
            paths = [line.split()[1] for line in result.stderr.splitlines()
                     if line.startswith('RADISH_DRAW_INDIRECT path=')]
            expected = 'path=native' if native else 'path=cpu'
            if paths != [expected] * INDIRECT_DRAWS:
                raise RuntimeError(f'{label}: expected {INDIRECT_DRAWS} {expected} '
                                   f'diagnostics for color-only sysmem draws, got {paths}')
            print(f'RADISH_NATIVE_DRAW_INDIRECT_RUN {label} GPU readback and selection PASS',
                  flush=True)
    print(f'RADISH_NATIVE_DRAW_INDIRECT PASS: four Radish processes, '
          f'{CASES * 4} verified 128x128 renders, {INDIRECT_DRAWS * 4} indirect draws',
          flush=True)


def main():
    parser = argparse.ArgumentParser(
        description=('Compile and run a real GPU-readback Vulkan draw-indirect probe. '
                     'A compute shader writes valid indirect commands; a shader-write/'
                     'draw-indirect-read barrier orders them before color-only rendering. '
                     'Four separate Radish processes cover native 0/1 x async 0/1. '
                     'GPU pixels must prove VertexIndex/InstanceIndex, offsets, strides, '
                     'zero counts, and direct/indirect alternation. Selection diagnostics '
                     'must prove CPU/native execution; another Vulkan driver is rejected.'),
        epilog=('Host staging:\n'
                '  python3 src/freedreno/tests/radish_native_draw_indirect_test.py '
                '--compile-only --glslc "glslangValidator -V" '
                '--output-directory /tmp/radish-native-draw-shaders\n'
                'Phone, using staged SPIR-V and the phone C compiler:\n'
                '  python3 src/freedreno/tests/radish_native_draw_indirect_test.py '
                '--shader-directory /tmp/radish-native-draw-shaders '
                '--icd-json /path/to/staged/radish_icd.aarch64.json\n'
                'No system ICD or installed driver is modified. GMEM is disabled in '
                'the runtime processes because native graphics currently targets sysmem.'),
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--cc', default=os.environ.get('CC', 'cc'),
                        help='shell-split C compiler command (default: CC or cc)')
    parser.add_argument('--glslc', default=os.environ.get('GLSLC', 'glslc'),
                        help='shell-split GLSL compiler command; also accepts "glslangValidator -V"')
    parser.add_argument('--include', type=Path,
                        help='additional Vulkan header directory; repository include is always used')
    parser.add_argument('--vulkan-library', default='-lvulkan',
                        help='shell-split link arguments, e.g. /path/libvulkan.so (default: -lvulkan)')
    parser.add_argument('--shader-directory', type=Path,
                        help='use precompiled vertex.spv, fragment.spv and compute.spv in this directory')
    parser.add_argument('--compile-only', action='store_true',
                        help='compile the probe/shaders without executing Vulkan; not a GPU correctness result')
    parser.add_argument('--output-directory', type=Path,
                        help='retain compiled probe and shaders here; otherwise use a temporary directory')
    parser.add_argument('--icd-json', type=Path,
                        help='select a staged Radish ICD via VK_DRIVER_FILES and VK_ICD_FILENAMES')
    parser.add_argument('--timeout', type=float, default=30.0,
                        help='seconds allowed per process (default: 30; only 18 tiny renders per process)')
    args = parser.parse_args()
    if not args.timeout > 0:
        parser.error('--timeout must be positive')
    context = (nullcontext(args.output_directory) if args.output_directory else
               tempfile.TemporaryDirectory(prefix='radish-native-draw-indirect-'))
    with context as directory:
        run(args, parser, directory)


if __name__ == '__main__':
    main()
