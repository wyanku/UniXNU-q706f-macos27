#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""
Convert UniXNU payload.img (512B-sector FAT ramdisk) into a 512 MiB 4K-sector
FAT32 ESP image (esp.img) matching TB-Q706F LUN 0 partition #19 ('esp',
LBA 40351488..40482559, 4096-byte UFS sectors).
"""
from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

ESP_SIZE_MIB = 512
ESP_SIZE_BYTES = ESP_SIZE_MIB * 1024 * 1024


def verify_fat32_4k_bpb(esp_path: Path) -> dict:
    data = esp_path.read_bytes()
    if len(data) != ESP_SIZE_BYTES:
        raise RuntimeError(f"esp.img size mismatch: {len(data)} != {ESP_SIZE_BYTES}")
    bpb = data[:512]
    bps = struct.unpack_from("<H", bpb, 11)[0]
    spc = bpb[13]
    rsv = struct.unpack_from("<H", bpb, 14)[0]
    nfats = bpb[16]
    tot32 = struct.unpack_from("<I", bpb, 32)[0]
    fatsz32 = struct.unpack_from("<I", bpb, 36)[0]
    if bpb[510:512] != b"\x55\xaa":
        raise RuntimeError(f"Invalid FAT32 boot signature: {bpb[510:512].hex()}")
    if bps != 4096 or spc != 1:
        raise RuntimeError(f"Expected 4K-sector FAT32 (bps=4096, spc=1), got bps={bps}, spc={spc}")
    clusters = (tot32 - rsv - nfats * fatsz32) // spc
    if clusters < 65525:
        raise RuntimeError(f"FAT32 cluster count too small: {clusters}")
    info = {"bps": bps, "spc": spc, "tot32": tot32, "clusters": clusters}
    print(f"[OK] FAT32 4K BPB verified: {info}")
    return info


def find_mkfs_vfat() -> str:
    mkfs = shutil.which("mkfs.vfat")
    if mkfs:
        return mkfs
    for cand in ("/opt/homebrew/opt/dosfstools/sbin/mkfs.vfat", "/usr/local/opt/dosfstools/sbin/mkfs.vfat", "/sbin/mkfs.vfat"):
        if Path(cand).is_file():
            return cand
    prefix = subprocess.check_output(["brew", "--prefix", "dosfstools"], text=True).strip()
    cand = Path(prefix) / "sbin" / "mkfs.vfat"
    if cand.is_file():
        return str(cand)
    raise RuntimeError("mkfs.vfat not found (install dosfstools)")


def patch_adt_sip_disable(adt_path: Path, lp_sip0: int = 0x67) -> None:
    """Set /chosen/asmb/lp-sip0 (uint64) to 0x67 (standard csrutil disable) so macOS 27.3
    launchd honors /private/var/db/com.apple.xpc.launchd/disabled*.plist from lite=3."""
    raw = adt_path.read_bytes()

    def parse_node(buf: bytes, off: int):
        nprops, nchildren = struct.unpack_from("<II", buf, off)
        off += 8
        props = []
        for _ in range(nprops):
            name = buf[off : off + 32].split(b"\x00", 1)[0].decode("ascii", "replace")
            raw_sz = struct.unpack_from("<I", buf, off + 32)[0]
            sz = raw_sz & 0x7FFFFFFF
            off += 36
            val = buf[off : off + sz]
            off += (sz + 3) & ~3
            props.append([name, raw_sz, val])
        children = []
        for _ in range(nchildren):
            ch, off = parse_node(buf, off)
            children.append(ch)
        return {"props": props, "children": children}, off

    def dump_node(node) -> bytes:
        out = bytearray()
        out += struct.pack("<II", len(node["props"]), len(node["children"]))
        for name, raw_sz, val in node["props"]:
            nb = name.encode("ascii")[:31].ljust(32, b"\x00")
            out += nb + struct.pack("<I", raw_sz) + val
            pad = (-len(val)) & 3
            if pad:
                out += b"\x00" * pad
        for ch in node["children"]:
            out += dump_node(ch)
        return bytes(out)

    root, end = parse_node(raw, 0)
    if end != len(raw):
        raise RuntimeError(f"ADT parse length mismatch: {end} != {len(raw)}")

    def node_name(n) -> str:
        for k, _, v in n["props"]:
            if k == "name":
                return v.rstrip(b"\x00").decode("ascii", "replace")
        return ""

    patched = False
    for ch in root["children"]:
        if node_name(ch) == "chosen":
            for c in ch["children"]:
                if node_name(c) == "asmb":
                    for p in c["props"]:
                        if p[0] == "lp-sip0" and len(p[2]) == 8:
                            p[2] = struct.pack("<Q", lp_sip0)
                            patched = True
    if not patched:
        raise RuntimeError("Could not locate /chosen/asmb/lp-sip0 in kernel.macho.adt")

    out_bytes = dump_node(root)
    if len(out_bytes) != len(raw):
        raise RuntimeError(f"ADT size changed after lp-sip0 patch: {len(out_bytes)} != {len(raw)}")
    adt_path.write_bytes(out_bytes)
    print(f"[OK] Patched {adt_path.name}: /chosen/asmb/lp-sip0 = {lp_sip0:#x} ({len(out_bytes)}B)")


def pack_esp(payload_img: Path, out_esp: Path, volume_label: str = "Q706FESP") -> None:
    if not payload_img.is_file():
        raise FileNotFoundError(f"Missing payload.img: {payload_img}")

    mkfs = find_mkfs_vfat()
    env = dict(os.environ, MTOOLS_SKIP_CHECK="1", TZ="UTC")

    with tempfile.TemporaryDirectory(prefix="q706f-esp-") as td:
        tmp = Path(td)
        extract_dir = tmp / "extract"
        extract_dir.mkdir(parents=True, exist_ok=True)

        # Extract complete EFI tree from payload.img
        subprocess.run(["mcopy", "-i", str(payload_img), "-s", "-m", "::/EFI", str(extract_dir)], env=env, check=True)
        efi_dir = extract_dir / "EFI"
        unixnu_toml = efi_dir / "UniXNU" / "unixnu.toml"
        payloads_dir = efi_dir / "UniXNU" / "Payloads"
        if not unixnu_toml.is_file():
            raise RuntimeError(f"Missing {unixnu_toml}")

        print("=== EFI/UniXNU/unixnu.toml ===")
        print(unixnu_toml.read_text(encoding="utf-8", errors="replace"))

        required = ["kernel.macho", "kernel.macho.adt", "kernel.macho.trustcache"]
        for fname in required:
            p = payloads_dir / fname
            if not p.is_file() or p.stat().st_size == 0:
                raise RuntimeError(f"Missing or empty payload file: {p}")
        patch_adt_sip_disable(payloads_dir / "kernel.macho.adt", lp_sip0=0x67)
        print(f"[OK] Verified EFI/UniXNU/Payloads files: {[p.name for p in sorted(payloads_dir.iterdir())]}")

        out_esp.parent.mkdir(parents=True, exist_ok=True)
        with out_esp.open("wb") as f:
            f.truncate(ESP_SIZE_BYTES)
        subprocess.run([mkfs, "-F", "32", "-S", "4096", "-s", "1", "-n", volume_label, str(out_esp)], check=True)
        verify_fat32_4k_bpb(out_esp)

        subprocess.run(["mcopy", "-i", str(out_esp), "-s", "-Q", "-m", str(efi_dir), "::/"], env=env, check=True)
        verify_fat32_4k_bpb(out_esp)

        listing = subprocess.check_output(["mdir", "-i", str(out_esp), "::/EFI/UniXNU/Payloads"], env=env, text=True)
        print("=== mdir ::/EFI/UniXNU/Payloads ===")
        print(listing)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--payload", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--label", default="Q706FESP")
    args = ap.parse_args()
    pack_esp(args.payload, args.out, args.label)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
