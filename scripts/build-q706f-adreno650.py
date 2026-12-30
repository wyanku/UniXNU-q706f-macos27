#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build TB-Q706F Adreno 650 kernel driver archive:
  build/adreno650/libAdreno650.a  (and compat copy at build/adreno740/libAdreno740.a)

Self-contained adaptation of UniXNU-pipa-macos27/scripts/build-adreno650.py for
TB-Q706F (SM8250-AC, Adreno 650 chip_id 0x06050002, macOS 27.3 arm64e 4K).
Compiles:
  - ArmSmmu4K (xVanTuring/ArmSmmu4K pipa branch preferred, fallback UniXNU/kits/ArmSmmu4K)
  - AdrenoPM4 + AdrenoFirmware HFI kit (UniXNU kits/)
  - A650Gmu.c (package/display27/A650Gmu.c)
  - xVanTuring/Adreno650 (+ patches/adreno650-pipa-local.patch, WindowServer render-server patch)
"""
from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ['UNIXNU_DEVICE']).expanduser() if os.environ.get('UNIXNU_DEVICE') else ROOT


def xnu_recipe_path(root: Path, subdir: str, filename: str) -> Path:
    base = root / 'build/xnu/ios-obj'
    for cand in sorted(base.glob(f'*/{subdir}/*/{filename}')):
        if cand.is_file():
            return cand
    raise SystemExit(f'Missing XNU compile recipe {subdir}/.../{filename} under {base}')


def main() -> int:
    c_recipe = json.loads(xnu_recipe_path(ROOT, 'bsd', 'bsd_init.o.json').read_text().strip().rstrip(','))
    cxx_recipe = json.loads(xnu_recipe_path(ROOT, 'iokit', 'IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
    out = ROOT / 'build/adreno650'
    out.mkdir(parents=True, exist_ok=True)

    driver = next(
        (p for p in (DEVICE / 'drivers/Adreno650', ROOT / 'drivers/Adreno650')
         if (p / 'NativeAdrenoGpuContext.cpp').is_file()),
        None,
    )
    if driver is None:
        raise SystemExit(f'Missing drivers/Adreno650 under {DEVICE} or {ROOT}')

    # Stage a patched copy inside build/adreno650/src without mutating the source checkout.
    local_patch = next(
        (p for p in (DEVICE / 'patches/adreno650-pipa-local.patch', ROOT / 'patches/adreno650-pipa-local.patch')
         if p.is_file()),
        None,
    )
    if local_patch is not None:
        staged_driver = out / 'src'
        if staged_driver.exists():
            shutil.rmtree(staged_driver)
        shutil.copytree(driver, staged_driver, ignore=shutil.ignore_patterns('.git'))
        already = subprocess.run(
            ['patch', '-p1', '--batch', '-R', '--dry-run', '-i', str(local_patch)],
            cwd=staged_driver, capture_output=True, text=True,
        )
        if already.returncode == 0 and (staged_driver / 'NativeAdrenoViewLifetime.h').is_file():
            print(f'{local_patch.name} already applied identically in {driver}')
        else:
            res = subprocess.run(
                ['patch', '-p1', '--batch', '--forward', '-i', str(local_patch)],
                cwd=staged_driver, capture_output=True, text=True,
            )
            if res.returncode != 0:
                raise SystemExit(f'Failed to apply {local_patch} to staged Adreno650:\n{res.stdout}\n{res.stderr}')
            print(f'Applied {local_patch.name} to staged {staged_driver}')
        driver = staged_driver

    # Prefer xVanTuring/ArmSmmu4K (pipa 4K branch) staged in device/kits/ArmSmmu4K.
    smmu_dir = next(
        (p for p in (DEVICE / 'kits/ArmSmmu4K', ROOT / 'kits/ArmSmmu4K') if list(p.glob('ArmSmmu4K*.c'))),
        None,
    )
    if smmu_dir is None:
        raise SystemExit(f'Missing ArmSmmu4K sources under {DEVICE}/kits/ArmSmmu4K or {ROOT}/kits/ArmSmmu4K')
    print(f'Using ArmSmmu4K from {smmu_dir}')

    gmu_dir = next(
        (p for p in (
            ROOT / 'kits/j716f/display27',
            ROOT / 'kits/q706f/display27',
            DEVICE / 'package/display27',
        ) if (p / 'A650Gmu.c').is_file()),
        None,
    )
    if gmu_dir is None:
        raise SystemExit(f'Missing A650Gmu.c under {ROOT}/kits or {DEVICE}/package/display27')

    sources: list[Path] = []
    sources += sorted(smmu_dir.glob('ArmSmmu4K*.c'))
    sources += [ROOT / 'kits/AdrenoPM4/AdrenoPM4.c']
    sources += [ROOT / 'kits/AdrenoFirmware' / f'{name}.c' for name in (
        'AdrenoFirmware', 'AdrenoHfi', 'AdrenoHfiStartup', 'AdrenoHfiVotes',
    )]
    sources += [gmu_dir / 'A650Gmu.c']
    sources += [driver / f'{name}.cpp' for name in (
        'NativeAdrenoGpuContext', 'NativeAdrenoSmmuContext', 'NativeAdrenoSmmuMemory',
        'NativeAdrenoMemory', 'NativeAdrenoCpu', 'NativeAdrenoVm', 'NativeAdrenoRing',
        'NativeAdrenoSubmit', 'NativeAdrenoTimer', 'NativeAdrenoUserClient',
        'NativeAdrenoPublish', 'NativeAdrenoCpInit', 'NativeAdrenoIrq',
        'NativeAdrenoGmuContext', 'NativeAdrenoGmuMemory',
    )]

    objects: list[Path] = []
    is_macos = 'XNU_TARGET_OS_OSX' in ' '.join(cxx_recipe['arguments'])
    for source in sources:
        if is_macos and source.name == 'NativeAdrenoPublish.cpp':
            staged = out / 'NativeAdrenoPublish.macos.cpp'
            text = source.read_text(encoding='utf-8')
            if '"backboardd"' not in text:
                raise SystemExit('NativeAdrenoPublish.cpp missing expected render-server checks')
            staged.write_text(text.replace('"backboardd"', '"WindowServer"'), encoding='utf-8')
            source = staged
        recipe = c_recipe if source.suffix == '.c' else cxx_recipe
        obj = out / (source.stem + ('.kit.o' if source.suffix == '.c' else '.o'))
        command: list[str] = []
        i = 0
        args = recipe['arguments']
        while i < len(args):
            value = args[i]
            if value == recipe['file']:
                command.append(str(source))
            elif value == '-o':
                command += ['-o', str(obj)]
                i += 1
            elif value in ('-MF', '-MJ'):
                i += 1
            elif value == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
                i += 1
            elif not value.startswith('-W') and value not in ('-MD', '-MP'):
                command.append(value)
            i += 1
        command += [
            '-I', str(ROOT / 'kits/AdrenoPM4'),
            '-I', str(smmu_dir),
            '-I', str(ROOT / 'kits/AdrenoFirmware'),
            '-I', str(gmu_dir),
            '-I', str(ROOT / '.cache/xnu-work/osfmk'),
            '-I', str(driver),
            '-mtune=cortex-a77',
            '-Wall', '-Wextra', '-Werror',
            '-Wno-unused-parameter',
            '-Wno-incompatible-sysroot',
            '-Wno-c99-designator',
            '-Wno-reorder-init-list',
            '-Wno-deprecated-enum-enum-conversion',
            '-Wno-missing-designated-field-initializers',
            '-Wno-unnecessary-virtual-specifier',
        ]
        result = subprocess.run(command, cwd=recipe['directory'], capture_output=True, text=True)
        if result.returncode != 0:
            raise SystemExit(f'{source}:\n{result.stderr[-3000:]}')
        objects.append(obj)

    archive = out / 'libAdreno650.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', str(archive), *[str(o) for o in objects]], check=True)

    # build-xnu-4k-baseline.sh hardcodes build/adreno740/libAdreno740.a when XNU_NATIVE_ADRENO=1.
    compat_dir = ROOT / 'build/adreno740'
    compat_dir.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(archive, compat_dir / 'libAdreno740.a')

    nm = subprocess.run(['xcrun', 'nm', '-gP', str(archive)], capture_output=True, text=True, check=True).stdout.splitlines()
    defined = {f.split()[0] for f in nm if len(f.split()) > 1 and f.split()[1] in 'TSDBC'}
    undefined = {f.split()[0] for f in nm if len(f.split()) > 1 and f.split()[1] == 'U'}
    missing = sorted(
        s for s in undefined - defined
        if re.search(r'NativeAdreno|native_adreno|ArmSmmu4K|AdrenoPM4|AdrenoHfi|AdrenoFirmware|A650Gmu|Sheng', s)
    )
    if missing:
        raise SystemExit('NativeAdreno symbols used but not built here: ' + ', '.join(missing))

    required = (
        '_NativeAdrenoGpuContextBringup', '_NativeAdrenoGpuContextBuffers', '_NativeAdrenoGpuContextVm',
        '_native_adreno_publish', '_native_adreno_submit_ring_words', '_native_adreno_wait_ring_fence',
        '_native_adreno_reclaim_after_gpu_reset', '_ArmSmmu4KAttachStreams', '_AdrenoPM4Type7',
        '_NativeAdrenoGmuContextBringupRoutes', '_NativeAdrenoGmuContextPayloads',
        '_A650GmuColdStart', '_A650GmuBuildStartup',
    )
    absent = [s for s in required if s not in defined]
    if absent:
        raise SystemExit('Required definitions absent: ' + ', '.join(absent))

    print(f'PASS: {len(objects)} NativeAdreno a650 objects archived -> {archive}')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
