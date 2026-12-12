import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


def main():
    parser = argparse.ArgumentParser(
        description=('Compile a focused Vulkan indirect-dispatch correctness probe, '
                     'then run six separate on-device Radish processes: native '
                     'indirect off/on/default crossed with async queue synchronization off/on.'),
        epilog=('Host: python3 src/freedreno/tests/radish_indirect_test.py --compile-only\n'
                'Device: VK_DRIVER_FILES=/path/radish_icd.aarch64.json '
                'VK_ICD_FILENAMES=/path/radish_icd.aarch64.json '
                'python3 src/freedreno/tests/radish_indirect_test.py\n'
                'Each process checks 24 GPU-produced indirect grids, including '
                'a workgroup-barrier consumer that must use CPU fallback. Runtime '
                'rejects non-Radish devices and requires driver diagnostics proving '
                'native selection for the barrier-free consumer in on/default modes.'),
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--cc', default=os.environ.get('CC', 'cc'),
                        help='C compiler command (default: CC or cc)')
    parser.add_argument('--glslc', default=os.environ.get('GLSLC', 'glslc'),
                        help='GLSL compiler command (default: GLSLC or glslc); '
                             'also accepts "glslangValidator -V"')
    parser.add_argument('--include', type=Path,
                        help='extra Vulkan header include directory; repository include is always used')
    parser.add_argument('--vulkan-library', default='-lvulkan',
                        help='shell-split Vulkan link arguments, e.g. /path/libvulkan.so (default: -lvulkan)')
    parser.add_argument('--shader-directory', type=Path,
                        help='use previously compiled producer.spv, consumer.spv and barrier.spv from this directory')
    parser.add_argument('--compile-only', action='store_true',
                        help='compile all three GLSL shaders and the C probe without executing Vulkan; '
                             'success does not imply GPU correctness')
    parser.add_argument('--icd', type=Path,
                        help='select this staged Radish ICD in both loader environment variables; '
                             'otherwise preserve their existing values')
    parser.add_argument('--timeout', type=float, default=30.0,
                        help='seconds allowed per runtime process (default: 30; grids are tiny)')
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error('--timeout must be positive')
    tests = Path(__file__).resolve().parent
    repository = tests.parents[2]
    includes = ['-I', str(repository / 'include')]
    if args.include:
        includes = ['-I', str(args.include), *includes]
    with tempfile.TemporaryDirectory(prefix='radish-indirect-test-') as directory:
        directory = Path(directory)
        shaders = []
        for name, staged in (('radish_indirect_producer.comp', 'producer.spv'),
                             ('radish_indirect_consumer.comp', 'consumer.spv'),
                             ('radish_indirect_barrier.comp', 'barrier.spv')):
            if args.shader_directory:
                shader = (args.shader_directory / staged).resolve()
                if not shader.is_file():
                    parser.error(f'missing precompiled shader: {shader}')
            else:
                shader = directory / f'{name}.spv'
                subprocess.run([*shlex.split(args.glslc), str(tests / name),
                                '-o', str(shader)], check=True, timeout=30)
            shaders.append(str(shader))
        binary = directory / 'radish_indirect_probe'
        subprocess.run([*shlex.split(args.cc), '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-O2', *includes, '-o', str(binary),
                        str(tests / 'radish_indirect_probe.c'),
                        *shlex.split(args.vulkan_library)], check=True, timeout=30)
        print('RADISH_INDIRECT_COMPILE PASS: C probe; ' +
              ('using precompiled shaders' if args.shader_directory else 'three GLSL shaders compiled'), flush=True)
        if args.compile_only:
            print('Compile-only: no Vulkan device selected and no GPU execution performed.', flush=True)
            return
        environment = dict(os.environ, RADISH_PROFILE='0', RADISH_NATIVE_INDIRECT_DEBUG='1')
        environment.pop('RADISH_NATIVE_INDIRECT', None)
        environment.pop('RADISH_TRACE', None)
        if args.icd:
            icd = str(args.icd.resolve())
            environment.update(VK_DRIVER_FILES=icd, VK_ICD_FILENAMES=icd)
        for native_mode in ('0', '1', 'default'):
            for asynchronous in (0, 1):
                env = dict(environment, RADISH_ASYNC_QUEUE_SYNC=str(asynchronous))
                if native_mode != 'default':
                    env['RADISH_NATIVE_INDIRECT'] = native_mode
                label = f'native={native_mode} async={asynchronous}'
                print(f'RADISH_INDIRECT_RUN {label}', flush=True)
                result = subprocess.run([str(binary), *shaders], env=env, text=True,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                        timeout=args.timeout)
                print(result.stdout, end='', flush=True)
                if result.stderr:
                    print(result.stderr, end='', file=sys.stderr, flush=True)
                result.check_returncode()
                if ('RADISH_INDIRECT_DEVICE name=Radish ' not in result.stdout or
                        'RADISH_INDIRECT_GPU_READBACK PASS cases=24' not in result.stdout):
                    raise RuntimeError(f'{label}: missing Radish GPU readback completion')
                paths = [line.split()[1] for line in result.stderr.splitlines()
                         if line.startswith('RADISH_INDIRECT path=')]
                use_native = native_mode == '1'
                expected_paths = ['path=native' if use_native else 'path=cpu'] * 12 + ['path=cpu'] * 12
                if paths != expected_paths:
                    raise RuntimeError(f'{label}: expected native/fallback selection {expected_paths}, got {paths}')
                print(f'RADISH_INDIRECT_RUN {label} GPU readback PASS', flush=True)
        print('RADISH_INDIRECT PASS: six Radish runtime processes, 144 verified dispatches', flush=True)


if __name__ == '__main__':
    main()
