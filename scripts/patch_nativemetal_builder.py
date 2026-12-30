#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Patch UniXNU/scripts/build-native-metal-plugin.py for TB-Q706F (SM8250 / Adreno 650):
  1. Pass --chip 0x06050002 to nm_air_precompile (Adreno 650 instead of A740 default),
     with safe fallback if offline precompilation encounters an unsupported shader.
  2. Run Tier-1 static ARM64e SW-PAC rewriter (rewrite-arm64e-pac.py) + LC_SYMTAB
     8-byte alignment assertion on NativeAdrenoMetal BEFORE Mach-O audit & codesign,
     so the post-rewrite CDHash enters owner-trust.bundle automatically.
"""
from __future__ import annotations

import argparse
from pathlib import Path


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--builder', type=Path, required=True, help='Path to unixnu/scripts/build-native-metal-plugin.py')
    ap.add_argument('--rewriter', type=Path, required=True, help='Path to device/scripts/rewrite-arm64e-pac.py')
    ap.add_argument('--adreno-abi-dir', type=Path, required=True, help='Path to unixnu/drivers/Adreno740 (for NativeAdrenoABI.h)')
    args = ap.parse_args()

    p = args.builder
    s = p.read_text(encoding='utf-8')

    old_precomp = "[str(worker), str(sp), '--cache-dir', str(out_cache), '--fs-desc-set-1'],"
    new_precomp = "[str(worker), str(sp), '--cache-dir', str(out_cache), '--fs-desc-set-1', '--chip', '0x06050002'],"
    if old_precomp not in s:
        raise SystemExit('Expected nm_air_precompile invocation not found in build-native-metal-plugin.py')
    s = s.replace(old_precomp, new_precomp, 1)

    old_seed_call = (
        "        if tcfg['macos']:\n"
        "            effective_air_tar = ensure_desktop_seed_air_cache_tar(\n"
        "                source, mesa_src, mesa_host, tools, os_root)"
    )
    new_seed_call = (
        "        if tcfg['macos']:\n"
        "            try:\n"
        "                effective_air_tar = ensure_desktop_seed_air_cache_tar(\n"
        "                    source, mesa_src, mesa_host, tools, os_root)\n"
        "            except Exception as exc:\n"
        "                print(f'[WARN] A650 air-cache precompile skipped ({exc}); continuing with runtime AIR->NIR->IR3', flush=True)\n"
        "                effective_air_tar = None"
    )
    if old_seed_call not in s:
        raise SystemExit('Expected ensure_desktop_seed_air_cache_tar call not found in build-native-metal-plugin.py')
    s = s.replace(old_seed_call, new_seed_call, 1)

    abi_dir_str = str(args.adreno_abi_dir.resolve())
    old_ensure = "    if not dry_run:\n        ensure_mesa_compiler_archives(mesa_arm64e, mesa_src, target=target)"
    new_ensure = (
        f"    _abi_link = ROOT / 'drivers/Adreno740'\n"
        f"    if not _abi_link.exists():\n"
        f"        _abi_link.parent.mkdir(parents=True, exist_ok=True)\n"
        f"        _abi_link.symlink_to({abi_dir_str!r})\n"
        f"    if not dry_run:\n"
        f"        ensure_mesa_compiler_archives(mesa_arm64e, mesa_src, target=target)"
    )
    if old_ensure not in s:
        raise SystemExit('Expected ensure_mesa_compiler_archives hook anchor not found in build-native-metal-plugin.py')
    s = s.replace(old_ensure, new_ensure, 1)

    rewriter_str = str(args.rewriter.resolve())
    old_audit = "    hygiene = audit_post_link_macho(exe, tools['otool'], tools['nm'], allow_exceptions=debug)"
    new_audit = (
        f"    # TB-Q706F SM8250 Tier-1 static ARM64e PAC/LRCPC/PSTATE rewrite before codesign & trustcache hashing\n"
        f"    run([sys.executable, {rewriter_str!r}, exe, '--in-place', '--allow-arm64', '--verify', '--stats'])\n"
        f"    _raw_exe = exe.read_bytes()\n"
        f"    _ncmds = struct.unpack_from('<I', _raw_exe, 16)[0]\n"
        f"    _off = 32\n"
        f"    for _ in range(_ncmds):\n"
        f"        _cmd, _cmdsz = struct.unpack_from('<II', _raw_exe, _off)\n"
        f"        if _cmd == 0x2:\n"
        f"            _symoff, _nsyms, _stroff, _strsz = struct.unpack_from('<IIII', _raw_exe, _off + 8)\n"
        f"            require(_symoff % 8 == 0 and _stroff % 8 == 0,\n"
        f"                    f'Misaligned LC_SYMTAB after strip/SW-PAC: symoff={{_symoff}} stroff={{_stroff}}')\n"
        f"            print(f'[OK] NativeAdrenoMetal Tier-1 SW-PAC & LC_SYMTAB aligned (symoff={{_symoff}}, stroff={{_stroff}})', flush=True)\n"
        f"        _off += _cmdsz\n"
        f"    hygiene = audit_post_link_macho(exe, tools['otool'], tools['nm'], allow_exceptions=debug)"
    )
    if old_audit not in s:
        raise SystemExit('Expected audit_post_link_macho hook anchor not found in build-native-metal-plugin.py')
    s = s.replace(old_audit, new_audit, 1)

    p.write_text(s, encoding='utf-8')
    print(f'[OK] Patched {p} for Adreno 650 (0x06050002) + Tier-1 SW-PAC')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
