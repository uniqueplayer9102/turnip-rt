"""GPU-free ICD instance probe and source guards for shared compatibility paths."""
import argparse
import ctypes as c
from pathlib import Path
import re
import subprocess
import tempfile
import xml.etree.ElementTree as ET


def function(source, name):
    match = re.search(r'\n' + name + r'\([^;{}]*\)\s*\{', source)
    assert match, name
    return source[match.start():source.index('\n}', match.end()) + 3]


def static_guards(root):
    runtime = root / 'src/vulkan/runtime'
    driver = root / 'src/freedreno/radish'
    xml = ET.parse(root / 'src/vulkan/registry/vk.xml')
    extensions = {e.get('name'): e for e in xml.findall('./extensions/extension')}
    debug = extensions['VK_EXT_debug_utils']
    assert debug.get('type') == 'instance'
    commands = [e.get('name') for e in debug.findall('./require/command')]
    assert len(commands) == 11
    shared = (runtime / 'vk_debug_utils.c').read_text()
    for name in commands:
        assert function(shared, 'vk_common_' + name[2:]), name
    instance = (runtime / 'vk_instance.c').read_text()
    assert '&instance->dispatch_table, &vk_common_instance_entrypoints, false)' in instance
    assert 'VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT' in instance
    assert 'vk_instance_free_create_info(instance);' in function(instance, 'vk_instance_finish')
    assert 'vk_object_base_finish(&messenger->base);' in function(shared, 'vk_common_DestroyDebugUtilsMessengerEXT')
    assert 'list_del(&messenger->link);' in function(shared, 'vk_common_DestroyDebugUtilsMessengerEXT')
    assert 'vk_free(alloc, object->object_name);' in shared
    assert 'vk_object_base_finish' in (runtime / 'vk_object.c').read_text()
    command = (driver / 'rd_command.c').read_text()
    assert 'vk_command_buffer_reset(base);' in function(command, 'rd_command_reset')
    assert 'vk_command_buffer_finish(base);' in function(command, 'rd_command_destroy')
    for source, names in (('vk_command_buffer.c', ('vk_command_buffer_reset', 'vk_command_buffer_finish')),
                          ('vk_queue.c', ('vk_queue_finish',))):
        text = (runtime / source).read_text()
        for name in names:
            body = function(text, name)
            assert 'pLabelName' in body and 'vk_free(' in body, name
    device = (driver / 'rd_device.c').read_text()
    assert '&vk_common_device_entrypoints, false)' in device
    assert 'vk_queue_finish(' in device
    for extension in ('VK_KHR_map_memory2', 'VK_KHR_shader_non_semantic_info'):
        assert extensions[extension].get('type') == 'device'
        assert extensions[extension].get('nofeatures') == 'true'
    aliases = {e.get('name'): e.get('alias') for e in xml.findall('./commands/command') if e.get('alias')}
    for name in ('MapMemory2', 'UnmapMemory2'):
        assert aliases['vk' + name + 'KHR'] == 'vk' + name
    memory = (driver / 'rd_memory.c').read_text()
    for name in ('rd_MapMemory2', 'rd_UnmapMemory2'):
        assert 'info->flags' in function(memory, name)
        assert 'VK_ERROR_MEMORY_MAP_FAILED' in function(memory, name)
    legacy = (runtime / 'vk_device.c').read_text()
    for name in ('MapMemory', 'UnmapMemory'):
        assert 'device->dispatch_table.' + name + '2KHR(' in function(legacy, 'vk_common_' + name)
    spirv = (root / 'src/compiler/spirv/spirv_to_nir.c').read_text()
    assert 'strstr(ext, "NonSemantic.") == ext' in spirv
    assert 'val->ext_handler = vtn_handle_non_semantic_instruction;' in spirv
    assert '.ExpectAssumeKHR = true' in spirv
    assert re.search(r'case SpvOpAssumeTrueKHR:\s*break;', spirv)
    assert re.search(r'case SpvOpExpectKHR:\s*vtn_copy_value\(b, w\[3\], w\[2\]\);', spirv)
    generator = (root / 'src/vulkan/util/vk_physical_device_features_gen.py').read_text()
    assert "'ShaderExpectAssumeFeatures'" in generator and "'shaderExpectAssume'" in generator
    for source in ('rd_pipeline.c', 'rd_graphics_pipeline.c'):
        assert 'vk_pipeline_shader_stage_to_nir(' in (driver / source).read_text()
    return commands


class ApplicationInfo(c.Structure):
    _fields_ = [('sType', c.c_uint32), ('pNext', c.c_void_p), ('pApplicationName', c.c_char_p),
                ('applicationVersion', c.c_uint32), ('pEngineName', c.c_char_p),
                ('engineVersion', c.c_uint32), ('apiVersion', c.c_uint32)]


class InstanceInfo(c.Structure):
    _fields_ = [('sType', c.c_uint32), ('pNext', c.c_void_p), ('flags', c.c_uint32),
                ('pApplicationInfo', c.POINTER(ApplicationInfo)), ('enabledLayerCount', c.c_uint32),
                ('ppEnabledLayerNames', c.c_void_p), ('enabledExtensionCount', c.c_uint32),
                ('ppEnabledExtensionNames', c.POINTER(c.c_char_p))]


class CallbackData(c.Structure):
    _fields_ = [('sType', c.c_uint32), ('pNext', c.c_void_p), ('flags', c.c_uint32),
                ('pMessageIdName', c.c_char_p), ('messageIdNumber', c.c_int32), ('pMessage', c.c_char_p),
                ('queueLabelCount', c.c_uint32), ('pQueueLabels', c.c_void_p),
                ('cmdBufLabelCount', c.c_uint32), ('pCmdBufLabels', c.c_void_p),
                ('objectCount', c.c_uint32), ('pObjects', c.c_void_p)]


Callback = c.CFUNCTYPE(c.c_uint32, c.c_uint32, c.c_uint32, c.POINTER(CallbackData), c.c_void_p)


class MessengerInfo(c.Structure):
    _fields_ = [('sType', c.c_uint32), ('pNext', c.c_void_p), ('flags', c.c_uint32),
                ('messageSeverity', c.c_uint32), ('messageType', c.c_uint32),
                ('pfnUserCallback', Callback), ('pUserData', c.c_void_p)]


class Extension(c.Structure):
    _fields_ = [('extensionName', c.c_char * 256), ('specVersion', c.c_uint32)]


def probe(library, commands):
    icd = c.CDLL(str(library))
    gipa = icd.vk_icdGetInstanceProcAddr
    gipa.restype = c.c_void_p
    gipa.argtypes = [c.c_void_p, c.c_char_p]

    def proc(instance, name, result, *args):
        address = gipa(instance, name.encode())
        assert address, name
        return c.CFUNCTYPE(result, *args)(address)

    enumerate_extensions = proc(None, 'vkEnumerateInstanceExtensionProperties', c.c_int32,
                                c.c_char_p, c.POINTER(c.c_uint32), c.POINTER(Extension))
    count = c.c_uint32()
    assert enumerate_extensions(None, c.byref(count), None) == 0
    extensions = (Extension * count.value)()
    assert enumerate_extensions(None, c.byref(count), extensions) == 0
    assert b'VK_EXT_debug_utils' in [e.extensionName for e in extensions]
    version = c.c_uint32()
    assert proc(None, 'vkEnumerateInstanceVersion', c.c_int32, c.POINTER(c.c_uint32))(c.byref(version)) == 0
    assert version.value == (1 << 22) | (1 << 12)
    received = []

    @Callback
    def callback(severity, types, data, user):
        received.append((severity, types, data.contents.pMessage, user))
        return 0

    messenger_info = MessengerInfo(1000128004, None, 0, 0x1000, 1, callback, 123)
    app = ApplicationInfo(0, None, b'radish-host-probe', 0, None, 0, version.value)
    names = (c.c_char_p * 1)(b'VK_EXT_debug_utils')
    info = InstanceInfo(1, c.cast(c.pointer(messenger_info), c.c_void_p), 0,
                        c.pointer(app), 0, None, 1, names)
    create = proc(None, 'vkCreateInstance', c.c_int32, c.POINTER(InstanceInfo), c.c_void_p, c.POINTER(c.c_void_p))
    # No physical-device enumeration, DRM calls, or GPU execution.
    for enabled in (False, True):
        info.enabledExtensionCount = int(enabled)
        instance = c.c_void_p()
        assert create(c.byref(info), None, c.byref(instance)) == 0
        destroy = proc(instance, 'vkDestroyInstance', None, c.c_void_p, c.c_void_p)
        if not enabled:
            for name in commands:
                assert not gipa(instance, name.encode()), name
        else:
            for name in commands:
                assert gipa(instance, name.encode()), name
            create_messenger = proc(instance, 'vkCreateDebugUtilsMessengerEXT', c.c_int32,
                                    c.c_void_p, c.POINTER(MessengerInfo), c.c_void_p, c.POINTER(c.c_uint64))
            destroy_messenger = proc(instance, 'vkDestroyDebugUtilsMessengerEXT', None,
                                     c.c_void_p, c.c_uint64, c.c_void_p)
            submit = proc(instance, 'vkSubmitDebugUtilsMessageEXT', None, c.c_void_p,
                          c.c_uint32, c.c_uint32, c.POINTER(CallbackData))
            data = CallbackData(1000128003, None, 0, b'host-probe', 1, b'hello')
            messenger = c.c_uint64()
            for _ in range(3):
                assert create_messenger(instance, c.byref(messenger_info), None, c.byref(messenger)) == 0
                before = len(received)
                submit(instance, 0x10, 1, c.byref(data))  # severity filtered
                submit(instance, 0x1000, 2, c.byref(data))  # type filtered
                assert len(received) == before
                submit(instance, 0x1000, 1, c.byref(data))
                assert received[-1] == (0x1000, 1, b'hello', 123)
                assert len(received) == before + 1  # pNext callback is instance-only
                destroy_messenger(instance, messenger, None)
                submit(instance, 0x1000, 1, c.byref(data))
                assert len(received) == before + 1
            destroy_messenger(instance, 0, None)
        destroy(instance, None)


def mapping_test(root):
    source = (root / 'src/freedreno/radish/rd_memory.c').read_text()
    with tempfile.TemporaryDirectory(prefix='radish-map-memory2-') as directory:
        directory = Path(directory)
        names = ('rd_MapMemory2', 'rd_UnmapMemory2', 'rd_mapped_range_size',
                 'rd_FlushMappedMemoryRanges', 'rd_InvalidateMappedMemoryRanges')
        (directory / 'mapping_under_test.h').write_text(''.join(
            ('static bool' if name == 'rd_mapped_range_size' else 'VkResult') + function(source, name)
            for name in names))
        binary = directory / 'mapping-test'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-parameter', '-I' + str(root / 'include'), '-I' + str(directory),
                        str(root / 'src/freedreno/tests/radish_map_memory2_test.c'), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--icd', required=True, type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[3]
    commands = static_guards(root)
    mapping_test(root)
    probe(args.icd, commands)
    print('radish compatibility: 11 debug-utils procs, messenger lifecycle, mapping and shared-code guards passed')
