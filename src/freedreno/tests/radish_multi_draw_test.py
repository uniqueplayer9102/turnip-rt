import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    parser.add_argument('--source', type=Path)
    args = parser.parse_args()
    tests = Path(__file__).resolve().parent
    record = (args.source or tests.parent / 'radish/rd_graphics_record.c').read_text()
    cmd = (tests.parent / 'radish/rd_graphics_cmd.c').read_text()
    functions = record[record.index('bool\nrd_multi_draw_args_valid('):
                       record.index('\nstatic bool\nrd_indirect_range_valid(')]
    functions += cmd[cmd.index('VKAPI_ATTR void VKAPI_CALL\nrd_CmdDrawMultiEXT('):
                      cmd.index('\nVKAPI_ATTR void VKAPI_CALL\nrd_CmdDrawIndirect(')]
    with tempfile.TemporaryDirectory(prefix='radish-multi-draw-test-') as directory:
        directory = Path(directory)
        (directory / 'multi_draw_under_test.h').write_text(functions + '\n')
        binary = directory / 'radish_multi_draw_test'
        subprocess.run([*shlex.split(args.cc), '-Wall', '-Wextra', '-Werror', '-O2',
                        '-I', str(directory), '-o', str(binary),
                        str(tests / 'radish_multi_draw_test.c')], check=True)
        subprocess.run([str(binary)], check=True, timeout=5)


if __name__ == '__main__':
    main()
