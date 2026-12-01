# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-mainline
# 0d1d32e870c94e5aff06f5b5b01aa5f3372ceaaf, tools/prepare-dualboot.py (adapted).
"""Read sgdisk reports and plan the supported board layouts. No device IO."""
import re
import runpy
import tomllib
from dataclasses import dataclass, replace
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
CFG = tomllib.loads((REPO / 'boards/erhai/board.toml').read_text())['installer']
SECTOR = CFG['sector_bytes']
MIB = 1024 ** 2
GIB = 1024 ** 3
ALIGN = CFG['alignment_bytes'] // SECTOR
MIN_DISK_SECTORS = 180 * GIB // SECTOR
DISK_PRESETS = {256: 60817408, 512: CFG['disk_sectors']}
APFS = '7C3457EF-0000-11AA-AA11-00306543ECAC'
EFI = 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B'
LINUX = '0FC63DAF-8483-4772-8E79-3D69D8477DE4'
ANDROID = '1B81E7E6-F50D-419B-A739-2AEEF8DA3335'
# Project-defined fixed GPT type GUID for the dedicated macOS NVRAM partition (RFC 4122 v4).
NVRAM = '7E0056A9-C6BC-4A77-BDBA-D5535F1C827B'
ESP_NAME = 'macos_esp'
NVRAM_NAME = 'macos_nvram'
LINUX_ROOTFS_NAME = 'linux_rootfs'
LAYOUT_SYSTEMS = runpy.run_path(str(REPO / 'boot/menu/config.py'))['LAYOUTS']
LAYOUTS = tuple(LAYOUT_SYSTEMS)
TYPES = {'userdata': ANDROID, LINUX_ROOTFS_NAME: LINUX, 'linux_data': LINUX,
         ESP_NAME: EFI, NVRAM_NAME: NVRAM, 'macos_root': APFS, 'macos_data': APFS}


def need(condition, message):
    if not condition:
        raise ValueError(message)


def align(n):
    return (n + ALIGN - 1) // ALIGN * ALIGN


@dataclass(frozen=True)
class Partition:
    number: int
    first: int
    last: int
    name: str
    kind: str
    guid: str
    flags: str = '0000000000000000'

    @property
    def size(self):
        return (self.last - self.first + 1) * SECTOR


@dataclass
class Table:
    sectors: int
    last: int
    guid: str
    parts: list

    def part(self, name):
        found = [p for p in self.parts if p.name == name]
        need(len(found) == 1, f'Expected exactly one {name} partition')
        return found[0]


def parse(text):
    """Accept print + info records, optionally followed by a lsblk capture."""
    def field(pattern, source=text):
        match = re.search(pattern, source, re.M)
        need(match is not None, f'Missing sgdisk field: {pattern}')
        return match[1]
    sectors = int(field(r'Disk \S+: (\d+) sectors'))
    sector = int(field(r'Sector size \(logical/physical\): (\d+)/'))
    need(sector == SECTOR, 'Expected 4096-byte logical sectors')
    last = int(field(r'last usable sector is (\d+)'))
    guid = field(r'Disk identifier \(GUID\): ([A-Fa-f0-9-]+)').upper()
    rows = re.findall(r'^\s*(\d+)\s+(\d+)\s+(\d+)\s+.*?\s+[0-9A-Fa-f]{4}\s+(\S+)\s*$', text, re.M)
    infos = {}
    for match in re.finditer(r'Partition GUID code: ([\s\S]*?)(?=Partition GUID code:|\Z)', text):
        info = 'Partition GUID code: ' + match[1]
        name = field(r"Partition name: '([^']+)'", info)
        infos[name] = (field(r'Partition GUID code: ([A-Fa-f0-9-]+)', info).upper(),
                       field(r'Partition unique GUID: ([A-Fa-f0-9-]+)', info).upper(),
                       field(r'Attribute flags: ([A-Fa-f0-9]+)', info))
    # Recorded lsblk output can supply identities for the protected prefix.
    for line in text.splitlines():
        m = re.search(r'\b(sda\d+)\s+\d+\s+4096\s+(\S+)\s+([a-fA-F0-9-]{36})\s+([a-fA-F0-9-]{36})', line)
        if m and m[2] not in infos:
            infos[m[2]] = (m[3].upper(), m[4].upper(), '0000000000000000')
    parts = []
    for n, start, end, name in rows:
        need(name in infos, f'Missing partition identity for {name}')
        parts.append(Partition(int(n), int(start), int(end), name, *infos[name]))
    return Table(sectors, last, guid, parts)


def validate(table):
    need(table.sectors >= MIN_DISK_SECTORS and table.last == table.sectors - 6,
         'Only supported UFS disk geometries (>= 256 GB) are accepted')
    need([p.number for p in table.parts] == list(range(1, len(table.parts) + 1)), 'Unexpected partition numbering')
    need(len({p.name for p in table.parts}) == len(table.parts), 'Duplicate partition names')
    protected = CFG['protected']
    need(len(table.parts) >= len(protected), 'Missing protected partitions')
    i = 0
    while i < len(protected):
        part, fixed = table.parts[i], protected[i]
        if (i + 1 < len(protected) and fixed['name'].endswith('_a') and
                protected[i + 1]['name'] == fixed['name'][:-2] + '_b'):
            part_b, fixed_b = table.parts[i + 1], protected[i + 1]
            need((part.number, part.first, part.last, part.name) ==
                 (fixed['number'], fixed['first'], fixed['last'], fixed['name']),
                 f'Protected partition {part.number} differs from the supported layout')
            need((part_b.number, part_b.first, part_b.last, part_b.name) ==
                 (fixed_b['number'], fixed_b['first'], fixed_b['last'], fixed_b['name']),
                 f'Protected partition {part_b.number} differs from the supported layout')
            need(sorted((part.kind, part_b.kind)) == sorted((fixed['type'], fixed_b['type'])),
                 f'Protected partition {part.number}/{part_b.number} type differs from the supported layout')
            i += 2
            continue
        need((part.number, part.first, part.last, part.name, part.kind) ==
             (fixed['number'], fixed['first'], fixed['last'], fixed['name'], fixed['type']),
             f'Protected partition {part.number} differs from the supported layout')
        i += 1
    need(len(table.parts) >= 15, 'Missing userdata')
    data = table.part('userdata')
    need(data.number == 15 and data.first == CFG['userdata_first_lba'] and data.kind == ANDROID,
         'userdata identity or start differs')
    for a, b in zip(table.parts, table.parts[1:]):
        need(a.first <= a.last < b.first, 'Overlapping or out-of-order partitions')
    need(table.parts[-1].last <= table.last, 'Partition exceeds the disk')
    tail = table.parts[15:]
    names = [p.name for p in tail]
    if not tail:
        need(data.last == table.last, 'Unrecognized stock userdata length')
        return 'stock'
    need(names in (['linux_rootfs', 'linux_data'],
                   ['macos_esp', 'macos_root', 'macos_data'],
                   ['macos_esp', NVRAM_NAME, 'macos_root', 'macos_data'],
                   ['linux_rootfs', 'linux_data', 'macos_esp', 'macos_root', 'macos_data'],
                   ['linux_rootfs', 'linux_data', 'macos_esp', NVRAM_NAME, 'macos_root', 'macos_data']),
         'Unrecognized partition layout')
    need(data.size % GIB == 0 and CFG['android_gib'] * GIB <= data.size,
         'Unrecognized Android allocation')
    need(tail[0].first == align(data.last + 1) and tail[-1].last == table.last,
         'Unrecognized layout endpoints')
    for i, part in enumerate(tail):
        need(part.kind == TYPES[part.name], f'Wrong type for {part.name}')
        need(part.first % ALIGN == 0, f'Unaligned {part.name}')
        if i:
            need(part.first == tail[i-1].last + 1, 'Gaps in system allocation')
    if names[0] == 'linux_rootfs':
        need(tail[0].size == CFG['linux_root_gib'] * GIB, 'Unexpected Linux root size')
    if 'macos_esp' in names:
        need(table.part('macos_esp').size == GIB, 'Unexpected ESP size')
        if NVRAM_NAME in names:
            need(table.part(NVRAM_NAME).size == CFG['macos_nvram_mib'] * MIB, 'Unexpected NVRAM size')
        need(table.part('macos_root').size % (ALIGN * SECTOR) == 0, 'Unexpected macOS root size')
    if names == ['linux_rootfs', 'linux_data']:
        return 'linux'
    if names in (['linux_rootfs', 'linux_data', 'macos_esp', 'macos_root', 'macos_data'],
                 ['linux_rootfs', 'linux_data', 'macos_esp', NVRAM_NAME, 'macos_root', 'macos_data']):
        legacy = (NVRAM_NAME not in names and data.size == 200 * GIB and
                  table.part('linux_data').size == 100 * GIB and table.part('macos_root').size == 48 * GIB)
        current = (tail[0].size == CFG['linux_root_gib'] * GIB and
                   table.part('linux_data').size >= ALIGN * SECTOR)
        need(legacy or current, 'Unrecognized three-system allocation')
        return 'linux-macos'
    return 'macos'


def plan(table, layout, root_bytes, data_bytes, *, android_gib=None, linux_gib=None):
    validate(table)
    need(layout in LAYOUT_SYSTEMS, 'Unknown requested layout')
    need(root_bytes > 0 and root_bytes % SECTOR == 0, 'Invalid root logical length')
    nvram_bytes = CFG['macos_nvram_mib'] * MIB
    need(nvram_bytes > 0 and nvram_bytes % (ALIGN * SECTOR) == 0, 'Invalid NVRAM size')
    android_gib = CFG['android_gib'] if android_gib is None else android_gib
    need(isinstance(android_gib, int) and android_gib >= CFG['android_gib'],
         f'android-gib must be at least {CFG["android_gib"]} GiB')
    user_last = CFG['userdata_first_lba'] + android_gib * GIB // SECTOR - 1
    need(user_last < table.last, 'Android allocation exceeds disk')
    user = replace(table.part('userdata'), last=user_last)
    cursor = align(user.last + 1)
    parts = table.parts[:14] + [user]
    def add(name, blocks):
        nonlocal cursor
        need(blocks > 0 and cursor + blocks - 1 <= table.last, f'No room for {name}')
        parts.append(Partition(len(parts) + 1, cursor, cursor + blocks - 1, name, TYPES[name], ''))
        cursor += blocks
    if 'linux' in LAYOUT_SYSTEMS[layout]:
        root_blocks = CFG['linux_root_gib'] * GIB // SECTOR
        if linux_gib is not None:
            need(isinstance(linux_gib, int) and linux_gib >= CFG['linux_root_gib'] + 8,
                 f'linux-gib must be at least {CFG["linux_root_gib"] + 8} GiB')
            linux_blocks = align(linux_gib * GIB // SECTOR)
        else:
            linux_blocks = ((table.last + 1 - cursor + ALIGN) // (2 * ALIGN)) * ALIGN
        add('linux_rootfs', root_blocks)
        add('linux_data', linux_blocks - root_blocks)
    else:
        need(linux_gib is None, '--linux-gib applies only to layouts with Linux')
    add('macos_esp', GIB // SECTOR)
    add(NVRAM_NAME, nvram_bytes // SECTOR)
    add('macos_root', max(align(root_bytes // SECTOR), CFG['macos_root_gib'] * GIB // SECTOR))
    add('macos_data', table.last + 1 - cursor)
    blocks = (data_bytes + SECTOR - 1) // SECTOR
    required = SECTOR * (1 + (blocks + 32767) // 32768 + blocks)
    need(parts[-1].size >= required, f'Data overlay needs {required} bytes; partition has {parts[-1].size}')
    return Table(table.sectors, table.last, table.guid, parts)


def commands(old, new):
    """Use the distribution GPT writer; preserve userdata identity and flags."""
    cmd = ['sgdisk', '--set-alignment=1']
    cmd += [f'--delete={p.number}' for p in old.parts[14:]]
    for p in new.parts[14:]:
        cmd += [f'--new={p.number}:{p.first}:{p.last}', f'--typecode={p.number}:{p.kind}',
                f'--change-name={p.number}:{p.name}']
        if p.guid:
            cmd += [f'--partition-guid={p.number}:{p.guid}']
        if p.name == 'userdata':
            cmd += [f'--attributes={p.number}:=:0x{p.flags}']
    return cmd + [CFG['disk']]


def show(table):
    print('Number  First LBA      Last LBA       Bytes           Name')
    for p in table.parts:
        print(f'{p.number:6}  {p.first:13}  {p.last:13}  {p.size:14}  {p.name}')


def data_capacity_mib(layout, root_bytes, *, disk_sectors=None, last_usable_lba=None,
                      android_gib=None, linux_gib=None):
    """Largest whole-MiB logical Data volume after overlay metadata."""
    sectors = CFG['disk_sectors'] if disk_sectors is None else disk_sectors
    last = (CFG['last_usable_lba'] if disk_sectors is None else sectors - 6) if last_usable_lba is None else last_usable_lba
    parts = [Partition(p['number'], p['first'], p['last'], p['name'], p['type'], '')
             for p in CFG['protected']]
    parts.append(Partition(15, CFG['userdata_first_lba'], last, 'userdata', ANDROID, ''))
    table = Table(sectors, last, '', parts)
    capacity = plan(table, layout, root_bytes, 0, android_gib=android_gib, linux_gib=linux_gib).part('macos_data').size // SECTOR
    low, high = 0, capacity
    while low < high:
        n = (low + high + 1) // 2
        if 1 + (n + 32767) // 32768 + n <= capacity:
            low = n
        else:
            high = n - 1
    return low * SECTOR // (1024 ** 2)
