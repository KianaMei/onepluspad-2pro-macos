#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the board's native driver objects against this build of XNU."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tomllib

PROJECT = Path('/project')
WORK = Path.cwd()
INPUTS = Path('/build/driver-inputs')
NATIVE = INPUTS / 'native'
K27 = NATIVE / 'tooling/k27'
PACKAGE = NATIVE / 'package'
DRIVERS = PROJECT / 'drivers'
OUTPUT = Path('/build/native-kexts')
INCLUDE = OUTPUT / 'include'
STAGE = Path('/build/driver-stage')
PIN = tomllib.loads((PROJECT / 'pins/kernel-build.lock.toml').read_text())
GLUE = K27 / 'NativeKextGlue.cpp'
os.environ['PIANO_K27_TREE'] = str(WORK)

DRIVER_SPECS = {
    'gpu': {
        'patches': (
            'a830-board', 'smoothness', 'irq-platform', 'fault-report', 'diagnostics-sysctl', 'frame-trace',
            'hangcheck-timeout', 'display-hold', 'hang-containment', 'gmu-cold-recovery', 'rscc-dump',
            'sleep-drop-display-floor', 'slumber-zero-vote',
            'paged-alias-index', 'error-contract', 'retired-fence-memstore',
        ),
    },
    'backlight': {
        'pre_patches': ('gop-brightness.patch',),
        'patches': (
            'dpu/erhai-dpu.patch', 'display-smoothness.patch', 'gop-native-scaling.patch',
            'hidpi-board-limits.patch', 'hidpi-cpu-fallback.patch', 'hidpi-gop-shot.patch',
            'frame-trace.patch', 'flip-no-black-flash.patch', 'display-hold.patch',
            'dpu/sleep-scanout-status.patch', 'dpu-sleep-scanout.patch',
        ),
    },
    'usb': {
        'dwc3_patches': (
            'erhai-usb.patch', 'usb-output-queue.patch', 'usb-wedge-recovery.patch',
            'usb-host-repeater.patch', 'usb-acm-rx.patch', 'usb-shared.patch', 'usb-smmu-dram.patch',
            'usb-handoff-cancel.patch', 'usb-sleep-clocks-gdsc.patch',
        ),
        'host_patches': (
            'erhai-usb-host.patch', 'erhai-usb-host-loan.patch', 'session-lifecycle.patch', 'nub-interrupt.patch',
            'host-role.patch', '../patches/usb-shared.patch', 'smmu-dram.patch',
            'dock-power.patch', 'stack-a2-match.patch', 'handoff-cancel.patch', 'lpm-ucsi-wake.patch',
        ),
    },
    'input': {
        'patches': ('erhai-buttons.patch',),
    },
    'policy': {
        'patches': ('policy-hardening.patch',),
    },
    'bluetooth': {
        'patches': ('erhai-bluetooth.patch', 'se6-irq-fifo.patch'),
    },
    'video': {
        'patches': ('erhai-video.patch',),
    },
    'sensors': {
        'patches': ('erhai-sensors.patch', 'service-lifecycle.patch'),
    },
    'storage': {
        'network_patches': ('null-ethernet-address.patch',),
        'crypto_patches': ('fairplay-uid-selectors.patch',),
    },
}


@contextmanager
def stage_dir(name):
    """Prepare a fixed staging path under /build/driver-stage so ccache keys stay path-independent."""
    path = STAGE / name
    shutil.rmtree(path, ignore_errors=True)
    path.mkdir(parents=True, exist_ok=True)
    try:
        yield path
    finally:
        shutil.rmtree(path, ignore_errors=True)


def run(*args, **kwargs):
    subprocess.run([str(a) for a in args], check=True, **kwargs)


def stage_common_headers():
    INCLUDE.mkdir(parents=True, exist_ok=True)
    for src in (DRIVERS / 'common/smmu/Sm8750SmmuLock.h', DRIVERS / 'common/smmu/DramStage1.h',
                DRIVERS / 'soc/frametrace/FrameTrace.h', DRIVERS / 'soc/gpu/DisplayHold.h'):
        dst = INCLUDE / src.name
        if not dst.is_file() or dst.read_bytes() != src.read_bytes():
            dst.write_bytes(src.read_bytes())


def replace_exact(text, old, new, label):
    if text.count(old) != 1:
        raise ValueError(f'Unexpected {label} source (expected 1 match for {old!r})')
    return text.replace(old, new)


def _compile_objects(name, sources, target, includes=(), defines=(),
                     c_recipe='bsd/DEVELOPMENT/bsd_init.o.json'):
    tree = WORK / 'out/x12377/build/xnu/native-obj/DEVELOPMENT_ARM64_BCM2837'
    recipes = {
        suffix: json.JSONDecoder().raw_decode((tree / rel).read_text())[0]
        for suffix, rel in (('.cpp', 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'), ('.c', c_recipe))
    }
    target = Path(target)
    target.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, CCC_OVERRIDE_OPTIONS='+-Wno-error=missing-designated-field-initializers')
    env.pop('SDKROOT', None)
    jobs = max(1, int(os.environ.get('JOBS', '8')))

    def build_one(src):
        source = Path(src).resolve()
        destination = target / (source.stem + '.o')
        record = recipes['.c' if source.suffix == '.c' else '.cpp']
        command, arguments, index = ['/usr/bin/ccache'], record['arguments'], 0
        while index < len(arguments):
            value = arguments[index]
            if value == record['file']:
                command.append(str(source))
            elif value == '-o':
                command += ['-o', str(destination)]
                index += 1
            elif value in ('-MF', '-MJ', '-MT', '-MQ'):
                index += 1
            elif value == '-Xclang' and arguments[index + 1].startswith('-W'):
                index += 1
            elif value not in ('-MD', '-MMD', '-MP', '-g') and not value.startswith('-W'):
                command.append(value)
            index += 1
        for include in includes:
            command += ['-I', str(include)]
        command += ['-I', str(PACKAGE / 'include'), f'-DPIANO_KEXT_NAME="{name}"']
        for define in defines:
            command += ['-U', define[2:]] if define.startswith('U:') else ['-D', define]
        command += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-c99-designator',
                    '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
                    '-Wno-unnecessary-virtual-specifier', '-Wno-missing-designated-field-initializers']
        result = subprocess.run(command, cwd=record['directory'], capture_output=True, text=True, env=env)
        if result.returncode:
            raise SystemExit(result.stdout + result.stderr)
        return str(destination)

    if len(sources) > 1 and jobs > 1:
        with ThreadPoolExecutor(max_workers=min(jobs, len(sources))) as pool:
            objects = list(pool.map(build_one, sources))
    else:
        objects = [build_one(s) for s in sources]
    (target / 'objects.json').write_text(json.dumps(objects, indent=1) + '\n')
    print(f'{name}: {len(objects)} object(s) in {target}')


def compile_driver(name, sources, includes=(), defines=(), descriptor=None, destination=OUTPUT):
    stage_common_headers()
    if (INPUTS / PIN['mac_sdk']['directory']).is_dir():
        sdk_headers()
    target = destination / name
    shutil.rmtree(target, ignore_errors=True)
    _compile_objects(name, [*sources, GLUE], target, includes=includes, defines=defines)
    objects = target / 'objects.json'
    if name == 'PianoA830':
        run('python3', K27 / 'coalesce-weak.py', objects, target / 'coalesced')
        objects = target / 'coalesced/objects.json'
    spec = json.loads((descriptor or K27 / 'kext' / (name + '.json')).read_text())
    if name in ('NativeUfs', 'PianoDwc3'):
        spec.setdefault('libraries', {})['com.unixnu.driver.ARMPlatformStandIn'] = '1.0.0'
    spec['objects'] = str(objects)
    (destination / (name + '.json')).write_text(json.dumps(spec, indent=2) + '\n')


def _ensure_link(dst, src):
    if dst.is_symlink() and os.readlink(dst) == str(src):
        return
    if dst.exists() or dst.is_symlink():
        dst.unlink()
    dst.symlink_to(src)


def sdk_headers():
    stage_common_headers()
    sdk = INPUTS / PIN['mac_sdk']['directory']
    headers = sdk / 'System/Library/Frameworks/Kernel.framework/Headers'
    (INCLUDE / 'IOKit').mkdir(parents=True, exist_ok=True)
    for group in ('storage', 'graphics', 'hidsystem', 'hid', 'hidevent'):
        _ensure_link(INCLUDE / 'IOKit' / group, headers / 'IOKit' / group)
    _ensure_link(INCLUDE / 'IOKit/network', DRIVERS / 'common/network/include')
    _ensure_link(INCLUDE / 'HIDDriverKit', headers / 'HIDDriverKit')
    _ensure_link(INCLUDE / 'TargetConditionals.h', sdk / 'usr/include/TargetConditionals.h')
    return headers


def display_abi():
    run('make', '-C', INPUTS / 'lzfse', '-j' + os.environ.get('JOBS', '8'))
    decompress = NATIVE / 'tooling/k273/decompress-kernelcache.py'
    # Keep its IM4P parser and fat-slice checks, run the pinned Linux LZFSE decoder.
    linux_tool = INPUTS / 'decompress.py'
    source = replace_exact(decompress.read_text(), "'/usr/bin/compression_tool', '-decode', '-a', 'lzfse'",
                           "str(Path(__file__).parent / 'lzfse/build/bin/lzfse'), '-decode'", 'decompress')
    linux_tool.write_text(source)
    for key in ('display_reference', 'desktop_collection'):
        pin = PIN[key]
        out_bin = INPUTS / (key + '.bin')
        out_bin.unlink(missing_ok=True)
        run('python3', linux_tool, INPUTS / 'apple' / pin['build'] / pin['member'], out_bin,
            '--sha256', pin['sha256'])
    ref = INPUTS / 'display_reference.bin'
    base = INPUTS / 'desktop_collection.bin'
    family = 'com.apple.iokit.IOMobileGraphicsFamily'
    classes = ['IOMobileFramebuffer', 'IOMobileFramebufferLegacy', 'IOMFBSwapIORequest']
    run('python3', NATIVE / 'tooling/k273/check-family-abi.py', '--vtables-only', ref, base,
        *(f'{cls}@{family}' for cls in classes))
    header = INCLUDE / 'IOMobileFramebufferABI.h'
    header.unlink(missing_ok=True)
    run('python3', WORK / 'scripts/gen-iomfb-abi.py', ref, header)
    lines = header.read_text().splitlines(keepends=True)
    updated = []
    hits = 0
    for line in lines:
        if ('iomfbLegacyState' in line or 'static_assert' in line) and '0x1dd8' in line:
            line = line.replace('0x1dd8', '0x23a0')
            hits += 1
        updated.append(line)
    if hits < 1:
        raise ValueError('Unexpected IOMobileFramebufferABI.h offset layout')
    header.write_text(''.join(updated))


def graphics():
    policy = tomllib.loads((PROJECT / 'boards/erhai/board.toml').read_text())['gpu']
    (INCLUDE / 'ErhaiGpuPolicy.h').write_text(
        '// SPDX-License-Identifier: BSD-2-Clause-Patent\n#pragma once\n'
        f'#define ERHAI_GPU_PASSIVE_MC {policy["thermal_passive_mc"]}\n'
        f'#define ERHAI_GPU_HYSTERESIS_MC {policy["thermal_hysteresis_mc"]}\n')
    # The driver and the shared headers it includes come from their own pin (pins/gpu.lock.toml), not the native checkout.
    pin = tomllib.loads((PROJECT / 'pins/gpu.lock.toml').read_text())['source']
    with stage_dir('gpu') as stage:
        archive = stage / 'gpu.tar'
        run('git', '-C', '/build/gpu-source', 'archive', '--output', archive, pin['commit'],
            'package/PianoA830', 'package/include')
        with tarfile.open(archive) as files:
            files.extractall(stage, filter='data')
        for name in DRIVER_SPECS['gpu']['patches']:
            run('patch', '--batch', '--forward', '--fuzz=0', '-p1', '-d', stage,
                '-i', PROJECT / 'drivers/soc/gpu' / (name + '.patch'))
        compile_graphics(stage / 'package/PianoA830')


def compile_graphics(root):
    a = root / 'adreno830'
    soc = a / 'platform/sm8750'
    kits = root / 'kits'
    board = root / 'board'
    units = ('UserClient Submit Ring Vm Memory Cpu SmmuMemory SmmuContext GmuContext GpuContext GmuMemory '
             'Timer Pwrup Firmware FirmwareDefaults Sha256 KernelTime').split()
    sources = [a / ('NativeAdreno' + n + '.cpp') for n in units]
    sources += [a / 'Adreno830Status.cpp']
    sources += [a / ('A830' + n + '.cpp') for n in
                'Smmu GmuFirmware Gmu Votes Hfi Cp Zap Irq Fence SelfTest PowerState Recovery Dcvs'.split()]
    sources += [a / 'NativeAdrenoPublish.cpp', a / 'Adreno830Start.cpp']
    sources += [soc / ('Sm8750' + n + '.c') for n in 'GpuPower Rpmh Scm SocInfo AossQmp Llcc Tsens'.split()]
    sources += [kits / 'AdrenoPM4/AdrenoPM4.c', *sorted((kits / 'ArmSmmu4K').glob('ArmSmmu4K*.c'))]
    sources += [board / n for n in ['PianoA830.cpp', 'PianoA830Board.cpp', 'PianoA830Survey.cpp']]
    gpu = DRIVERS / 'soc/gpu'
    # The driver's shared headers come from its own pin (root.parent), ahead of the native checkout's package/include.
    compile_driver('PianoA830', [*sources, gpu / 'VendorFirmware.cpp'],
                   [a, soc, kits / 'ArmSmmu4K', kits / 'AdrenoPM4', board, INCLUDE, gpu, root.parent / 'include'],
                   ['ADRENO830_MACOS'])


def backlight():
    panel = DRIVERS / 'board/erhai/backlight'
    run(sys.executable, panel / 'generate.py', PROJECT / 'boards/erhai/board.toml', INCLUDE / 'ErhaiBacklightBoard.h')
    compile_driver('PianoBacklight', [panel / 'Backlight.cpp'], [INCLUDE, PACKAGE / 'PianoBacklight'],
                   descriptor=panel / 'PianoBacklight.json')
    with stage_dir('display') as stage:
        archive = stage / 'display.tar'
        run('git', '-C', NATIVE, 'archive', '--output', archive, 'HEAD', 'package/NativeGopDisplay',
            'package/PianoDpu', 'package/common/PianoIrq.h', 'package/PianoDp/DpFake.h',
            'package/include', 'package/PianoBacklight/PianoBacklightClient.h', 'package/PianoTouch/PianoTouchClient.h')
        with tarfile.open(archive) as files:
            files.extractall(stage, filter='data')
        for pre in DRIVER_SPECS['backlight']['pre_patches']:
            run('patch', '--batch', '--forward', '--fuzz=0', '-p1', '-d', stage,
                '-i', DRIVERS / 'soc/display' / pre)
        shutil.copyfile(PROJECT / 'userland/gop-shot/GopShot.h', stage / 'package/NativeGopDisplay/GopShot.h')
        shutil.copyfile('/build/display-headers/PianoGpuQualificationDisplay.h', stage / 'package/include/PianoGpuQualificationDisplay.h')
        shutil.copyfile('/build/display-headers/PianoTouchClient.h', stage / 'package/PianoTouch/PianoTouchClient.h')
        adapter = DRIVERS / 'soc/display/dpu'
        run(sys.executable, adapter / 'board-header.py', PROJECT / 'boards/erhai/board.toml',
            INCLUDE / 'ErhaiDpuBoard.h')
        for name in DRIVER_SPECS['backlight']['patches']:
            run('patch', '--batch', '--forward', '--fuzz=0', '-p1', '-d', stage,
                '-i', DRIVERS / 'soc/display' / name)
        dpu = stage / 'package/PianoDpu'
        compile_driver('PianoDpu', [dpu / n for n in ('PianoDpu.cpp', 'DpuFlip.cpp', 'DpuSlices.cpp')],
                       [INCLUDE, adapter], ['PIANO_DPU_IOSURFACE_CACHE_MODE=1'], descriptor=adapter / 'PianoDpu.json')
        compile_driver('NativeGopDisplay', [stage / 'package/NativeGopDisplay/NativeGopDisplay.cpp'],
                       [INCLUDE, DRIVERS / 'soc/display'], ['NATIVE_GOP_IOMFB_ABI=2'])


def storage_driver(persistent=False):
    includes = [INCLUDE, WORK / 'out/x12377/xnu-m/osfmk']
    defines = ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1', 'NATIVE_UFS_SM8750=1',
               'NATIVE_UFS_UNVERIFIED_ROOT=1']
    if persistent:
        defines.append('NATIVE_UFS_DATA_WRITES=1')
    compile_driver('NativeUfs', [DRIVERS / 'soc/ufs/NativeUfs.cpp'], includes, defines,
                   destination=Path('/build/persistent-kexts') if persistent else OUTPUT)


def usb_host():
    board = PROJECT / 'boards/erhai/board.toml'
    host = DRIVERS / 'soc/usb/host'
    pin = tomllib.loads((PROJECT / 'pins/usb-host.lock.toml').read_text())['source']
    checkout = Path('/build/usb-host-upstream')
    run(sys.executable, host / 'board-header.py', board, INCLUDE / 'ErhaiUsbHostBoard.h')
    with stage_dir('usb-host') as stage:
        archive = stage / 'usb-host.tar'
        run('git', '-C', checkout, 'archive', '--output', archive, pin['commit'],
            'package/PianoUsbHost', 'package/PianoXhciHost', 'package/PianoDwc3', 'package/PianoPower',
            'package/include', 'package/common', 'data/usb-xhci', 'tooling/k27/xhci-abi.py',
            'tooling/k27/k27_tree.py', 'tooling/k27/kext/PianoUsbHostStackA2.json')
        with tarfile.open(archive) as files:
            files.extractall(stage, filter='data')
        for name in DRIVER_SPECS['usb']['host_patches']:
            run('patch', '--batch', '--fuzz=0', '-p1', '-d', stage, '-i', host / name)
        pkg = stage / 'package'
        compile_driver('PianoUsbHost', [pkg / 'PianoUsbHost/PianoUsbHost.cpp'],
                       [pkg / name for name in ('PianoUsbHost', 'PianoDwc3', 'PianoPower', 'include')] + [INCLUDE],
                       descriptor=host / 'PianoUsbHost.json')
        abi = stage / 'tooling/k27/xhci-abi.py'
        base = INPUTS / 'desktop_collection.bin'
        out = OUTPUT / 'PianoXhciHost'
        shutil.rmtree(out, ignore_errors=True)
        out.mkdir(exist_ok=True)
        obj = out / 'PianoXhciHost.o'
        thunks = out / 'xhci-thunks.o'
        run(sys.executable, abi, 'check-kc', base)
        run(sys.executable, abi, 'header', '--out', out)
        _compile_objects('PianoXhciHost', [pkg / 'PianoXhciHost/PianoXhciHost.cpp'], out, includes=[out])
        run(sys.executable, abi, 'thunks', obj, '--out', out)
        run('/usr/bin/ccache', '/usr/lib/llvm-21/bin/clang', '-target', 'arm64e-apple-ios', '-c',
            out / 'xhci-thunks.S', '-o', thunks)
        run(sys.executable, abi, 'check-object', obj, '--thunks', thunks)
        run(sys.executable, abi, 'check-imports', base, '--objects', obj, thunks, '--descriptor', host / 'PianoXhciHost.json')
        (out / 'objects.json').write_text(json.dumps([str(obj), str(thunks)]))
        spec = json.loads((host / 'PianoXhciHost.json').read_text())
        spec['objects'] = str(out / 'objects.json')
        (OUTPUT / 'PianoXhciHost.json').write_text(json.dumps(spec, indent=2))
        shutil.copyfile(stage / 'tooling/k27/kext/PianoUsbHostStackA2.json', OUTPUT / 'PianoUsbHostStackA2.json')


def usb_driver():
    board = tomllib.loads((PROJECT / 'boards/erhai/board.toml').read_text())
    (INCLUDE / 'ErhaiUsbRepeater.inc').write_text(''.join(
        f'{{0x{reg:02x}, 0x{value:02x}}},\n' for reg, value in board['usb']['repeater']['tuning']))
    headers = INPUTS / PIN['mac_sdk']['directory'] / 'System/Library/Frameworks/Kernel.framework/Headers'
    with stage_dir('usb') as stage:
        # Start from the pin even if an older build modified this checkout.
        archive = stage / 'usb.tar'
        run('git', '-C', NATIVE, 'archive', '--output', archive, 'HEAD', 'package/PianoDwc3',
            'package/PianoUsbHost/SmmuIdentity.h', 'package/common/PianoIrq.h')
        with tarfile.open(archive) as files:
            files.extractall(stage, filter='data')
        for patch in DRIVER_SPECS['usb']['dwc3_patches']:
            run('patch', '--batch', '--forward', '--fuzz=0', '-p1', '-d', stage,
                '-i', DRIVERS / 'soc/usb/patches' / patch)
        usb = stage / 'package/PianoDwc3'
        compile_driver('PianoDwc3', [usb / 'PianoDwc3.cpp', usb / 'PianoUsbNet.cpp'],
                       [usb, *(PACKAGE / d for d in ('PianoKeyboard', 'PianoBacklight', 'PianoBluetooth', 'PianoPower')),
                        INCLUDE, headers], ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'])

    usb_host()


def input_driver():
    board = tomllib.loads((PROJECT / 'boards/erhai/board.toml').read_text())['input']
    (INCLUDE / 'ErhaiInputBoard.h').write_text(
        '// SPDX-License-Identifier: BSD-2-Clause-Patent\n'
        '#pragma once\n'
        f'#define ERHAI_INPUT_PON_PPID {board["pon_ppid"]:#x}u\n'
        f'#define ERHAI_INPUT_PON_POWER_BIT {board["pon_power_bit"]:#x}u\n'
        f'#define ERHAI_INPUT_PON_VOL_UP_BIT {board["pon_vol_up_bit"]:#x}u\n'
        f'#define ERHAI_INPUT_PON_VOL_DOWN_BIT {board["pon_vol_down_bit"]:#x}u\n'
        f'#define ERHAI_INPUT_GPIO_PPID {board["gpio_ppid"]:#x}u\n'
        f'#define ERHAI_INPUT_GPIO_VOL_DOWN_BIT {board["gpio_vol_down_bit"]:#x}u\n'
        f'#define ERHAI_INPUT_GPIO_VOL_UP_BIT {board["gpio_vol_up_bit"]:#x}u\n')
    with stage_dir('input') as stage:
        archive = stage / 'input.tar'
        run('git', '-C', NATIVE, 'archive', '--output', archive, 'HEAD', 'package/PianoInput',
            'package/common/PianoIrq.h', 'package/include/PianoPowerContract.h',
            'package/include/PianoDisplayFollow.h', 'package/include/PianoSpmi.h')
        with tarfile.open(archive) as files:
            files.extractall(stage, filter='data')
        for patch in DRIVER_SPECS['input']['patches']:
            run('patch', '--batch', '--forward', '--fuzz=0', '-p1', '-d', stage,
                '-i', DRIVERS / 'board/erhai/input' / patch)
        inp = stage / 'package/PianoInput'
        compile_driver('PianoInput', [inp / 'PianoInput.cpp'],
                       [inp, stage / 'package/include', INCLUDE],
                       ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1', 'ERHAI_INPUT_BOARD=1', 'PIANO_KEXT_NAME="PianoInput"'])


def platform_standin():
    compile_driver('ARMPlatformStandIn', [PACKAGE / 'ARMPlatformStandIn/ARMPlatformStandIn.cpp',
                   PACKAGE / 'ARMPlatformStandIn/UsbCableKeys.cpp',
                   PACKAGE / 'PianoUsbHostStandIn/PianoUsbHostStandIn.cpp',
                   DRIVERS / 'common/smmu/Sm8750SmmuLock.cpp',
                   DRIVERS / 'common/platform/SepManagerStandIn.cpp',
                   DRIVERS / 'common/platform/KeyStoreStandIn.cpp',
                   DRIVERS / 'common/platform/DiagnosticDataReadOnly.cpp'])
    # AppleCredentialManager's library for the Secure Enclave this SoC lacks (SepManagerStandIn.cpp),
    # and the software AppleKeyStore service for system and per-user keybags (KeyStoreStandIn.cpp).
    descriptor = OUTPUT / 'ARMPlatformStandIn.json'
    spec = json.loads(descriptor.read_text())
    spec['stands_in_for'].append('com.apple.driver.AppleSEPManager')
    spec.setdefault('libraries', {})['com.apple.kpi.bsd'] = '18.0.0'
    spec.setdefault('personalities', {})['AppleKeyStore'] = {
        'CFBundleIdentifier': 'com.unixnu.driver.ARMPlatformStandIn',
        'IOClass': 'AppleKeyStore',
        'IOMatchCategory': 'AppleKeyStore',
        'IOProviderClass': 'IOResources',
        'IOResourceMatch': 'IOKit',
        'IOUserClientClass': 'AppleKeyStoreUserClient',
    }
    local = json.loads((DRIVERS / 'common/platform/ARMPlatformStandIn.json').read_text())
    spec['personalities'].update(local['personalities'])
    descriptor.write_text(json.dumps(spec, indent=2) + '\n')


def policy_driver():
    with stage_dir('policy') as stage:
        archive = stage / 'policy.tar'
        run('git', '-C', NATIVE, 'archive', '--output', archive, 'HEAD', 'package/PianoPolicy')
        with tarfile.open(archive) as files:
            files.extractall(stage, filter='data')
        for patch in DRIVER_SPECS['policy']['patches']:
            run('patch', '--batch', '--forward', '--fuzz=0', '-p1', '-d', stage,
                '-i', DRIVERS / 'common/policy' / patch)
        policy = stage / 'package/PianoPolicy'
        source = policy / 'PianoPolicy.cpp'
        source.write_text(replace_exact(source.read_text(), '"PianoKeyboard", "IOPMPowerSource"',
                                        '"ErhaiKeyboard", "IOPMPowerSource"', 'policy cover service'))
        compile_driver('PianoPolicy', [source], [policy, INCLUDE], ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'])


def bluetooth_driver():
    pin = tomllib.loads((PROJECT / 'pins/bluetooth.lock.toml').read_text())['source']
    stage = Path('/build/bluetooth/kernel-source')
    shutil.rmtree(stage, ignore_errors=True)
    stage.mkdir(parents=True, exist_ok=True)
    archive = stage / 'bt.tar'
    run('git', '-C', '/build/bluetooth-upstream', 'archive', '--output', archive, pin['commit'],
        'package/PianoBluetooth', 'package/PianoPower/FatVolume.c', 'package/PianoPower/FatVolume.h',
        'package/PianoPower/SpmiObserver.h', 'package/PianoKeyboard/CmdDb.h',
        'package/include/PianoPowerContract.h')
    with tarfile.open(archive) as files:
        files.extractall(stage, filter='data')
    archive.unlink()
    for bt_patch in DRIVER_SPECS['bluetooth']['patches']:
        run('patch', '--batch', '--forward', '--fuzz=0', '-p1', '-d', stage,
            '-i', DRIVERS / 'soc/bluetooth' / bt_patch)
    board_header = Path('/build/bluetooth/ErhaiWifiBoard.h')
    run(sys.executable, DRIVERS / 'soc/wifi/board-header.py', PROJECT / 'boards/erhai/board.toml', board_header)
    bt = stage / 'package/PianoBluetooth'
    wcn_inc = Path('/build/wifi/kernel-source/package/include')
    if not (wcn_inc / 'PianoWcnRails.h').is_file():
        raise FileNotFoundError(f'Missing staged PianoWcnRails.h at {wcn_inc}')
    includes = ['/build/bluetooth', bt, DRIVERS / 'soc/bluetooth', wcn_inc, stage / 'package/PianoPower',
                stage / 'package/PianoKeyboard', stage / 'package/include', INCLUDE]
    sources = [bt / 'PianoBluetooth.cpp', bt / 'BtFirmware.c', bt / 'QbtTty.c',
               stage / 'package/PianoPower/FatVolume.c']
    compile_driver('PianoBluetooth', sources, includes, ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'],
                   descriptor=DRIVERS / 'soc/bluetooth/PianoBluetooth.json')


def video_driver():
    video = DRIVERS / 'soc/video'
    pin = tomllib.loads((PROJECT / 'pins/video.lock.toml').read_text())['source']
    with stage_dir('video') as root:
        archive = root / 'video.tar'
        run('git', '-C', '/build/video-source', 'archive', '--output', archive, pin['commit'],
            'package/PianoVideo', 'package/include')
        with tarfile.open(archive) as files:
            files.extractall(root, filter='data')
        for patch in DRIVER_SPECS['video']['patches']:
            run('patch', '--batch', '--forward', '--fuzz=0', '-p1', '-d', root,
                '-i', video / patch)
        run(sys.executable, video / 'video-pin.py', PROJECT / 'boards/erhai/board.toml',
            PROJECT / 'pins/vendor-firmware.lock.toml', root / 'ErhaiVideoBoard.h')
        package = root / 'package'
        vpu = package / 'PianoVideo'
        sources = [vpu / name for name in ('PianoVideo.cpp', 'QcomMdt.c', 'Sm8750Scm.c',
                   'vt/PianoVideoVTParavirt.cpp', 'vt/PianoVideoVTHost.cpp')]
        compile_driver('PianoVideo', sources, [root, vpu, package / 'include', INCLUDE],
                       ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'], descriptor=video / 'PianoVideo.json')


def sensors_driver():
    sdk_headers()
    folder = DRIVERS / 'soc/sensors'
    pin = tomllib.loads((PROJECT / 'pins/sensors.lock.toml').read_text())['source']
    with stage_dir('sensors') as root:
        archive = root / 'source.tar'
        run('git', '-C', '/build/sensors-upstream', 'archive', '--output', archive, pin['commit'],
            'package/PianoSensors', 'package/PianoAuto', 'package/include')
        with tarfile.open(archive) as files:
            files.extractall(root, filter='data')
        for patch in DRIVER_SPECS['sensors']['patches']:
            run('patch', '--batch', '--fuzz=0', '-p1', '-d', root, '-i', folder / patch)
        pkg = root / 'package'
        sensors = pkg / 'PianoSensors'
        run(sys.executable, folder / 'board-header.py', PROJECT / 'boards/erhai/board.toml',
            sensors / 'ErhaiSensorsBoard.h')
        auto = pkg / 'PianoAuto'
        sources = [sensors / 'PianoSensors.cpp', *sorted(sensors.glob('*.c')), auto / 'AutoStream.c']
        compile_driver('PianoSensors', sources, [sensors, auto, pkg / 'include', INCLUDE],
                       ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'], descriptor=folder / 'PianoSensors.json')


def touch_driver():
    common = ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1']
    touch = DRIVERS / 'board/erhai/touch'
    stage_common_headers()
    run(sys.executable, touch / 'board-header.py', PROJECT / 'boards/erhai/board.toml', INCLUDE / 'TouchBoard.h')
    compile_driver('ErhaiTouch', [touch / 'Nt36536.cpp'], [INCLUDE, PACKAGE / 'common'], common, touch / 'ErhaiTouch.json')


def extra_driver(name):
    if name in ('torch', 'dp'):
        run(sys.executable, DRIVERS / 'soc' / name / 'compile.py')
        return
    root = Path('/build/camera')
    shutil.rmtree(OUTPUT / 'PianoCamera', ignore_errors=True)
    run(sys.executable, DRIVERS / 'soc/camera/board-header.py', PROJECT / 'boards/erhai/board.toml', root / 'ErhaiCameraBoard.h')
    run(sys.executable, DRIVERS / 'soc/camera/build-kext.py',
        WORK / 'out/x12377/build/xnu/native-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json',
        root / 'package', root / 'tooling/k27/NativeKextGlue.cpp', root, OUTPUT / 'PianoCamera')
    spec = json.loads((OUTPUT / 'PianoCamera/PianoCamera.json').read_text())
    spec.pop('SPDX-License-Identifier', None)
    (OUTPUT / 'PianoCamera.json').write_text(json.dumps(spec, indent=2) + '\n')
    shutil.copyfile(DRIVERS / 'soc/camera/PianoCamera.json.license', OUTPUT / 'PianoCamera.json.license')


def null_ethernet():
    # Upstream's built-in en0, with this tablet's address from the device tree (drivers/common/network).
    with stage_dir('network') as stage:
        archive = stage / 'network.tar'
        run('git', '-C', NATIVE, 'archive', '--output', archive, 'HEAD', 'package/PianoNullEthernet')
        with tarfile.open(archive) as files:
            files.extractall(stage, filter='data')
        for patch in DRIVER_SPECS['storage']['network_patches']:
            run('patch', '--batch', '--forward', '--fuzz=0', '-p1', '-d', stage,
                '-i', DRIVERS / 'common/network' / patch)
        compile_driver('PianoNullEthernet', [stage / 'package/PianoNullEthernet/PianoNullEthernet.cpp'], [INCLUDE])


def thermal_driver():
    thermal = DRIVERS / 'soc/thermal'
    stage_common_headers()
    run(sys.executable, thermal / 'board-header.py', PROJECT / 'boards/erhai/board.toml', INCLUDE / 'ErhaiThermalConnectors.h')
    compile_driver('PianoThermal', [thermal / 'PianoThermal.cpp'], [INCLUDE], descriptor=thermal / 'PianoThermal.json')


def software_aes():
    pin = tomllib.loads((PROJECT / 'pins/software-aes.lock.toml').read_text())['source']
    with stage_dir('software-aes') as stage:
        archive = stage / 'software-aes.tar'
        run('git', '-C', '/build/software-aes-upstream', 'archive', '--output', archive, pin['commit'],
            *pin['sha256'].keys())
        with tarfile.open(archive) as files:
            files.extractall(stage, filter='data')
        for rel, expected in pin['sha256'].items():
            actual = hashlib.sha256((stage / rel).read_bytes()).hexdigest()
            if actual != expected:
                raise ValueError(f'SoftwareAES {rel}: digest {actual} != pinned {expected}')
        for patch in DRIVER_SPECS['storage']['crypto_patches']:
            run('patch', '--batch', '--forward', '--fuzz=0', '-p1', '-d', stage,
                '-i', DRIVERS / 'common/crypto' / patch)
        compile_driver('SoftwareAES', [stage / 'NativeAES.cpp'], [stage],
                       defines=['NATIVE_AES_DARWIN26=1'],
                       descriptor=DRIVERS / 'common/crypto/SoftwareAES.json')


def storage_group(persistent=False):
    platform_standin()
    storage_driver(persistent=persistent)
    compile_driver('NativeRamBlock', [DRIVERS / 'common/ramblock/NativeRamBlock.cpp'],
                   [INCLUDE, WORK / 'out/x12377/xnu-m/osfmk'], ['U:TARGET_OS_OSX', 'TARGET_OS_OSX=1'])
    # drivers/common, like the storage drivers: the same stamp (tools/build storage_version) covers it.
    null_ethernet()
    software_aes()
    run(sys.executable, DRIVERS / 'common/boot-mailbox/compile.py')


def run_group(name):
    if name == 'storage-ro':
        storage_group(persistent=False)
    elif name == 'storage-rw':
        storage_group(persistent=True)
    elif name == 'backlight':
        backlight()
    elif name == 'touch':
        touch_driver()
    elif name == 'input':
        input_driver()
    elif name == 'usb':
        usb_driver()
    elif name == 'gpu':
        graphics()
    elif name == 'thermal':
        thermal_driver()
    elif name == 'policy':
        policy_driver()
    elif name == 'video':
        video_driver()
    elif name == 'sensors':
        sensors_driver()
    elif name == 'bluetooth':
        bluetooth_driver()
    elif name in ('torch', 'dp', 'camera'):
        extra_driver(name)
    else:
        raise ValueError(f'Unknown driver group: {name}')


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == '--groups':
        sdk_headers()
        for group in sys.argv[2].split(','):
            if group:
                run_group(group)
    elif sys.argv[1:] == ['--prepare-only']:
        sdk_headers()
        display_abi()
    else:
        sys.exit('Usage: drivers.py --prepare-only | --groups GROUP[,GROUP...]')
