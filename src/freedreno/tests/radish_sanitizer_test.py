"""Sanitize extracted Radish event, query, external-buffer, sampler, cache, resource, and attachment helpers."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

from radish_correctness_unit_test import extract, read_graphics_sources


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
    graphics = read_graphics_sources(driver)
    helpers = (driver / 'rd_graphics_helpers.h').read_text()
    resources = (driver / 'rd_resources.c').read_text()
    query = (driver / 'rd_query.c').read_text()
    instance = (driver / 'rd_instance.c').read_text()
    image = (driver / 'rd_image.c').read_text()
    memory = (driver / 'rd_memory.c').read_text()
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
        (directory / 'attachment_none_under_test.h').write_text(
            extract(helpers, 'rd_attachment_ops_supported') +
            extract(helpers, 'rd_render_color_none') +
            extract(graphics, 'rd_render_pass_none'))
        (directory / 'audit_resources_under_test.h').write_text(''.join(
            extract(resources, name) for name in
            ('rd_mapping_descriptor', 'rd_stage_resources_ready', 'rd_emit_stage_textures')))
        (directory / 'storage_descriptor_under_test.h').write_text(
            extract(resources, 'rd_storage_shader_format_supported') +
            extract(resources, 'rd_descriptor_ready'))
        (directory / 'query_results_under_test.h').write_text(''.join(
            extract(query, name) for name in ('rd_query_range', 'rd_query_layout',
                                               'rd_query_wait', 'rd_query_store', 'rd_query_results')))
        (directory / 'mapping_under_test.h').write_text(''.join(
            extract(memory.replace('VKAPI_ATTR VkResult VKAPI_CALL', 'VkResult'), name)
            for name in ('rd_MapMemory2', 'rd_UnmapMemory2', 'rd_mapped_range_size',
                         'rd_FlushMappedMemoryRanges', 'rd_InvalidateMappedMemoryRanges')))
        (directory / 'sync_type_under_test.h').write_text(extract(instance, 'rd_sync_type_usable'))
        (directory / 'external_buffer_under_test.h').write_text(
            extract(instance, 'rd_GetPhysicalDeviceExternalBufferProperties'))
        (directory / 'sampler_create_under_test.h').write_text(
            extract(image, 'rd_sampler_pnext_supported') +
            extract(image, 'rd_sampler_normalize_ignored') +
            extract(image.replace('VKAPI_ATTR VkResult VKAPI_CALL', 'VkResult'), 'rd_CreateSampler'))
        for compiler, source, standard in (
            (args.cc, 'radish_event_wait_test.c', '-std=gnu11'),
            (args.cc, 'radish_query_results_test.c', '-std=gnu11'),
            (args.cc, 'radish_map_memory2_test.c', '-std=gnu11'),
            (args.cc, 'radish_sync_type_test.c', '-std=gnu11'),
            (args.cc, 'radish_external_buffer_test.c', '-std=gnu11'),
            (args.cc, 'radish_sampler_create_test.c', '-std=gnu11'),
            (args.cxx, 'radish_cache_metadata_test.cpp', '-std=c++17'),
            (args.cc, 'radish_attachment_none_test.c', '-std=gnu11'),
            (args.cc, 'radish_audit_resources_test.c', '-std=gnu11'),
            (args.cc, 'radish_storage_descriptor_test.c', '-std=gnu11')):
            binary = directory / Path(source).stem
            extra = ['-Wno-unused-parameter'] if source == 'radish_map_memory2_test.c' else []
            subprocess.run([*shlex.split(compiler), standard, *flags, *extra,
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
    print('Sanitized event, query, mapping, sync-type, external-buffer, sampler, cache, resource-preflight, attachment-NONE, and '
          'storage-descriptor checks; not a whole-driver or GPU sanitizer run.')


if __name__ == '__main__':
    main()
