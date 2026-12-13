"""Standalone Radish std140/std430 GPU readback runner. AI-generated; GPU pending."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

class Unsupported(RuntimeError):
    pass

def validate(result):
    if result.returncode == 3 and any(line.startswith('RADISH_UBO_UNSUPPORTED ') for line in result.stdout.splitlines()):
        raise Unsupported(result.stdout.strip())
    result.check_returncode()
    lines = result.stdout.splitlines()
    if not any(line.startswith('RADISH_UBO_DEVICE name=Radish ') for line in lines):
        raise RuntimeError('missing Radish device')
    for dynamic in (0, 1):
        for layout in (140, 430):
            expected = f'RADISH_UBO_READBACK PASS layout={layout} dynamic={dynamic} words=30 guards=2'
            if lines.count(expected) != 1:
                raise RuntimeError(f'missing/duplicate completion: {expected}')
    if lines.count('RADISH_UBO_GPU_READBACK PASS cases=4') != 1:
        raise RuntimeError('missing/duplicate GPU completion')

def run_gpu(binary, shaders, environment, timeout):
    env = dict(environment, RADISH_UNIFORM_BUFFER_STANDARD_LAYOUT='1')
    for key in ('RADISH_TRACE', 'RADISH_GMEM_STOP'):
        env.pop(key, None)
    result = subprocess.run([str(binary), *map(str, shaders)], env=env, text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)
    print(result.stdout, end='', flush=True)
    print(result.stderr, end='', file=sys.stderr, flush=True)
    validate(result)

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    p.add_argument('--glslc', default='glslangValidator -V --target-env vulkan1.1')
    p.add_argument('--vulkan-library', default='-lvulkan')
    p.add_argument('--include', type=Path)
    p.add_argument('--icd-json', type=Path)
    p.add_argument('--shader-directory', type=Path)
    p.add_argument('--output-directory', type=Path)
    p.add_argument('--compile-only', action='store_true')
    p.add_argument('--timeout', type=float, default=60)
    a = p.parse_args()
    if not 0 < a.timeout < float('inf'):
        p.error('--timeout must be finite and positive')
    tests = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory(prefix='radish-ubo-probe-') as temp:
        directory = a.output_directory or Path(temp)
        directory.mkdir(parents=True, exist_ok=True)
        binary = directory / 'radish_ubo_layout_probe'
        includes = ['-I', str(tests.parents[2] / 'include')]
        if a.include:
            includes += ['-I', str(a.include)]
        subprocess.run([*shlex.split(a.cc), '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2',
                        *includes, str(tests / 'radish_ubo_layout_probe.c'),
                        *shlex.split(a.vulkan_library), '-o', str(binary)], check=True, timeout=30)
        shaders = []
        for layout in (140, 430):
            shader = (a.shader_directory or directory) / f'std{layout}.spv'
            if a.shader_directory:
                if not shader.is_file(): p.error(f'missing shader: {shader}')
            else:
                subprocess.run([*shlex.split(a.glslc), f'-DUBO_LAYOUT=std{layout}',
                                str(tests / 'radish_ubo_layout.comp'), '-o', str(shader)], check=True, timeout=30)
            shaders.append(shader)
        print(f'RADISH_UBO_COMPILE PASS probe={binary}', flush=True)
        if a.compile_only:
            print('Compile-only; no Vulkan execution or GPU correctness claim.')
            return 0
        env = dict(os.environ)
        if a.icd_json:
            if not a.icd_json.is_file(): p.error('missing ICD JSON')
            env.update(VK_DRIVER_FILES=str(a.icd_json.resolve()), VK_ICD_FILENAMES=str(a.icd_json.resolve()))
        try:
            run_gpu(binary, shaders, env, a.timeout)
        except Unsupported as error:
            print(f'RADISH_UBO SKIP/UNSUPPORTED: {error}')
            return 77
    return 0

if __name__ == '__main__': sys.exit(main())
