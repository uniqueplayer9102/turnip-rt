#!/usr/bin/env python3
"""Read-only Linux DRM/KGSL inventory for diagnosing Radish prerequisites.

This does not open GPU devices, issue ioctls, or test Vulkan execution.
"""
import argparse
import json
import os
from pathlib import Path
import re
import stat


def read_text(path):
    try:
        return path.read_text(encoding='utf-8', errors='replace').strip()
    except OSError:
        return None


def link_name(path):
    try:
        # strict=True avoids presenting a stale sysfs link as a live driver.
        return path.resolve(strict=True).name
    except (OSError, RuntimeError):
        return None


def device_node(path):
    try:
        st = path.stat()
    except OSError:
        return {'path': str(path), 'exists': False}
    is_character = stat.S_ISCHR(st.st_mode)
    return {
        'path': str(path), 'exists': True, 'character_device': is_character,
        'major': os.major(st.st_rdev) if is_character else None,
        'minor': os.minor(st.st_rdev) if is_character else None,
        'readable': os.access(path, os.R_OK), 'writable': os.access(path, os.W_OK),
    }


def inventory(sys_root, dev_root, proc_root):
    drm_root = sys_root / 'class' / 'drm'
    renders = []
    try:
        entries = sorted(drm_root.iterdir(), key=lambda p: p.name)
    except OSError:
        entries = []
    for entry in entries:
        if not re.fullmatch(r'renderD[0-9]+', entry.name):
            continue
        node = device_node(dev_root / 'dri' / entry.name)
        node['sysfs_driver'] = link_name(entry / 'device' / 'driver')
        node['sysfs_module'] = link_name(entry / 'device' / 'driver' / 'module')
        node['uevent'] = read_text(entry / 'device' / 'uevent')
        renders.append(node)
    kgsl = device_node(dev_root / 'kgsl-3d0')
    notes = [
        'Radish requires a usable DRM render node whose DRM driver is msm; KGSL alone is not a Radish backend.',
        'A sysfs driver name is a hint, not the DRM version/driver ioctl result.',
        'Kernel release and node presence do not establish GPU ID 506, syncobj support, permissions to submit, or Vulkan correctness.',
        'No GPU devices were opened and no ioctls were issued.',
    ]
    return {
        'kernel_release': read_text(proc_root / 'sys' / 'kernel' / 'osrelease'),
        'render_nodes': renders, 'kgsl_node': kgsl, 'notes': notes,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sys-root', type=Path, default=Path('/sys'), help='sysfs root (default: /sys)')
    parser.add_argument('--dev-root', type=Path, default=Path('/dev'), help='device root (default: /dev)')
    parser.add_argument('--proc-root', type=Path, default=Path('/proc'), help='procfs root (default: /proc)')
    args = parser.parse_args()
    print(json.dumps(inventory(args.sys_root, args.dev_root, args.proc_root), indent=2, sort_keys=True))


if __name__ == '__main__':
    main()
