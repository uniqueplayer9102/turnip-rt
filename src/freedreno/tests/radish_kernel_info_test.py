"""Regression tests for read-only Radish kernel environment reporting."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile


SCRIPT = Path(__file__).resolve().parents[3] / 'build-support' / 'radish-kernel-info.py'


def run(sys_root, dev_root, proc_root):
    result = subprocess.run([sys.executable, str(SCRIPT), '--sys-root', str(sys_root),
                             '--dev-root', str(dev_root), '--proc-root', str(proc_root)],
                            check=True, capture_output=True, text=True, timeout=10)
    return json.loads(result.stdout)


def main():
    with tempfile.TemporaryDirectory(prefix='radish-kernel-info-') as directory:
        root = Path(directory)
        sys_root, dev_root, proc_root = (root / n for n in ('sys', 'dev', 'proc'))
        empty = run(sys_root, dev_root, proc_root)
        assert empty['kernel_release'] is None and empty['render_nodes'] == []
        assert empty['kgsl_node']['exists'] is False

        release = proc_root / 'sys/kernel/osrelease'
        release.parent.mkdir(parents=True)
        release.write_text('4.19.325-test\n')
        drivers = sys_root / 'bus/platform/drivers'
        (drivers / 'msm').mkdir(parents=True)
        (drivers / 'other').mkdir()
        module = sys_root / 'module/msm'
        module.mkdir(parents=True)
        (drivers / 'msm/module').symlink_to(module)
        drm = sys_root / 'class/drm'
        for name, driver in (('renderD128', 'msm'), ('renderD129', 'other')):
            device = drm / name / 'device'
            device.mkdir(parents=True)
            (device / 'driver').symlink_to(drivers / driver)
            (device / 'uevent').write_text('DRIVER=' + driver + '\n')
        (drm / 'card0').mkdir()
        (drm / 'renderD128-connector').mkdir()
        (dev_root / 'dri').mkdir(parents=True)
        (dev_root / 'dri/renderD128').touch()
        (dev_root / 'kgsl-3d0').touch()
        report = run(sys_root, dev_root, proc_root)
        assert report['kernel_release'] == '4.19.325-test'
        assert len(report['render_nodes']) == 2
        first, second = report['render_nodes']
        assert first['sysfs_driver'] == 'msm' and first['sysfs_module'] == 'msm'
        assert first['uevent'] == 'DRIVER=msm' and first['exists']
        assert not first['character_device'] and first['major'] is None
        assert second['sysfs_driver'] == 'other' and second['sysfs_module'] is None
        assert not second['exists'] and report['kgsl_node']['exists']
        (drivers / 'msm/module').unlink()
        (drivers / 'msm/module').symlink_to(root / 'missing')
        assert run(sys_root, dev_root, proc_root)['render_nodes'][0]['sysfs_module'] is None
        assert 'No GPU devices were opened' in report['notes'][-1]
    print('KERNEL_INFO PASS: empty, mixed nodes, fake 4.19, stale module link')


if __name__ == '__main__':
    main()
