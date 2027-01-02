#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build signed macOS 27.3 (26C5035r) QCA6390 Wi-Fi 6 userspace supplicant for TB-Q706F.

Invoked by UniXNU scripts/build-boot-runtime.py via board.toml [payload.runtime]:
  wifi_tool = "scripts/build-q706f-wifi-userspace.py"
  wifi_target = "macos27"
  wifi_bin_prefix = "bin"

Stages into the NGPUADD2 owner addon:
  - bin/unixnu-wpa_supplicant                       (/private/var/ngpu/bin/unixnu-wpa_supplicant, 4K ad-hoc signed)
  - bin/unixnu-wifi-start.sh                        (/private/var/ngpu/bin/unixnu-wifi-start.sh)
  - etc/wifi/wpa_supplicant.conf                    (/private/var/ngpu/etc/wifi/wpa_supplicant.conf)
  - Library/LaunchDaemons/org.unixnu.wifi.supplicant.plist
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
from pathlib import Path

WIFI_START_SH = """#!/bin/sh
# TB-Q706F macOS 27.3 QCA6390 Wi-Fi supplicant launcher:
# Ensures SystemConfiguration has registered en0 as Hardware Port: Wi-Fi before
# starting unixnu-wpa_supplicant over org.unixnu.wifi.control (-D sheng).
exec >/dev/console 2>&1

if ! /usr/sbin/networksetup -listallhardwareports 2>/dev/null | /usr/bin/grep -q 'Hardware Port: Wi-Fi'; then
  /usr/sbin/networksetup -detectnewhardware >/dev/null 2>&1 || true
  /bin/sleep 1
fi

IFACE=$(/usr/sbin/networksetup -listallhardwareports 2>/dev/null | /usr/bin/awk '/Hardware Port: Wi-Fi/{f=1;next} f&&/Device:/{print $2;exit}')
[ -n "$IFACE" ] || IFACE=en0

/bin/echo "q706f-wifi: starting unixnu-wpa_supplicant on $IFACE"
exec /private/var/ngpu/bin/unixnu-wpa_supplicant -i "$IFACE" -D sheng -c /private/var/ngpu/etc/wifi/wpa_supplicant.conf -s
"""


def find_ath12k() -> Path:
    cands: list[Path] = []
    if os.environ.get("UNIXNU_ATH12K_DIR"):
        cands.append(Path(os.environ["UNIXNU_ATH12K_DIR"]).expanduser())
    here = Path(__file__).resolve().parents[1]
    cands.extend([
        here / "drivers/Ath12kWifi",
        here.parent / "tree/drivers/Ath12kWifi",
    ])
    if os.environ.get("UNIXNU_CORE"):
        cands.append(Path(os.environ["UNIXNU_CORE"]).expanduser() / "drivers/Ath12kWifi")
    for p in cands:
        if (p / "tools/build-supplicant.py").is_file():
            return p.resolve()
    raise SystemExit(f"Ath12kWifi component not found (checked {cands})")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("output", type=Path)
    ap.add_argument("target", choices=["macos27"])
    ap.add_argument(
        "--pagesize",
        type=int,
        choices=(4096, 16384),
        default=int(os.environ.get("UNIXNU_PAGE_SIZE", "4096")),
    )
    args = ap.parse_args()

    ath12k = find_ath12k()
    subprocess.run(
        [
            sys.executable,
            str(ath12k / "tools/build-supplicant.py"),
            "--target",
            "macos",
        ],
        check=True,
    )
    built_bin = ath12k / "out/wpa-macos/bin/wpa_supplicant"
    if not built_bin.is_file():
        raise SystemExit(f"Expected built supplicant missing: {built_bin}")

    out = args.output.resolve()
    bin_dir = out / "bin"
    etc_wifi = out / "etc/wifi"
    daemons_dir = out / "daemons"
    for d in (bin_dir, etc_wifi, daemons_dir):
        if d.exists():
            shutil.rmtree(d)
        d.mkdir(parents=True, exist_ok=True)

    supp_dst = bin_dir / "unixnu-wpa_supplicant"
    shutil.copy2(built_bin, supp_dst)
    supp_dst.chmod(0o755)

    subprocess.run(
        [
            "codesign",
            "--force",
            "--sign",
            "-",
            "--pagesize",
            str(args.pagesize),
            "--identifier",
            "org.unixnu.wpa_supplicant",
            str(supp_dst),
        ],
        check=True,
    )
    subprocess.run(["codesign", "--verify", "--strict", str(supp_dst)], check=True)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(supp_dst)],
        check=True,
        capture_output=True,
        text=True,
    ).stderr
    match = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
    if not match:
        raise SystemExit("signed unixnu-wpa_supplicant has no CDHash")

    start_dst = bin_dir / "unixnu-wifi-start.sh"
    start_dst.write_text(WIFI_START_SH, encoding="utf-8", newline="\n")
    start_dst.chmod(0o755)

    conf_dst = etc_wifi / "wpa_supplicant.conf"
    conf_dst.write_text("ap_scan=1\n", encoding="utf-8", newline="\n")
    conf_dst.chmod(0o644)

    plist_dst = daemons_dir / "org.unixnu.wifi.supplicant.plist"
    plist_dst.write_bytes(
        plistlib.dumps(
            {
                "Label": "org.unixnu.wifi.supplicant",
                "ProgramArguments": ["/bin/sh", "/private/var/ngpu/bin/unixnu-wifi-start.sh"],
                "RunAtLoad": True,
                "KeepAlive": True,
                "ThrottleInterval": 2,
                "UserName": "root",
            },
            fmt=plistlib.FMT_XML,
        )
    )
    plist_dst.chmod(0o644)

    report = {
        "built": True,
        "target": args.target,
        "component": str(ath12k),
        "daemons_prefix": "Library/LaunchDaemons",
        "cdhash": match[1],
        "pagesize": args.pagesize,
        "files": {
            "bin/unixnu-wpa_supplicant": hashlib.sha256(supp_dst.read_bytes()).hexdigest(),
            "bin/unixnu-wifi-start.sh": hashlib.sha256(start_dst.read_bytes()).hexdigest(),
            "etc/wifi/wpa_supplicant.conf": hashlib.sha256(conf_dst.read_bytes()).hexdigest(),
            "Library/LaunchDaemons/org.unixnu.wifi.supplicant.plist": hashlib.sha256(plist_dst.read_bytes()).hexdigest(),
        },
    }
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"[OK] Staged Q706F macOS 27.3 Wi-Fi userspace supplicant in {out} (CDHash={match[1]})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
