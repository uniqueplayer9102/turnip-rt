"""Compile and run actual Radish ICD behavior; GPU coverage is device-only."""
import argparse
from contextlib import nullcontext
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        epilog=('Host: --icd /build/src/freedreno/libvulkan_radish.so\n'
                'Stage shaders: --compile-only --output-directory /tmp/enablement\n'
                'Phone: --device --icd-json /staged/radish_icd.json '
                '--shader-directory /staged/enablement\n'
                'Host success does not claim physical-device or shader execution coverage.'),
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--icd', type=Path,
                        help='direct Radish shared library for GPU-free host checks (not an ICD JSON)')
    parser.add_argument('--device', action='store_true',
                        help='explicitly run physical-device, mapping, pipelines and GPU readback checks')
    parser.add_argument('--icd-json', type=Path,
                        help='device mode: staged Radish ICD manifest; overrides loader driver selection')
    parser.add_argument('--loader', default='libvulkan.so.1',
                        help='device mode: Vulkan loader shared library to dlopen (default: libvulkan.so.1)')
    parser.add_argument('--cc', default=os.environ.get('CC', 'cc'), help='C compiler command')
    parser.add_argument('--cflags', default=os.environ.get('CFLAGS', ''),
                        help='shell-split extra compiler flags, including optional sanitizer flags')
    parser.add_argument('--ldflags', default=os.environ.get('LDFLAGS', ''),
                        help='shell-split extra link flags')
    parser.add_argument('--sanitize', metavar='LIST',
                        help='compiler sanitizers, e.g. address,undefined; applied when compiling/linking')
    parser.add_argument('--include', type=Path, help='additional Vulkan header include directory')
    parser.add_argument('--glslc', default=os.environ.get('GLSLC', 'glslangValidator -V'),
                        help='GLSL compiler command (default: glslangValidator -V; glslc also accepted)')
    parser.add_argument('--shader-directory', type=Path,
                        help='use precompiled plain.spv, subgroup.spv, expect.spv; no GLSL compiler needed')
    parser.add_argument('--compile-only', action='store_true',
                        help='compile C and all three shaders without calling any Vulkan API')
    parser.add_argument('--output-directory', type=Path,
                        help='retain compiled probe and shaders here for staging; otherwise temporary')
    parser.add_argument('--timeout', type=float, default=30.0,
                        help='runtime timeout in seconds (default: 30, 18 tiny dispatches on device)')
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error('--timeout must be positive')
    if args.device and args.icd:
        parser.error('--device uses --icd-json, not the host --icd shared library')
    if args.icd_json and not args.device:
        parser.error('--icd-json requires --device')
    if not args.compile_only:
        if args.device and not args.icd_json:
            parser.error('--device requires --icd-json to select only the staged Radish ICD')
        if not args.device and not args.icd:
            parser.error('host execution requires --icd with the actual Radish shared library')
    tests = Path(__file__).resolve().parent
    includes = ['-I', str(tests.parents[2] / 'include')]
    if args.include:
        includes = ['-I', str(args.include.resolve()), *includes]
    sanitizer_flags = ([f'-fsanitize={args.sanitize}', '-fno-omit-frame-pointer']
                       if args.sanitize else [])
    if args.output_directory:
        args.output_directory.mkdir(parents=True, exist_ok=True)
        context = nullcontext(str(args.output_directory.resolve()))
    else:
        context = tempfile.TemporaryDirectory(prefix='radish-enablement-')
    with context as directory:
        directory = Path(directory)
        binary = directory / 'radish_enablement_probe'
        subprocess.run([*shlex.split(args.cc), '-std=c11', '-O2', *includes,
                        *shlex.split(args.cflags), *sanitizer_flags,
                        '-Wall', '-Wextra', '-Werror',
                        str(tests / 'radish_enablement_probe.c'), '-o', str(binary),
                        *shlex.split(args.ldflags), *sanitizer_flags, '-ldl'],
                       check=True, timeout=30)
        shader_directory = args.shader_directory.resolve() if args.shader_directory else directory
        shader_compiler = shlex.split(args.glslc)
        target_flags = (['--target-env=vulkan1.1'] if Path(shader_compiler[0]).name == 'glslc'
                        else ['--target-env', 'vulkan1.1'])
        if args.device or args.compile_only:
            for name in ('plain', 'subgroup', 'expect'):
                shader = shader_directory / f'{name}.spv'
                if args.shader_directory:
                    if not shader.is_file():
                        parser.error(f'missing precompiled shader: {shader}')
                else:
                    subprocess.run([*shader_compiler, *target_flags,
                                    '-Od', str(tests / f'radish_enablement_{name}.comp'),
                                    '-o', str(shader)], check=True, timeout=30)
        if args.compile_only:
            print('RADISH_ENABLEMENT_COMPILE PASS: C and three shaders; no Vulkan execution', flush=True)
            return
        environment = dict(os.environ)
        if args.device:
            icd_json = args.icd_json.resolve(strict=True)
            environment.update(VK_DRIVER_FILES=str(icd_json), VK_ICD_FILENAMES=str(icd_json),
                               VK_LOADER_LAYERS_DISABLE='*', MESA_SHADER_CACHE_DISABLE='true',
                               RADISH_PROFILE='0')
            for key in ('VK_INSTANCE_LAYERS', 'VK_LOADER_DRIVERS_SELECT', 'VK_LOADER_DRIVERS_DISABLE',
                        'RADISH_TRACE'):
                environment.pop(key, None)
            command = [str(binary), '--device', '--loader', args.loader,
                       '--shader-directory', str(shader_directory)]
        else:
            command = [str(binary), '--icd', str(args.icd.resolve(strict=True))]
        subprocess.run(command, env=environment, check=True, timeout=args.timeout)


if __name__ == '__main__':
    main()
