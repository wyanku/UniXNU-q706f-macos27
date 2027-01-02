#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build signed macOS 27.3 (26C5035r) QCA6390 Bluetooth userspace for TB-Q706F.

Invoked by UniXNU scripts/build-boot-runtime.py via board.toml [payload.runtime]:
  bluetooth_tool = "scripts/build-q706f-bluetooth-userspace.py"
  bluetooth_target = "macos27"

Stages into the NGPUADD2 owner addon:
  - sbin/BlueTool            (shown over /usr/sbin/BlueTool via macos-addon-sbin.patch)
  - sbin/bluetoothd          (patched 26C5035r arm64e bluetoothd over /usr/sbin/bluetoothd)
  - lib/QcaBTType0.dylib     (shown over /usr/lib/QcaBTType0.dylib)
  - bin/unixnu-bluetooth-start.sh (/private/var/ngpu/bin/unixnu-bluetooth-start.sh)
  - Library/LaunchDaemons/org.unixnu.bluetooth.plist
"""
from __future__ import annotations

import argparse
import json
import os
import plistlib
import shutil
import subprocess
import sys
from pathlib import Path

BT_START_SH = """#!/bin/sh
# TB-Q706F macOS 27.3 Bluetooth bootstrap:
# launchd starts jobs in /System/Library/LaunchDaemons as Apple system services,
# where our owner-signed bluetoothd & BlueTool (trust category 0) would hit a
# Launch Constraint Violation. Re-bootstrap the exact same plists from
# /private/var/run/org.unixnu.bluetooth as ordinary system services once
# /dev/cu.BLTH is ready.
exec >/dev/console 2>&1
run=/private/var/run/org.unixnu.bluetooth
/bin/mkdir -p "$run"
n=0
while [ "$n" -lt 60 ] && [ ! -e /dev/cu.BLTH ]; do
  /bin/sleep 1
  n=$((n + 1))
done
for job in com.apple.BlueTool com.apple.bluetoothd; do
  /bin/launchctl bootout "system/$job" 2>/dev/null || true
  /bin/cp "/System/Library/LaunchDaemons/$job.plist" "$run/$job.plist"
  /usr/sbin/chown root:wheel "$run/$job.plist"
  /bin/chmod 644 "$run/$job.plist"
done
ours() {
  /bin/launchctl print "system/$1" 2>/dev/null | /usr/bin/grep -q "path = $run/$1.plist"
}
t=0
ok=0
while [ "$t" -lt 90 ]; do
  missing=0
  for job in com.apple.BlueTool com.apple.bluetoothd; do
    ours "$job" && continue
    missing=1
    ok=0
    /bin/launchctl bootout "system/$job" 2>/dev/null || true
    if /bin/launchctl bootstrap system "$run/$job.plist" 2>/dev/null; then
      /bin/echo "q706f-bt: $job loaded (check $t)"
      if [ "$job" = "com.apple.BlueTool" ] && ours com.apple.bluetoothd; then
        /bin/launchctl kickstart -k system/com.apple.bluetoothd 2>/dev/null || true
      fi
    fi
  done
  if [ "$missing" -eq 0 ]; then
    ok=$((ok + 1))
    [ "$ok" -ge 5 ] && break
  fi
  t=$((t + 1))
  /bin/sleep 2
done
/bin/echo "q706f-bt: done (checks=$t ok=$ok)"
"""


def find_qca_bluetooth(explicit: Path | None) -> Path:
    cands: list[Path] = []
    if explicit:
        cands.append(explicit)
    if os.environ.get("UNIXNU_CORE"):
        cands.append(Path(os.environ["UNIXNU_CORE"]) / "drivers/QcaBluetooth")
    here = Path(__file__).resolve().parents[1]
    cands.extend([
        here / "drivers/QcaBluetooth",
        here.parent / "tree/drivers/QcaBluetooth",
    ])
    for p in cands:
        if (p / "tools/build-userland.py").is_file():
            return p.resolve()
    raise SystemExit(f"QcaBluetooth component not found (checked {cands})")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("output", type=Path)
    ap.add_argument("target", choices=["macos27"])
    ap.add_argument("--os-root", type=Path, required=True)
    ap.add_argument("--component", type=Path)
    args = ap.parse_args()

    qcabt = find_qca_bluetooth(args.component)
    orig_btd = args.os_root / "usr/sbin/bluetoothd"
    if not orig_btd.is_file():
        raise SystemExit(f"Missing bluetoothd in mounted OS root: {orig_btd}")

    out = args.output.resolve()
    work = out / "_qcabt_build"
    work.mkdir(parents=True, exist_ok=True)

    subprocess.run(
        [
            sys.executable,
            str(qcabt / "tools/build-userland.py"),
            str(work),
            "--bluetoothd",
            str(orig_btd),
            "--os",
            "macos27",
        ],
        check=True,
    )
    userland_report = json.loads((work / "report.json").read_text(encoding="utf-8"))

    sbin_dir = out / "sbin"
    lib_dir = out / "lib"
    bin_dir = out / "bin"
    daemons_dir = out / "daemons"
    for d in (sbin_dir, lib_dir, bin_dir, daemons_dir):
        if d.exists():
            shutil.rmtree(d)
        d.mkdir(parents=True, exist_ok=True)

    for exe_name in ("BlueTool", "bluetoothd"):
        dst = sbin_dir / exe_name
        shutil.copy2(work / "bin" / exe_name, dst)
        dst.chmod(0o755)

    dylib_dst = lib_dir / "QcaBTType0.dylib"
    shutil.copy2(work / "lib/QcaBTType0.dylib", dylib_dst)
    dylib_dst.chmod(0o755)

    start_dst = bin_dir / "unixnu-bluetooth-start.sh"
    start_dst.write_text(BT_START_SH, encoding="utf-8", newline="\n")
    start_dst.chmod(0o755)

    plist_dst = daemons_dir / "org.unixnu.bluetooth.plist"
    plist_dst.write_bytes(
        plistlib.dumps(
            {
                "Label": "org.unixnu.bluetooth",
                "ProgramArguments": ["/bin/sh", "/private/var/ngpu/bin/unixnu-bluetooth-start.sh"],
                "RunAtLoad": True,
                "UserName": "root",
            },
            fmt=plistlib.FMT_XML,
        )
    )
    plist_dst.chmod(0o644)

    report = {
        "built": True,
        "target": args.target,
        "component": str(qcabt),
        "directories": {
            "sbin": "sbin",
            "lib": "lib",
            "bin": "bin",
            "Library/LaunchDaemons": "daemons",
        },
        "launchd_job_overrides": {},
        "files": userland_report.get("files", {}),
        "native_input_sha256": userland_report.get("native_input_sha256"),
        "native_uuid": userland_report.get("native_uuid"),
    }
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"[OK] Staged Q706F macOS 27.3 Bluetooth userspace in {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
