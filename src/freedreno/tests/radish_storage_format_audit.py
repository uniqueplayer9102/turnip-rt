"""Audit storage, color-attachment, and vertex formats without a build or GPU."""
from pathlib import Path
import re
import sys


def function_body(source, name):
    start = source.index(name + '(')
    start = source.rfind('\n', 0, start) + 1
    return source[start:source.index('\n}', start)]


def cases(source, name, prefix):
    return set(re.findall(r'case (' + re.escape(prefix) + r'[A-Z0-9_]+):',
                          function_body(source, name)))


def alias_map(yaml):
    aliases = {}
    current = None
    for line in yaml.splitlines():
        match = re.match(r'- name: ([A-Z0-9_]+)', line.strip())
        if match:
            current = match.group(1)
            continue
        match = re.match(r'alias: ([A-Z0-9_]+)', line.strip())
        if match and current:
            aliases[match.group(1)] = current
    return aliases


def format_entries(source, macros, reject_none):
    entries = set()
    pattern = r'\b(?:' + '|'.join(macros) + r')\(([A-Z0-9_]+),\s*[^,]+,\s*([A-Z0-9_]+),'
    for name, third in re.findall(pattern, source):
        if not reject_none or third != 'NONE':
            entries.add(name)
    return entries


def detailed_format_entries(source):
    entries = {}
    pattern = r'\b(VT|_T|V_)\(([A-Z0-9_]+),\s*([^,]+),\s*([^,]+),\s*([A-Z0-9_]+)\)'
    for macro, name, texture, attachment, swap in re.findall(pattern, source):
        entries[name] = (macro, texture.strip(), attachment.strip(), swap)
    return entries


def main():
    tests = Path(__file__).resolve().parent
    root = tests.parents[2]
    resources = (tests.parent / 'radish/rd_resources.c').read_text()
    nir_resources = (tests.parent / 'radish/rd_nir_resources.c').read_text()
    vk_format = (root / 'src/vulkan/util/vk_format.c').read_text()

    sampled = cases(resources, 'rd_resource_format', 'VK_FORMAT_')
    rejected = cases(resources, 'rd_storage_shader_format_supported', 'VK_FORMAT_')
    implemented = cases(nir_resources, 'rd_storage_format', 'PIPE_FORMAT_')
    native_pipe = cases(nir_resources, 'rd_storage_format_native', 'PIPE_FORMAT_')
    descriptor_native = function_body(resources, 'rd_storage_resource_format').split('default:', 1)[0]
    native_tex = set(re.findall(r'case (TFMT5_[A-Z0-9_]+):', descriptor_native))
    def tex_name(pipe):
        root, numeric = pipe.removeprefix('PIPE_FORMAT_').rsplit('_', 1)
        channels = re.sub(r'(?<=\d)[A-Z](?=\d)', '_', root.removeprefix('R'))
        return 'TFMT5_' + channels + '_' + numeric
    expected_tex = {tex_name(pipe) for pipe in native_pipe}
    if len(native_pipe) != 22:
        print(f'NATIVE count={len(native_pipe)} expected=22', file=sys.stderr)
    if len(native_pipe) != 22 or expected_tex != native_tex:
        for name in sorted(expected_tex ^ native_tex):
            print(f'NATIVE {name}: descriptor and NIR native storage subsets differ', file=sys.stderr)
        raise SystemExit('FORMAT_AUDIT FAIL: native storage subset mismatch')
    mappings = re.findall(r'\[(VK_FORMAT_[A-Z0-9_]+)\] = (PIPE_FORMAT_[A-Z0-9_]+)',
                          vk_format)
    mismatches = []
    checked = 0
    for vk, pipe in mappings:
        if vk not in sampled or '_SRGB' in vk or vk == 'VK_FORMAT_B8G8R8A8_UNORM':
            continue
        if any(tag in vk for tag in ('ETC2_', 'EAC_', 'ASTC_', '_BC',
                                    'D16_', 'D24_', 'D32_', 'S8_')):
            continue
        checked += 1
        expected = pipe in implemented
        advertised = vk not in rejected
        if expected != advertised:
            mismatches.append((vk, pipe, expected, advertised))
    image = (tests.parent / 'radish/rd_image.c').read_text()
    table = (tests.parent / 'radish/rd_format.c').read_text()
    gallium_table = (root / 'src/gallium/drivers/freedreno/a5xx/fd5_format.c').read_text()
    radish_entries = detailed_format_entries(table)
    gallium_entries = detailed_format_entries(gallium_table)
    if radish_entries != gallium_entries:
        for name in sorted(radish_entries.keys() | gallium_entries.keys()):
            if radish_entries.get(name) != gallium_entries.get(name):
                print(f'TABLE {name}: radish={radish_entries.get(name)} '
                      f'gallium={gallium_entries.get(name)}', file=sys.stderr)
        raise SystemExit('FORMAT_AUDIT FAIL: copied A5xx table differs from Gallium')
    aliases = alias_map((root / 'src/util/format/u_format.yaml').read_text())
    rb_entries = format_entries(table, ('VT', '_T'), True)
    vertex_entries = format_entries(table, ('VT', 'V_'), False)
    unsupported = []
    for label, helper, entries in (('COLOR', 'rd_image_color_attachment_supported', rb_entries),
                                   ('BLEND', 'rd_image_color_blend_supported', rb_entries),
                                   ('VERTEX', 'rd_image_required_vertex_buffer', vertex_entries)):
        public = cases(image, helper, 'VK_FORMAT_')
        for vk, pipe in mappings:
            if vk not in public:
                continue
            bare = pipe.removeprefix('PIPE_FORMAT_')
            canonical = aliases.get(bare, bare)
            if canonical not in entries:
                unsupported.append((label, vk, pipe, canonical))
    color_public = cases(image, 'rd_image_color_attachment_supported', 'VK_FORMAT_')
    blend_public = cases(image, 'rd_image_color_blend_supported', 'VK_FORMAT_')
    blit_dst_body = function_body(image, 'rd_image_required_blit_dst')
    blit_dst_public = (color_public if 'return rd_image_color_attachment_supported(format);' in blit_dst_body
                       else cases(image, 'rd_image_required_blit_dst', 'VK_FORMAT_'))
    if blit_dst_public != color_public:
        raise SystemExit('FORMAT_AUDIT FAIL: BLIT_DST differs from color attachments')
    if not blend_public.issubset(color_public):
        raise SystemExit('FORMAT_AUDIT FAIL: blend format without color-attachment support')
    if mismatches or unsupported:
        for vk, pipe, expected, advertised in mismatches:
            print(f'STORAGE {vk} -> {pipe}: implemented={expected} advertised={advertised}',
                  file=sys.stderr)
        for label, vk, pipe, canonical in unsupported:
            print(f'{label} {vk} -> {pipe} -> {canonical}: no hardware entry', file=sys.stderr)
        raise SystemExit('FORMAT_AUDIT FAIL mismatches=' +
                         str(len(mismatches) + len(unsupported)))
    color_count = len(color_public)
    blend_count = len(blend_public)
    vertex_count = len(cases(image, 'rd_image_required_vertex_buffer', 'VK_FORMAT_'))
    print(f'FORMAT_AUDIT PASS storage={checked} native={len(native_pipe)} color={color_count} '
          f'blend={blend_count} vertex={vertex_count} table={len(radish_entries)}; '
          'public predicates and A5xx table match hardware and aliases; no build or GPU execution')


if __name__ == '__main__':
    main()
