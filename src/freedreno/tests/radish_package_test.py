"""Exercise release archive and relocated Vulkan manifest generation."""
import hashlib
import importlib.util
import json
import struct
from pathlib import Path
import tarfile
import tempfile

SCRIPT = Path(__file__).resolve().parents[3] / 'build-support' / 'radish-package.py'
spec = importlib.util.spec_from_file_location('radish_package', SCRIPT)
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)


def main():
    with tempfile.TemporaryDirectory(prefix='radish-package-test-') as directory:
        root = Path(directory)
        driver, manifest, license_file = root / 'driver.so', root / 'input.json', root / 'LICENSE'
        def elf(machine, elf_type=3):
            header = bytearray(64)
            header[:6] = b'\x7fELF\x02\x01'
            struct.pack_into('<HH', header, 16, elf_type, machine)
            return bytes(header) + b'packaging fixture'

        license_file.write_text('test license\n')
        original = {'file_format_version': '1.0.1', 'ICD': {
            'library_path': '/usr/lib/libvulkan_radish.so', 'api_version': '1.1.321', 'library_arch': '64'}}
        manifest.write_text(json.dumps(original))
        for arch, machine in (('x86_64', 62), ('aarch64', 183)):
            driver.write_bytes(elf(machine))
            out = root / arch
            archive = mod.package(driver, manifest, out, arch, 'deadbeef', license_file)
            with tarfile.open(archive) as tar:
                assert set(tar.getnames()) == {'libvulkan_radish.so', 'radish_icd.json', 'README.txt', 'LICENSE'}
                assert tar.extractfile('libvulkan_radish.so').read() == driver.read_bytes()
                packaged = json.load(tar.extractfile('radish_icd.json'))
                assert packaged['ICD']['library_path'] == './libvulkan_radish.so'
                assert packaged['ICD']['api_version'] == original['ICD']['api_version']
                assert packaged['ICD']['library_arch'] == '64'
                assert b'Not a musl build.' in tar.extractfile('README.txt').read()
            checksum = (out / (archive.name + '.sha256')).read_text().split()
            assert checksum == [hashlib.sha256(archive.read_bytes()).hexdigest(), archive.name]
            before = archive.read_bytes()
            mod.package(driver, manifest, out, arch, 'deadbeef', license_file)
            assert archive.read_bytes() == before
        driver.write_bytes(elf(183))
        musl = mod.package(driver, manifest, root / 'musl', 'aarch64', 'deadbeef', license_file, 'musl')
        assert musl.name == 'radish-linux-aarch64-musl.tar.gz'
        with tarfile.open(musl) as tar:
            readme = tar.extractfile('README.txt').read()
            assert b'Alpine Linux 3.22' in readme and b'Not a glibc build.' in readme
        assert (musl.parent / (musl.name + '.sha256')).is_file()
        for invalid_driver in (b'', b'bad', elf(62), elf(183, 2), elf(183)[:20]):
            driver.write_bytes(invalid_driver)
            try:
                mod.package(driver, manifest, root / 'bad-elf', 'aarch64', 'deadbeef', license_file)
                raise AssertionError('invalid ELF accepted')
            except ValueError:
                pass
        assert not (root / 'bad-elf').exists()
        driver.write_bytes(elf(183))
        assert json.loads(manifest.read_text()) == original
        for invalid in ('{}', '{"ICD":{}}'):
            manifest.write_text(invalid)
            try:
                mod.package(driver, manifest, root / 'invalid', 'aarch64', 'deadbeef', license_file)
                raise AssertionError('invalid manifest accepted')
            except ValueError:
                pass
    print('PACKAGE PASS: architecture/ELF checks, deterministic archives, relocatable manifest and checksums')


if __name__ == '__main__':
    main()
