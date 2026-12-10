#!/usr/bin/env python3
"""Package a built Radish ICD and manifest as a relocatable Linux archive."""
import argparse
import gzip
import hashlib
import io
import json
import struct
from pathlib import Path
import tarfile


README = '''Radish experimental Vulkan driver — Linux {arch} ({libc})
Commit: {commit}

Built on {platform}. This archive is not a self-contained distribution:
its shared library needs compatible system libraries, including the Vulkan
loader, libdrm, Wayland and {libc}. It is not an Android/KGSL build.
{compatibility}
The aarch64 archive is not proof of compatibility with a particular phone.
Radish requires DRM MSM and currently targets Adreno 506. No GPU execution
or device-kernel validation is performed by the release build workflow.

Extract to a private directory and select the included manifest, for example:
  VK_DRIVER_FILES="$PWD/radish_icd.json" vulkaninfo
Older loaders may require VK_ICD_FILENAMES instead. Avoid overwriting system
libraries; consult docs/radish-build-guide.md before testing on a device.
The manifest resolves ./libvulkan_radish.so relative to itself.
'''


def package(driver, manifest, output, arch, commit, license_path, libc='glibc'):
    if libc not in ('glibc', 'musl'):
        raise ValueError('unsupported libc')
    if not driver.is_file() or not manifest.is_file() or not license_path.is_file():
        raise ValueError('driver, generated manifest and license must be regular files')
    binary = driver.read_bytes()
    # Reject mislabeled, truncated, non-ELF and non-shared-object inputs before
    # creating any artifacts. This validates the header, not loadability.
    if len(binary) < 64 or binary[:6] != b'\x7fELF\x02\x01':
        raise ValueError('driver must be a 64-bit little-endian ELF file')
    elf_type, machine = struct.unpack_from('<HH', binary, 16)
    expected_machine = {'x86_64': 62, 'aarch64': 183}.get(arch)
    if elf_type != 3 or expected_machine is None or machine != expected_machine:
        raise ValueError('driver must be a shared object for the selected architecture')
    data = json.loads(manifest.read_text(encoding='utf-8'))
    if not isinstance(data, dict) or not isinstance(data.get('ICD'), dict):
        raise ValueError('invalid ICD manifest')
    if not isinstance(data['ICD'].get('api_version'), str) or not data.get('file_format_version'):
        raise ValueError('ICD manifest missing version information')
    data['ICD']['library_path'] = './libvulkan_radish.so'
    suffix = '-musl' if libc == 'musl' else ''
    archive_name = f'radish-linux-{arch}{suffix}.tar.gz'
    output.mkdir(parents=True, exist_ok=True)
    archive = output / archive_name
    files = {
        'libvulkan_radish.so': binary,
        'radish_icd.json': (json.dumps(data, indent=2, sort_keys=True) + '\n').encode(),
        'README.txt': README.format(arch=arch, commit=commit, libc=libc,
                                    platform='Alpine Linux 3.22' if libc == 'musl' else 'Ubuntu 24.04',
                                    compatibility=('Not a glibc build.' if libc == 'musl' else
                                                   'Not a musl build.')).encode(),
        'LICENSE': license_path.read_bytes(),
    }
    # Fix both gzip and tar timestamps so identical inputs produce identical
    # archives; omit the output filename from the gzip header as well.
    with archive.open('wb') as output_file:
        with gzip.GzipFile(fileobj=output_file, mode='wb', filename='', mtime=0) as compressed:
            with tarfile.open(fileobj=compressed, mode='w') as tar:
                for name, contents in files.items():
                    info = tarfile.TarInfo(name)
                    info.size = len(contents)
                    info.mode = 0o755 if name.endswith('.so') else 0o644
                    info.mtime = 0
                    tar.addfile(info, io.BytesIO(contents))
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    (output / (archive_name + '.sha256')).write_text(f'{digest}  {archive_name}\n', encoding='ascii')
    return archive


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--driver', type=Path, required=True)
    parser.add_argument('--manifest', type=Path, required=True)
    parser.add_argument('--license', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--arch', choices=('x86_64', 'aarch64'), required=True)
    parser.add_argument('--commit', required=True)
    parser.add_argument('--libc', choices=('glibc', 'musl'), default='glibc')
    args = parser.parse_args()
    print(package(args.driver, args.manifest, args.output, args.arch, args.commit, args.license, args.libc))


if __name__ == '__main__':
    main()
