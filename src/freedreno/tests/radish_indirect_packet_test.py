import argparse
import json
from pathlib import Path
import shlex
import subprocess
import tempfile

from radish_correctness_unit_test import extract


def main():
    parser = argparse.ArgumentParser(description='Host A5xx indirect packet and eligibility checks; no GPU execution.')
    parser.add_argument('--build', type=Path, required=True, help='configured Mesa host build directory')
    parser.add_argument('--cc', default='cc')
    args = parser.parse_args()
    tests = Path(__file__).resolve().parent
    root = tests.parents[2]
    queue = (tests.parent / 'radish/rd_queue.c').read_text()
    shader = (tests.parent / 'ir3/ir3_shader.h').read_text()
    start = shader.index('struct ir3_driver_params_cs {')
    params = shader[start:shader.index('\n};', start) + 3]
    commands = json.loads((args.build / 'compile_commands.json').read_text())
    command = next(row for row in commands if row['file'].endswith('/rd_queue.c'))
    definitions = [arg for arg in shlex.split(command['command']) if arg.startswith('-D')]
    with tempfile.TemporaryDirectory(prefix='radish-indirect-packets-') as temporary:
        directory = Path(temporary)
        (directory / 'indirect_under_test.h').write_text(params + '\n' + ''.join(
            extract(queue, name) for name in ('rd_native_indirect_supported',
                                              'rd_emit_indirect_driver_params',
                                              'rd_emit_indirect_dispatch')))
        binary = directory / 'packets'
        subprocess.run([*shlex.split(args.cc), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O2',
                        *definitions,
                        '-I', str(directory), '-I', str(root / 'include'), '-I', str(root / 'src'),
                        '-I', str(root / 'src/freedreno/common'),
                        '-I', str(args.build / 'src/freedreno/registers/adreno'),
                        '-I', str(args.build / 'src'), '-o', str(binary),
                        str(tests / 'radish_indirect_packet_test.c')], check=True, timeout=30)
        subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == '__main__':
    main()
