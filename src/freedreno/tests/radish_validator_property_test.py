"""Property-check actual Radish descriptor and subgroup validators."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

from radish_correctness_unit_test import extract


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cc', default='cc', help='C compiler command (may include arguments)')
    parser.add_argument('--no-sanitize', action='store_true',
                        help='disable host ASan/UBSan instrumentation for phone execution')
    parser.add_argument('--driver-source', type=Path,
                        help='Radish source directory (defaults to the adjacent radish directory)')
    parser.add_argument('--include', type=Path,
                        help='Vulkan include directory (defaults to the repository include directory)')
    args = parser.parse_args()
    tests = Path(__file__).resolve().parent
    driver = (args.driver_source or tests.parent / 'radish').resolve()
    include = (args.include or tests.parents[2] / 'include').resolve()
    descriptor = (driver / 'rd_descriptor.c').read_text()
    private = (driver / 'rd_private.h').read_text()

    # Use the same extraction helper as the correctness runner. The binding
    # and layout declarations also come from the driver, not a copied test ABI.
    # Their unused vk_descriptor_set_layout base is the only runtime stand-in;
    # the subgroup header and all Vulkan types/prototypes are real headers.
    binding_start = private.index('struct rd_binding {')
    layout_start = private.index('struct rd_set_layout {', binding_start)
    layout_end = private.index('\n};', layout_start) + len('\n};')
    flags = ['-std=gnu11', '-O2', '-g', '-UNDEBUG', '-Wall', '-Wextra', '-Werror']
    environment = dict(os.environ)
    if not args.no_sanitize:
        flags += ['-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                  '-fno-omit-frame-pointer']
        environment.update(ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
                           UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    with tempfile.TemporaryDirectory(prefix='radish-validator-properties-') as temporary:
        directory = Path(temporary)
        (directory / 'descriptor_types_under_test.h').write_text(
            private[binding_start:layout_end] + '\n')
        (directory / 'descriptor_validators_under_test.h').write_text(
            extract(descriptor, 'rd_find_binding') +
            extract(descriptor, 'rd_descriptor_span_valid'))
        binary = directory / 'radish_validator_property_test'
        subprocess.run([*shlex.split(args.cc), *flags,
                        '-I', str(directory), '-I', str(driver), '-I', str(include),
                        str(tests / 'radish_validator_property_test.c'), '-o', str(binary)],
                       check=True, timeout=30)
        result = subprocess.run([str(binary)], env=environment, text=True,
                                capture_output=True, timeout=15)
        print(result.stdout, end='')
        if result.stderr:
            print(result.stderr, end='', file=sys.stderr)
        result.check_returncode()
        if not args.no_sanitize and any(marker in result.stderr for marker in
                                       ('AddressSanitizer', 'LeakSanitizer',
                                        'UndefinedBehaviorSanitizer', 'runtime error:')):
            raise RuntimeError('validator properties: sanitizer diagnostic despite successful exit')
    print('VALIDATOR_PROPERTIES mode=' + ('unsanitized' if args.no_sanitize else 'ASan+UBSan'))
    print('Scope: descriptor slot coverage/type and binding lookup; '
          'subgroup workgroup/stage validation. Not full descriptor update rollover conformance.')


if __name__ == '__main__':
    main()
