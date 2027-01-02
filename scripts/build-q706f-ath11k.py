#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build TB-Q706F QCA6390 Wi-Fi 6 kernel archive:
  build/pipa-ath11k-wifi/libPipaAth11kWifi.a

Invokes drivers/PipaAth11kWifi/tools/build-pipa-ath11k.py against pinned
UniXNU/Ath12kWifi + Linux ath11k sources using the exact XNU kernel clang &
arm64e target triple from build/xnu/ios-obj/.../bsd_init.o.json.
Never falls back to a silent stub archive in kernel builds.
"""
from __future__ import annotations

import json
import os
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


def find_builder() -> Path:
    cands = [
        DEVICE / 'drivers/PipaAth11kWifi/tools/build-pipa-ath11k.py',
        ROOT / 'drivers/PipaAth11kWifi/tools/build-pipa-ath11k.py',
    ]
    found = next((p for p in cands if p.is_file()), None)
    if found is None:
        raise SystemExit(f'build-q706f-ath11k: build-pipa-ath11k.py not found (checked {cands})')
    return found


def find_ath12k() -> Path:
    cands: list[Path] = []
    if os.environ.get('UNIXNU_ATH12K_DIR'):
        cands.append(Path(os.environ['UNIXNU_ATH12K_DIR']).expanduser())
    cands.extend([
        DEVICE / 'drivers/Ath12kWifi',
        ROOT / 'drivers/Ath12kWifi',
    ])
    if os.environ.get('UNIXNU_CORE'):
        cands.append(Path(os.environ['UNIXNU_CORE']).expanduser() / 'drivers/Ath12kWifi')
    found = next((p for p in cands if (p / 'deps/linux/drivers/net/wireless/ath/ath11k').is_dir()), None)
    if found is None:
        raise SystemExit(
            f'build-q706f-ath11k: Ath12kWifi with fetched deps/linux/.../ath11k not found (checked {cands})'
        )
    return found.resolve()


def main() -> int:
    builder = find_builder()
    if '--check' in sys.argv[1:]:
        raise SystemExit(subprocess.call([sys.executable, str(builder), *sys.argv[1:]]))

    ath12k_dir = find_ath12k()
    c_recipe = json.loads(xnu_recipe_path(ROOT, 'bsd', 'bsd_init.o.json').read_text().strip().rstrip(','))
    clang_bin = c_recipe['arguments'][0]
    target = next(
        (a.split('=', 1)[1] for a in c_recipe['arguments'] if a.startswith('--target=')),
        'arm64e-apple-ios27.0',
    )
    xcrun = shutil.which('xcrun')
    if xcrun:
        ar_bin = subprocess.check_output([xcrun, '--find', 'ar'], text=True).strip()
    else:
        ar_bin = shutil.which('llvm-ar') or shutil.which('ar') or 'ar'

    out_dir = ROOT / 'build/pipa-ath11k-wifi'
    out_dir.mkdir(parents=True, exist_ok=True)
    archive = out_dir / 'libPipaAth11kWifi.a'

    subprocess.run(
        [
            sys.executable,
            str(builder),
            '--ath12k',
            str(ath12k_dir),
            '--out',
            str(out_dir),
            '--cc',
            clang_bin,
            '--ar',
            ar_bin,
            '--target',
            target,
            *sys.argv[1:],
        ],
        check=True,
    )
    if not archive.is_file():
        raise SystemExit(f'build-q706f-ath11k: expected archive not produced at {archive}')

    nm_cmd = [xcrun, 'nm', '-gP', str(archive)] if xcrun else ['nm', '-gP', str(archive)]
    nm_lines = subprocess.check_output(nm_cmd, text=True).splitlines()
    defined = {ln.split()[0] for ln in nm_lines if len(ln.split()) > 1 and ln.split()[1] in 'TSDBC'}
    required = (
        '_nw_wifi_start',
        '_nw_wifi_step',
        '_nw_wifi_stop',
        '_nw_wifi_scan_frequencies',
        '_nw_wifi_connect',
        '_nw_wifi_disconnect',
        '_nw_wifi_power',
        '_nw_wifi_control_attach',
        '_ath11k_pci_init',
        '_ath11k_debug_mask',
    )
    missing = [s for s in required if s not in defined]
    if missing:
        raise SystemExit(f'build-q706f-ath11k: missing required symbols in {archive}: {missing}')

    print(f'PASS: Built & symbol-verified {archive} ({archive.stat().st_size} bytes, target={target})')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
