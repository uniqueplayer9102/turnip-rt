"""Exercise release archive and relocated Vulkan manifest generation."""
import hashlib
import importlib.util
import json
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
        driver.write_bytes(b'fake shared library for packaging test')
        license_file.write_text('test license\n')
        original = {'file_format_version': '1.0.1', 'ICD': {
            'library_path': '/usr/lib/libvulkan_radish.so', 'api_version': '1.1.321', 'library_arch': '64'}}
        manifest.write_text(json.dumps(original))
        for arch in ('x86_64', 'aarch64'):
            out = root / arch
            archive = mod.package(driver, manifest, out, arch, 'deadbeef', license_file)
            with tarfile.open(archive) as tar:
                assert set(tar.getnames()) == {'libvulkan_radish.so', 'radish_icd.json', 'README.txt', 'LICENSE'}
                assert tar.extractfile('libvulkan_radish.so').read() == driver.read_bytes()
                packaged = json.load(tar.extractfile('radish_icd.json'))
                assert packaged['ICD']['library_path'] == './libvulkan_radish.so'
                assert packaged['ICD']['api_version'] == original['ICD']['api_version']
                assert packaged['ICD']['library_arch'] == '64'
                assert b'not an Android/KGSL or musl build' in tar.extractfile('README.txt').read()
            checksum = (out / (archive.name + '.sha256')).read_text().split()
            assert checksum == [hashlib.sha256(archive.read_bytes()).hexdigest(), archive.name]
        assert json.loads(manifest.read_text()) == original
        for invalid in ('{}', '{"ICD":{}}'):
            manifest.write_text(invalid)
            try:
                mod.package(driver, manifest, root / 'invalid', 'aarch64', 'deadbeef', license_file)
                raise AssertionError('invalid manifest accepted')
            except ValueError:
                pass
    print('PACKAGE PASS: both architectures, relocatable manifest, checksums, invalid input')


if __name__ == '__main__':
    main()
