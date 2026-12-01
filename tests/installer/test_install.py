#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline acceptance: real geometry, complete transactions, no physical device IO."""
import argparse
import contextlib
from dataclasses import replace
import hashlib
import io
import json
import os
from pathlib import Path
import re
import runpy
import shlex
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tools/installer'))
import main
import sensors
from layout import ALIGN, CFG, GIB, SECTOR, Partition, Table, commands, parse, plan, validate, data_capacity_mib
from sparse import empty_overlay, logical_size, MAGIC

SERIAL = 'FIXTURE'
GUID = '00000000-0000-0000-0000-000000000001'
RECORDED = None
LOG_DIR = None


def captured(table):
    lines = [f'Disk /dev/sda: {table.sectors} sectors, 473.8 GiB',
             'Sector size (logical/physical): 4096/4096 bytes',
             'Disk identifier (GUID): ' + table.guid,
             f'First usable sector is 6, last usable sector is {table.last}']
    for p in table.parts:
        lines.append(f'{p.number:3} {p.first} {p.last} 1.0 GiB  FFFF {p.name}')
    for p in table.parts:
        lines += [f'Partition GUID code: {p.kind}', f'Partition unique GUID: {p.guid}',
                  f'First sector: {p.first}', f'Last sector: {p.last}', f'Attribute flags: {p.flags}',
                  f"Partition name: '{p.name}'"]
    return '\n'.join(lines)


def original_table():
    if RECORDED:
        return parse(RECORDED.read_text())
    # Public fixture retains only model-wide geometry; identities are synthetic.
    parts = [Partition(p['number'], p['first'], p['last'], p['name'], p['type'], GUID)
             for p in CFG['protected']]
    from layout import TYPES
    for n, first, last, name in [(15, 3617586, 56046385, 'userdata'),
                                (16, 56047616, 71776255, 'linux_rootfs'),
                                (17, 71776256, 97990655, 'linux_data'),
                                (18, 97990656, 98252799, 'macos_esp'),
                                (19, 98252800, 110835711, 'macos_root'),
                                (20, 110835712, 124196858, 'macos_data')]:
        parts.append(Partition(n, first, last, name, TYPES[name], GUID))
    return Table(CFG['disk_sectors'], CFG['last_usable_lba'], GUID, parts)


def stock_table():
    table = original_table()
    return replace(table, parts=table.parts[:14] + [replace(table.part('userdata'), last=table.last)])


BOOT_BYTES = 5 * 4096


def sealed_boot(data):
    return (data + bytes(BOOT_BYTES))[:BOOT_BYTES - 64] + b'AVBf' + bytes(60)


def coexist(macos, linux=b'linux'):
    # Minimal combined v2 image: the kernel field's first branch targets the selector at 64, the macOS half follows.
    page = 4096
    kernel = bytearray(linux.ljust(64, b'\0'))
    kernel[4:8] = (0x14000000 | (64 - 4) // 4).to_bytes(4, 'little')
    kernel += macos
    header = bytearray(page)
    header[:8] = b'ANDROID!'
    struct.pack_into('<5I', header, 8, len(kernel), 0, 4, 0, 0)
    struct.pack_into('<2I', header, 36, page, 2)
    struct.pack_into('<I', header, 1648, 4)
    return sealed_boot(bytes(header) + bytes(kernel).ljust(page, b'\0') + b'ramd'.ljust(page, b'\0') + b'dtb!')


def plain_ubuntu(kernel=b'Linux version 7.4.0-fixture (builder@host) #1 SMP',
                 cmdline=b'rdinit=/init erhai.root=PARTLABEL=linux_rootfs', os_version=0x1e0001a7):
    # Android v4 boot as the Linux installer leaves it in boot_a: kernel, command line and OS version only.
    header = bytearray(4096)
    header[:8] = b'ANDROID!'
    struct.pack_into('<4I', header, 8, len(kernel), 0, os_version, 1584)
    struct.pack_into('<I', header, 40, 4)
    header[44:44 + len(cmdline)] = cmdline
    return sealed_boot(bytes(header) + kernel)


# This tablet's persist registry and SoC identity as the RAM installer reports them (mainline socinfo), and the
# same identity as Android's /sys/devices/soc0 shows it.
REGISTRY = {'registry/registry/sns_reg_accel': b'{"accel": 1}\n', 'registry/registry/sns_reg_als': b'\x00\x01als',
            'registry/sns_reg_version': b'4\n', 'registry/parsed_file_list.csv': b'a.json,1\n'}
SOCINFO = ('SOC0 soc_id 639\nSOC0 revision 2.0\nSOCINFO hardware_platform 8\n'
           'SOCINFO hardware_platform_subtype 0\nSOCINFO platform_version 65536')
ANDROID_SOC0 = dict(hw_platform=b'MTP\n', platform_subtype=b'Unknown\n', platform_subtype_id=b'0\n',
                    platform_version=b'65536\n', revision=b'2.0\n', soc_id=b'639\n')


def fdt(banks, granted):
    """A flattened device tree holding what tools/erhai-memory.py reads: two-cell address and size, the DDR regions
    and the memory ABL grants."""
    strings, body, offsets = bytearray(), bytearray(), {}
    cells = struct.pack('>I', 2)
    pairs = lambda rows: b''.join(struct.pack('>QQ', a, b - a) for a, b in rows)
    def node(name, props, *children):
        body.extend(struct.pack('>I', 1) + name.encode() + bytes(1 + -(len(name) + 1) % 4))
        for key, value in props.items():
            if key not in offsets:
                offsets[key] = len(strings)
                strings.extend(key.encode() + b'\0')
            body.extend(struct.pack('>3I', 3, len(value), offsets[key]) + value + bytes(-len(value) % 4))
        for child in children:
            child()
        body.extend(struct.pack('>I', 2))
    node('', {'#address-cells': cells, '#size-cells': cells},
         lambda: node('ddr-regions', {f'region{i}': pairs([row]) for i, row in enumerate(banks)}),
         lambda: node('memory@80000000', {'device_type': b'memory\0', 'reg': pairs(granted)}),
         lambda: node('reserved-memory', {'#address-cells': cells, '#size-cells': cells}))
    body.extend(struct.pack('>I', 9))
    start = 40 + 16
    return (struct.pack('>10I', 0xd00dfeed, start + len(body) + len(strings), start, start + len(body), 40, 17, 16, 0,
                        len(strings), len(body)) + bytes(16) + bytes(body) + bytes(strings))


# Synthetic 12 GB and 16 GB maps: one DDR bank, a low and a high grant.
FDT_12 = fdt([(0x80000000, 0x380000000)], [(0x80000000, 0xc0000000), (0x100000000, 0x380000000)])
FDT_16 = fdt([(0x80000000, 0x480000000)], [(0x80000000, 0xc0000000), (0x100000000, 0x480000000)])


def memory_record(blob, directory):
    path = Path(directory) / 'live.dtb'
    path.write_bytes(blob)
    return runpy.run_path(str(main.MEMORY_RULES))['extract'](path)


def registry_tar():
    stream = io.BytesIO()
    with tarfile.open(fileobj=stream, mode='w') as archive:
        for name, data in sorted(REGISTRY.items()):
            info = tarfile.TarInfo('sensors/' + name)
            info.size = len(data)
            archive.addfile(info, io.BytesIO(data))
    return stream.getvalue()


def abl_target(boot):
    # Model the board's missing-AVB-footer rejection, not signature verification. The parked
    # RAM installer is read-only and its session ends in fastboot.
    if boot[-64:-60] != b'AVBf':
        return 'fastboot'
    return 'installer' if boot.startswith(b'installer') else 'system'


def sha(data):
    return hashlib.sha256(data).hexdigest()


class FakeSerial:
    def __init__(self, table, version=None, fail_backup=False):
        self.table = table
        self.before = table
        self.commands = []
        self.files = {}
        self.version = version
        self.fail_backup = fail_backup
        self.live = {n: sealed_boot(n.encode()) for n in main.TRIPLET}
        for n in main.TRIPLET:
            self.files['/dev/disk/by-partlabel/' + n] = self.live[n]
            self.files['/run/linux/var/lib/erhai/switch/android/' + n.removesuffix('_a') + '.img'] = self.live[n]
        self.files['/run/esp/EFI/DARWIN/BOOT.BIN'] = b'old payload'
        self.files['/run/esp/EFI/DARWIN/VERSION'] = json.dumps(version).encode()
        self.files['/run/esp/' + sensors.PACK] = b'installed pack'
        self.files['/sys/firmware/fdt'] = FDT_12
        self.sensors_fail = False

    def close(self):
        pass

    def inspect(self):
        return ('MODEL=OnePlus Pad 2 Pro\nCMDLINE=oplusboot.prjname=24926 oplusboot.serialno=FIXTURE '
                'rdinit=/init erhai.installer=1\nSECTOR=4096\nTABLE\n' + captured(self.table) +
                '\nMOUNTS\nproc /proc proc rw 0 0\ntmpfs /run tmpfs rw 0 0\n')

    def run(self, command, **kwargs):
        self.commands.append(command)
        print('SERIAL ' + command)
        if command == 'installer-device inspect':
            return self.inspect()
        if command == 'installer-device boot-info':
            return '\n'.join(f'{n} {len(v)}\n{sha(v)}  /dev/disk/by-partlabel/{n}' for n, v in self.live.items())
        if command == 'installer-device version':
            return json.dumps(self.version)
        if command == 'installer-device sensors':
            if self.sensors_fail:
                # As Serial.run reports a nonzero exit, here the RAM installer's deadline.
                raise RuntimeError('SOC0 soc_id 639\nSensor read did not finish within 60 seconds\n')
            self.files['/run/sensors/persist.tar'] = registry_tar()
            return SOCINFO
        if command == f'if [ -f /run/esp/{sensors.PACK} ]; then echo present; fi':
            return 'present' if '/run/esp/' + sensors.PACK in self.files else ''
        if command.startswith('sgdisk --backup='):
            self.files['/run/gpt.bin'] = b'fixture-gpt-backup'
        elif command.startswith('sgdisk --load-backup='):
            self.table = self.before
        elif command.startswith('sgdisk --set-alignment='):
            parts = {p.number: p for p in self.table.parts}
            new = {}
            for arg in shlex.split(command)[2:-1]:
                option, value = arg.split('=', 1)
                fields = value.split(':')
                n = int(fields[0])
                if option == '--delete':
                    del parts[n]
                elif option == '--new':
                    new[n] = dict(number=n, first=int(fields[1]), last=int(fields[2]),
                                  guid=GUID, flags='0000000000000000')
                elif option in ('--typecode', '--change-name', '--partition-guid'):
                    key = {'--typecode': 'kind', '--change-name': 'name', '--partition-guid': 'guid'}[option]
                    new[n][key] = fields[1]
                elif option == '--attributes':
                    new[n]['flags'] = fields[-1].removeprefix('0x')
            parts.update({n: Partition(**p) for n, p in new.items()})
            self.table = replace(self.table, parts=[parts[n] for n in sorted(parts)])
        elif command.startswith('sgdisk --verify'):
            return 'No problems found. 1230 free sectors available.'
        elif command.startswith('sha256sum '):
            path = shlex.split(command)[1]
            name = path.removeprefix('/dev/disk/by-partlabel/')
            return sha(self.live[name] if name in self.live else self.files[path]) + '  ' + path
        elif command.startswith('cp /run/erhai-sensors.pack '):
            self.files['/run/esp/' + sensors.PACK] = self.files['/run/erhai-sensors.pack']
        elif command.startswith('cp /run/BOOT.NEW '):
            self.files['/run/esp/EFI/DARWIN/BOOT.BIN'] = self.files['/run/BOOT.NEW']
            self.files['/run/esp/EFI/DARWIN/VERSION'] = self.files['/run/VERSION.NEW']
        return ''

    def download(self, remote, local):
        self.commands.append('DOWNLOAD ' + remote)
        print('SERIAL base64 ' + remote + ' -> ' + str(local))
        name = remote.removeprefix('/dev/disk/by-partlabel/')
        data = self.live[name] if name in self.live else self.files[remote]
        Path(local).write_bytes(data[:-1] if self.fail_backup and 'boot_a' in remote else data)

    def upload(self, local, remote):
        self.commands.append('UPLOAD ' + remote)
        print('SERIAL upload ' + str(local) + ' -> ' + remote)
        self.files[remote] = Path(local).read_bytes()

    def reboot_bootloader(self):
        self.commands.append('reboot-bootloader')
        print('SERIAL reboot-bootloader')


class FakeFastboot:
    def __init__(self, serial):
        self.channel = serial
        self.base = ['fake-fastboot', '-s', SERIAL]
        self.commands = []

    def run(self, *args):
        self.commands.append(tuple(map(str, args)))
        print('HOST ' + shlex.join([*self.base, *map(str, args)]))
        if args[:1] == ('getvar',):
            name = args[1]
            value = {'current-slot': 'a', 'unlocked': 'yes', 'is-userspace': 'no'}.get(name)
            if name == 'partition-size:boot_a':
                value = hex(len(self.channel.live['boot_a']))
            elif name.startswith('partition-size:'):
                value = hex(self.channel.table.part(name.split(':', 1)[1]).size)
            return f'(bootloader) {name}: {value}\nOKAY'
        if args[:1] == ('boot',) and abl_target(self.channel.live['boot_a']) == 'fastboot':
            # This bootloader refuses `fastboot boot` while boot_a lacks an AVB footer.
            raise subprocess.CalledProcessError(1, args, "FAILED (remote: 'Failed to load/authenticate boot image: Load Error')")
        if args == ('erase', 'boot_a'):
            self.channel.live['boot_a'] = bytes(4096)
        if 'flash' in args and args[-2] == 'boot_a':
            self.channel.live['boot_a'] = Path(args[-1]).read_bytes()
        return 'OKAY'

    def variable(self, name):
        return self.run('getvar', name).split(': ', 1)[1].splitlines()[0]

    def flash(self, name, path):
        self.run('-S', '256M', 'flash', name, str(path))


class Acceptance(unittest.TestCase):
    def setUp(self):
        # Outside the checkout: the sensor pack generator refuses private output inside it.
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.bundle = self.root / 'bundle'
        self.bundle.mkdir()
        files = {}
        for role in ('installer', 'root', 'esp', 'payload', 'version', 'boot_macos', 'boot_dual'):
            path = self.bundle / role
            if role == 'esp':
                with path.open('wb') as stream:
                    boot = bytearray(4096)
                    struct.pack_into('<H', boot, 11, 4096)
                    struct.pack_into('<H', boot, 50, 6)
                    boot[82:90] = b'FAT32   '
                    stream.write(boot)
                    stream.seek(6 * 4096)
                    stream.write(boot)
                    stream.truncate(GIB)
            elif role == 'root':
                path.write_bytes(struct.pack('<IHHHHIIIIHHIII', MAGIC, 1, 0, 28, 12, 4096, 48 * GIB // 4096,
                                             1, 0, 0xCAC2, 0, 48 * GIB // 4096, 16, 0))
            else:
                sealed = role.startswith('boot_') or role == 'installer'
                data = (coexist(b'macos-new') if role == 'boot_dual' else
                        sealed_boot(b'installer rdinit=/init erhai.installer=1') if role == 'installer' else
                        sealed_boot(role.encode()) if sealed else role.encode())
                path.write_bytes(data)
            files[role] = dict(name=role, bytes=path.stat().st_size, sha256=main.digest(path))
        # The plain Ubuntu triplet the bundle's entry is built from: plain_ubuntu() and the fixture's other two.
        kernel = plain_ubuntu()[4096:4096 + struct.unpack_from('<I', plain_ubuntu(), 8)[0]]
        ubuntu = dict(kernelrelease='7.4.0-fixture', kernel_sha256=sha(kernel), os_version=0x1e0001a7,
                      cmdline='rdinit=/init erhai.root=PARTLABEL=linux_rootfs', boot_a=sha(plain_ubuntu()),
                      **{n: sha(sealed_boot(n.encode())) for n in ('init_boot_a', 'vendor_boot_a')})
        self.manifest = dict(format=1, version='test-new', root_bytes=48 * GIB, data_bytes=8 * GIB,
                             root_sha256='f' * 64, root_code_sha256='c' * 64, root_inputs_sha256='a' * 64,
                             memory_sha256=main.memory_identity(memory_record(FDT_12, self.root)),
                             files=files, ubuntu=ubuntu)
        (self.bundle / 'install.json').write_text(json.dumps(self.manifest))
        self.log = io.StringIO()

    def app(self, action='install', apply=False, layout='macos', table=None, fail=False):
        args = argparse.Namespace(serial=SERIAL, fastboot='fake-fastboot', bundle=self.bundle,
            installer_image=None, port=None, layout=layout, action=action, work=self.root / (action + layout),
            erase_android=apply and action != 'update', execute=apply and action == 'update',
            android_backup=None, backup=None)
        version = dict(version='test-old', root_sha256=self.manifest['root_sha256'], data_bytes=8 * GIB)
        serial = FakeSerial(table or original_table(), version=version, fail_backup=fail)
        fb = FakeFastboot(serial)
        app = main.Installer(args, fb, serial)
        app.reconnect = app.connect
        return app

    def run_app(self, app):
        with contextlib.redirect_stdout(self.log):
            app.connect()
            getattr(app, app.args.action.replace('-', '_'))()
        if LOG_DIR:
            (LOG_DIR / (self.id().split('.')[-1] + '.log')).write_text(self.log.getvalue())

    def writes(self, app):
        return [c for c in app.channel.commands if ('--setrw' in c or '--delete=' in c or
                '--load-backup=' in c or 'mount -t vfat -o rw' in c or c.startswith('cp /run/BOOT.NEW'))] + [
                c for c in app.fb.commands if 'flash' in c or 'erase' in c]

    def test_recorded_geometry_both_layouts(self):
        table = original_table()
        validate(table)
        for layout in ('macos', 'dual'):
            result = plan(table, layout, 48 * GIB, 50 * GIB)
            validate(result)
            self.assertEqual(result.part('userdata').first, table.part('userdata').first)
            self.assertEqual(result.part('userdata').guid, table.part('userdata').guid)
            self.assertEqual(result.parts[:14], table.parts[:14])
            self.assertEqual(result.part('userdata').size, CFG['android_gib'] * GIB)
            for a, b in zip(result.parts, result.parts[1:]):
                self.assertLess(a.last, b.first)
            self.assertTrue(all(p.first % ALIGN == 0 for p in result.parts[15:]))
            self.assertTrue(all(p.name in main.TYPES for p in result.parts[14:]))
            if layout == 'dual':
                linux = sum(p.size for p in result.parts if p.name.startswith('linux_'))
                macos = sum(p.size for p in result.parts if p.name.startswith('macos_'))
                self.assertLessEqual(abs(linux - macos), ALIGN * SECTOR)
            else:
                self.assertEqual(result.parts[-1].last, table.last)
        validate(stock_table())
        linux = replace(table, parts=table.parts[:16] + [replace(table.part('linux_data'), last=table.last)])
        validate(linux)

    def test_maximum_data_capacity(self):
        for layout, expected in [('dual', 168938), ('macos', 388052)]:
            self.assertEqual(data_capacity_mib(layout, 48 * GIB), expected)
            raw = self.root / 'root.img'
            with raw.open('wb') as stream:
                stream.truncate(48 * GIB)
            result = subprocess.run([sys.executable, str(REPO / 'tools/installer-pack'),
                '--root', str(raw), '--layout', layout, '--print-data-size-mib'],
                check=True, capture_output=True, text=True)
            self.assertEqual(int(result.stdout), expected)
            for root in (48 * GIB, 23 * GIB + SECTOR):
                capacity = data_capacity_mib(layout, root)
                plan(original_table(), layout, root, capacity * 1024 ** 2)
                with self.assertRaisesRegex(ValueError, 'Data overlay'):
                    plan(original_table(), layout, root, (capacity + 1) * 1024 ** 2)

    def test_reset_and_resume_at_each_post_gpt_operation(self):
        # Crash after every serial/fastboot operation from the GPT write through
        # the data flash, including geometry checks and either erase. A reset
        # loses the host's ACK and may therefore repeat the interrupted action.
        # Image conversion and digests are exercised by the ordinary install
        # cases; fault injection here isolates transaction ordering.
        with contextlib.ExitStack() as stack:
            stack.enter_context(patch.object(main, 'encode', return_value=None))
            stack.enter_context(patch.object(main.Installer, 'verify_files', return_value=None))
            self.addCleanup(stack.pop_all().close)
        class Reset(Exception):
            pass
        for layout in ('dual', 'macos'):
            reference = self.app(apply=True, layout=layout)
            events = []
            def instrument(app, crash_at=None):
                active = False
                count = 0
                def wrap(original):
                    def call(*args, **kwargs):
                        nonlocal active, count
                        result = original(*args, **kwargs)
                        command = str(args[0]) if args else ''
                        if command.startswith('sgdisk --set-alignment='):
                            active = True
                        if active:
                            # ABL model: a final boot can start only after every
                            # data operation is durable on the device.
                            boot = app.channel.live['boot_a']
                            if abl_target(boot) != 'installer':
                                self.assertEqual(app.state['completed'][:6], [
                                    'erase:userdata', 'erase:metadata', 'flash:macos_esp',
                                    'flash:macos_root', 'flash:macos_data', 'sensors:macos_esp'])
                                active = False
                            else:
                                count += 1
                                if crash_at is None:
                                    events.append(args)
                                elif count == crash_at:
                                    raise Reset()
                        return result
                    return call
                app.channel.run = wrap(app.channel.run)
                app.channel.reboot_bootloader = wrap(app.channel.reboot_bootloader)
                app.fb.run = wrap(app.fb.run)
            instrument(reference)
            self.run_app(reference)
            print(f'{layout}: {len(events)} reset boundaries', file=sys.stderr)
            import shutil
            shutil.rmtree(reference.work)
            for point in range(1, len(events) + 1):
                with self.subTest(layout=layout, point=point):
                    app = self.app(apply=True, layout=layout)
                    instrument(app, point)
                    with self.assertRaises(Reset):
                        self.run_app(app)
                    self.assertEqual(abl_target(app.channel.live['boot_a']), 'installer')
                    resumed = self.app(action='resume', apply=True, table=app.channel.table)
                    resumed.args.work = app.work
                    resumed.work = app.work
                    resumed.channel.live['boot_a'] = app.channel.live['boot_a']
                    self.run_app(resumed)
                    expected = resumed.file('installer' if layout == 'dual' else 'boot_macos').read_bytes()
                    self.assertEqual(resumed.channel.live['boot_a'], expected)
                    self.assertFalse(any('--delete=' in c for c in resumed.channel.commands))
                    self.assertFalse(any('DOWNLOAD' in c for c in resumed.channel.commands))
                    self.assertEqual(resumed.channel.files['/run/esp/' + sensors.PACK],
                                     (app.work / 'sensors/erhai-sensors.pack').read_bytes())
                    shutil.rmtree(app.work)

    def test_resume_rejects_changed_table_and_bundle(self):
        app = self.app(apply=True, layout='dual')
        self.run_app(app)
        for table in (original_table(), replace(app.channel.table, guid='BAD')):
            resumed = self.app(action='resume', apply=True, table=table)
            resumed.work = app.work
            with self.assertRaisesRegex(ValueError, 'Live GPT differs'):
                self.run_app(resumed)
            self.assertFalse(self.writes(resumed))
        (self.bundle / 'install.json').write_text(json.dumps(self.manifest) + ' ')
        resumed = self.app(action='resume', apply=True, table=app.channel.table)
        resumed.work = app.work
        with self.assertRaisesRegex(ValueError, 'original tablet and bundle'):
            self.run_app(resumed)
        self.assertFalse(self.writes(resumed))

    def test_reject_unknown_and_wrong_guids(self):
        table = original_table()
        for bad in (replace(table, sectors=table.sectors + 1),
                    replace(table, parts=[replace(table.parts[0], first=8)] + table.parts[1:]),
                    replace(table, parts=table.parts[:-1] + [replace(table.parts[-1], kind=GUID)]),
                    replace(table, parts=table.parts[:-1] + [replace(table.parts[-1], name='other_data')])):
            with self.assertRaises(ValueError):
                plan(bad, 'dual', 48 * GIB, 50 * GIB)
        with self.assertRaisesRegex(ValueError, 'Data overlay'):
            plan(table, 'dual', 48 * GIB, 400 * GIB)

    def test_swapped_ab_vbmeta_type_guids(self):
        table = stock_table()
        swapped = list(table.parts)
        swapped[5], swapped[6] = replace(swapped[5], kind=swapped[6].kind), replace(swapped[6], kind=swapped[5].kind)
        swapped[7], swapped[8] = replace(swapped[7], kind=swapped[8].kind), replace(swapped[8], kind=swapped[7].kind)
        swapped_table = replace(table, parts=swapped)
        self.assertEqual(validate(swapped_table), 'stock')
        result = plan(swapped_table, 'macos', 48 * GIB, 50 * GIB)
        self.assertEqual(result.parts[:14], swapped_table.parts[:14])
        # Duplicate or foreign GUIDs on the pair must still be rejected.
        dup = list(table.parts)
        dup[5] = replace(dup[5], kind=dup[6].kind)
        with self.assertRaisesRegex(ValueError, 'Protected partition 6/7'):
            validate(replace(table, parts=dup))
        foreign = list(table.parts)
        foreign[5] = replace(foreign[5], kind=GUID)
        with self.assertRaisesRegex(ValueError, 'Protected partition 6/7'):
            validate(replace(table, parts=foreign))

    def test_macos_install(self):
        app = self.app(apply=True, table=stock_table())
        self.run_app(app)
        self.assertTrue((app.work / 'backup/android/boot_a.img').is_file())
        targets = [c[-2] for c in app.fb.commands if 'flash' in c]
        self.assertEqual(targets, ['boot_a', 'macos_esp', 'macos_root', 'macos_data', 'boot_a'])
        self.assertEqual(app.fb.commands[-1], ('reboot',))

    def test_dual_install(self):
        app = self.app(apply=True, layout='dual')
        self.run_app(app)
        self.assertIn('installer-device android-archive', app.channel.commands)
        self.assertNotIn(('reboot',), app.fb.commands)
        self.assertIn('--phase install --erase-linux', self.log.getvalue())
        installer = app.file('installer').read_bytes()
        self.assertEqual(app.channel.live['boot_a'], installer)
        self.assertEqual([c[-1] for c in app.fb.commands if 'flash' in c and c[-2] == 'boot_a'],
                         [str(app.file('installer'))])

    def test_unparked_boot_stops_before_the_table_changes(self):
        app = self.app(apply=True, layout='dual')
        run = app.fb.run
        app.fb.run = lambda *args: None if 'flash' in args and args[-2] == 'boot_a' else run(*args)
        with self.assertRaisesRegex(ValueError, 'does not hold the RAM installer'):
            self.run_app(app)
        self.assertFalse(any('--setrw' in c or '--delete=' in c for c in app.channel.commands))

    def test_unreadable_boot_stops_before_the_table_changes(self):
        app = self.app(apply=True, layout='dual')
        run = app.channel.run
        app.channel.run = lambda command, **kw: ("sha256sum: can't open '/dev/disk/by-partlabel/boot_a'\n"
                                                 if command == 'sha256sum /dev/disk/by-partlabel/boot_a' else run(command, **kw))
        with self.assertRaisesRegex(ValueError, 'does not hold the RAM installer'):
            self.run_app(app)
        self.assertFalse(any('--setrw' in c or '--delete=' in c for c in app.channel.commands))

    def test_unsealed_installer_stops_before_any_write(self):
        app = self.app(apply=True, layout='dual')
        app.args.installer_image = self.root / 'unsealed.img'
        app.args.installer_image.write_bytes(b'installer'.ljust(4096, b'\0'))
        with self.assertRaisesRegex(ValueError, 'must be AVB sealed'):
            self.run_app(app)
        self.assertFalse(self.writes(app))

    def test_rerun_after_parking_refuses_the_installer_as_android(self):
        # A run that parked the RAM installer in boot_a and stopped before the table changed leaves a stock table.
        first = self.app(apply=True, table=stock_table())
        run = first.channel.run
        def disconnect(command, **kw):
            if command.startswith('blockdev --setrw'):
                raise TimeoutError('Serial response timed out')
            return run(command, **kw)
        first.channel.run = disconnect
        with self.assertRaises(TimeoutError):
            self.run_app(first)
        self.assertEqual(abl_target(first.channel.live['boot_a']), 'installer')
        self.assertEqual(first.channel.table, stock_table())
        originals = {n: (first.work / 'backup/android' / (n + '.img')).read_bytes() for n in main.TRIPLET}
        # Run again in a new directory: the installer in boot_a must not become the Android backup.
        second = self.app(apply=True, table=stock_table())
        second.args.work = second.work = self.root / 'second'
        second.channel.live = dict(first.channel.live)
        with self.assertRaisesRegex(ValueError, 'RAM installer .* not the original Android boot.*--android-backup'):
            self.run_app(second)
        self.assertFalse(self.writes(second))
        self.assertFalse((second.work / 'backup/android/boot_a.img').exists())
        # With the earlier run's Android backup it installs, and keeps the original triplet.
        third = self.app(apply=True, table=stock_table())
        third.args.work = third.work = self.root / 'third'
        third.args.android_backup = first.work / 'backup/android'
        third.channel.live = dict(first.channel.live)
        self.run_app(third)
        for name in main.TRIPLET:
            self.assertEqual((third.work / 'backup/android' / (name + '.img')).read_bytes(), originals[name])
            self.assertEqual(originals[name], sealed_boot(name.encode()))

    def test_another_memory_map_stops_before_any_write(self):
        for action, layout in (('install', 'macos'), ('install', 'dual'), ('update', 'dual')):
            with self.subTest(action=action, layout=layout):
                app = self.app(action=action, apply=True, layout=layout, table=stock_table() if layout == 'macos' else None)
                app.args.work = app.work = self.root / f'memory-{action}-{layout}'
                app.channel.files['/sys/firmware/fdt'] = FDT_16
                app.channel.live['boot_a'] = app.file('boot_dual').read_bytes()
                with self.assertRaisesRegex(ValueError, 'different memory map'):
                    self.run_app(app)
                self.assertFalse(self.writes(app))
                self.assertFalse(app.work.exists())
                self.assertEqual(app.channel.commands[-1], 'DOWNLOAD /sys/firmware/fdt')
        # A bundle without the record is refused as well; the saved map and the live tree give one identity.
        del self.manifest['memory_sha256']
        (self.bundle / 'install.json').write_text(json.dumps(self.manifest))
        with self.assertRaisesRegex(ValueError, 'does not record the memory map'):
            self.run_app(self.app(apply=True))
        saved = self.root / 'erhai-memory.json'
        main.save_json(saved, memory_record(FDT_16, self.root))
        self.assertEqual(main.memory_identity(json.loads(saved.read_text())),
                         main.memory_identity(memory_record(FDT_16, self.root)))
        self.assertNotEqual(main.memory_identity(memory_record(FDT_16, self.root)),
                            main.memory_identity(memory_record(FDT_12, self.root)))

    def test_dual_install_with_host_android_backup(self):
        app = self.app(apply=True, layout='dual')
        backup = self.root / 'android-backup'
        backup.mkdir()
        for name, data in app.channel.live.items():
            (backup / (name + '.img')).write_bytes(data)
        app.args.android_backup = backup
        self.run_app(app)
        self.assertNotIn('installer-device android-archive', app.channel.commands)
        for name in main.TRIPLET:
            self.assertEqual((app.args.work / 'backup/android' / (name + '.img')).read_bytes(), (backup / (name + '.img')).read_bytes())

    def test_backup_failure_stops_all_writes(self):
        app = self.app(apply=True, fail=True)
        with self.assertRaisesRegex(ValueError, 'Incomplete boot_a backup'):
            self.run_app(app)
        self.assertFalse(self.writes(app))

    def test_default_install_and_update_read_only(self):
        for layout in ('macos', 'dual'):
            app = self.app(layout=layout)
            self.run_app(app)
            self.assertFalse(self.writes(app))
            self.assertFalse(app.work.exists())
        app = self.app(action='update')
        self.run_app(app)
        self.assertFalse(self.writes(app))

    def test_update_keeps_data_and_root(self):
        app = self.app(action='update', apply=True)
        app.channel.live['boot_a'] = coexist(b'macos-old')
        self.run_app(app)
        writes = self.writes(app)
        self.assertTrue(writes)
        self.assertNotIn('macos_root', str(writes))
        self.assertNotIn('macos_data', str(writes))
        self.assertNotIn('erase', str(app.fb.commands))
        self.assertEqual([c[-2] for c in app.fb.commands if 'flash' in c], ['boot_a'])

    def test_update_changes_the_project_image_and_keeps_data(self):
        # The project's components are part of BOOT.BIN: a new image arrives with the payload alone, whether the
        # installed bundle had an older image or predates the image (its components then sit in the Data volume).
        for i, before in enumerate(('b' * 64, None)):
            self.manifest['project_sha256'] = 'a' * 64
            (self.bundle / 'install.json').write_text(json.dumps(self.manifest))
            app = self.app(action='update', apply=True)
            app.args.work = app.work = self.root / f'update-project-{i}'
            if before:
                app.channel.version['project_sha256'] = before
            app.channel.live['boot_a'] = app.file('boot_dual').read_bytes()
            self.run_app(app)
            writes = self.writes(app)
            self.assertTrue(writes)
            self.assertNotIn('macos_root', str(writes))
            self.assertNotIn('macos_data', str(writes))
            self.assertFalse(app.fb.commands and any('flash' in c or 'erase' in c for c in app.fb.commands))
            self.assertEqual(app.channel.files['/run/esp/EFI/DARWIN/BOOT.BIN'], app.file('payload').read_bytes())
            self.assertEqual(app.channel.files['/run/esp/EFI/DARWIN/VERSION'], app.file('version').read_bytes())
            self.assertIn('Project image: ' + (before or 'none'), self.log.getvalue())

    def test_update_refuses_a_foreign_boot(self):
        # A plain Ubuntu boot after a kernel upgrade, another kernel's entry, or Android after a switch.
        for i, live in enumerate((sealed_boot(b'ANDROID!plain'), coexist(b'macos-old', linux=b'other'))):
            app = self.app(action='update', apply=True)
            app.args.work = app.work = self.root / f'update-foreign-{i}'
            app.channel.live['boot_a'] = live
            with self.assertRaisesRegex(ValueError, 'does not hold the Ubuntu'):
                self.run_app(app)
            self.assertFalse(self.writes(app))

    def test_update_unchanged_boot_skips_flash(self):
        app = self.app(action='update', apply=True)
        app.channel.live['boot_a'] = app.file('boot_dual').read_bytes()
        self.run_app(app)
        self.assertFalse(any('flash' in c for c in app.fb.commands))

    def test_sensor_pack_equals_the_generator_output(self):
        # Reference: the generator on Android's copy of persist/sensors and soc0, with the stock configuration.
        reference = self.root / 'reference'
        for name, data in REGISTRY.items():
            (reference / 'persist/sensors' / name).parent.mkdir(parents=True, exist_ok=True)
            (reference / 'persist/sensors' / name).write_bytes(data)
        (reference / 'soc0').mkdir()
        for name, data in ANDROID_SOC0.items():
            (reference / 'soc0' / name).write_bytes(data)
        shutil.copytree(sensors.ROM, reference / 'rom', ignore=shutil.ignore_patterns('*.license'))
        subprocess.run([sys.executable, '-I', str(sensors.GENERATOR), '--rom-config', reference / 'rom',
                        '--persist', reference / 'persist/sensors', '--soc0', reference / 'soc0',
                        '--out', reference / 'erhai-sensors.pack'], check=True, capture_output=True)
        expected = (reference / 'erhai-sensors.pack').read_bytes()
        for layout in ('macos', 'dual'):
            app = self.app(apply=True, layout=layout, table=stock_table() if layout == 'macos' else None)
            self.run_app(app)
            self.assertEqual(app.channel.files['/run/esp/' + sensors.PACK], expected)
            self.assertIn('blockdev --setro /dev/disk/by-partlabel/persist', (REPO / 'boot/installer/device').read_text())
            # Read before the first write, written after the data and before the final boot.
            commands = app.channel.commands
            self.assertLess(commands.index('installer-device sensors'), commands.index('sgdisk --backup=/run/gpt.bin /dev/sda'))
            flashes = [c[-2] for c in app.fb.commands if 'flash' in c]
            self.assertEqual(flashes[-1], 'boot_a' if layout == 'macos' else 'macos_data')

    def test_install_continues_without_a_sensor_pack(self):
        for layout in ('macos', 'dual'):
            with self.subTest(layout=layout):
                self.log = io.StringIO()
                app = self.app(apply=True, layout=layout, table=stock_table() if layout == 'macos' else None)
                app.args.work = app.work = self.root / f'no-sensors-{layout}'
                app.channel.sensors_fail = True
                del app.channel.files['/run/esp/' + sensors.PACK]
                self.run_app(app)
                targets = [c[-2] for c in app.fb.commands if 'flash' in c]
                self.assertEqual(targets, ['boot_a', 'macos_esp', 'macos_root', 'macos_data'] +
                                 (['boot_a'] if layout == 'macos' else []))
                self.assertNotIn('sensors:macos_esp', app.state['completed'])
                self.assertNotIn('/run/esp/' + sensors.PACK, app.channel.files)
                self.assertFalse(any('erhai-sensors.pack' in c for c in app.channel.commands))
                log = self.log.getvalue()
                self.assertIn('No sensor pack was built: SOC0 soc_id 639 Sensor read did not finish', log)
                self.assertIn('automatic brightness and automatic rotation stay off', log)
                self.assertIn('WARNING   python3 tools/install update --serial FIXTURE --bundle', log)

    def test_update_adds_a_missing_sensor_pack(self):
        for fail in (False, True):
            with self.subTest(fail=fail):
                self.log = io.StringIO()
                app = self.app(action='update', apply=True, layout='dual')
                app.args.work = app.work = self.root / f'update-pack-{fail}'
                app.channel.live['boot_a'] = app.file('boot_dual').read_bytes()
                del app.channel.files['/run/esp/' + sensors.PACK]
                app.channel.sensors_fail = fail
                self.run_app(app)
                # The boot payload is updated either way; the pack only when it could be built.
                self.assertEqual(app.channel.files['/run/esp/EFI/DARWIN/BOOT.BIN'], app.file('payload').read_bytes())
                if fail:
                    self.assertNotIn('/run/esp/' + sensors.PACK, app.channel.files)
                    self.assertIn('No sensor pack was built', self.log.getvalue())
                else:
                    self.assertEqual(app.channel.files['/run/esp/' + sensors.PACK],
                                     (app.work / 'sensors/erhai-sensors.pack').read_bytes())
                self.assertEqual(app.fb.commands[-1], ('reboot',))

    def test_update_writes_the_entry_over_its_plain_ubuntu(self):
        # After the Linux installer: boot_a is the plain Ubuntu the entry is built from; the ESP is current.
        app = self.app(action='update', apply=True, layout='dual')
        app.channel.live['boot_a'] = plain_ubuntu()
        app.channel.files['/run/esp/EFI/DARWIN/BOOT.BIN'] = app.file('payload').read_bytes()
        app.channel.files['/run/esp/EFI/DARWIN/VERSION'] = app.file('version').read_bytes()
        self.run_app(app)
        self.assertEqual(app.channel.live['boot_a'], app.file('boot_dual').read_bytes())
        run, = (app.work / 'update-backup').iterdir()
        self.assertEqual((run / 'boot_a.img').read_bytes(), plain_ubuntu())
        self.assertEqual([c[-2] for c in app.fb.commands if 'flash' in c], ['boot_a'])
        # Read back from the RAM installer after the write; the unchanged ESP is neither copied nor written.
        flash = next(i for i, c in enumerate(app.fb.commands) if 'flash' in c)
        self.assertIn('boot', [c[0] for c in app.fb.commands[flash:]])
        self.assertEqual(app.channel.commands.count('sha256sum /dev/disk/by-partlabel/boot_a'), 1)
        self.assertFalse(any('vfat -o rw' in c or 'DOWNLOAD /run/esp' in c for c in app.channel.commands))
        self.assertEqual(app.fb.commands[-1], ('reboot',))

    def test_update_names_what_differs_from_its_ubuntu(self):
        android = sealed_boot(b'Android kernel'.ljust(64, b'\0'))
        cases = [(plain_ubuntu(kernel=b'Linux version 7.5.0-newer (builder@host) #1 SMP'), {}, 'kernel: boot_a holds 7.5.0-newer'),
                 (plain_ubuntu(cmdline=b'rdinit=/init quiet'), {}, 'command line'),
                 (plain_ubuntu(os_version=0x1e0001a8), {}, 'OS version'),
                 (plain_ubuntu(), {'init_boot_a': sealed_boot(b'other')}, 'init_boot_a .generic ramdisk.'),
                 (plain_ubuntu(), {'vendor_boot_a': sealed_boot(b'other')}, 'vendor_boot_a .vendor ramdisk and DTB.'),
                 (plain_ubuntu()[:-64] + b'AVBf' + bytes(59) + b'x', {}, 'rest of the image'),
                 (android, {}, 'neither a combined entry'),
                 (coexist(b'macos-old', linux=b'other'), {}, 'kernel of the Ubuntu in boot_a')]
        for i, (boot, others, message) in enumerate(cases):
            with self.subTest(message):
                app = self.app(action='update', apply=True, layout='dual')
                app.args.work = app.work = self.root / f'update-differs-{i}'
                app.channel.live.update(others, boot_a=boot)
                with self.assertRaisesRegex(ValueError, message):
                    self.run_app(app)
                self.assertFalse(self.writes(app))

    def test_execute_switch(self):
        base = ['--serial', SERIAL, '--bundle', str(self.bundle), '--work', str(self.root / 'cli')]
        for argv in (['update', *base, '--execute'], ['update', *base, '--erase-android']):
            with patch.object(main, 'Installer') as installer:
                main.cli(argv)
            args = installer.call_args[0][0]
            self.assertTrue(args.execute or args.erase_android)
        for argv in (['install', *base, '--execute'], ['resume', *base, '--execute'], ['inspect', *base, '--execute']):
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                main.cli(argv)

    def test_update_matches_the_system_volume_by_code(self):
        # VERSION with a code identity compares it, and the input identity when both have one; a VERSION from before
        # the code identity compares the image digest.
        cases = [(dict(root_sha256='e' * 64, root_code_sha256='c' * 64), None),
                 (dict(root_sha256='e' * 64, root_code_sha256='c' * 64, root_inputs_sha256='a' * 64), None),
                 (dict(root_sha256='e' * 64, root_code_sha256='c' * 64, root_inputs_sha256='b' * 64),
                  'built from other inputs'),
                 (dict(root_sha256='f' * 64, root_code_sha256='d' * 64), 'programs on the installed system volume differ'),
                 (dict(root_sha256='f' * 64), None),
                 (dict(root_sha256='e' * 64), 'root_sha256; installed before code identities')]
        for i, (installed, refusal) in enumerate(cases):
            with self.subTest(installed=installed):
                app = self.app(action='update', apply=True)
                app.args.work = app.work = self.root / f'update-code-{i}'
                app.channel.version = dict(installed, version='test-old', data_bytes=8 * GIB)
                app.channel.live['boot_a'] = app.file('boot_dual').read_bytes()
                if refusal:
                    with self.assertRaisesRegex(ValueError, refusal + '.*reinstall the system volume'):
                        self.run_app(app)
                    self.assertFalse(self.writes(app))
                else:
                    self.run_app(app)
                    self.assertEqual(app.channel.files['/run/esp/EFI/DARWIN/BOOT.BIN'], app.file('payload').read_bytes())

    def test_root_code_identity(self):
        pack = runpy.run_path(str(REPO / 'tools/installer-pack'))
        root = self.root / 'volumes/root.img'
        root.parent.mkdir()
        root.write_bytes(b'apfs')
        records = [dict(path='/image/OS/b', cpu=1, subtype=2, filetype=2, hash_type=2, cdhash='11'),
                   dict(path='/image/OS/a', cpu=1, subtype=3, filetype=2, hash_type=2, cdhash='22'),
                   dict(path='/image/OS/a', cpu=1, subtype=2, filetype=6, hash_type=2, cdhash='33')]
        st = root.stat()
        inventory = root.parent / 'root-inventory.json'
        inventory.write_text(json.dumps(dict(root_stat=[st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns], records=records)))
        expected = hashlib.sha256(json.dumps([records[2], records[1], records[0]], sort_keys=True,
                                             separators=(',', ':')).encode()).hexdigest()
        self.assertEqual(pack['root_code'](root), expected)
        os.utime(root, ns=(st.st_atime_ns, st.st_mtime_ns + 1))
        with self.assertRaisesRegex(ValueError, 'does not describe this root.img'):
            pack['root_code'](root)

    def test_restore_and_readonly_restore(self):
        app = self.app(apply=True)
        self.run_app(app)
        after = app.channel.table
        for apply in (False, True):
            restore = self.app(action='restore-android', apply=apply, table=after)
            restore.args.backup = app.work / 'backup'
            restore.channel.before = original_table()
            self.run_app(restore)
            if not apply:
                self.assertFalse(self.writes(restore))
            else:
                self.assertEqual(restore.channel.table, original_table())
                self.assertEqual([c[-2] for c in restore.fb.commands if 'flash' in c],
                                 ['boot_a', 'init_boot_a', 'vendor_boot_a', 'boot_a'])


class EmptyOverlay(unittest.TestCase):
    def test_zeroes_the_header_block_the_driver_uses(self):
        """The driver puts its store window at the end of the partition; the blank image must clear that header block."""
        import struct, tempfile
        with tempfile.TemporaryDirectory() as directory:
            image = Path(directory) / 'data.sparse'
            partition, data = 45346811 * 4096, 45345280 * 4096      # this tablet's dual layout: header at block 146
            empty_overlay(image, partition, data)
            raw = image.read_bytes()
            self.assertEqual(logical_size(image), partition)
            offset, block, fills = 28, 0, []
            for _ in range(struct.unpack_from('<I', raw, 20)[0]):
                kind, _, count, size = struct.unpack_from('<HHII', raw, offset)
                if kind == 0xCAC2:
                    self.assertEqual(struct.unpack_from('<I', raw, offset + 12)[0], 0)
                    fills.append((block, count))
                block += count
                offset += size
            self.assertEqual(block, partition // 4096)
            self.assertEqual(fills, [(0, 1), (146, 1)])
            with self.assertRaises(ValueError):
                empty_overlay(image, 4096 * 10, 4096 * 10)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--recorded-gpt', type=Path, help='Private sgdisk/lsblk capture; never copied into source')
    parser.add_argument('--logs', type=Path)
    args, remaining = parser.parse_known_args()
    RECORDED = args.recorded_gpt
    LOG_DIR = args.logs
    if LOG_DIR:
        LOG_DIR.mkdir(parents=True, exist_ok=True)
    (REPO / 'out').mkdir(exist_ok=True)
    unittest.main(argv=[sys.argv[0], *remaining])
