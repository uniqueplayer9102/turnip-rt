#!/usr/bin/env python3
"""Package a built Radish ICD and manifest as a relocatable Linux archive."""
import argparse
import hashlib
import io
import json
from pathlib import Path
import tarfile


README = '''Radish experimental Vulkan driver — Linux {arch} (glibc)
Commit: {commit}

Built on Ubuntu 24.04. This archive is not a self-contained distribution:
its shared library needs compatible system libraries, including the Vulkan
loader, libdrm, Wayland and glibc. It is not an Android/KGSL or musl build.
The aarch64 archive is not proof of compatibility with a particular phone.
Radish requires DRM MSM and currently targets Adreno 506. No GPU execution
or device-kernel validation is performed by the release build workflow.

Extract to a private directory and select the included manifest, for example:
  VK_DRIVER_FILES="$PWD/radish_icd.json" vulkaninfo
Older loaders may require VK_ICD_FILENAMES instead. Avoid overwriting system
libraries; consult docs/radish-build-guide.md before testing on a device.
The manifest resolves ./libvulkan_radish.so relative to itself.
'''


def package(driver, manifest, output, arch, commit, license_path):
    if not driver.is_file() or not manifest.is_file() or not license_path.is_file():
        raise ValueError('driver, generated manifest and license must be regular files')
    if not driver.stat().st_size:
        raise ValueError('driver library must not be empty')
    data = json.loads(manifest.read_text(encoding='utf-8'))
    if not isinstance(data, dict) or not isinstance(data.get('ICD'), dict):
        raise ValueError('invalid ICD manifest')
    if not isinstance(data['ICD'].get('api_version'), str) or not data.get('file_format_version'):
        raise ValueError('ICD manifest missing version information')
    data['ICD']['library_path'] = './libvulkan_radish.so'
    archive_name = f'radish-linux-{arch}.tar.gz'
    output.mkdir(parents=True, exist_ok=True)
    archive = output / archive_name
    files = {
        'libvulkan_radish.so': driver.read_bytes(),
        'radish_icd.json': (json.dumps(data, indent=2, sort_keys=True) + '\n').encode(),
        'README.txt': README.format(arch=arch, commit=commit).encode(),
        'LICENSE': license_path.read_bytes(),
    }
    with tarfile.open(archive, 'w:gz') as tar:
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
    args = parser.parse_args()
    print(package(args.driver, args.manifest, args.output, args.arch, args.commit, args.license))


if __name__ == '__main__':
    main()
