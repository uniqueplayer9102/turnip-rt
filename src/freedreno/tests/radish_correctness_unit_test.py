import argparse
from contextlib import contextmanager
from pathlib import Path
import re
import shlex
import subprocess
import tempfile


GRAPHICS_SOURCES = (
    'rd_graphics.c', 'rd_graphics_pipeline.c', 'rd_graphics_record.c', 'rd_graphics_cmd.c',
    'rd_graphics_emit.c', 'rd_graphics_sysmem.c', 'rd_graphics_gmem.c', 'rd_graphics_meta.c',
    'rd_graphics_blit_record.c', 'rd_graphics_ds.c',
)


def read_graphics_sources(driver):
    return ''.join((driver / name).read_text() for name in GRAPHICS_SOURCES)


def struct_fields(source, name):
    """Field names of `struct NAME { ... };` (last identifier per declarator)."""
    start = source.index(f"struct {name} {{")
    end = source.index("\n};", start)
    body = source[start:end]
    # drop the opening line itself
    body = body[body.index("{") + 1:]
    body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
    fields = []
    for decl in body.split(";"):
        decl = decl.strip()
        if not decl:
            continue
        for part in decl.split(","):
            part = part.strip()
            if not part or part.startswith(("static_assert", "_Static_assert")):
                continue
            part = re.sub(r"\[[^\]]*\]", "", part)
            ident = part.split()[-1].lstrip("*").strip()
            if ident:
                fields.append(ident)
    return fields


@contextmanager
def validation_directory(source_only):
    if source_only:
        # Nura must not compile or delete files; leave generated mocks for review.
        yield Path(tempfile.mkdtemp(prefix='radish-correctness-source-'))
    else:
        with tempfile.TemporaryDirectory(prefix='radish-correctness-unit-') as directory:
            yield Path(directory)


def assert_mock_members(body, mock, struct_name, member):
    start = mock.index('struct ' + struct_name + ' {')
    layout = mock[start:mock.index('\n};', start) + 3]
    fields = sorted(set(re.findall(r'\b' + re.escape(member) + r'->(\w+)', body)))
    missing = [field for field in fields if not re.search(r'\b' + field + r'\b', layout)]
    assert not missing, (struct_name, missing)


def extract(source, name, cpp=False):
    prefix = r'^static bool ' if cpp else (
        r'^(?:VKAPI_ATTR (?:void|VkResult) VKAPI_CALL|(?:static (?:inline )?)?'
        r'(?:void|bool|unsigned|uint32_t|uint64_t|VkResult|VkFormat|VkExtent3D|VkImageAspectFlags|'
        r'VkImageUsageFlags2KHR|nir_mem_access_size_align|'
        r'const struct (?:rd_binding|rd_nir_resource_binding|vk_sampler_state|'
        r'vk_ycbcr_conversion_state|vk_format_ycbcr_info) \*))\n')
    match = re.search(prefix + re.escape(name) + r'\([^;{}]*\)\s*\{', source, re.M)
    assert match, name
    return source[match.start():source.index('\n}', match.end()) + 3] + '\n'


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--driver-source', type=Path)
    parser.add_argument('--cc', default='cc')
    parser.add_argument('--cxx', default='c++')
    parser.add_argument('--include', type=Path)
    parser.add_argument('--source-only', action='store_true',
                        help='run source checks and generate mocks without compiling (retains temp files)')
    args = parser.parse_args()
    tests = Path(__file__).resolve().parent
    driver = args.driver_source or tests.parent / 'radish'
    graphics = read_graphics_sources(driver)
    helpers = (driver / 'rd_graphics_helpers.h').read_text()
    trace = (driver / 'rd_trace.c').read_text()
    resources = (driver / 'rd_resources.c').read_text()
    memory_src = (driver / 'rd_memory.c').read_text()
    pipeline = (driver / 'rd_pipeline.c').read_text()
    cache = (driver / 'rd_pipeline_cache.cpp').read_text()
    instance = (driver / 'rd_instance.c').read_text()
    queue = (driver / 'rd_queue.c').read_text()
    descriptor = (driver / 'rd_descriptor.c').read_text()
    command = (driver / 'rd_command.c').read_text()
    image_src = (driver / 'rd_image.c').read_text()
    device_src = (driver / 'rd_device.c').read_text()
    private = (driver / 'rd_private.h').read_text()
    subgroup = (driver / 'rd_subgroup.h').read_text()
    event = (driver / 'rd_event.c').read_text()
    dependency = (driver / 'rd_dependency.h').read_text()
    query = (driver / 'rd_query.c').read_text()
    transfer = (driver / 'rd_transfer.c').read_text()
    assert '!buffer->memory' in extract(transfer, 'rd_transfer_range')
    assert '!buffer->memory->bo' in extract(transfer, 'rd_transfer_range')
    copy_buffer = extract(transfer, 'rd_CmdCopyBuffer')
    copy_buffer2 = extract(transfer, 'rd_CmdCopyBuffer2')
    assert 'src->vk.usage & VK_BUFFER_USAGE_TRANSFER_SRC_BIT' in copy_buffer
    assert 'if (!regions[i].size)' in copy_buffer
    assert 'if (count && !regions)' in copy_buffer
    assert 'if (!info || (info->regionCount && !info->pRegions))' in copy_buffer2
    copy_image = extract(image_src, 'rd_CmdCopyImage')
    copy_image2 = extract(image_src, 'rd_CmdCopyImage2')
    buffer_image = extract(image_src, 'rd_record_buffer_image')
    buffer_image2 = extract(image_src, 'rd_CmdCopyBufferToImage2')
    image_buffer2 = extract(image_src, 'rd_CmdCopyImageToBuffer2')
    assert 'if (!rd_image_command_valid(command, !count || regions))' in copy_image
    assert 'if (!info || (info->regionCount && !info->pRegions))' in copy_image2
    assert 'if (!rd_image_command_valid(command, !count || regions))' in buffer_image
    assert 'if (!info || (info->regionCount && !info->pRegions))' in buffer_image2
    assert 'if (!info || (info->regionCount && !info->pRegions))' in image_buffer2
    clear_color = extract(image_src, 'rd_CmdClearColorImage')
    assert 'color && (!count || ranges)' in clear_color
    assert clear_color.index('color &&') < clear_color.index('util_format_pack_rgba')
    blit_image2 = extract(graphics, 'rd_CmdBlitImage2')
    resolve_image2 = extract(graphics, 'rd_CmdResolveImage2')
    for image_info2 in (blit_image2, resolve_image2):
        assert image_info2.index('if (!info)') < image_info2.index('info->srcImage')
        assert '(info->regionCount && !info->pRegions)' in image_info2
    assert 'rd_buffer_image_offset_aligned(format, region->bufferOffset)' in buffer_image
    assert transfer.count('dst->vk.usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT') >= 2
    assert 'rd_transfer_range(command, dst, offset, size) || !size' in extract(transfer, 'rd_CmdFillBuffer')
    vk_runtime = driver.parent.parent / 'vulkan' / 'runtime'
    sync_header = (vk_runtime / 'vk_sync.h').read_text()
    sync_mock = (tests / 'radish_sync_type_test.c').read_text()
    for feature in ('BINARY', 'TIMELINE', 'GPU_WAIT', 'CPU_WAIT', 'CPU_RESET',
                    'CPU_SIGNAL', 'WAIT_PENDING'):
        pattern = r'VK_SYNC_FEATURE_' + feature + r'\s*=\s*\(?1\s*<<\s*(\d+)\)?'
        real_bit = re.search(pattern, sync_header)
        mock_bit = re.search(pattern, sync_mock)
        assert real_bit and mock_bit and real_bit.group(1) == mock_bit.group(1), feature
    direct = extract(graphics, 'rd_execute_render_direct')
    assert re.search(r'result\s*=\s*queries\s*\?\s*rd_finish_submit\(', direct)
    assert direct.index('result = queries ?') < direct.index('if (result == VK_SUCCESS && queries)')
    assert 'q.zero |= i != 0;' in graphics
    assert '.pipelineStatisticsQuery = false' in instance
    assert '#ifdef VK_USE_PLATFORM_XCB_KHR' in instance
    assert '.GOOGLE_display_timing = true,' in instance
    assert '.KHR_calibrated_timestamps = true,' in instance
    assert 'vk_device_dispatch_table_from_entrypoints(&dispatch, &vk_common_device_entrypoints, false)' in device_src
    assert 'device->vk.get_timestamp = rd_device_get_timestamp;' in device_src
    assert 'vk_physical_device_dispatch_table_from_entrypoints(&dispatch,' in instance
    assert '&vk_common_physical_device_entrypoints, false)' in instance
    assert '.KHR_xcb_surface = true,' in instance
    for extension in ('KHR_surface_maintenance1', 'EXT_surface_maintenance1',
                      'KHR_swapchain_maintenance1', 'EXT_swapchain_maintenance1'):
        assert '.' + extension + ' = true,' in instance
    for feature, extension in (('swapchainMaintenance1', 'KHR_swapchain_maintenance1'),
                               ('presentId', 'KHR_present_id'), ('presentWait', 'KHR_present_wait')):
        assert '.' + feature + ' = extensions.' + extension in instance
    assert 'rd_device_extensions_for_wsi(&extensions, rd_graphics_enabled(), timeline);' in instance
    assert '.KHR_draw_indirect_count = true' in instance
    assert '.KHR_create_renderpass2 = true' in instance
    assert '.KHR_dynamic_rendering = true' in instance
    assert '.KHR_separate_depth_stencil_layouts = true' in instance
    assert '.KHR_shader_float_controls = true' in instance
    assert '.shaderDenormFlushToZeroFloat32 = true' in instance
    assert '.shaderRoundingModeRTEFloat32 = true' in instance
    assert '.separateDepthStencilLayouts = true' in instance
    assert '.EXT_extended_dynamic_state = true' in instance
    assert '.extendedDynamicState = rd_graphics_enabled()' in instance
    assert '.EXT_extended_dynamic_state2 = true' in instance
    assert '.extendedDynamicState2 = rd_graphics_enabled()' in instance
    assert '.extendedDynamicState2LogicOp = false' in instance
    assert '.extendedDynamicState2PatchControlPoints = false' in instance
    assert '.dynamicRendering = rd_graphics_enabled()' in instance
    assert 'rd_CmdBeginRendering' in graphics
    assert 'rd_CmdEndRendering' in graphics
    assert '.drawIndirectCount = rd_graphics_enabled()' in instance
    assert '.KHR_maintenance4 = true' in instance
    assert '.KHR_maintenance6 = true' in instance
    assert '.maintenance6 = true' in instance
    assert 'rd_CmdBindDescriptorSets2' in command
    assert 'rd_CmdPushConstants2' in command
    assert 'rd_CmdPushDescriptorSet2' in descriptor
    assert 'rd_CmdPushDescriptorSetWithTemplate2' in descriptor
    assert 'stages == VK_SHADER_STAGE_ALL' in private
    assert 'rd_bind_points_from_shader_stages(info->stageFlags)' in command
    assert 'rd_bind_points_from_shader_stages(info->stageFlags)' in descriptor
    assert '.maintenance4 = true' in instance
    assert '.maxBufferSize = UINT32_MAX - 4095ull' in instance
    assert '.EXT_pipeline_creation_cache_control = true' in instance
    assert '.EXT_pipeline_creation_feedback = true' in instance
    assert '.pipelineCreationCacheControl = true' in instance
    assert '.EXT_shader_module_identifier = true' in instance
    assert '.shaderModuleIdentifier = true' in instance
    assert '.shaderModuleIdentifierAlgorithmUUID = "MESA-BLAKE3"' in instance
    assert 'rd_GetDeviceBufferMemoryRequirements' in memory_src
    assert 'rd_CreateBuffer(handle, info->pCreateInfo, NULL, &buffer)' in memory_src
    assert 'rd_GetDeviceImageMemoryRequirements' in image_src
    assert 'rd_CreateImage(handle, info->pCreateInfo, NULL, &image)' in image_src
    assert 'rd_GetDeviceImageSparseMemoryRequirements' in image_src
    assert '.EXT_private_data = true' in instance
    assert '.privateData = true' in instance
    assert '.EXT_memory_priority = true' in instance and '.memoryPriority = true' in instance
    physical_init = extract(instance, 'rd_try_create_physical')
    assert physical_init.index('rd_sync_type_usable(&physical->sync_type)') < physical_init.index('vk_physical_device_init(')
    assert 'return VK_ERROR_INCOMPATIBLE_DRIVER;' in physical_init
    assert 'extensions.KHR_timeline_semaphore = timeline;' in instance
    for extension in ('EXT_present_mode_fifo_latest_ready', 'KHR_present_mode_fifo_latest_ready',
                      'EXT_present_timing', 'KHR_present_id2', 'KHR_present_wait2'):
        assert '.' + extension + ' = true' not in instance
    assert 'util_dynarray_append(' not in graphics
    assert re.search(r'if \(draw->rasterizer_discard\)\s*\n\s*nr = 0;', graphics)
    execute_event = extract(event, 'rd_execute_event')
    assert 'os_time_get_nano' not in execute_event
    assert 'vk_device_set_lost' not in execute_event
    event_wait = extract(event, 'rd_CmdWaitEvents2')
    assert event_wait.index('if (count && (!events || !infos))') < event_wait.index('if (command->render_continue)')
    assert 'rd_dependency_info_valid(&infos[i])' in event_wait
    assert 'if (command->render_continue)' in event_wait
    assert 'recorded[render_index + i] = wait;' in event_wait
    assert event_wait.index('rd_CmdPipelineBarrier2(') < event_wait.index('recorded[render_index + i] = wait;')
    assert 'barrier->render_pass_barrier = command->vk.runtime_rp_barrier;' in event_wait
    push_command = extract(command, 'rd_CmdPushConstants')
    assert 'stages != VK_SHADER_STAGE_ALL && (stages & ~core)' in push_command
    assert 'VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT' in push_command
    assert 'memset(primary->gfx_push, 0, sizeof(primary->gfx_push));' in extract(
        command, 'rd_CmdExecuteCommands')
    begin_command = extract(command.replace('VKAPI_ATTR VkResult VKAPI_CALL', 'VkResult'),
                            'rd_BeginCommandBuffer')
    assert '\n   rd_command_reset(&command->vk, 0);' not in begin_command
    assert begin_command.index('if (!info)') < begin_command.index('info->pNext')
    assert 'vk_command_buffer_begin(&command->vk, info);' in begin_command
    execute_commands = extract(command, 'rd_CmdExecuteCommands')
    assert execute_commands.index('if (count && !handles)') < execute_commands.index('handles[i]')
    assert 'secondary->vk.level != VK_COMMAND_BUFFER_LEVEL_SECONDARY' in execute_commands
    assert '#define RD_MAX_WORKGROUP_DEPTH 64' in subgroup
    assert 'i == 2 && size[i] > RD_MAX_WORKGROUP_DEPTH' in subgroup
    assert 'RD_MAX_WORKGROUP_DEPTH}' in instance
    compile_compute = extract(pipeline, 'rd_compile_pipeline')
    clone = compile_compute.index('pipeline->sampling_nir = nir_shader_clone')
    guard = compile_compute.index('if (!pipeline->sampling_nir)')
    assert clone < guard < compile_compute.index('rd_build_nir_pipeline')
    assert 'ralloc_free(nir);' in compile_compute[guard:compile_compute.index('rd_build_nir_pipeline')]
    assert compile_compute.index('!rd_subgroup_workgroup_valid(') < compile_compute.index('local_count *=')
    assert 'v->image_mapping.tex_base > 32 ||' in pipeline
    assert 'v->image_mapping.num_tex > 32 - v->image_mapping.tex_base' in pipeline
    assert 'v->image_mapping.tex_base + v->image_mapping.num_tex' not in pipeline
    assert 'pipeline->buffer_count > 32 ||' in pipeline
    assert 'pipeline->resource_usage.image_count > 32 - pipeline->buffer_count' in pipeline
    assert 'pipeline->buffer_count + pipeline->resource_usage.image_count' not in pipeline
    register = driver.parent / 'registers/adreno/a5xx.xml'
    assert re.search(r'<reg32 offset="0xe750" name="TPL1_FS_TEX_COUNT" type="uint"\s*/>',
                     register.read_text())
    assert '#include "a5xx.xml.h"' in (driver.parent / 'common/fd5_hw.h').read_text()
    create_graphics = extract(graphics.replace('VKAPI_ATTR VkResult VKAPI_CALL', 'VkResult'),
                              'rd_CreateGraphicsPipelines')
    assert 'failure == VK_SUCCESS || result == VK_ERROR_OUT_OF_HOST_MEMORY' in create_graphics
    gfx_compile = extract(graphics, 'rd_gfx_compile')
    assert 'if (!ir3) {\n      ralloc_free(nir);' in gfx_compile
    assert 'resource_usage.image_writes' in gfx_compile
    assert 'resource_usage.image_unsupported_vertex' in gfx_compile
    sampling_compile = extract(pipeline, 'rd_sampling_compile')
    assert sampling_compile.index('nir_shader_clone') < sampling_compile.index('if (!nir)') < \
        sampling_compile.index('rd_nir_lower_array_fetch')
    assert 'return VK_ERROR_OUT_OF_HOST_MEMORY;' in sampling_compile
    assert '(resources->used_descriptors | resources->resource_usage.descriptors)' in \
        extract(graphics, 'rd_submit_classify_render')
    assert '#define RD_MAX_STORAGE_BUFFER_RANGE (128u * 1024u * 1024u)' in private
    assert '#define RD_MAX_UNIFORM_BUFFER_RANGE 16384u' in private
    assert '#define RD_MIN_MEMORY_MAP_ALIGNMENT 64u' in private
    assert '.minMemoryMapAlignment = RD_MIN_MEMORY_MAP_ALIGNMENT' in instance
    memory_source = (driver / 'rd_memory.c').read_text().replace(
        'VKAPI_ATTR VkResult VKAPI_CALL', 'VkResult')
    assert 'info->offset & (RD_MIN_MEMORY_MAP_ALIGNMENT - 1)' not in extract(memory_source, 'rd_MapMemory2')
    for name in ('rd_FlushMappedMemoryRanges', 'rd_InvalidateMappedMemoryRanges'):
        body = extract(memory_source, name)
        assert body.index('if (count && !ranges)') < body.index('for (uint32_t i = 0; i < count; i++)')
        assert body.index('rd_mapped_range_size') < body.index('if (!memory->cached)')
    map_test = (tests / 'radish_map_memory2_test.c').read_text()
    assert 'memory.cached = false;' in map_test
    assert 'flush_count == flushes && invalidate_count == invalidations' in map_test
    assert '.maxStorageBufferRange = RD_MAX_STORAGE_BUFFER_RANGE' in instance
    assert '.maxUniformBufferRange = RD_MAX_UNIFORM_BUFFER_RANGE' in instance
    assert 'descriptor->range <= limit' in extract(resources, 'rd_descriptor_ready')
    assert 'if (sb == SB4_VS_TEX)' in extract(resources, 'rd_emit_stage_textures')
    assert 'descriptor->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER &&' in extract(
        resources, 'rd_descriptor_ready')
    assert '(!info->memoryBarrierCount || info->pMemoryBarriers)' in dependency
    assert '(!info->bufferMemoryBarrierCount || info->pBufferMemoryBarriers)' in dependency
    assert '(!info->imageMemoryBarrierCount || info->pImageMemoryBarriers)' in dependency
    barrier = extract(command, 'rd_CmdPipelineBarrier2')
    assert barrier.index('if (!rd_dependency_info_valid(info))') < barrier.index('rd_render_barrier(command);')
    assert 'rd_render_barrier(command);' in barrier
    assert barrier.index('if (!rd_dependency_has_effect(info))') < barrier.index('rd_render_barrier(command);')
    # UBO standard layout is byte-addressed and experimental, not an API bump.
    assert 'debug_get_bool_option("RADISH_UNIFORM_BUFFER_STANDARD_LAYOUT", false)' in instance
    assert 'debug_get_bool_option("RADISH_SCALAR_BLOCK_LAYOUT", false)' in instance
    assert '.scalarBlockLayout = extensions.EXT_scalar_block_layout' in instance
    assert '.uniformBufferStandardLayout = extensions.KHR_uniform_buffer_standard_layout' in instance
    assert '.apiVersion = VK_API_VERSION_1_1' in instance
    assert 'return rd_nir_lower_ubo_load(b, intr, NULL);' in extract(pipeline, 'rd_lower_intrinsic')
    assert 'rd_lower_stage_buffers(nir, shader->res)' in graphics
    assert 'nir_var_mem_ssbo | nir_var_mem_ubo' in graphics
    ubo_lower = (driver / 'rd_nir_ubo.c').read_text()
    for preserved in ('intr->src[0].ssa, intr->src[1].ssa',
                      '.align_mul = nir_intrinsic_align_mul(intr)',
                      '.align_offset = nir_intrinsic_align_offset(intr)',
                      '.access = nir_intrinsic_access(intr)'):
        assert preserved in ubo_lower
    # HW visibility is only consumed after a completed, checked binning pass.
    assert 'gfx->vs.v->constlen / 4' in extract(graphics, 'rd_gfx_program')
    assert 'rd_gfx_consts(ring, device, &gfx->vs, SB4_VS_SHADER,' in graphics
    assert 'binning ? gfx->vs_binning.v : gfx->vs.v' in extract(graphics, 'rd_gfx_draw')
    assert '&v->image_mapping' in extract(resources, 'rd_stage_resources_ready')
    assert 'result == VK_SUCCESS && debug_get_option_gmem_hw_binning()' in graphics
    device_source = (driver / 'rd_device.c').read_text()
    assert 'rd_init_vsc(device);' not in extract(device_source, 'rd_CreateDevice')
    lazy_vsc = extract(device_source, 'rd_init_vsc')
    assert 'return true;' in lazy_vsc and 'return false;' in lazy_vsc
    assert 'device->vsc_pipe_bo[i] = NULL;' in lazy_vsc
    probe = extract(graphics, 'rd_gmem_run_binning')
    assert probe.index('rd_queue_drain_pending(') < probe.index('FD_BO_PREP_WRITE')
    assert probe.index('rd_finish_submit(') < probe.index('FD_BO_PREP_READ')
    assert probe.index('FD_BO_PREP_READ') < probe.index('rd_gmem_vsc_counts_valid(')
    assert 'counts[i] = UINT32_MAX' in probe
    assert 'DEBUG_GET_ONCE_BOOL_OPTION(gmem_hw_binning_debug, "RADISH_GMEM_HW_BINNING_DEBUG", false)' in graphics
    report = extract(graphics, 'rd_gmem_hw_binning_report')
    assert report.index('if (!debug_get_option_gmem_hw_binning_debug())') < report.index('fprintf(')
    for forbidden in ('fd_bo_', 'rd_queue_drain', 'rd_finish_submit', 'OUT_RELOC', 'iova'):
        assert forbidden not in report
    assert probe.index('FD_BO_PREP_READ') < probe.index('memcpy(diag->counts')
    assert 'if (debug_get_option_gmem_hw_binning_debug())' in probe
    assert 'rd_gmem_vsc_count_masks(diag->active' in probe
    assert 'overflow_missing_write' in probe and 'missing_write' in probe
    assert 'segs[i].draw' in probe and 'true, UINT32_MAX, true' in probe
    # Degenerate draws must be omitted identically from both GPU streams.
    empty_skip = 'segs[i].maxx <= segs[i].minx || segs[i].maxy <= segs[i].miny'
    assert probe.count(empty_skip) == 1
    consumer_start = graphics.index('program_cache = (struct rd_gfx_program_cache) {')
    assert '.use_visibility = debug_get_option_gmem_hw_binning_consume()' in graphics
    consumer_end = graphics.index('fd_ringbuffer_del(draw_ring);\n         draw_ring = consumer;', consumer_start)
    assert graphics[consumer_start:consumer_end].count(empty_skip) == 1
    assert 'CP_DRAW_INDX_OFFSET_0_VIS_CULL(USE_VISIBILITY)' in extract(graphics, 'rd_gfx_draw_auto')
    assert 'CP_DRAW_INDX_OFFSET_0_VIS_CULL(USE_VISIBILITY)' in extract(graphics, 'rd_gfx_draw')
    tile = extract(graphics, 'rd_gmem_emit_tile')
    assert 'OUT_RING(ring, 0);' in tile and 'OUT_RING(ring, 0x1);' in tile
    assert 'cull = false;\n      viewport_reuse = false;' in graphics
    assert 'bool damage_tiles = !hw_binning &&' in graphics
    draw_preflight = extract(graphics, 'rd_gfx_draw')
    assert draw_preflight.index('rd_stage_resources_ready(') < draw_preflight.index('OUT_PKT4(')
    assert 'vk_device_set_lost(' in draw_preflight
    resource_cache = extract(graphics, 'rd_gfx_resources_unchanged')
    assert 'cache->resource_pipeline == gfx' in resource_cache
    assert 'cache->vs_descriptors == draw->descriptors[0]' in resource_cache
    assert 'cache->fs_descriptors == draw->descriptors[1]' in resource_cache
    assert 'gmem_input_slot == UINT32_MAX' in resource_cache
    draw_resources = extract(graphics, 'rd_gfx_draw')
    assert draw_resources.index('rd_gfx_resources_unchanged(') < draw_resources.index('rd_emit_stage_textures(')
    assert 'copy->barrier |= render->trailing_barrier || input;' in graphics
    direct_dispatch = extract(command, 'rd_CmdDispatch')
    base_dispatch = extract(command, 'rd_CmdDispatchBase')
    assert direct_dispatch.index('rd_dispatch_grid_valid') < direct_dispatch.index('if (!x || !y || !z)')
    assert 'rd_dispatch_grid_valid' in base_dispatch
    compute_constants = extract(queue, 'rd_emit_constants')
    graphics_constants = extract(graphics, 'rd_gfx_consts')
    assert 'MIN2(v->imm_state.count,' in compute_constants
    assert 'MIN2(v->imm_state.count, constlen - base)' in graphics_constants
    assert 'MIN2(align(v->imm_state.count, 4)' not in compute_constants
    assert 'MIN2(align(v->imm_state.count, 4)' not in graphics_constants
    # The packet helpers zero-pad to vec4. Passing the aligned input count
    # would read up to three dwords beyond a three-dword deserialized array.
    immediate_count = 3
    assert (immediate_count + 3) // 4 * 4 == 4
    assert min(immediate_count, 4) == immediate_count
    robust_source = (driver / 'rd_nir_robust.c').read_text()
    for name in ('rd_robust_load', 'rd_robust_store', 'rd_robust_atomic'):
        body = extract(robust_source, name)
        assert 'nir_intrinsic_offset_shift(intr)' in body
        assert body.index('nir_intrinsic_offset_shift(intr)') < body.index('state->failed = true')
    # A raw offset of four passes a 16-byte, four-byte access check, but an
    # offset_shift of three addresses byte 32. Never validate the wrong units.
    def byte_range_valid(offset, size, component, byte_count):
        part = (offset + component) & 0xffffffff
        return size >= byte_count and part <= size - byte_count and \
            (not component or offset <= 0xffffffff - component)
    assert byte_range_valid(4, 16, 0, 4)
    assert not byte_range_valid(4 << 3, 16, 0, 4)
    transfer_valid = extract(queue, 'rd_transfer_valid')
    assert '!transfer->dst || !(transfer->dst->vk.usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT)' in transfer_valid
    assert 'transfer->src && (transfer->src->vk.usage & VK_BUFFER_USAGE_TRANSFER_SRC_BIT)' in transfer_valid
    transfer_test = (tests / 'radish_transfer_record_test.c').read_text()
    assert 'dst.vk.size = dst_memory.vk.size = 65537;' in transfer_test
    assert 'fill.size = 65536;' in transfer_test
    assert 'dst.vk.size = dst_memory.vk.size = 64;' in transfer_test
    for expression in ('dst.offset = 32;', 'dst.offset = 64;',
                       'src.offset = 32;', 'src.offset = 64;'):
        assert expression in transfer_test
    batch = extract(queue, 'rd_render_batch_count')
    assert 'command->type != RD_CMD_RENDER' in batch
    assert 'recorded->type >= RD_CMD_EVENT_SET && recorded->type <= RD_CMD_EVENT_WAIT' in queue
    assert queue.index('if (!can_defer) {', queue.index('for (uint32_t i = 0; i < submit->command_buffer_count')) < queue.index('result = rd_execute_event(')
    assert 'rd_query_range(pool, query, rd_query_view_count(command))' in \
        query[query.index('rd_CmdEndQuery('):][:400]
    query_copy = extract(query, 'rd_CmdCopyQueryPoolResults')
    query_execute = extract(query, 'rd_execute_query')
    assert 'rd_query_copy_cache(true, data + 8, 16, false)' in \
        (tests / 'radish_correctness_unit_test.c').read_text()
    assert query_execute.index('rd_query_results(') < \
        query_execute.index('rd_query_copy_cache(dst->memory->cached, result_data, bytes, true)')
    assert '(flags & VK_QUERY_RESULT_WAIT_BIT)' not in query_copy
    assert '(command->flags & VK_QUERY_RESULT_WAIT_BIT)' not in query_execute
    assert 'recorded->flags = flags;' in query_copy
    assert 'command->stride, command->flags' in query_execute
    assert 'if (flags & VK_QUERY_RESULT_WAIT_BIT)' in extract(query, 'rd_query_results')
    multi_indexed = extract(graphics, 'rd_CmdDrawMultiIndexedEXT')
    assert multi_indexed.index('if (!info->indexCount)') < \
        multi_indexed.index('if (!command->index_buffer)') < \
        multi_indexed.index('rd_record_multi_draw(')
    record_indirect = extract(graphics, 'rd_record_indirect')
    assert 'indexed && count && !command->index_buffer' in record_indirect
    assert 'count_buffer->vk.usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT' in record_indirect
    assert 'count_offset & 3' in record_indirect
    assert 'draw->indirect_count = count_buffer' in record_indirect
    draw_indirect = extract(graphics, 'rd_resolve_draw_indirect')
    assert '!rd_indirect_count_includes_draw(draw->indirect_draw_index, draw_count)' in draw_indirect
    assert 'draw->indirect_count_offset' in draw_indirect
    assert 'draw->indirect_count ||' in extract(graphics, 'rd_native_draw_supported')
    assert 'rd_CmdDrawIndirectCount' in graphics
    assert 'rd_CmdDrawIndexedIndirectCount' in graphics
    draw_counts = extract(graphics, 'rd_draw_counts')
    dispatch_indirect = extract(queue, 'rd_resolve_indirect')
    assert draw_indirect.index('util_flush_inval_range((void *)map, size)') < draw_indirect.index('memcpy(&c, map, sizeof(c))')
    assert draw_counts.index('util_flush_inval_range((void *)indices, bytes)') < draw_counts.index('rd_restart_counts(')
    assert dispatch_indirect.index('util_flush_inval_range((void *)indirect, sizeof(VkDispatchIndirectCommand))') < dispatch_indirect.index('memcpy(&args, indirect, sizeof(args))')
    cpu_transfer = extract(queue, 'rd_execute_transfer')
    assert cpu_transfer.index('util_flush_inval_range((void *)src_data, transfer->size)') < cpu_transfer.index('memmove(dst_data, src_data, transfer->size)')
    assert 'util_flush_inval_range(dst_data, transfer->size)' not in cpu_transfer
    assert cpu_transfer.index('memmove(dst_data, src_data, transfer->size)') < cpu_transfer.index('util_flush_range(dst_data, transfer->size)')
    assert '!rd_image_required_vertex_buffer(attribute->format)' in extract(graphics, 'rd_vertex_input_valid')
    assert 'rd_vertex_input_valid(info->pVertexInputState)' in graphics
    assert 'first > RD_MAX_VERTEX_BINDINGS || count > RD_MAX_VERTEX_BINDINGS - first' in graphics
    for name, value, prop in (
            ('RD_MAX_VERTEX_ATTRIBUTES', 16, 'maxVertexInputAttributes'),
            ('RD_MAX_VERTEX_BINDINGS', 16, 'maxVertexInputBindings'),
            ('RD_MAX_VERTEX_BINDING_STRIDE', 2048, 'maxVertexInputBindingStride'),
            ('RD_MAX_VERTEX_ATTRIBUTE_OFFSET', 2047, 'maxVertexInputAttributeOffset')):
        assert private.count(f'#define {name} {value}') == 1
        assert f'.{prop} = {name}' in instance
        assert f'#define {name}' not in graphics
    for field in ('vertex_buffers', 'vertex_offsets', 'vertex_sizes'):
        assert private.count(field + '[RD_MAX_VERTEX_BINDINGS]') == 2
        assert field + '[32]' not in private
    assert descriptor.count('rd_descriptor_span_valid(') >= 4
    update_sets = extract(descriptor, 'rd_UpdateDescriptorSets')
    assert update_sets.index('if ((write_count && !writes) || (copy_count && !copies))') < \
        update_sets.index('for (uint32_t i = 0; i < write_count; i++)')
    layout_supported = extract(descriptor, 'rd_descriptor_layout_supported')
    assert layout_supported.index('if (!info ||') < layout_supported.index('info->flags')
    create_layout = extract(descriptor.replace('VKAPI_ATTR VkResult VKAPI_CALL', 'VkResult'),
                             'rd_CreateDescriptorSetLayout')
    assert create_layout.index('if (!out)') < create_layout.index('*out = VK_NULL_HANDLE')
    assert create_layout.index('if (!info)') < create_layout.index('rd_descriptor_layout_supported(info,')
    diag_tail = queue[queue.rindex('if (device->trace) {'):]
    assert 'const struct rd_command *executed = recorded;' in queue
    assert '.type = executed->type' in diag_tail
    assert 'info.bytes = executed->transfer.size;' in diag_tail
    assert '(unsigned)recorded->type' not in diag_tail
    diag_report = extract(queue, 'rd_submit_diag_report')
    assert 'RADISH_SUBMIT_DIAG id=' in diag_report and 'seq=' in diag_report
    assert 'RADISH_SUBMIT_DIAG_EVERY' in queue
    for field in ('seq_before', 'cmd_wall_ns', 'cmd_host_ns', 'submit_ready_ns',
                  'wait_export_ns', 'completion_wait_ns', 'oldest_wait_ns',
                  'wait_export_result', 'out_fence_export_failures'):
        assert field + '=' in diag_report, field
    assert 'vk_id=' in queue
    assert 'RADISH_PENDING_BLOCKING_WAIT' in device_src
    assert '!!transfer->src_buffer == !!transfer->dst_buffer' in image_src
    assert 'assert(!!transfer->src_buffer != !!transfer->src_image)' in image_src
    assert '(rd_image_required_blit_src(format) ? VK_FORMAT_FEATURE_BLIT_SRC_BIT : 0)' in image_src
    execute_dispatch = extract(queue, 'rd_execute_dispatch')
    tail_submit = execute_dispatch[execute_dispatch.rindex('\n   if (submit) {'):]
    assert tail_submit.index('rd_gpu_elapsed_emit(ring, sample->bo, 16);') < \
        tail_submit.index('rd_finish_dispatch_submit(')
    assert 'OUT_WFI5(ring);' in tail_submit
    assert 'compute_deferred' not in queue
    assert 'rd_compute_can_defer(async, deferred,' in queue
    assert 'device->publish_signal_fence' in queue
    assert 'RADISH_RENDER_BATCH' in queue
    assert 'RADISH_RENDER_BATCH_DEBUG' in queue
    assert 'rd_render_batch_count' in queue
    assert 'rd_render_batch_supported' in graphics
    assert 'rd_execute_render_batch' in graphics
    with validation_directory(args.source_only) as directory:
        (directory / 'trace_defs_under_test.h').write_text(
            (driver / 'rd_trace.h').read_text().replace('#include "util/u_dynarray.h"\n', ''))
        names = ('rd_render_append_query', 'rd_render_append_meta_draw', 'rd_primitive_count',
                 'rd_restart_counts', 'rd_vertex_binding_offset', 'rd_vertex_fetch_size', 'rd_render_query_op',
                 'rd_render_needs_query_accounting', 'rd_account_draw')
        (directory / 'graphics_under_test.h').write_text(''.join(extract(graphics, name) for name in names))
        (directory / 'gmem_subpass_roles_under_test.h').write_text(
            private[private.index('enum rd_gmem_subpass_role {'):private.index('/* One dynamic-rendering')])
        (directory / 'gmem_subpass_under_test.h').write_text(
            extract(graphics, 'rd_local_read_format_pair_valid') +
            extract(graphics, 'rd_gmem_tag_subpass') + extract(queue, 'rd_gmem_next_subpass'))
        names = ('rd_trace_accumulate', 'rd_trace_submit_begin', 'rd_trace_submit_end',
                 'rd_trace_needs_resolve', 'rd_trace_command_begin', 'rd_trace_command_end',
                 'rd_trace_resolve')
        (directory / 'trace_under_test.h').write_text(''.join(extract(trace, name) for name in names))
        correctness_test = (tests / 'radish_correctness_unit_test.c').read_text()
        assert '.slot_first = RD_TRACE_SLOTS - 1, .slot_count = 4' in correctness_test
        assert 'wrapped.gpu_last == 170 && wrapped.invalid == 2' in correctness_test
        assert 'later.gpu_ticks == 50 && later.gpu_first == 999' in correctness_test
        color = resources[resources.index('struct rd_border_color {'):resources.index('\n_Static_assert')]
        (directory / 'border_under_test.h').write_text(color + extract(resources, 'rd_init_border_colors'))
        (directory / 'texture_pitch_under_test.h').write_text(
            extract((driver / 'rd_image.h').read_text(), 'rd_texture_array_pitch_fits') +
            extract(resources, 'rd_resource_texture_pitch'))
        (directory / 'cache_under_test.h').write_text(extract(cache, 'resource_metadata_valid', True) +
                                                    extract(cache, 'variant_resources_valid', True))
        variant_validation = extract(cache, 'variant_resources_valid', True)
        assert 'variant->num_ssbos != saved->buffer_count' in variant_validation
        assert 'compmask & ~0xfu' in variant_validation
        assert 'variant->inputs[i].inloc > 123 - last || ++linked > 30' in variant_validation
        assert 'variant->info.max_reg < -1 || variant->info.max_reg > 62' in variant_validation
        assert 'variant->info.max_half_reg < -1 || variant->info.max_half_reg > 62' in variant_validation
        assert 'variant->instrlen > variant->info.size / (16 * 8)' in variant_validation
        assert 'variant->shared_size > RD_MAX_SHARED_SIZE' in variant_validation
        cache_test = (tests / 'radish_cache_metadata_test.cpp').read_text()
        assert 'variant.shared_size = RD_MAX_SHARED_SIZE;' in cache_test
        assert 'variant.shared_size++;' in cache_test
        assert 'variant.info.size = 128;' in cache_test
        assert 'variant.instrlen = 2;' in cache_test
        assert 'variant.info.max_reg = variant.info.max_half_reg = 62;' in cache_test
        assert 'variant.info.max_reg = variant.info.max_half_reg = -1;' in cache_test
        assert 'variant.inputs_count = 31;' in cache_test
        assert 'variant.inputs_count = 30;' in cache_test
        assert 'inputs[44], outputs[34]' in cache_test
        assert 'variant.inputs_count = 45;' in cache_test
        assert 'variant.outputs_count = 35;' in cache_test
        assert 'uint32_t num_enabled, range[32]' in cache_test
        assert 'state.ubo_state.num_enabled = 32;' in cache_test
        assert 'state.ubo_state.num_enabled = 33;' in cache_test
        assert 'variant.inputs[0].compmask = 0x11;' in cache_test
        assert 'variant.num_ssbos = good.buffer_count = 32;' in cache_test
        assert 'variant.image_mapping.num_tex = 33;' in cache_test
        assert 'variant.num_ssbos = 2;' in cache_test
        assert 'state.image_dims.off[0] = 122;' in cache_test
        assert 'state.image_dims.off[0] = 123;' in cache_test
        assert 'state.ssbo_size_offset[0] = 127;' in cache_test
        (directory / 'subword_under_test.h').write_text(
            extract((driver / 'rd_nir_robust.c').read_text(), 'rd_subword_storage_access'))
        (directory / 'format_features_under_test.h').write_text(
            extract((driver / 'rd_image.c').read_text(), 'rd_image_required_blit_src') +
            extract((driver / 'rd_image.c').read_text(), 'rd_image_color_attachment_supported') +
            extract((driver / 'rd_image.c').read_text(), 'rd_image_color_blend_supported') +
            extract((driver / 'rd_image.c').read_text(), 'rd_image_required_blit_dst') +
            extract((driver / 'rd_image.c').read_text(), 'rd_image_required_vertex_buffer'))
        (directory / 'device_extensions_under_test.h').write_text(
            extract(instance, 'rd_device_extensions_for_mode'))
        (directory / 'wsi_extensions_under_test.h').write_text(
            extract(instance, 'rd_device_extensions_for_mode') +
            extract(instance, 'rd_device_extensions_for_wsi'))
        (directory / 'sampler_info_under_test.h').write_text(
            extract(image_src, 'rd_sampler_pnext_supported'))
        (directory / 'sampler_create_under_test.h').write_text(
            extract(image_src, 'rd_sampler_pnext_supported') +
            extract(image_src, 'rd_sampler_normalize_ignored') +
            extract(image_src.replace('VKAPI_ATTR VkResult VKAPI_CALL', 'VkResult'), 'rd_CreateSampler'))
        create_sampler = extract(image_src.replace('VKAPI_ATTR VkResult VKAPI_CALL', 'VkResult'),
                                 'rd_CreateSampler')
        assert create_sampler.index('rd_sampler_pnext_supported') < \
            create_sampler.index('vk_find_struct_const')
        create_conversion = extract(
            image_src.replace('VKAPI_ATTR VkResult VKAPI_CALL', 'VkResult'),
            'rd_CreateSamplerYcbcrConversion')
        assert 'device->vk.enabled_features.samplerYcbcrConversion' in create_conversion
        assert create_conversion.index('enabled_features.samplerYcbcrConversion') < \
            create_conversion.index('rd_ycbcr_format_supported')
        (directory / 'mapped_range_under_test.h').write_text(
            extract((driver / 'rd_memory.c').read_text(), 'rd_mapped_range_size'))
        allocate_memory = extract(
            (driver / 'rd_memory.c').read_text().replace('VKAPI_ATTR VkResult VKAPI_CALL', 'VkResult'),
            'rd_AllocateMemory')
        (directory / 'allocate_memory_under_test.h').write_text(allocate_memory)
        assert allocate_memory.index('if (!map)') < allocate_memory.index('util_flush_range')
        allocate_test = (tests / 'radish_allocate_memory_test.c').read_text()
        assert 'map_fails = true;' in allocate_test
        assert 'destroy_calls == 1 && bo_delete_calls == 1' in allocate_test
        assert '!flush_calls && !gem_close_calls' in allocate_test
        assert '#define vk_find_struct_const(pnext, type) test_find_struct(pnext, TEST_##type)' in allocate_test
        assert 'import_fails = true;' in allocate_test
        assert 'bo_size = 32;' in allocate_test
        assert 'close_fd == -1 && !bo_delete_calls' in allocate_test
        assert 'close_fd == 43 && bo.bo_reuse == NO_CACHE' in allocate_test
        (directory / 'image_pitch_under_test.h').write_text(
            extract((driver / 'rd_image.c').read_text(), 'rd_image_sampled_pitch_supported'))
        image_h = (vk_runtime / 'vk_image.h').read_text()
        vk_util = vk_runtime.parent / 'util'
        format_h = (vk_util / 'vk_format.h').read_text()
        format_c = (vk_util / 'vk_format.c').read_text()
        util_h = (vk_util / 'vk_util.h').read_text()
        enum_helpers = util_h.index('#define VK_EXT_OFFSET')
        (directory / 'ycbcr_formats_under_test.h').write_text(
            util_h[enum_helpers:util_h.index('\n\n', enum_helpers)] + '\n' +
            format_h[format_h.index('struct vk_format_ycbcr_plane {'):
                     format_h.index('const struct vk_format_ycbcr_info *vk_format_get_ycbcr_info')] + '\n' +
            format_c[format_c.index('#define fmt_unsupported'):
                     format_c.index('const struct vk_format_ycbcr_info *\nvk_format_get_ycbcr_info')] +
            ''.join(extract(format_c, name) for name in ('vk_format_get_ycbcr_info', 'vk_format_aspects')) +
            extract(format_h, 'vk_format_get_plane_count') + extract(format_c, 'vk_format_get_plane_format') +
            extract(image_h, 'vk_image_mip_level_extent') + ''.join(
                extract(image_src, name) for name in ('rd_ycbcr_format_supported',
                                                     'rd_image_aspect_plane', 'rd_image_plane_extent')))
        nir_resources = (driver / 'rd_nir_resources.c').read_text()
        for expression in ('entry->texture_slot + plane + element',
                           'entry->sampler_slot + element', 'entry->image_slot + element',
                           'entry->descriptor_slot + element'):
            assert expression not in nir_resources
        (directory / 'resource_element_under_test.h').write_text(
            extract(pipeline, 'rd_resource_element_add'))
        (directory / 'sampler_slots_under_test.h').write_text(
            extract(pipeline, 'rd_pipeline_resource') + extract(nir_resources, 'rd_texture_resource_slot') +
            extract(nir_resources, 'rd_mark_resource') + extract(nir_resources, 'rd_lower_texture_sampler'))
        (directory / 'event_wait_under_test.h').write_text(
             extract(event, 'rd_record_event') + event_wait)
        (directory / 'binning_under_test.h').write_text(
            extract(graphics, 'rd_gmem_vsc_counts_valid') +
            extract(helpers, 'rd_gmem_vsc_count_masks'))
        (directory / 'audit_resources_under_test.h').write_text(''.join(extract(resources, name)
            for name in ('rd_mapping_descriptor', 'rd_stage_resources_ready', 'rd_emit_stage_textures')))
        (directory / 'storage_descriptor_under_test.h').write_text(
            extract(resources, 'rd_storage_shader_format_supported') +
            extract(resources, 'rd_descriptor_ready'))
        (directory / 'rd_dependency.h').write_text((driver / 'rd_dependency.h').read_text())
        hash_stage = (vk_runtime / 'vk_pipeline.c').read_text()
        assert '_mesa_blake3_update(&ctx, &info->flags, sizeof(info->flags));' in hash_stage
        assert '_mesa_blake3_update(&ctx, &req_subgroup_size, sizeof(req_subgroup_size));' in hash_stage
        (directory / 'audit_compute_under_test.h').write_text(extract(
            pipeline.replace('VKAPI_ATTR VkResult VKAPI_CALL', 'VkResult'), 'rd_CreateComputePipelines'))
        (directory / 'audit_workgroup_under_test.h').write_text((driver / 'rd_subgroup.h').read_text())
        (directory / 'audit_event_under_test.h').write_text(
            extract(event, 'rd_event_set_state') + extract(event, 'rd_execute_event'))
        (directory / 'audit_unmap_under_test.h').write_text(extract(
            (driver / 'rd_memory.c').read_text().replace('VKAPI_ATTR VkResult VKAPI_CALL', 'VkResult'),
            'rd_UnmapMemory2'))
        (directory / 'sampled_textures_under_test.h').write_text(''.join(
             extract(resources, name) for name in ('rd_resource_packet', 'rd_emit_resource_texture_words',
                                                    'rd_emit_resource_texture_sb', 'rd_emit_sampled_textures',
                                                    'rd_emit_gmem_fp16_input')))
        layers = image_h.index('#define vk_image_subresource_layer_count(')
        (directory / 'clear_ds_under_test.h').write_text(
            image_h[layers:image_h.index('\n\n', layers)] + '\n' +
            extract(image_h, 'vk_image_subresource_level_count') +
            extract((vk_runtime / 'vk_image.c').read_text(), 'vk_image_usage') +
            extract(graphics, 'rd_clear_ds_range_valid') +
            extract(graphics, 'rd_CmdClearDepthStencilImage'))
        (directory / 'clear_ds_types_under_test.h').write_text(
            private[private.index('enum rd_command_type {'):private.index('struct rd_transfer {')])
        (directory / 'render_bounds_under_test.h').write_text(''.join(
            extract(graphics, name) for name in ('rd_area_fits', 'rd_render_view_fits',
                'rd_clear_rect_fits', 'rd_CmdClearAttachments', 'rd_meta_subresource',
                'rd_offset_fits', 'rd_resolve_box_fits', 'rd_meta_images_valid',
                'rd_offsets', 'rd_CmdBlitImage2', 'rd_CmdResolveImage2')))
        (directory / 'external_buffer_under_test.h').write_text(
            extract(instance, 'rd_GetPhysicalDeviceExternalBufferProperties'))
        (directory / 'query_results_under_test.h').write_text(''.join(
            extract(query, name) for name in ('rd_query_range', 'rd_query_layout',
                                               'rd_query_wait', 'rd_query_store', 'rd_query_results')))
        begin_query = extract(query, 'rd_CmdBeginQuery')
        assert 'flags & ~VK_QUERY_CONTROL_PRECISE_BIT' in begin_query
        assert 'enabled_features.occlusionQueryPrecise' in begin_query
        assert begin_query.index('enabled_features.occlusionQueryPrecise') < \
            begin_query.index('rd_render_query(command')
        (directory / 'render_timestamps_under_test.h').write_text(
            extract(query, 'rd_query_view_count') + begin_query +
            extract(query, 'rd_CmdEndQuery') + extract(query, 'rd_CmdWriteTimestamp2') +
            extract(graphics, 'rd_execute_render'))
        # Agent-proofing: the hand-written stubs in radish_attachment_none_test.c
        # must stay in sync with rd_private.h. Fail here, at test-generation
        # time, if a field the extracted functions access is renamed/removed
        # in the real structs (or a stub field stops existing upstream).
        _attachment_real = struct_fields(private, 'rd_render_attachment')
        _attachment_stub = struct_fields(
            (tests / 'radish_attachment_none_test.c').read_text(), 'rd_render_attachment')
        assert set(_attachment_stub) <= set(_attachment_real), (
            _attachment_stub, _attachment_real)
        assert {'view', 'load', 'store', 'load_none', 'store_none'} <= set(_attachment_stub)
        _render_real = struct_fields(private, 'rd_render')
        _render_stub = struct_fields(
            (tests / 'radish_attachment_none_test.c').read_text(), 'rd_render')
        assert set(_render_stub) <= set(_render_real), (_render_stub, _render_real)
        assert {'color_count', 'color', 'sysmem_none'} <= set(_render_stub)
        (directory / 'attachment_none_under_test.h').write_text(
            extract(helpers, 'rd_attachment_ops_supported') +
            extract(helpers, 'rd_render_color_none') +
            extract(graphics, 'rd_render_pass_none'))
        assert 'if (rd_render_color_none(render))' in extract(graphics, 'rd_execute_render_gmem_supported')
        (directory / 'gmem_indirect_under_test.h').write_text(
            extract(helpers, 'rd_render_color_none') +
            extract(graphics, 'rd_draw_uses_input_attachment') +
            extract(graphics, 'rd_execute_render_gmem_supported'))
        gmem_test = (tests / 'radish_gmem_indirect_test.c').read_text()
        assert 'indirect draws are CPU-resolved' in gmem_test
        assert '.EXT_load_store_op_none = true' not in instance
        assert '.KHR_load_store_op_none = true' not in instance
        (directory / 'sync_waits_under_test.h').write_text(
            extract(sync_header, 'vk_sync_waits_have_timeline'))
        (directory / 'export_waits_under_test.h').write_text(extract(queue, 'rd_export_waits'))
        (directory / 'fault_pending_under_test.h').write_text(''.join(
            extract(queue, name) for name in ('rd_device_faulted',
                                              'rd_signal_submit_fence')))
        (directory / 'pending_wait_under_test.h').write_text(''.join(
            extract(device_src, name) for name in ('rd_sync_wait_binary_available',
                                                    'rd_sync_wait_many')))
        vk_queue_runtime = (vk_runtime / 'vk_queue.c').read_text()
        idle_body = extract(vk_queue_runtime, 'vk_common_QueueWaitIdle')
        cpu_wait_start = vk_queue_runtime.index('static const struct vk_sync_type *\nget_cpu_wait_type(')
        cpu_wait_end = vk_queue_runtime.index('\n}', cpu_wait_start) + 3
        (directory / 'queue_wait_idle_under_test.h').write_text(
            vk_queue_runtime[cpu_wait_start:cpu_wait_end] + '\n' + idle_body + '\n')
        idle_body = idle_body.replace(
            '   VkResult result;', '   VkResult result = VK_SUCCESS;')
        assert 'vk_queue_drain(queue)' in idle_body
        (directory / 'sync_policy_under_test.h').write_text(''.join(
            extract(queue, name) for name in ('rd_compute_can_defer', 'rd_publish_signal_fences',
                                              'rd_compute_tail_batch',
                                              'rd_render_exports_fence',
                                              'rd_render_query_before_work')))
        (directory / 'vertex_input_under_test.h').write_text(
            extract(graphics, 'rd_vertex_input_valid') + extract(graphics, 'rd_indirect_range_valid') +
            extract(graphics, 'rd_indirect_draw_base_offsets'))
        (directory / 'indirect_record_under_test.h').write_text(
            '#define RD_MAX_DRAW_INDIRECT_COUNT 4096\n' +
            extract(helpers, 'rd_indirect_count_includes_draw') +
            extract(graphics, 'rd_indirect_range_valid') + extract(graphics, 'rd_record_indirect'))
        (directory / 'transfer_record_under_test.h').write_text(
            extract(transfer, 'rd_transfer_range') + extract(queue, 'rd_transfer_buffer_range') +
            extract(queue, 'rd_transfer_valid') +
            extract(transfer, 'rd_CmdCopyBuffer') + extract(transfer, 'rd_CmdCopyBuffer2') +
            extract(transfer, 'rd_CmdFillBuffer') +
            extract(transfer, 'rd_CmdUpdateBuffer'))
        assert_mock_members(extract(queue, 'rd_transfer_valid'),
                            (tests / 'radish_transfer_record_test.c').read_text(),
                            'rd_transfer', 'transfer')
        (directory / 'query_range_under_test.h').write_text(
            extract(query, 'rd_query_range') + extract(query, 'rd_query_layout') +
            extract(query, 'rd_query_copy_cache'))
        (directory / 'dispatch_grid_under_test.h').write_text(
            extract(command, 'rd_dispatch_grid_valid'))
        (directory / 'push_constants_under_test.h').write_text(
            extract(command, 'rd_push_constants_covered') +
            extract(command, 'rd_CmdPushConstants'))
        (directory / 'gfx_push_under_test.h').write_text(''.join(
            extract(graphics, name) for name in ('rd_gfx_push_range', 'rd_gfx_const', 'rd_gfx_emit_push')))
        set_version = private[private.index('struct rd_descriptor_set_version {'):
                              private.index('struct rd_descriptor_set {')]
        (directory / 'descriptor_set_version_under_test.h').write_text(set_version)
        conversion_h = (vk_runtime / 'vk_ycbcr_conversion.h').read_text()
        conversion = conversion_h.index('struct vk_ycbcr_conversion_state {')
        (directory / 'ycbcr_conversion_state_under_test.h').write_text(
            conversion_h[conversion:conversion_h.index('\n};', conversion) + 3] + '\n')
        (directory / 'descriptor_updates_under_test.h').write_text(
            extract((vk_runtime / 'vk_buffer.h').read_text(), 'vk_buffer_range') + ''.join(
                extract(descriptor, name) for name in (
                    'rd_descriptor_type_supported', 'rd_descriptor_layout_supported',
                    'rd_find_binding', 'rd_descriptor_span_valid', 'rd_immutable_sampler',
                    'rd_descriptor_set_init_version', 'rd_sampler_ycbcr_conversion',
                    'rd_ycbcr_conversions_match', 'rd_validate_descriptor_conversion',
                    'rd_write_descriptor', 'rd_UpdateDescriptorSets',
                    'rd_descriptor_template_data_valid', 'rd_UpdateDescriptorSetWithTemplate')))
        (directory / 'dispatch_preflight_under_test.h').write_text(
            extract(descriptor, 'rd_descriptor_dynamic_offset_valid') +
            ''.join(extract(queue, name) for name in ('rd_window_pipeline',
                                                     'rd_native_indirect_supported',
                                                     'rd_resolve_dispatch_descriptors',
                                                     'rd_window_dispatch_supported')))
        cache_types = private[private.index('struct rd_stage_dynamic_offsets {'):
                              private.index('struct rd_command_buffer {')]
        (directory / 'draw_descriptor_cache_types_under_test.h').write_text(cache_types)
        (directory / 'draw_descriptor_cache_under_test.h').write_text(
            extract(private, 'rd_invalidate_draw_descriptor_cache') +
            extract(graphics, 'rd_draw_descriptor_cache_track_set') +
            extract(graphics, 'rd_draw_descriptor_cache_enabled') +
            extract(graphics, 'rd_draw_descriptor_cache_hit'))
        diag_types = private[private.index('enum rd_drain_reason {'):private.index('\nstruct rd_device {')]
        drain_names = queue[queue.index('static const char *rd_drain_names'):queue.index('\nstatic unsigned\nrd_drain_index')]
        (directory / 'submit_diag_under_test.h').write_text(diag_types + drain_names + '\n' + ''.join(
            extract(queue, name) for name in ('rd_drain_index', 'rd_submit_diag_accounted_ns',
                                               'rd_submit_diag_end_commands')))
        (directory / 'copy_side_under_test.h').write_text(''.join(
            extract(image_src, name) for name in ('rd_image_transfer_bounds', 'rd_image_transfer_memory',
                                                  'rd_image_copy_side', 'rd_image_copy_bos',
                                                  'rd_buffer_image_offset_aligned')))
        (directory / 'image_clear_under_test.h').write_text(extract(image_src, 'rd_image_clear_cpu'))
        assert_mock_members(extract(image_src, 'rd_image_clear_cpu'),
                            (tests / 'radish_correctness_unit_test.c').read_text(),
                            'rd_image_transfer', 'transfer')
        (directory / 'stencil_copy_under_test.h').write_text(
            extract(image_src, 'rd_image_transfer_bounds') +
            extract(image_src, 'rd_image_copy_cpu') +
            extract(image_src, 'rd_execute_image_transfer'))
        assert_mock_members(extract(image_src, 'rd_image_transfer_bounds') +
                            extract(image_src, 'rd_image_copy_cpu') +
                            extract(image_src, 'rd_execute_image_transfer'),
                            (tests / 'radish_stencil_copy_test.c').read_text(),
                            'rd_image_transfer', 'transfer')
        (directory / 'ring_backings_under_test.h').write_text(
            extract(queue, 'rd_ring_backings'))
        includes = ['-I', str(directory)]
        (directory / 'descriptor_bind_noop_under_test.h').write_text(
            extract(command, 'rd_descriptor_bind_noop'))
        (directory / 'local_read_pattern_under_test.h').write_text(
            extract(graphics, 'rd_local_read_pattern_valid'))
        (directory / 'local_read_eligibility_under_test.h').write_text(''.join(
            extract(graphics, name) for name in ('rd_local_read_format_pair_valid',
                                                 'rd_local_read_draw_count_valid',
                                                 'rd_local_read_pattern_valid')))
        pair = extract(graphics, 'rd_try_gmem_fp16_subpasses')
        assert 'const bool prototype = debug_get_option_local_read_prototype();' in pair
        assert 'rd_local_read_draw_count_valid(draws,' in pair
        assert 'rd_local_read_format_pair_valid(VK_FORMAT_R16G16B16A16_SFLOAT,' in pair
        assert 'rd_gmem_fp16_view(dst, dst->color[0].view->vk.format)' in pair
        assert 'if (prototype && previous && rd_gmem_draw_needs_idle(previous, draw))' in pair
        assert 'rd_gmem_emit_draw_ib(ring, produce);' in pair
        assert 'rd_gmem_emit_draw_seg(' not in pair
        assert 'enum { MAX_DRAWS = 64 };' in pair
        begin_rendering = extract(graphics, 'rd_CmdBeginRendering')
        assert begin_rendering.index('if (!info)') < begin_rendering.index('info->colorAttachmentCount')
        assert 'layers > limits->maxMultiviewViewCount' in begin_rendering
        vertex_bind = extract(graphics, 'rd_CmdBindVertexBuffers2')
        assert vertex_bind.index('(count && (!buffers || !offsets))') < vertex_bind.index('for (uint32_t i = 0; i < count; i++)')
        multi_vertex = extract(graphics, 'rd_CmdDrawMultiEXT')
        multi_indexed = extract(graphics, 'rd_CmdDrawMultiIndexedEXT')
        assert multi_vertex.index('rd_multi_draw_args_valid(draw_count, stride, sizeof(*vertex_info))') < multi_vertex.index('vk_foreach_multi_draw(')
        assert multi_indexed.index('rd_multi_draw_args_valid(draw_count, stride, sizeof(*index_info))') < multi_indexed.index('vk_foreach_multi_draw_indexed(')
        assert '#define RD_MAX_DRAW_INDIRECT_COUNT 4096' in private
        assert 'DEBUG_GET_ONCE_BOOL_OPTION(native_indirect, "RADISH_NATIVE_INDIRECT", false)' in queue
        assert '#define RD_MAX_MULTI_DRAW_COUNT 4096' in private
        assert '.maxDrawIndirectCount = RD_MAX_DRAW_INDIRECT_COUNT' in instance
        assert '.maxMultiDrawCount = RD_MAX_MULTI_DRAW_COUNT' in instance
        assert 'count > RD_MAX_DRAW_INDIRECT_COUNT' in extract(graphics, 'rd_indirect_range_valid')
        assert 'rd_gmem_fp16_subpass_enabled())' in begin_rendering
        assert begin_rendering.count('!rd_render_add_clear(') == 2
        add_clear = extract(graphics, 'rd_render_add_clear')
        assert add_clear.index('!rect.extent.width') < add_clear.index('rd_clear_pipeline(device)')
        input_draw = extract(graphics, 'rd_gmem_fp16_draw')
        assert 'view->format != VK_FORMAT_R16G16B16A16_SFLOAT' in input_draw
        assert 'desc->image_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL' in input_draw
        assert 'desc->image_layout != VK_IMAGE_LAYOUT_GENERAL' in input_draw
        assert 'fs->local_read_input_invalid' in input_draw
        assert 'var->data.index != 0 || glsl_type_is_array(var->type)' in extract(
            graphics, 'rd_local_read_input_index_valid')
        assert '.KHR_dynamic_rendering_local_read = true' not in instance
        (directory / 'push_immutable_under_test.h').write_text(
            extract(descriptor, 'rd_push_immutable_samplers'))
        bank = descriptor.index('static struct rd_descriptor_set *\nrd_push_descriptor_bank(')
        (directory / 'push_bank_under_test.h').write_text(
            descriptor[bank:descriptor.index('\n}', bank) + 3] + '\n' +
            extract(command, 'rd_free_push_descriptor_banks'))
        if args.source_only:
            print(f'SOURCE_ONLY PASS: source assertions and mock generation; files retained at {directory}')
            return
        if args.include:
            includes += ['-I', str(args.include)]
        for compiler, source, standard in ((args.cc, 'radish_correctness_unit_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_audit_resources_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_binning_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_storage_descriptor_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_audit_event_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_query_results_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_external_buffer_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_sampler_create_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_audit_unmap_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_allocate_memory_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_stencil_copy_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_indirect_record_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_transfer_record_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_gmem_indirect_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_audit_workgroup_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_audit_compute_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_local_read_eligibility_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_event_wait_test.c', '-std=gnu11'),
                                             (args.cc, 'radish_wsi_extensions_test.c', '-std=gnu11'),
                                            (args.cc, 'radish_attachment_none_test.c', '-std=gnu11'),
                                            (args.cc, 'radish_pending_wait_test.c', '-std=gnu11'),
                                            (args.cc, 'radish_fault_pending_test.c', '-std=gnu11'),
                                            (args.cc, 'radish_queue_idle_test.c', '-std=gnu11'),
                                            (args.cxx, 'radish_cache_metadata_test.cpp', '-std=c++17')):
            binary = directory / Path(source).stem
            subprocess.run([*shlex.split(compiler), standard, '-Wall', '-Wextra', '-Werror', '-O2', '-fno-strict-aliasing',
                            *includes, '-o', str(binary), str(tests / source)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15)
        # Exercise the SSBO descriptor path with driver asserts disabled as well.
        binary = directory / 'radish_audit_resources_release_test'
        subprocess.run([*shlex.split(args.cc), '-std=gnu11', '-DNDEBUG', '-Wall', '-Wextra',
                        '-Werror', '-O2', '-fno-strict-aliasing', *includes, '-o', str(binary),
                        str(tests / 'radish_audit_resources_test.c')], check=True)
        subprocess.run([str(binary)], check=True, timeout=15)
        binary = directory / 'radish_push_bank_test'
        subprocess.run([*shlex.split(args.cc), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O2', '-fno-strict-aliasing',
                        *includes, '-o', str(binary), str(tests / 'radish_push_bank_test.c')], check=True)
        subprocess.run([str(binary)], check=True, timeout=15)
    print('QUERY_POLICY PASS: accounting waits for completion; ordinary renders remain deferred; unsupported statistics are not advertised')


if __name__ == '__main__':
    main()
