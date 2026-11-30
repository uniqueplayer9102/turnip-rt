"""Static guards for the conservative extension surface and cache wiring."""
from pathlib import Path
import re

root = Path(__file__).resolve().parents[1]
instance = (root / 'radish/rd_instance.c').read_text()
pipeline = (root / 'radish/rd_pipeline.c').read_text()
graphics = (root / 'radish/rd_graphics.c').read_text()
cache = (root / 'radish/rd_pipeline_cache.cpp').read_text()
runtime = (root.parent / 'vulkan/runtime/vk_pipeline.c').read_text()

instance_extensions = instance.split('rd_instance_extensions = {', 1)[1].split('};', 1)[0]
device_extensions = instance.split('rd_device_extensions = {', 1)[1].split('};', 1)[0]
assert '.EXT_debug_utils = true' in instance_extensions
assert 'EXT_debug_utils' not in device_extensions
for field in ('KHR_map_memory2', 'KHR_shader_non_semantic_info', 'KHR_shader_expect_assume'):
    assert '.' + field + ' = true' in device_extensions, field
assert '.shaderExpectAssume = true' in instance
for field in ('EXT_map_memory_placed', 'memoryMapPlaced', 'memoryUnmapReserve'):
    assert not re.search(r'\.' + field + r'\s*=\s*true\b', instance), field
assert '*version = VK_API_VERSION_1_1;' in instance
assert '.apiVersion = VK_API_VERSION_1_1,' in instance
assert "'--api-version', '1.1'" in (root / 'radish/meson.build').read_text()

for field in ('EXT_subgroup_size_control', 'subgroupSizeControl', 'computeFullSubgroups'):
    assert re.search(r'\.' + field + r'\s*=\s*true\b', instance), field
for field in ('subgroupSize', 'minSubgroupSize', 'maxSubgroupSize'):
    assert re.search(r'\.' + field + r'\s*=\s*RD_SUBGROUP_SIZE\b', instance), field
assert '.requiredSubgroupSizeStages = VK_SHADER_STAGE_COMPUTE_BIT' in instance
assert '.maxComputeWorkgroupSubgroups = RD_MAX_WORKGROUP_INVOCATIONS / RD_SUBGROUP_SIZE' in instance
for field in ('KHR_buffer_device_address', 'bufferDeviceAddress',
              'bufferDeviceAddressCaptureReplay', 'bufferDeviceAddressMultiDevice',
              'KHR_shader_subgroup_extended_types', 'shaderSubgroupExtendedTypes'):
    assert re.search(r'\.' + field + r'\s*=\s*false\b', instance), field
for field in ('shaderFloat16', 'shaderInt16', 'shaderInt64'):
    assert not re.search(r'\.' + field + r'\s*=\s*true\b', instance), field
assert pipeline.index('rd_subgroup_stage_valid(&infos[i].stage') < pipeline.index(
    'bool cached = rd_pipeline_cache_restore')
assert graphics.index('rd_subgroup_stage_valid(stage,') < graphics.index(
    'bool cached = rd_pipeline_cache_restore')
assert 'cached && !rd_subgroup_workgroup_valid(infos[i].stage.flags' in pipeline
assert '!rd_subgroup_workgroup_valid(stage->flags, pipeline->logical_local_size' in pipeline
assert ('pipeline->linear_subgroups = rd_uses_subgroups(nir) ||\n'
        '       (stage->flags & VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT)') in pipeline
assert '.api_subgroup_size = RD_SUBGROUP_SIZE' in pipeline
assert '.real_wavesize = rd_real_wavesize()' in pipeline
assert 'vk_pipeline_hash_shader_stage(flags, stage, nullptr, shader)' in cache
assert '_mesa_blake3_update(&ctx, &info->flags, sizeof(info->flags))' in runtime
assert 'get_required_subgroup_size(info)' in runtime
assert '_mesa_blake3_update(&ctx, &req_subgroup_size, sizeof(req_subgroup_size))' in runtime
print('radish conservative enablement/cache guards passed')
