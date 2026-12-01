"""Sanitize actual extracted Radish event and cache-validation helpers."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

from radish_correctness_unit_test import extract


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cc', default='cc')
    parser.add_argument('--cxx', default='c++')
    args = parser.parse_args()
    tests = Path(__file__).resolve().parent
    driver = tests.parent / 'radish'
    include = tests.parents[2] / 'include'
    event = (driver / 'rd_event.c').read_text()
    cache = (driver / 'rd_pipeline_cache.cpp').read_text()
    environment = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
                       UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    flags = ['-O1', '-g', '-UNDEBUG', '-Wall', '-Wextra', '-Werror',
             '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
    with tempfile.TemporaryDirectory(prefix='radish-sanitizers-') as temporary:
        directory = Path(temporary)
        (directory / 'rd_dependency.h').write_text((driver / 'rd_dependency.h').read_text())
        (directory / 'event_wait_under_test.h').write_text(
            extract(event, 'rd_record_event') + extract(event, 'rd_CmdWaitEvents2'))
        (directory / 'cache_under_test.h').write_text(
            extract(cache, 'resource_metadata_valid', True) +
            extract(cache, 'variant_resources_valid', True))
        for compiler, source, standard in (
            (args.cc, 'radish_event_wait_test.c', '-std=gnu11'),
            (args.cxx, 'radish_cache_metadata_test.cpp', '-std=c++17')):
            binary = directory / Path(source).stem
            subprocess.run([*shlex.split(compiler), standard, *flags,
                            '-I', str(directory), '-I', str(include),
                            str(tests / source), '-o', str(binary)], check=True, timeout=30)
            result = subprocess.run([str(binary)], env=environment, text=True,
                                    capture_output=True, timeout=15)
            print(result.stdout, end='')
            if result.stderr:
                print(result.stderr, end='')
            result.check_returncode()
            if any(marker in result.stderr for marker in
                   ('AddressSanitizer', 'LeakSanitizer', 'UndefinedBehaviorSanitizer', 'runtime error:')):
                raise RuntimeError(f'{source}: sanitizer diagnostic despite successful exit')
            print(f'SANITIZER PASS: {source}')
    print('Sanitized event hoisting and cache metadata checks; not a whole-driver or GPU sanitizer run.')


if __name__ == '__main__':
    main()
