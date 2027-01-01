#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Patch UniXNU/scripts/build-native-metal-plugin.py for TB-Q706F (SM8250 / Adreno 650 Stage-5):
  1. Use plain Mesa 85fda3b + Mesa.patch (mesa-a650 / mesa-a650-arm64e) and its 11 NIR/IR3 archives
     matching 7HE-W0R1D/UniXNU-pipa-macos27 NativeMetal.patch (665 KB).
  2. Compile Rust arm64e staticlib with RUSTFLAGS="-C target-feature=-rcpc2" (Kryo 585 has no LRCPC2).
  3. Pass -DNM_V2_PIPA to ObjC++ link (enables pipa_scanout.mm compressed UBWC GPU scanout +
     pipa_ws_pacing.mm ca-triple-buffer & ca-free-wakeup inside WindowServer).
  4. Pass --chip 0x06050002 to nm_air_precompile (with graceful fallback on unsupported shaders).
  5. Run Tier-1 static ARM64e SW-PAC rewriter + LC_SYMTAB 8-byte alignment check before codesign.
"""
from __future__ import annotations

import argparse
from pathlib import Path


def replace_once(text: str, old: str, new: str, label: str) -> str:
    if old not in text:
        raise SystemExit(f'Expected anchor not found ({label}) in build-native-metal-plugin.py')
    return text.replace(old, new, 1)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--builder', type=Path, required=True, help='Path to unixnu/scripts/build-native-metal-plugin.py')
    ap.add_argument('--rewriter', type=Path, required=True, help='Path to device/scripts/rewrite-arm64e-pac.py')
    ap.add_argument('--adreno-abi-dir', type=Path, required=True, help='Path to unixnu/drivers/Adreno740 (for NativeAdrenoABI.h)')
    ap.add_argument('--mesa-src', type=Path, required=True, help='Absolute path to plain Mesa 85fda3b+Mesa.patch checkout')
    ap.add_argument('--mesa-arm64e', type=Path, required=True, help='Absolute path to prebuilt arm64e Mesa build dir')
    ap.add_argument('--mesa-venv', type=Path, required=True, help='Absolute path to Mesa meson/mako python venv')
    args = ap.parse_args()

    p = args.builder
    s = p.read_text(encoding='utf-8')

    mesa_src_str = str(args.mesa_src.resolve())
    mesa_arm64e_str = str(args.mesa_arm64e.resolve())
    mesa_venv_str = str(args.mesa_venv.resolve())

    # 1. Point Mesa source & arm64e build to absolute plain Mesa 85fda3b + Mesa.patch paths
    #    (build-native-metal-plugin.py runs from unixnu/out/.../tree/, not unixnu/)
    s = replace_once(
        s,
        "DEFAULT_MESA_ARM64E = ROOT / 'build/mesa-tu-macos27'\n"
        "DEFAULT_MESA_HOST = ROOT / 'build/mesa-compiler-host'\n"
        "DEFAULT_MESA_SRC = ROOT / '.cache/mesa-work'",
        f"DEFAULT_MESA_ARM64E = Path({mesa_arm64e_str!r})\n"
        f"DEFAULT_MESA_HOST = ROOT / 'build/mesa-a650-host'\n"
        f"DEFAULT_MESA_SRC = Path({mesa_src_str!r})",
        'DEFAULT_MESA_* paths',
    )
    s = replace_once(
        s,
        "'default_mesa': ROOT / 'build/mesa-tu-macos27',",
        f"'default_mesa': Path({mesa_arm64e_str!r}),",
        'TARGET_CONFIG macos27 default_mesa',
    )

    # 2. Match pipa-macos27's exact 11 NIR/IR3 Mesa archives (compiler-shim is excluded for V2)
    s = replace_once(
        s,
        "MESA_COMPILER_ARCHIVES = (\n"
        "    'src/freedreno/ir3/libfreedreno_ir3.a',\n"
        "    'src/freedreno/isa/libir3encode.a',\n"
        "    'src/freedreno/isa/libir3decode.a',\n"
        "    'src/freedreno/common/libfreedreno_common.a',\n"
        "    'src/freedreno/fdl/libfreedreno_layout.a',\n"
        "    'src/compiler/spirv/libvtn.a',\n"
        "    'src/compiler/nir/libnir.a',\n"
        "    'src/compiler/libcompiler.a',\n"
        "    'src/compiler/isaspec/libisaspec.a',\n"
        "    'src/util/libmesa_util.a',\n"
        "    'src/c11/impl/libmesa_util_c11.a',\n"
        "    'src/util/libmesa_util_simd.a',\n"
        "    'src/util/blake3/libblake3.a',\n"
        "    'src/util/libxmlconfig.a',\n"
        ")",
        "MESA_COMPILER_ARCHIVES = (\n"
        "    'src/freedreno/ir3/libfreedreno_ir3.a',\n"
        "    'src/freedreno/isa/libir3encode.a',\n"
        "    'src/freedreno/isa/libir3decode.a',\n"
        "    'src/freedreno/common/libfreedreno_common.a',\n"
        "    'src/compiler/nir/libnir.a',\n"
        "    'src/compiler/libcompiler.a',\n"
        "    'src/compiler/isaspec/libisaspec.a',\n"
        "    'src/util/libmesa_util.a',\n"
        "    'src/c11/impl/libmesa_util_c11.a',\n"
        "    'src/util/libmesa_util_simd.a',\n"
        "    'src/util/blake3/libblake3.a',\n"
        ")",
        'MESA_COMPILER_ARCHIVES',
    )

    # 3. Host Mesa compiler archives: use softpipe + freedreno tools (works on plain 85fda3b + Mesa.patch)
    s = replace_once(
        s,
        "    venv = ROOT / '.cache/mesa-venv'\n"
        "    ninja_env = clean_compiler_env()\n"
        "    ninja_env['PATH'] = f\"{ROOT / '.cache/mesa-tools/bin'}:{venv / 'bin'}:{ninja_env.get('PATH', '')}\"\n"
        "    ninja_env.update(CC=tools['clang'], CXX=tools['clang++'], SDKROOT=tools['sdk'])\n"
        "    if not (mesa_host / 'build.ninja').is_file():\n"
        "        mesa_host.mkdir(parents=True, exist_ok=True)\n"
        "        opts = [\n"
        "            '-Dgallium-drivers=', '-Dvulkan-drivers=freedreno', '-Dfreedreno-kmds=darwin',\n"
        "            f'-Dtu-darwin-abi-dir={ROOT / \"drivers/Adreno740\"}', '-Dplatforms=macos',\n"
        "            '-Dglx=disabled', '-Degl=disabled', '-Dgbm=disabled', '-Dopengl=false',\n"
        "            '-Dgles1=disabled', '-Dgles2=disabled', '-Dllvm=disabled', '-Dshared-glapi=disabled',\n"
        "            '-Dxmlconfig=disabled', '-Dshader-cache=enabled', '-Dtools=', '-Dbuild-tests=false',\n"
        "            '-Dvideo-codecs=', '-Dvulkan-layers=', '-Dlibunwind=disabled', '-Dlmsensors=disabled',\n"
        "            '-Dvalgrind=disabled', '-Dexpat=disabled', '-Dzstd=disabled',\n"
        "            '-Dbuildtype=release', '-Db_ndebug=true',\n"
        "        ]\n"
        "        run([venv / 'bin/meson', 'setup', mesa_host, mesa_src, '--wrap-mode=nodownload', *opts], env=ninja_env)",
        f"    venv = Path({mesa_venv_str!r})\n"
        "    ninja_env = clean_compiler_env()\n"
        "    ninja_env['PATH'] = f\"{venv / 'bin'}:/opt/homebrew/opt/bison/bin:/opt/homebrew/bin:/usr/local/bin:{ninja_env.get('PATH', '')}\"\n"
        "    ninja_env.update(CC=tools['clang'], CXX=tools['clang++'], SDKROOT=tools['sdk'])\n"
        "    if not (mesa_host / 'build.ninja').is_file():\n"
        "        mesa_host.mkdir(parents=True, exist_ok=True)\n"
        "        opts = [\n"
        "            '-Dgallium-drivers=softpipe', '-Dvulkan-drivers=', '-Dplatforms=', '-Dtools=freedreno',\n"
        "            '-Dglx=disabled', '-Degl=disabled', '-Dgbm=disabled', '-Dopengl=true',\n"
        "            '-Dgles1=disabled', '-Dgles2=disabled', '-Dllvm=disabled',\n"
        "            '-Dxmlconfig=disabled', '-Dshader-cache=disabled', '-Dbuild-tests=false',\n"
        "            '-Dvideo-codecs=', '-Dlibunwind=disabled', '-Dlmsensors=disabled',\n"
        "            '-Dvalgrind=disabled', '-Dexpat=disabled', '-Dzstd=disabled',\n"
        "            '-Dbuildtype=release', '-Db_ndebug=true',\n"
        "        ]\n"
        "        run([venv / 'bin/meson', 'setup', mesa_host, mesa_src, '--wrap-mode=nofallback', *opts], env=ninja_env)",
        'ensure_host_mesa_compiler_archives',
    )

    # 4. Expand offline A650 air-cache precompile list with interactive macOS 27 UI frameworks
    #    (AppKit, SwiftUICore, CoreMaterial, System Settings, Dock, Finder, ControlCenter)
    #    and pass --chip 0x06050002 to nm_air_precompile + graceful fallback.
    s = replace_once(
        s,
        "    'System/Library/Frameworks/SwiftUI.framework',\n"
        "    'System/Library/PrivateFrameworks/SwiftUI.framework',",
        "    'System/Library/Frameworks/SwiftUI.framework',\n"
        "    'System/Library/PrivateFrameworks/SwiftUI.framework',\n"
        "    'System/Library/Frameworks/SwiftUICore.framework',\n"
        "    'System/Library/PrivateFrameworks/SwiftUICore.framework',\n"
        "    'System/Library/Frameworks/AppKit.framework',\n"
        "    'System/Library/PrivateFrameworks/CoreMaterial.framework',\n"
        "    'System/Applications/System Settings.app',\n"
        "    'System/Library/CoreServices/Dock.app',\n"
        "    'System/Library/CoreServices/Finder.app',\n"
        "    'System/Library/CoreServices/ControlCenter.app',\n"
        "    'System/Library/CoreServices/SystemUIServer.app',",
        'CORE_DESKTOP_FRAMEWORK_RELPATHS interactive UI expansion',
    )
    s = replace_once(
        s,
        "[str(worker), str(sp), '--cache-dir', str(out_cache), '--fs-desc-set-1'],",
        "[str(worker), str(sp), '--cache-dir', str(out_cache), '--fs-desc-set-1', '--chip', '0x06050002'],",
        'nm_air_precompile --chip',
    )
    s = replace_once(
        s,
        "        if tcfg['macos']:\n"
        "            effective_air_tar = ensure_desktop_seed_air_cache_tar(\n"
        "                source, mesa_src, mesa_host, tools, os_root)",
        "        if tcfg['macos']:\n"
        "            try:\n"
        "                effective_air_tar = ensure_desktop_seed_air_cache_tar(\n"
        "                    source, mesa_src, mesa_host, tools, os_root)\n"
        "            except Exception as exc:\n"
        "                print(f'[WARN] A650 air-cache precompile skipped ({exc}); continuing with runtime AIR->NIR->IR3', flush=True)\n"
        "                effective_air_tar = None",
        'ensure_desktop_seed_air_cache_tar fallback',
    )

    # 5. Symlink drivers/Adreno740 for NativeAdrenoABI.h before Mesa check
    abi_dir_str = str(args.adreno_abi_dir.resolve())
    s = replace_once(
        s,
        "    if not dry_run:\n        ensure_mesa_compiler_archives(mesa_arm64e, mesa_src, target=target)",
        f"    _abi_link = ROOT / 'drivers/Adreno740'\n"
        f"    if not _abi_link.exists():\n"
        f"        _abi_link.parent.mkdir(parents=True, exist_ok=True)\n"
        f"        _abi_link.symlink_to({abi_dir_str!r})\n"
        f"    if not dry_run:\n"
        f"        ensure_mesa_compiler_archives(mesa_arm64e, mesa_src, target=target)",
        'Adreno740 ABI symlink',
    )

    # 6. Rust -C target-feature=-rcpc2 (Kryo 585 lacks ARMv8.4 LRCPC2)
    s = replace_once(
        s,
        "    cargo_env = dict(os.environ, RUSTC_BOOTSTRAP='1', SDKROOT=tools['sdk'])",
        "    _rf = (os.environ.get('RUSTFLAGS', '') + ' -C target-feature=-rcpc2').strip()\n"
        "    cargo_env = dict(os.environ, RUSTC_BOOTSTRAP='1', SDKROOT=tools['sdk'], RUSTFLAGS=_rf)",
        'cargo_env RUSTFLAGS -rcpc2',
    )

    # 7. Define -DNM_V2_PIPA and optional weak-lookup scanout symbols on ObjC++ bundle link
    s = replace_once(
        s,
        "        tools['clang++'], *objcxx_flags, '-std=c++20', '-fobjc-arc', '-Wno-deprecated-declarations', '-bundle',",
        "        tools['clang++'], *objcxx_flags, '-std=c++20', '-fobjc-arc', '-Wno-deprecated-declarations', '-DNM_V2_PIPA', '-bundle',",
        'link_cmd -DNM_V2_PIPA',
    )
    s = replace_once(
        s,
        "        '-Wl,-dead_strip', f'-Wl,-map,{link_map}',",
        "        '-Wl,-dead_strip', f'-Wl,-map,{link_map}',\n"
        "        '-Wl,-U,_nmb_scanout_convert_air', '-Wl,-U,_native_bridge_metal_library_with_air',\n"
        "        '-Wl,-U,_NBWaitInFlight', '-Wl,-U,_NBTraceSwap',",
        'link_cmd scanout -Wl,-U symbols',
    )

    # 8. Tier-1 static ARM64e SW-PAC rewrite + LC_SYMTAB alignment check before Mach-O audit & codesign
    rewriter_str = str(args.rewriter.resolve())
    s = replace_once(
        s,
        "    hygiene = audit_post_link_macho(exe, tools['otool'], tools['nm'], allow_exceptions=debug)",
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
        f"    hygiene = audit_post_link_macho(exe, tools['otool'], tools['nm'], allow_exceptions=debug)",
        'audit_post_link_macho SW-PAC hook',
    )

    p.write_text(s, encoding='utf-8')
    print(f'[OK] Patched {p} for Adreno 650 Stage-5 (Mesa 85fda3b+Mesa.patch, -rcpc2, -DNM_V2_PIPA, Tier-1 SW-PAC)')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
