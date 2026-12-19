import argparse
import json
from pathlib import Path
import shlex
import subprocess
import tempfile

from radish_correctness_unit_test import extract


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--cc', default='cc')
    args = parser.parse_args()
    tests = Path(__file__).resolve().parent
    root = tests.parents[2]
    source = (tests.parent / 'radish/rd_graphics_helpers.h').read_text()
    commands = json.loads((args.build / 'compile_commands.json').read_text())
    command = next(row for row in commands if row['file'].endswith('/rd_graphics_gmem.c'))
    definitions = [arg for arg in shlex.split(command['command']) if arg.startswith('-D')]
    with tempfile.TemporaryDirectory(prefix='radish-polygon-mode-') as temporary:
        directory = Path(temporary)
        (directory / 'polygon_under_test.h').write_text(
            extract(source, 'rd_polygon_raster_cntl') +
            extract(source, 'rd_gmem_draw_needs_idle'))
        binary = directory / 'test'
        subprocess.run([*shlex.split(args.cc), '-std=gnu11', '-Wall', '-Wextra',
                        '-Werror', '-O2', *definitions,
                        '-I', str(directory), '-I', str(root / 'include'),
                        '-I', str(root / 'src'), '-I', str(root / 'src/freedreno/common'),
                        '-I', str(args.build / 'src/freedreno/registers/adreno'),
                        '-I', str(args.build / 'src'),
                        '-o', str(binary), str(tests / 'radish_polygon_mode_test.c')],
                       check=True, timeout=15)
        subprocess.run([str(binary)], check=True, timeout=5)


if __name__ == '__main__':
    main()
