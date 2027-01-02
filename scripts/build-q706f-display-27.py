#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build TB-Q706F macOS 27.3 (26C5035r, arm64e) Stage-2 archive:
  build/native-legacy-display/libNativeLegacyDisplay.late.a

Bundles (all ABI-verified directly against 26C5035r kernelcache.decompressed,
with arm64e bti-c trampolines and zero uncovered extern "C" N_WEAK_DEF symbols):
  1. GopFramebuffer (483-slot IOMobileFramebufferLegacy + NativeGOPPresenter +
     LegacyDefaultSurface27 + Q706fDisplayProbe, 240 PPI 12.6" 2560x1600)
  2. AppleKeyStoreState (NativeKeyStoreEvents + KeyStoreProbe)
  3. SoftwareAES (285-slot IOAESAccelerator + NativeAES + SoftwareAesProbe)
  4. Q706fEthernet (400-slot IOEthernetController built-in en0 for IOTimeSync)
  5. PipaUsbHost (427-slot AppleUSBXHCI SM8250 DWC3 + PM8150B Type-C/OTG)
  6. Q706fDisplayStubs (strong non-weak fallbacks for optional DPU/GPU/backlight hooks)
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
from native_prelink import macho  # noqa: E402


def run(cmd: list[str | Path], **kw) -> str:
    proc = subprocess.run(
        [str(x) for x in cmd],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=180,
        **kw,
    )
    if proc.returncode != 0:
        raise SystemExit(
            f'command failed ({proc.returncode}): {" ".join(str(x) for x in cmd)}\n{proc.stdout[-4000:]}'
        )
    return proc.stdout


def require(cond: bool, why: str) -> None:
    if not cond:
        raise SystemExit(f'build-q706f-display-27: {why}')


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def xnu_recipe_path(root: Path, subdir: str, filename: str) -> Path:
    base = root / 'build/xnu/ios-obj'
    for cand in sorted(base.glob(f'*/{subdir}/*/{filename}')):
        if cand.is_file():
            return cand
    raise SystemExit(f'Missing XNU compile recipe {subdir}/.../{filename} under {base}')


def macho_any(data: bytes) -> dict:
    if len(data) >= 12 and (struct.unpack_from('<I', data, 8)[0] & 0xFF) == 2:
        data = data[:8] + bytes(4) + data[12:]
    return macho(data)


def text_bytes(path: Path) -> bytes:
    d = path.read_bytes()
    info = macho_any(d)
    sec = next(s for g in info['segments'] for s in g['sections'] if s['name'] == '__text')
    return d[sec['fileoff'] : sec['fileoff'] + sec['size']]


def llvm_tool(name: str) -> Path:
    found = shutil.which(name)
    if found:
        return Path(found)
    tc = os.environ.get('UNIXNU_TOOLCHAIN')
    if tc and (Path(tc) / 'bin' / name).is_file():
        return Path(tc) / 'bin' / name
    prefix = run(['brew', '--prefix', 'llvm']).strip()
    tool = Path(prefix) / 'bin' / name
    require(tool.is_file(), f'Missing LLVM tool {name}')
    return tool


def obj_symbols(raw: bytes) -> list[tuple[str, int, int, int]]:
    """Return list of (name, va, n_type, n_desc) from an object file."""
    img = macho_any(raw)
    st = next(p for c, p, _ in img['commands'] if c == 2)
    sy, scnt, strs, _ = struct.unpack_from('<4I', raw, st + 8)
    out = []
    for idx in range(scnt):
        ix, n_type, _sect, n_desc, va = struct.unpack_from('<IBBHQ', raw, sy + idx * 16)
        nm = raw[strs + ix : raw.index(b'\0', strs + ix)].decode('ascii', 'ignore')
        out.append((nm, va, n_type, n_desc))
    return out


def obj_vtable_relocs(raw: bytes, syms: list[tuple[str, int, int, int]], vt_name: str, count: int):
    img = macho_any(raw)
    vt_va = next((va for nm, va, t, _ in syms if nm == vt_name and t != 1), None)
    require(vt_va is not None, f'Missing vtable {vt_name}')
    relocs: dict[int, str] = {}
    vsec = None
    for seg in img['segments']:
        for sec in seg['sections']:
            if sec['va'] <= vt_va < sec['va'] + sec['size']:
                vsec = sec
                ro, rc = struct.unpack_from('<2I', raw, sec['command_offset'] + 56)
                for idx in range(rc):
                    off, bits = struct.unpack_from('<2I', raw, ro + idx * 8)
                    if (bits >> 27) & 1 and (bits >> 28) in (0, 11) and ((bits >> 25) & 3) == 3:
                        relocs[sec['va'] + off] = syms[bits & 0xFFFFFF][0]
    require(vsec is not None, f'Missing section for {vt_name}')
    names = [relocs.get(vt_va + 16 + i * 8) for i in range(count)]
    require(
        all(names) and (vt_va + 16 + count * 8) not in relocs,
        f'{vt_name}: expected exactly {count} vtable slots (missing={[i for i, x in enumerate(names) if not x][:8]})',
    )
    return vt_va, vsec, names


def main() -> int:
    objcopy = llvm_tool('llvm-objcopy')
    fp_dir = OUT / 'stage2'
    fp_dir.mkdir(parents=True, exist_ok=True)

    # Locate XNU C++ & C compile recipes
    r = json.loads(xnu_recipe_path(ROOT, 'iokit', 'IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
    require('XNU_TARGET_OS_OSX' in ' '.join(r['arguments']), 'build-q706f-display-27 requires macOS 27.3 (XNU_TARGET_OS_OSX)')

    device_dir = Path(os.environ['UNIXNU_DEVICE']).expanduser() if os.environ.get('UNIXNU_DEVICE') else ROOT
    src_dir = next(
        (
            p
            for p in (
                ROOT / 'kits/j716f/display27',
                ROOT / 'kits/q706f/display27',
                device_dir / 'package/display27',
            )
            if (p / 'Q706fDisplayProbe.cpp').is_file()
        ),
        None,
    )
    require(src_dir is not None, f'Missing Q706F Stage-2 display27 sources under {ROOT}/kits or {device_dir}/package')

    # Locate 26C5035r decompressed kernelcache
    kc_candidates = []
    if os.environ.get('Q706F_MACOS_KERNELCACHE'):
        kc_candidates.append(Path(os.environ['Q706F_MACOS_KERNELCACHE']))
    if len(ROOT.parents) >= 4:
        kc_candidates.append(ROOT.parents[3] / 'ipsw/26C5035r/kernelcache.decompressed')
    kc_candidates.append(ROOT / 'ipsw/26C5035r/kernelcache.decompressed')
    kc_path = next((p for p in kc_candidates if p.is_file()), None)
    require(kc_path is not None, f'Missing 26C5035r kernelcache.decompressed (tried {kc_candidates})')

    # Locate upstream UniXNU driver components
    core_dir = Path(os.environ['UNIXNU_CORE']) if os.environ.get('UNIXNU_CORE') else None
    def find_driver(name: str, marker: str) -> Path:
        cands = [ROOT / 'drivers' / name]
        if core_dir:
            cands.append(core_dir / 'drivers' / name)
        found = next((p for p in cands if (p / marker).is_file()), None)
        require(found is not None, f'Missing component drivers/{name}/{marker} (tried {cands})')
        return found

    gop_dir = find_driver('GopFramebuffer', 'NativeLegacyDisplay.cpp')
    aks_dir = find_driver('AppleKeyStoreState', 'NativeKeyStoreEvents.cpp')
    aes_dir = find_driver('SoftwareAES', 'NativeAES.cpp')

    # Locate IONetworkingFamily-188 headers
    ionet_candidates = []
    if os.environ.get('Q706F_IONETWORKING_FAMILY'):
        ionet_candidates.append(Path(os.environ['Q706F_IONETWORKING_FAMILY']))
    ionet_candidates.extend([
        device_dir / '.cache/IONetworkingFamily-188',
        ROOT / '.cache/IONetworkingFamily-188',
    ])
    ionet_dir = next((p for p in ionet_candidates if (p / 'IONetworkController.h').is_file()), None)
    require(ionet_dir is not None, f'Missing IONetworkingFamily-188 headers (tried {ionet_candidates})')

    # Build C++ compile command template
    cmd = []
    args = r['arguments']
    i = 0
    while i < len(args):
        v = args[i]
        if v == r['file']:
            cmd.append('__Q706F_SRC__')
        elif v == '-o':
            cmd += ['-o', '__Q706F_OBJ__']
            i += 1
        elif v == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif not v.startswith('-W'):
            cmd.append(v)
        i += 1
    cmd += [
        '-mtune=cortex-a77',
        '-Wall',
        '-Wextra',
        '-Werror',
        '-Wno-unused-parameter',
        '-Wno-unnecessary-virtual-specifier',
        '-Wno-c99-designator',
        '-Wno-reorder-init-list',
        '-Wno-deprecated-enum-enum-conversion',
        '-Wno-deprecated-anon-enum-enum-conversion',
        '-Wno-deprecated-volatile',
        '-Wno-unknown-warning-option',
        '-Wno-missing-designated-field-initializers',
        '-Wno-unused-but-set-global',
        '-Wno-unused-but-set-variable',
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-I', str(src_dir),
    ]

    def cxx(src: Path, obj: Path, extra: tuple[str, ...] = ()) -> None:
        c = [str(src) if x == '__Q706F_SRC__' else str(obj) if x == '__Q706F_OBJ__' else x for x in cmd] + list(extra)
        run(c, cwd=r['directory'])

    # Build C compile command template
    c_rec = json.loads(xnu_recipe_path(ROOT, 'bsd', 'bsd_init.o.json').read_text().strip().rstrip(','))
    c_tmpl = []
    ca = c_rec['arguments']
    cj = 0
    while cj < len(ca):
        v = ca[cj]
        if v == c_rec['file']:
            c_tmpl.append('__Q706F_CSRC__')
        elif v in ('-o', '-MF', '-MT', '-MJ'):
            if v == '-o':
                c_tmpl += ['-o', '__Q706F_COBJ__']
            cj += 1
        elif v == '-Xclang' and cj + 1 < len(ca) and ca[cj + 1].startswith('-W'):
            cj += 1
        elif not v.startswith('-W') and v not in ('-MD', '-MP'):
            c_tmpl.append(v)
        cj += 1
    c_tmpl += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter']

    def cc(src: Path, obj: Path, extra: tuple[str, ...] = ()) -> None:
        c = [str(src) if x == '__Q706F_CSRC__' else str(obj) if x == '__Q706F_COBJ__' else x for x in c_tmpl] + list(extra)
        run(c, cwd=c_rec['directory'])

    clang_bin = r['arguments'][0]
    target_flag = next((a for a in r['arguments'] if a.startswith('--target=')), '--target=arm64e-apple-ios27.0')

    def emit_trampolines(prefix: str, bindings: dict[str, int], data_syms: set[str], slide: int) -> list[Path]:
        txt = '.text\n.p2align 2\n'
        addr = ''
        for nm, va in sorted(bindings.items()):
            if nm in data_syms:
                addr += f'.globl {nm}\n.set {nm}, {va + slide:#x}\n'
            else:
                addr += f'.globl {nm}.original\n.set {nm}.original, {va + slide:#x}\n'
                txt += f'.globl {nm}\n{nm}:\n bti c\n b {nm}.original\n'
        bs = fp_dir / f'{prefix}-bindings.S'
        as_ = fp_dir / f'{prefix}-addresses.S'
        bo = fp_dir / f'{prefix}-bindings.o'
        ao = fp_dir / f'{prefix}-addresses.o'
        bs.write_text(txt, encoding='utf-8')
        as_.write_text(addr, encoding='utf-8')
        run([clang_bin, target_flag, '-c', bs, '-o', bo])
        run([clang_bin, target_flag, '-c', as_, '-o', ao])
        return [bo, ao]

    def stage_late_init(obj: Path, late_obj: Path, src_name: str) -> None:
        run([
            objcopy,
            '--remove-section=__DATA,__mod_init_func',
            f'--globalize-symbol=__GLOBAL__sub_I_{src_name}',
            obj,
            late_obj,
        ])
        require(text_bytes(obj) == text_bytes(late_obj), f'{src_name}: __text changed during late-init staging')

    # Parse 26C5035r fileset kernelcache
    kc_data = kc_path.read_bytes()
    nc = struct.unpack_from('<I', kc_data, 16)[0]
    at = 32
    kc_ents: dict[str, tuple[int, int]] = {}
    kc_segs: list[tuple[int, int, int, int]] = []
    for _ in range(nc):
        c_cmd, c_sz = struct.unpack_from('<II', kc_data, at)
        if c_cmd == 0x80000035:
            vm, fo, so = struct.unpack_from('<QQI', kc_data, at + 8)
            eid = kc_data[at + so : kc_data.index(b'\0', at + so)].decode()
            kc_ents[eid] = (vm, fo)
        elif c_cmd == 0x19:
            kc_segs.append(struct.unpack_from('<QQQQ', kc_data, at + 24))
        at += c_sz
    kc_kbase = min(vm for vm, _vs, _fo, fs in kc_segs if vm >= 0xFFFFFE0000000000 and fs > 0)
    slide = 0x000001F000000000  # 26C5035r 0xfffffe0007004000 -> 0xfffffff007004000

    def kc_read(va: int, n: int) -> bytes:
        for vm, vs, fo, fs in kc_segs:
            if vm <= va and va + n <= vm + min(vs, fs):
                return kc_data[fo + va - vm : fo + va - vm + n]
        raise SystemExit(f'26C5035r kernelcache: {va:#x} not file-backed')

    def entry_syms(eid: str) -> dict[str, int]:
        require(eid in kc_ents, f'26C5035r kernelcache missing fileset entry {eid}')
        _, foff = kc_ents[eid]
        enc = struct.unpack_from('<I', kc_data, foff + 16)[0]
        p = foff + 32
        out: dict[str, int] = {}
        for _ in range(enc):
            ccmd, csz = struct.unpack_from('<II', kc_data, p)
            if ccmd == 0x2:
                sy, cnt, sto, _ = struct.unpack_from('<4I', kc_data, p + 8)
                for idx in range(cnt):
                    ix, _k, _s, _d, va = struct.unpack_from('<IBBHQ', kc_data, sy + idx * 16)
                    if va:
                        nm = kc_data[sto + ix : kc_data.index(b'\0', sto + ix)].decode('ascii', 'ignore')
                        out[nm] = va
            p += csz
        return out

    def decode_vtable(ztv_va: int, count: int, label: str) -> tuple[list[int], list[int]]:
        vas: list[int] = []
        divs: list[int] = []
        for si in range(count + 1):
            rw = struct.unpack_from('<Q', kc_read(ztv_va + 16 + si * 8, 8), 0)[0]
            if si == count:
                require(rw == 0, f'26C5035r {label} vtable must terminate at slot {count}')
                break
            divs.append((rw >> 32) & 0xFFFF)
            if rw == 0:
                vas.append(0)
            elif (rw >> 63) & 1:
                vas.append(kc_kbase + (rw & 0x3FFFFFFF))
            else:
                vas.append(rw | 0xFFFFFE0000000000 if rw < 0xFFFF000000000000 else rw)
        require(len(vas) == count, f'26C5035r {label} must have {count} vtable slots')
        return vas, divs

    objs: list[Path] = []
    src_hashes: dict[str, str] = {}

    def record_hash(path: Path) -> None:
        try:
            rel = str(path.resolve().relative_to(ROOT.resolve()))
            src_hashes[rel] = sha(path)
        except ValueError:
            pass

    # =========================================================================
    # 1. GopFramebuffer (483-slot IOMobileFramebufferLegacy + NativeGOPPresenter)
    # =========================================================================
    mfg_syms = entry_syms('com.apple.iokit.IOMobileGraphicsFamily')
    ioav_syms = entry_syms('com.apple.iokit.IOAVFamily')
    surf_syms = entry_syms('com.apple.iokit.IOSurface')
    ztv_va = mfg_syms['__ZTV25IOMobileFramebufferLegacy']
    slot_vas, _ = decode_vtable(ztv_va, 483, 'IOMobileFramebufferLegacy')
    pure_26 = [318, 320, 361, 362, 428, 429, 462, 463, 470]
    pure_target = slot_vas[318]
    observed_pure = [idx for idx, v in enumerate(slot_vas) if v == pure_target]
    require(observed_pure == pure_26, f'26C5035r pure virtual slot mismatch: {observed_pure} != {pure_26}')

    macos_abi = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated statically from macOS 27.3 (26C5035r) IOMobileGraphicsFamily.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
#define NATIVE_LEGACY_LEAVES(LEAF)
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
static constexpr unsigned kLegacyCurrentSwap=8192,kLegacyVsyncClients=8312,
    kLegacyDefaultSurface=8472,kLegacySwapInfoTime=264,kLegacySwapInfoHeld=9114;
static constexpr unsigned kRequestRect0=17,kRequestRect1=81,kRequestSwapInfoA=1072,
    kRequestSwapInfoB=1136,kRequestMasks=1144,kRequestOptions=1156,kRequestDropReasons=1164,
    kRequestDims=1168,kRequestSurfaces=3336,kRequestNext=4040;
static constexpr unsigned kNotifyAsyncReference=24,kNotifyMask=120,kNotifyLastTime=128;
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest { uint32_t skipRequested,requested,skipPowered,powered; uint8_t changed; uint8_t pad[11]; };
class IOMobileFramebufferLegacy : public IOService {
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[0x23a0-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+8448,sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }
 void installBootDimensions(uint32_t width,uint32_t height) {
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+8624)=width;
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+8628)=height;
 }
 const OriginalLegacySwapRequest *pendingSwapRequest() const {
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+8200,sizeof(request));return request;
 }
 static const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) {
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+4040,sizeof(next));return next;
 }
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+8192,8);memcpy(&head,self+8200,8);memcpy(&tail,self+8208,8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+4040,8);memcpy(&previous,bytes+4048,8);
  if(previous!=self+8200)return false;
  if(next) {
   const void *link=self+8200;
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+4048,&link,8);
  } else if(tail!=bytes+4040)return false;
  memcpy(self+8192,&request,8);
  if(next) {memcpy(self+8200,&next,8);}
  else {const void *empty=nullptr,*emptyTail=self+8200;memcpy(self+8200,&empty,8);memcpy(self+8208,&emptyTail,8);}
  return true;
 }
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
    named_slots = {
        289: ' virtual IOReturn setDisplayDevice(uint32_t);\n',
        290: ' virtual bool isMainDisplay();\n',
        291: ' virtual IOReturn setDigitalOutMode(uint32_t,uint32_t);\n',
        294: ' virtual IOReturn getDotPitch(uint32_t *);\n',
        307: ' virtual IOReturn setGammaTable(void *);\n',
        312: ' virtual IOReturn setColorRemapMode(uint32_t);\n',
        313: ' virtual IOReturn getColorRemapMode(uint32_t *);\n',
        318: ' virtual IOReturn setNotifyTagMaskGated(uint32_t,void *,uint32_t)=0;\n',
        320: ' virtual IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0;\n',
        343: ' virtual IOReturn swapSetColorMatrix(void *,uint32_t,uint32_t);\n',
        361: ' virtual IOReturn factoryPortal(void *,task_t)=0;\n',
        362: ' virtual IOReturn executeFactoryConfigurations()=0;\n',
        365: ' virtual void getDisplayDimensions(uint32_t *,uint32_t *);\n',
        409: ' virtual bool startHardware();\n',
        411: ' virtual void kickSwapQueue();\n',
        416: ' virtual void completeCurrentSwap();\n',
        417: ' virtual bool validateSwap(const OriginalLegacySwapRequest *);\n',
        420: ' virtual void create_default_fb_surface();\n',
        423: ' virtual bool getRefreshAttributes(uint64_t *,bool);\n',
        428: ' virtual IOReturn setFrameInfoNotificationState(void *,bool)=0;\n',
        429: ' virtual IOReturn doSwapInfoNotify(void *,const void *)=0;\n',
        461: ' virtual bool finfoSupportIOSharedQueue();\n',
        462: ' virtual IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0;\n',
        463: ' virtual IOReturn notifyCrcReady(uint32_t)=0;\n',
        470: ' virtual bool cancelSwapsAfterTimeout()=0;\n',
        479: ' virtual int applyStateRequest(OriginalLegacyStateRequest *,bool);\n',
    }
    for si in range(272, 483):
        macos_abi += named_slots.get(
            si, f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{si}();\n'
        )
    macos_abi += '};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)==0x23a0,"Actual 26C5035r original instance extent");\n'
    (OUT / 'OriginalLegacyFramebufferABI.h').write_text(macos_abi, encoding='utf-8')

    nld_src = gop_dir / 'NativeLegacyDisplay.cpp'
    nld_o = fp_dir / 'NativeLegacyDisplay.o'
    nld_lo = fp_dir / 'NativeLegacyDisplay.late.o'
    cxx(nld_src, nld_o, extra=('-DNATIVE_LEGACY_MACOS=1', '-I', str(OUT), '-I', str(gop_dir)))
    stage_late_init(nld_o, nld_lo, 'NativeLegacyDisplay.cpp')
    objs.append(nld_lo)
    record_hash(nld_src)

    nld_raw = nld_o.read_bytes()
    nld_syms = obj_symbols(nld_raw)
    _, _, compiled_483 = obj_vtable_relocs(nld_raw, nld_syms, '__ZTV19NativeLegacyDisplay', 483)
    b26 = {
        '__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass': mfg_syms['__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass'],
        '__ZN25IOMobileFramebufferLegacyD2Ev': mfg_syms['__ZN25IOMobileFramebufferLegacyD2Ev'],
        '__ZN25IOMobileFramebufferLegacy10gMetaClassE': mfg_syms['__ZN25IOMobileFramebufferLegacy10gMetaClassE'],
        '__ZTV25IOMobileFramebufferLegacy': ztv_va,
        '_native_legacy_swap_info_dispatch': mfg_syms['__ZN25IOMobileFramebufferLegacy31swap_info_notify_dispatch_gatedEPNS_12SwapInfoBlobE'],
        '_native_legacy_hotplug_notify': mfg_syms['__ZN25IOMobileFramebufferLegacy14hotPlug_notifyEy'],
        '_native_legacy_vsync_notify': mfg_syms['__ZN25IOMobileFramebufferLegacy26swap_notify_dispatch_gatedEyyy'],
        '_native_legacy_set_refresh_properties': mfg_syms['__ZN25IOMobileFramebufferLegacy27setDisplayRefreshPropertiesEv'],
        '_native_legacy_ioav_timing': ioav_syms['__ZN22IOAVVideoTimingElement8withDataEPK19IOAVVideoTimingData16IOAVStandardType23IOAVVideoTimingStandard'],
        '_native_legacy_ioav_timing_colors': ioav_syms['__ZN22IOAVVideoTimingElement16setColorElementsEP7OSArray'],
        '_native_legacy_ioav_color': ioav_syms['__ZN21IOAVVideoColorElement16withCapabilitiesE16IOAVStandardTypej22IOAVVideoPixelEncoding26IOAVVideoColorDynamicRange18IOAVVideoColorEOTF20IOAVVideoColorimetrybPK12OSDictionaryS7_S7_PK5OSSet'],
        '_native_legacy_surface_create': surf_syms['__ZN13IOSurfaceRoot13createSurfaceEP4taskP12OSDictionary'],
        '_native_legacy_surface_allocate': surf_syms['__ZN9IOSurface8allocateEv'],
        '_native_legacy_surface_descriptor': surf_syms['__ZNK9IOSurface19getMemoryDescriptorEv'],
        '_native_legacy_surface_width': surf_syms['__ZNK9IOSurface8getWidthEv'],
        '_native_legacy_surface_height': surf_syms['__ZNK9IOSurface9getHeightEv'],
        '_native_legacy_surface_stride': surf_syms['__ZNK9IOSurface14getBytesPerRowEv'],
        '_native_legacy_surface_allocation': surf_syms['__ZNK9IOSurface12getAllocSizeEv'],
        '_native_legacy_surface_format': surf_syms['__ZNK9IOSurface14getPixelFormatEv'],
        '_native_legacy_surface_planes': surf_syms['__ZNK9IOSurface13getPlaneCountEv'],
    }
    for si, nm in enumerate(compiled_483):
        if '25IOMobileFramebufferLegacy' in nm:
            require(si not in pure_26, f'Pure virtual slot {si} left unbound: {nm}')
            b26[nm] = slot_vas[si]
    undef_legacy = {nm for nm, _, k, _ in nld_syms if k == 1 and '25IOMobileFramebufferLegacy' in nm}
    require(not (undef_legacy - set(b26)), f'Unbound IOMobileFramebufferLegacy symbols: {sorted(undef_legacy - set(b26))}')
    objs += emit_trampolines(
        'display',
        b26,
        {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'},
        slide,
    )

    gop_src = gop_dir / 'NativeGOPPresenter.cpp'
    gop_o = fp_dir / 'NativeGOPPresenter.o'
    gop_lo = fp_dir / 'NativeGOPPresenter.late.o'
    cxx(gop_src, gop_o, extra=('-I', str(gop_dir)))
    stage_late_init(gop_o, gop_lo, 'NativeGOPPresenter.cpp')
    objs.append(gop_lo)
    record_hash(gop_src)

    defsurf_src = fp_dir / 'LegacyDefaultSurface27.cpp'
    defsurf_src.write_text('''// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+4095)&~uint64_t(4095);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"};
    const uint64_t values[]={width,height,stride,4,0x42475241,bytes};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){printf("q706f-fb: default surface factory failed\\n");return nullptr;}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("q706f-fb: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\\n",
           surface,status,valid,width,height,stride,bytes);
    if(!valid){surface->release();return nullptr;}
    return surface;
}
''', encoding='utf-8')
    defsurf_o = fp_dir / 'LegacyDefaultSurface27.o'
    cxx(defsurf_src, defsurf_o)
    objs.append(defsurf_o)

    probe_src = src_dir / 'Q706fDisplayProbe.cpp'
    probe_o = fp_dir / 'Q706fDisplayProbe.o'
    cxx(probe_src, probe_o, extra=('-DNATIVE_LEGACY_MACOS=1',))
    objs.append(probe_o)
    record_hash(probe_src)
    print('PASS: 26C5035r GopFramebuffer (483-slot IOMobileFramebufferLegacy + NativeGOPPresenter + Q706fDisplayProbe) staged')

    # =========================================================================
    # 2. AppleKeyStoreState (NativeKeyStoreEvents + KeyStoreProbe)
    # =========================================================================
    ks_src = src_dir / 'KeyStoreProbe.cpp'
    ks_o = fp_dir / 'KeyStoreProbe.o'
    cxx(ks_src, ks_o, extra=('-I', str(aks_dir)))
    objs.append(ks_o)
    record_hash(ks_src)

    ke_src = aks_dir / 'NativeKeyStoreEvents.cpp'
    ke_o = fp_dir / 'NativeKeyStoreEvents.o'
    ke_lo = fp_dir / 'NativeKeyStoreEvents.late.o'
    cxx(ke_src, ke_o, extra=('-I', str(aks_dir), '-Wno-overloaded-virtual'))
    stage_late_init(ke_o, ke_lo, 'NativeKeyStoreEvents.cpp')
    objs.append(ke_lo)
    record_hash(ke_src)
    print('PASS: 26C5035r AppleKeyStoreState (NativeKeyStoreEvents + KeyStoreProbe) staged')

    # =========================================================================
    # 3. SoftwareAES (285-slot IOAESAccelerator + NativeAES + SoftwareAesProbe)
    # =========================================================================
    aes_syms = entry_syms('com.apple.iokit.IOCryptoAcceleratorFamily')
    aztv_va = aes_syms['__ZTV16IOAESAccelerator']
    aslot_vas, aslot_divs = decode_vtable(aztv_va, 285, 'IOAESAccelerator')

    aes_src = aes_dir / 'NativeAES.cpp'
    aes_o = fp_dir / 'NativeAES.o'
    aes_lo = fp_dir / 'NativeAES.late.o'
    cxx(aes_src, aes_o, extra=('-DNATIVE_AES_DARWIN26=1', '-I', str(aes_dir)))
    stage_late_init(aes_o, aes_lo, 'NativeAES.cpp')
    araw = aes_o.read_bytes()
    asyms = obj_symbols(araw)
    avt, avsec, acomp = obj_vtable_relocs(araw, asyms, '__ZTV9NativeAES', 285)
    for si in range(285):
        w_val = struct.unpack_from('<Q', araw, avsec['fileoff'] + (avt + 16 + si * 8 - avsec['va']))[0]
        got_div = (w_val >> 32) & 0xFFFF
        require(got_div == aslot_divs[si], f'NativeAES slot {si} ({acomp[si]}) PAC div {got_div:#06x} != {aslot_divs[si]:#06x}')
    abind = {
        '__ZN16IOAESAcceleratorC2EPK11OSMetaClass': aes_syms['__ZN16IOAESAcceleratorC2EPK11OSMetaClass'],
        '__ZN16IOAESAcceleratorD2Ev': aes_syms['__ZN16IOAESAcceleratorD2Ev'],
        '__ZN16IOAESAccelerator10gMetaClassE': aes_syms['__ZN16IOAESAccelerator10gMetaClassE'],
        '__ZTV16IOAESAccelerator': aztv_va,
    }
    for si, nm in enumerate(acomp):
        if '16IOAESAccelerator' in nm or '19IOCryptoAccelerator' in nm:
            abind[nm] = aslot_vas[si]
    aundef = {nm for nm, _, k, _ in asyms if k == 1 and ('16IOAESAccelerator' in nm or '19IOCryptoAccelerator' in nm)}
    for nm in list(aundef):
        if nm not in abind and nm in aes_syms:
            abind[nm] = aes_syms[nm]
    require(not (aundef - set(abind)), f'Unbound IOAESAccelerator symbols: {sorted(aundef - set(abind))}')
    objs += emit_trampolines(
        'aes',
        {nm: abind[nm] for nm in aundef},
        {'__ZN16IOAESAccelerator10gMetaClassE', '__ZTV16IOAESAccelerator'},
        slide,
    )
    objs.append(aes_lo)
    record_hash(aes_src)

    aes_probe_src = src_dir / 'SoftwareAesProbe.cpp'
    aes_probe_o = fp_dir / 'SoftwareAesProbe.o'
    cxx(aes_probe_src, aes_probe_o)
    objs.append(aes_probe_o)
    record_hash(aes_probe_src)
    print('PASS: 26C5035r SoftwareAES (285-slot IOAESAccelerator, PAC diversities verified) staged')

    # =========================================================================
    # 4. Q706fEthernet (400-slot IOEthernetController + 346-slot PipaWifiInterface Wi-Fi en0)
    # =========================================================================
    net_syms = entry_syms('com.apple.iokit.IONetworkingFamily')
    macsdk = run(['xcrun', '--sdk', 'macosx', '--show-sdk-path']).strip()
    ionet_inc = fp_dir / 'ionet-include/IOKit'
    ionet_inc.mkdir(parents=True, exist_ok=True)
    net_link = ionet_inc / 'network'
    if net_link.is_symlink() or net_link.exists():
        net_link.unlink()
    net_link.symlink_to(ionet_dir.resolve())

    eztv_va = net_syms['__ZTV20IOEthernetController']
    eslot_vas, eslot_divs = decode_vtable(eztv_va, 400, 'IOEthernetController')
    iztv_va = net_syms['__ZTV19IOEthernetInterface']
    islot_vas, islot_divs = decode_vtable(iztv_va, 346, 'IOEthernetInterface')
    epure = eslot_vas[362]  # getHardwareAddress is pure

    eth_src = src_dir / 'Q706fEthernet.cpp'
    eth_o = fp_dir / 'Q706fEthernet.o'
    eth_lo = fp_dir / 'Q706fEthernet.late.o'
    cxx(
        eth_src,
        eth_o,
        extra=(
            '-I', str(fp_dir / 'ionet-include'),
            '-I', str(src_dir / 'wireless'),
            '-idirafter', f'{macsdk}/System/Library/Frameworks/Kernel.framework/Headers',
            '-Wno-overloaded-virtual',
            '-Wno-inconsistent-missing-override',
            '-Wno-error=deprecated-declarations',
            '-DQ706F_ETHERNET_CONTROLLER_SIZE=0x118',
            '-DQ706F_ETHERNET_INTERFACE_SIZE=0x148',
            '-DQ706F_WIFI_HAVE_ATH11K=1',
        ),
    )
    stage_late_init(eth_o, eth_lo, 'Q706fEthernet.cpp')
    eraw = eth_o.read_bytes()
    esyms = obj_symbols(eraw)
    efamily = tuple(
        f'{len(c)}{c}' for c in ('IONetworkController', 'IOEthernetController', 'IONetworkMedium', 'IONetworkInterface', 'IOEthernetInterface')
    )
    def is_efam(nm: str) -> bool:
        return any(tag in nm for tag in efamily)

    ebind = {nm: va for nm, va in net_syms.items() if is_efam(nm)}
    eundef = {nm for nm, _, k, _ in esyms if k == 1 and is_efam(nm)}

    def check_eth_vtable(cls: str, base: str, slot_vas: list[int], slot_divs: list[int]) -> None:
        vt, vsec, comp = obj_vtable_relocs(eraw, esyms, f'__ZTV{len(cls)}{cls}', len(slot_vas))
        own_pfx = (f'__ZN{len(cls)}{cls}', f'__ZNK{len(cls)}{cls}')
        mine: dict[str, int] = {}
        for si, nm in enumerate(comp):
            w_val = struct.unpack_from('<Q', eraw, vsec['fileoff'] + (vt + 16 + si * 8 - vsec['va']))[0]
            got_div = (w_val >> 32) & 0xFFFF
            require(got_div == slot_divs[si], f'{cls} slot {si} ({nm}) PAC div {got_div:#06x} != {slot_divs[si]:#06x}')
            if nm.startswith(own_pfx):
                mine[nm[len(own_pfx[0] if nm.startswith(own_pfx[0]) else own_pfx[1]) :]] = si
            elif is_efam(nm):
                require(slot_vas[si] != epure, f'{cls} slot {si} ({nm}) is pure in collection')
                require(ebind.setdefault(nm, slot_vas[si]) == slot_vas[si], f'{cls} slot {si} ({nm}) mismatched base entry')
            else:
                require(si < 272, f'{cls} slot {si} ({nm}) must be inherited from IOService')
        for nm in sorted(eundef - set(ebind)):
            tail = next((nm[len(q) :] for q in (f'__ZN{len(base)}{base}', f'__ZNK{len(base)}{base}') if nm.startswith(q)), None)
            if tail in mine:
                ebind[nm] = slot_vas[mine[tail]]

    check_eth_vtable('Q706fEthernetController', 'IOEthernetController', eslot_vas, eslot_divs)
    check_eth_vtable('PipaWifiInterface', 'IOEthernetInterface', islot_vas, islot_divs)
    eundef = {nm for nm in eundef if not (nm.endswith('.ptrauth') and nm[: -len('.ptrauth')] in ebind)}
    require(not (eundef - set(ebind)), f'Unbound IONetworkingFamily symbols: {sorted(eundef - set(ebind))}')
    objs += emit_trampolines(
        'eth',
        {nm: ebind[nm] for nm in eundef},
        {nm for nm in eundef if nm.endswith('10gMetaClassE') or nm.startswith('__ZTV')},
        slide,
    )
    objs.append(eth_lo)
    record_hash(eth_src)
    print(f'PASS: 26C5035r Q706fEthernetController (400 slots) + PipaWifiInterface (346 slots, {len(eundef)} bindings) staged')

    # =========================================================================
    # 5. PipaUsbHost (427-slot AppleUSBXHCI for SM8250 DWC3 + PM8150B Type-C)
    # =========================================================================
    xhci_syms = entry_syms('com.apple.driver.usb.AppleUSBXHCI')
    usbfam_syms = entry_syms('com.apple.iokit.IOUSBHostFamily')
    xztv_va = xhci_syms['__ZTV12AppleUSBXHCI']
    xslot_vas, xslot_divs = decode_vtable(xztv_va, 427, 'AppleUSBXHCI')

    xhci_abi = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated statically from macOS 27.3 (26C5035r) IOUSBHostFamily::AppleUSBHostController + AppleUSBXHCI.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IODMACommand.h>
class AppleUSBHostController : public IOService {
    OSDeclareAbstractStructors(AppleUSBHostController)
    unsigned char originalUsbHostPrivate[0x8b8 - sizeof(IOService)];
public:
    using IOService::setProperty;
    using IOService::matchPropertyTable;
    using IOService::newUserClient;
    using IOService::open;
    using IOService::close;
    using IOService::attach;
    void free() override;
    bool init(OSDictionary *properties = nullptr) override;
    IOReturn setProperties(OSObject *properties) override;
    bool didTerminate(IOService *provider, IOOptionBits options, bool *defer) override;
    void systemWillShutdown(IOOptionBits specifier) override;
    void registerService(IOOptionBits options = 0) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    bool open(IOService *forClient, IOOptionBits options = 0, void *arg = nullptr) override;
    void close(IOService *forClient, IOOptionBits options = 0) override;
    bool handleOpen(IOService *forClient, IOOptionBits options, void *arg) override;
    void handleClose(IOService *forClient, IOOptionBits options) override;
    bool handleIsOpen(const IOService *forClient) const override;
    bool terminate(IOOptionBits options = 0) override;
    bool matchPropertyTable(OSDictionary *table, SInt32 *score) override;
    bool attach(IOService *provider) override;
    IOWorkLoop *getWorkLoop() const override;
    IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) override;
    void PMstop() override;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
    unsigned long maxCapabilityForDomainState(IOPMPowerFlags domainState) override;
    unsigned long initialPowerStateForDomainState(IOPMPowerFlags domainState) override;
    IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) override;
    IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) override;
'''
    host_named = {
        292: '    virtual UInt32 defaultPowerState() const;\n',
        336: '    virtual IODMACommand *getDMACommand(UInt32 options = 0, UInt32 alignment = 0);\n',
    }
    for si in range(272, 385):
        xhci_abi += host_named.get(si, f'    virtual void opaqueHost{si}();\n')
    xhci_abi += '''};
static_assert(sizeof(AppleUSBHostController) == 0x8b8, "26C5035r AppleUSBHostController size");
class AppleUSBXHCI : public AppleUSBHostController {
    OSDeclareAbstractStructors(AppleUSBXHCI)
    unsigned char originalXhciPrivate[0xf88 - sizeof(AppleUSBHostController)];
public:
    void free() override;
    bool init(OSDictionary *properties = nullptr) override;
    bool start(IOService *provider) override;
'''
    xhci_named = {
        419: '    virtual uint64_t regRead64(uint64_t base, uint32_t offset);\n',
        420: '    virtual void regWrite32(uint64_t base, uint32_t offset, uint32_t value);\n',
        421: '    virtual void regWrite64(uint64_t base, uint32_t offset, uint64_t value);\n',
    }
    for si in range(385, 427):
        xhci_abi += xhci_named.get(si, f'    virtual void opaqueXhci{si}();\n')
    xhci_abi += '};\nstatic_assert(sizeof(AppleUSBXHCI) == 0xf88, "26C5035r AppleUSBXHCI size");\n'
    (fp_dir / 'OriginalUsbXhciABI.h').write_text(xhci_abi, encoding='utf-8')

    usb_src = src_dir / 'PipaUsbHost.cpp'
    usb_o = fp_dir / 'PipaUsbHost.o'
    usb_lo = fp_dir / 'PipaUsbHost.late.o'
    cxx(
        usb_src,
        usb_o,
        extra=('-DPIPA_USB_HAVE_APPLE_XHCI_ABI=1', '-DNATIVE_LEGACY_MACOS=1', '-I', str(fp_dir), '-Wno-overloaded-virtual'),
    )
    stage_late_init(usb_o, usb_lo, 'PipaUsbHost.cpp')
    uraw = usb_o.read_bytes()
    usyms = obj_symbols(uraw)
    uvt, uvsec, ucomp = obj_vtable_relocs(uraw, usyms, '__ZTV11PipaUsbXhci', 427)
    for si in (22, 77, 190, 292, 336, 419, 420, 421):
        w_val = struct.unpack_from('<Q', uraw, uvsec['fileoff'] + (uvt + 16 + si * 8 - uvsec['va']))[0]
        got_div = (w_val >> 32) & 0xFFFF
        require(got_div == xslot_divs[si], f'PipaUsbXhci slot {si} ({ucomp[si]}) PAC div {got_div:#06x} != {xslot_divs[si]:#06x}')
    ubind = {
        '__ZN12AppleUSBXHCIC2EPK11OSMetaClass': xhci_syms['__ZN12AppleUSBXHCIC2EPK11OSMetaClass'],
        '__ZN12AppleUSBXHCID2Ev': xhci_syms['__ZN12AppleUSBXHCID2Ev'],
        '__ZN12AppleUSBXHCI10gMetaClassE': xhci_syms['__ZN12AppleUSBXHCI10gMetaClassE'],
        '__ZTV12AppleUSBXHCI': xztv_va,
        '__ZN12AppleUSBXHCI5startEP9IOService': xhci_syms['__ZN12AppleUSBXHCI5startEP9IOService'],
        '__ZN12AppleUSBXHCI4freeEv': xhci_syms['__ZN12AppleUSBXHCI4freeEv'],
    }
    for si, nm in enumerate(ucomp):
        if '12AppleUSBXHCI' in nm or '22AppleUSBHostController' in nm:
            ubind[nm] = xslot_vas[si]
    uundef = {nm for nm, _, k, _ in usyms if k == 1 and ('12AppleUSBXHCI' in nm or '22AppleUSBHostController' in nm)}
    for nm in list(uundef):
        if nm not in ubind:
            if nm in xhci_syms:
                ubind[nm] = xhci_syms[nm]
            elif nm in usbfam_syms:
                ubind[nm] = usbfam_syms[nm]
    require(not (uundef - set(ubind)), f'Unbound AppleUSBXHCI symbols: {sorted(uundef - set(ubind))}')
    objs += emit_trampolines(
        'usb-xhci',
        {nm: ubind[nm] for nm in uundef},
        {'__ZN12AppleUSBXHCI10gMetaClassE', '__ZTV12AppleUSBXHCI'},
        slide,
    )
    objs.append(usb_lo)
    record_hash(usb_src)
    print('PASS: 26C5035r PipaUsbXhci (427-slot AppleUSBXHCI, PAC diversities verified) staged')

    # =========================================================================
    # 6. Adreno 650 GPU (GpuProbe + 272-slot AGXAccelerator + GMU/SQE/ZAP fw)
    # =========================================================================
    gmu_p = next(
        (p for p in (
            Path(os.environ['Q706F_GMU_FIRMWARE']) if os.environ.get('Q706F_GMU_FIRMWARE') else None,
            Path(os.environ['PIPA_GMU_FIRMWARE']) if os.environ.get('PIPA_GMU_FIRMWARE') else None,
            device_dir / '.cache/firmware/gpu/a650_gmu.bin',
            ROOT / '.cache/firmware/gpu/a650_gmu.bin',
        ) if p and p.is_file()),
        None,
    )
    sqe_p = next(
        (p for p in (
            Path(os.environ['Q706F_SQE_FIRMWARE']) if os.environ.get('Q706F_SQE_FIRMWARE') else None,
            Path(os.environ['PIPA_SQE_FIRMWARE']) if os.environ.get('PIPA_SQE_FIRMWARE') else None,
            device_dir / '.cache/firmware/linux-firmware/a650_sqe.fw',
            ROOT / '.cache/firmware/linux-firmware/a650_sqe.fw',
        ) if p and p.is_file()),
        None,
    )
    zap_p = next(
        (p for p in (
            Path(os.environ['Q706F_ZAP_FIRMWARE']) if os.environ.get('Q706F_ZAP_FIRMWARE') else None,
            Path(os.environ['PIPA_ZAP_FIRMWARE']) if os.environ.get('PIPA_ZAP_FIRMWARE') else None,
            device_dir / '.cache/firmware/gpu/a650_zap.elf',
            ROOT / '.cache/firmware/gpu/a650_zap.elf',
        ) if p and p.is_file()),
        None,
    )
    require(gmu_p is not None and sqe_p is not None and zap_p is not None,
            f'Missing Adreno 650 firmware blobs: gmu={gmu_p} sqe={sqe_p} zap={zap_p}')

    smmu_inc = next(
        (p for p in (device_dir / 'kits/ArmSmmu4K', ROOT / 'kits/ArmSmmu4K') if p.is_dir()),
        ROOT / 'kits/ArmSmmu4K',
    )
    adreno_src_inc = next(
        (p for p in (ROOT / 'build/adreno650/src', device_dir / 'drivers/Adreno650', ROOT / 'drivers/Adreno650')
         if (p / 'NativeAdrenoABI.h').is_file()),
        ROOT / 'build/adreno650/src',
    )
    gpu_src = src_dir / 'GpuProbe.cpp'
    gpu_o = fp_dir / 'GpuProbe.o'
    cxx(
        gpu_src,
        gpu_o,
        extra=(
            '-I', str(adreno_src_inc),
            '-I', str(smmu_inc),
            '-I', str(ROOT / 'kits/AdrenoFirmware'),
            '-I', str(ROOT / 'kits/AdrenoPM4'),
        ),
    )
    objs.append(gpu_o)
    record_hash(gpu_src)

    # Wire real macOS 27.3 (26C5035r) IOGraphicsFamily::IOAccelerator subclass (AGXAccelerator, size=136, 272 slots)
    accel_plan_p = next(
        (p for p in (
            ROOT / 'scripts/data/ioaccelerator-base-abi-26C5035r.json',
            (core_dir / 'scripts/data/ioaccelerator-base-abi-26C5035r.json') if core_dir else None,
        ) if p and p.is_file()),
        None,
    )
    require(accel_plan_p is not None, 'Missing scripts/data/ioaccelerator-base-abi-26C5035r.json')
    aplan = json.loads(accel_plan_p.read_text(encoding='utf-8'))
    require(
        aplan.get('base_class') == 'IOAccelerator'
        and aplan.get('instance_bytes') == 136
        and aplan.get('virtual_entries') == 272
        and not aplan.get('operational_overrides'),
        f'Unexpected 26C5035r IOAccelerator ABI plan: {accel_plan_p}',
    )
    (fp_dir / 'OriginalAcceleratorABI.h').write_text(
        '// SPDX-License-Identifier: MIT\n'
        '#pragma once\n'
        '#include <IOKit/IOService.h>\n'
        'class IOAccelerator : public IOService {\n'
        ' OSDeclareAbstractStructors(IOAccelerator)\n'
        '};\n'
        '#define NATIVE_ACCELERATOR_BASE IOAccelerator\n'
        'static_assert(sizeof(IOService)==136 && sizeof(NATIVE_ACCELERATOR_BASE)==136,'
        '"Qualified original accelerator base extent");\n',
        encoding='utf-8',
    )
    accel_cpp = fp_dir / 'NativeAdrenoAccelerator.cpp'
    accel_cpp.write_text(
        '// SPDX-License-Identifier: MIT\n'
        '#include "OriginalAcceleratorABI.h"\n'
        '#include <IOKit/IOUserClient.h>\n'
        'extern "C" IOReturn native_adreno_new_user_client(IOService *,task_t,void *,UInt32,OSDictionary *,IOUserClient **,unsigned);\n'
        'extern "C" boolean_t PE_parse_boot_argn(const char *,void *,int);\n'
        'extern "C" void native_adreno_note_property_read(const char *);\n'
        'class AGXAccelerator : public NATIVE_ACCELERATOR_BASE {\n'
        '    OSDeclareDefaultStructors(AGXAccelerator)\n'
        'public:\n'
        '    IOReturn newUserClient(task_t owningTask,void *securityID,UInt32 type,OSDictionary *properties,\n'
        '        IOUserClient **handler) APPLE_KEXT_OVERRIDE;\n'
        '    OSObject *copyProperty(const OSSymbol *key) const APPLE_KEXT_OVERRIDE;\n'
        '    OSObject *copyProperty(const OSString *key) const APPLE_KEXT_OVERRIDE;\n'
        '    OSObject *copyProperty(const char *key) const APPLE_KEXT_OVERRIDE;\n'
        '};\n'
        'OSDefineMetaClassAndStructors(AGXAccelerator,NATIVE_ACCELERATOR_BASE)\n'
        'IOReturn AGXAccelerator::newUserClient(task_t owningTask,void *securityID,UInt32 type,OSDictionary *properties,\n'
        '    IOUserClient **handler) {\n'
        '    unsigned limit=0;\n'
        '    PE_parse_boot_argn("gpu-metal-opens",&limit,sizeof(limit));\n'
        '    return native_adreno_new_user_client(this,owningTask,securityID,type,properties,handler,limit);\n'
        '}\n'
        'OSObject *AGXAccelerator::copyProperty(const OSSymbol *key) const {\n'
        '    native_adreno_note_property_read(key?key->getCStringNoCopy():nullptr);\n'
        '    return IORegistryEntry::copyProperty(key);\n'
        '}\n'
        'OSObject *AGXAccelerator::copyProperty(const OSString *key) const {\n'
        '    native_adreno_note_property_read(key?key->getCStringNoCopy():nullptr);\n'
        '    return IORegistryEntry::copyProperty(key);\n'
        '}\n'
        'OSObject *AGXAccelerator::copyProperty(const char *key) const {\n'
        '    native_adreno_note_property_read(key);\n'
        '    return IORegistryEntry::copyProperty(key);\n'
        '}\n'
        'extern "C" IOService *native_adreno_accelerator_allocate(void) {return new AGXAccelerator;}\n'
        'extern "C" unsigned native_adreno_accelerator_instance_size(void) {return sizeof(AGXAccelerator);}\n',
        encoding='utf-8',
    )
    accel_o = fp_dir / 'NativeAdrenoAccelerator.o'
    accel_lo = fp_dir / 'NativeAdrenoAccelerator.late.o'
    cxx(accel_cpp, accel_o, extra=('-I', str(fp_dir), '-Wno-overloaded-virtual'))
    stage_late_init(accel_o, accel_lo, 'NativeAdrenoAccelerator.cpp')
    acc_syms = obj_symbols(accel_o.read_bytes())
    acc_bind = {
        '__ZN13IOAcceleratorC2EPK11OSMetaClass': int(aplan['protected_compatible_constructor_aliases'][0], 16),
        '__ZN13IOAcceleratorD2Ev': int(aplan['nondeleting_destructor'], 16),
        '__ZN13IOAccelerator10gMetaClassE': int(aplan['metaclass'], 16),
    }
    acc_undef = {nm for nm, _, k, _ in acc_syms if k == 1 and '13IOAccelerator' in nm}
    require(bool(acc_undef) and not (acc_undef - set(acc_bind)),
            f'Unexpected IOAccelerator imports: {sorted(acc_undef - set(acc_bind))}')
    objs += emit_trampolines(
        'accel',
        {nm: acc_bind[nm] for nm in acc_undef},
        {'__ZN13IOAccelerator10gMetaClassE'},
        int(aplan['collection_slide'], 16),
    )
    objs.append(accel_lo)

    for stem, sym, fw_path, check_elf in (
        ('GmuFirmware', 'native_gpu_gmu_firmware', gmu_p, False),
        ('SqeFirmware', 'native_gpu_sqe_firmware', sqe_p, False),
        ('ZapFirmware', 'native_gpu_zap_firmware', zap_p, True),
    ):
        blob = fw_path.read_bytes()
        if check_elf:
            require(len(blob) >= 52 and blob[:5] == b'\x7fELF\x01', f'{fw_path} is not a 32-bit ELF')
        elif stem == 'SqeFirmware':
            require(len(blob) >= 8 and len(blob) % 4 == 0, f'{fw_path} is not an SQE image')
            sqe_ver = int.from_bytes(blob[4:8], 'little') & 0xFFF
            require(sqe_ver >= 0x095, f'{fw_path} SQE version 0x{sqe_ver:03x} < 0x095 (need linux-firmware qcom/a650_sqe.fw)')
        else:
            require(len(blob) >= 16 and len(blob) % 4 == 0, f'{fw_path} is not a GMU block image')
        fw_c = fp_dir / f'{stem}.c'
        fw_o = fp_dir / f'{stem}.o'
        fw_c.write_text(
            f'// {fw_path.name}, sha256 {hashlib.sha256(blob).hexdigest()}\n#include <stdint.h>\n'
            f'const uint8_t {sym}[] __attribute__((section("__DATA_CONST,__const"), aligned(16))) = '
            f'{{{",".join(map(str, blob))}}};\n'
            f'const uint32_t {sym}_size = {len(blob)};\n',
            encoding='utf-8',
        )
        cc(fw_c, fw_o)
        objs.append(fw_o)
    print('PASS: 26C5035r Adreno 650 (GpuProbe + 272-slot AGXAccelerator + GMU/SQE/ZAP firmware) staged')

    # =========================================================================
    # 7. Unattended Ramoops logger + USB CDC-ACM live terminal + Strong stubs
    # =========================================================================
    ramoops_src = src_dir / 'Q706fBootRamoops.c'
    ramoops_o = fp_dir / 'Q706fBootRamoops.o'
    cc(ramoops_src, ramoops_o, extra=('-mgeneral-regs-only',))
    objs.append(ramoops_o)
    record_hash(ramoops_src)

    usbdbg_dir = src_dir / 'usbdebug'
    rpmh_src = usbdbg_dir / 'J716fQcomRpmh.c'
    rpmh_o = fp_dir / 'J716fQcomRpmh.o'
    cc(rpmh_src, rpmh_o, extra=('-I', str(usbdbg_dir)))
    objs.append(rpmh_o)
    record_hash(rpmh_src)

    usbdbg_src = usbdbg_dir / 'Q706fUsbDebugCdc.cpp'
    usbdbg_o = fp_dir / 'Q706fUsbDebugCdc.o'
    cxx(usbdbg_src, usbdbg_o, extra=('-I', str(usbdbg_dir), '-Wno-unused-function'))
    objs.append(usbdbg_o)
    record_hash(usbdbg_src)
    print('PASS: TB-Q706F Ramoops + bare-metal USB CDC-ACM live debug terminal staged')

    # =========================================================================
    # 7b. TB-Q706F Goodix GT9916 SPI Touch + PM8150 Buttons + macOS 27.3 HID
    # =========================================================================
    input_dir = src_dir / 'input'
    geni_dir = next(
        (p for p in (
            ROOT / 'drivers/QcomGeniSpi',
            ROOT / 'kits/QcomGeniSpi',
            (core_dir / 'drivers/QcomGeniSpi') if core_dir else None,
            device_dir / 'drivers/QcomGeniSpi',
        ) if p and (p / 'GeniSpi.c').is_file() and (p / 'GeniSpi.h').is_file()),
        None,
    )
    require(geni_dir is not None, f'Missing QcomGeniSpi (GeniSpi.c/GeniSpi.h) under {ROOT}/drivers or {core_dir}/drivers')

    geni_src = geni_dir / 'GeniSpi.c'
    geni_o = fp_dir / 'GeniSpi.o'
    cc(geni_src, geni_o, extra=('-I', str(geni_dir)))
    objs.append(geni_o)

    tstate_src = input_dir / 'Q706fTouchState.cpp'
    tstate_o = fp_dir / 'Q706fTouchState.o'
    cxx(tstate_src, tstate_o, extra=('-I', str(input_dir)))
    objs.append(tstate_o)
    record_hash(tstate_src)

    tprobe_src = input_dir / 'Q706fTouchProbe.cpp'
    tprobe_o = fp_dir / 'Q706fTouchProbe.o'
    cxx(tprobe_src, tprobe_o, extra=('-I', str(input_dir), '-I', str(geni_dir), '-I', str(usbdbg_dir), '-I', str(src_dir)))
    objs.append(tprobe_o)
    record_hash(tprobe_src)

    btn_src = input_dir / 'Q706fButtons.c'
    btn_o = fp_dir / 'Q706fButtons.o'
    cc(btn_src, btn_o, extra=('-I', str(input_dir)))
    objs.append(btn_o)
    record_hash(btn_src)

    hid_syms = entry_syms('com.apple.iokit.IOHIDFamily')
    hztv_va = hid_syms['__ZTV11IOHIDDevice']
    hslot_vas, hslot_divs = decode_vtable(hztv_va, 334, 'IOHIDDevice')
    hid_abi = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated statically from macOS 27.3 (26C5035r) IOHIDFamily IOHIDDevice.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
class IOHIDElementPrivate;
class IOHIDEventQueue;
class IOHIDCompletion;
class IOBufferMemoryDescriptor;
enum IOHIDReportType {
    kIOHIDReportTypeInput = 0,
    kIOHIDReportTypeOutput = 1,
    kIOHIDReportTypeFeature = 2
};
class IOHIDDevice : public IOService {
    OSDeclareAbstractStructors(IOHIDDevice)
    unsigned char originalHidPrivate[0xd0 - sizeof(IOService)];
public:
    using IOService::setProperty;
    using IOService::matchPropertyTable;
    using IOService::newUserClient;
    kern_return_t Dispatch(const IORPC rpc) override;
    void free() override;
    bool init(OSDictionary *properties = nullptr) override;
    bool setProperty(const OSSymbol *aKey, OSObject *anObject) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    bool didTerminate(IOService *provider, IOOptionBits options, bool *defer) override;
    IOReturn configureReport(IOReportChannelList *channels, IOReportConfigureAction action, void *result, void *destination) override;
    IOReturn updateReport(IOReportChannelList *channels, IOReportUpdateAction action, void *result, void *destination) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    bool handleOpen(IOService *forClient, IOOptionBits options, void *arg) override;
    void handleClose(IOService *forClient, IOOptionBits options) override;
    bool handleIsOpen(const IOService *forClient) const override;
    bool matchPropertyTable(OSDictionary *table, SInt32 *score) override;
    IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;
'''
    hid_named = {
        275: '    virtual OSString *newTransportString() const;\n',
        276: '    virtual OSString *newManufacturerString() const;\n',
        277: '    virtual OSString *newProductString() const;\n',
        278: '    virtual OSNumber *newVendorIDNumber() const;\n',
        279: '    virtual OSNumber *newProductIDNumber() const;\n',
        284: '    virtual IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const = 0;\n',
        285: '    virtual IOReturn handleReport(IOMemoryDescriptor *report, IOHIDReportType reportType = kIOHIDReportTypeInput, IOOptionBits options = 0);\n',
        287: '    virtual IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options = 0);\n',
    }
    for si in range(272, 334):
        hid_abi += hid_named.get(si, f'    virtual void opaqueHid{si}();\n')
    hid_abi += '};\nstatic_assert(sizeof(IOHIDDevice) == 0xd0, "26C5035r IOHIDDevice size");\n'
    (fp_dir / 'OriginalHidDeviceMacABI.h').write_text(hid_abi, encoding='utf-8')

    hid_src = input_dir / 'Q706fMacHidInput.cpp'
    hid_o = fp_dir / 'Q706fMacHidInput.o'
    hid_lo = fp_dir / 'Q706fMacHidInput.late.o'
    cxx(hid_src, hid_o, extra=('-I', str(fp_dir), '-I', str(input_dir), '-Wno-overloaded-virtual'))
    stage_late_init(hid_o, hid_lo, 'Q706fMacHidInput.cpp')
    hraw = hid_o.read_bytes()
    hsyms = obj_symbols(hraw)
    hvt, hvsec, hcomp = obj_vtable_relocs(hraw, hsyms, '__ZTV16Q706fMacHidInput', 334)
    for si in (12, 22, 77, 79, 132, 133, 137, 138, 190, 191, 195, 196, 197, 205, 236, 244, 275, 276, 277, 284, 285):
        w_val = struct.unpack_from('<Q', hraw, hvsec['fileoff'] + (hvt + 16 + si * 8 - hvsec['va']))[0]
        got_div = (w_val >> 32) & 0xFFFF
        require(got_div == hslot_divs[si], f'Q706fMacHidInput slot {si} ({hcomp[si]}) PAC div {got_div:#06x} != {hslot_divs[si]:#06x}')
    hbind = {
        '__ZN11IOHIDDeviceC2EPK11OSMetaClass': hid_syms['__ZN11IOHIDDeviceC2EPK11OSMetaClass'],
        '__ZN11IOHIDDeviceD2Ev': hid_syms['__ZN11IOHIDDeviceD2Ev'],
        '__ZN11IOHIDDevice10gMetaClassE': hid_syms['__ZN11IOHIDDevice10gMetaClassE'],
        '__ZTV11IOHIDDevice': hztv_va,
        '__ZN11IOHIDDevice5startEP9IOService': hid_syms['__ZN11IOHIDDevice5startEP9IOService'],
        '__ZN11IOHIDDevice4stopEP9IOService': hid_syms['__ZN11IOHIDDevice4stopEP9IOService'],
        '__ZN11IOHIDDevice4freeEv': hid_syms['__ZN11IOHIDDevice4freeEv'],
    }
    for si, nm in enumerate(hcomp):
        if '11IOHIDDevice' in nm:
            require(si != 284, f'Pure virtual slot 284 left unbound: {nm}')
            hbind[nm] = hslot_vas[si]
    hundef = {nm for nm, _, k, _ in hsyms if k == 1 and '11IOHIDDevice' in nm}
    require(not (hundef - set(hbind)), f'Unbound IOHIDDevice symbols: {sorted(hundef - set(hbind))}')
    objs += emit_trampolines(
        'hid-device',
        {nm: hbind[nm] for nm in hundef},
        {'__ZN11IOHIDDevice10gMetaClassE', '__ZTV11IOHIDDevice'},
        slide,
    )
    objs.append(hid_lo)
    record_hash(hid_src)

    hprobe_src = input_dir / 'Q706fHidInputProbe.cpp'
    hprobe_o = fp_dir / 'Q706fHidInputProbe.o'
    cxx(hprobe_src, hprobe_o, extra=('-I', str(input_dir)))
    objs.append(hprobe_o)
    record_hash(hprobe_src)
    print('PASS: TB-Q706F Goodix GT9916 SPI Touch + PM8150 Buttons + 334-slot IOHIDDevice staged')

    # =========================================================================
    # 7c. SM8250 TSENS v2 Thermal Monitor + EPSS Dynamic CPUFreq & L3 Boost
    # =========================================================================
    thm_src = src_dir / 'Q706fThermal.cpp'
    thm_o = fp_dir / 'Q706fThermal.o'
    thm_lo = fp_dir / 'Q706fThermal.late.o'
    cxx(thm_src, thm_o, extra=('-I', str(src_dir)))
    stage_late_init(thm_o, thm_lo, 'Q706fThermal.cpp')
    objs.append(thm_lo)
    record_hash(thm_src)
    print('PASS: TB-Q706F SM8250 TSENS v2 + EPSS CPUFreq & L3 boost (Q706fThermal) staged')

    # =========================================================================
    # 7d. Stage-10a: Dual-Source Battery (BQ27541+SMB5) + QCA6390 PCIe0 + BT 5.2
    # =========================================================================
    power_dir = src_dir / 'power'
    bat_src = power_dir / 'Q706fBattery.cpp'
    bat_o = fp_dir / 'Q706fBattery.o'
    bat_lo = fp_dir / 'Q706fBattery.late.o'
    cxx(bat_src, bat_o, extra=('-I', str(power_dir), '-Wno-overloaded-virtual'))
    stage_late_init(bat_o, bat_lo, 'Q706fBattery.cpp')
    objs.append(bat_lo)
    record_hash(bat_src)
    print('PASS: TB-Q706F dual-source battery gauge (TI BQ27541 I2C15 + PM8150B SMB5/FG) staged')

    wireless_dir = src_dir / 'wireless'
    ath11k_inc = next(
        (p for p in (device_dir / 'drivers/PipaAth11kWifi/include', ROOT / 'drivers/PipaAth11kWifi/include')
         if (p / 'pipa_ath11k_abi.h').is_file()),
        None,
    )
    require(ath11k_inc is not None, f'Missing drivers/PipaAth11kWifi/include/pipa_ath11k_abi.h under {device_dir} or {ROOT}')

    airport_src = wireless_dir / 'PipaAirport.cpp'
    airport_o = fp_dir / 'PipaAirport.o'
    cxx(
        airport_src,
        airport_o,
        extra=(
            '-DQ706F_WIFI_HAVE_ATH11K=1',
            '-I', str(wireless_dir),
            '-I', str(ath11k_inc),
            '-Wno-tautological-pointer-compare',
            '-Wno-address',
        ),
    )
    objs.append(airport_o)
    record_hash(airport_src)

    wifi_src = wireless_dir / 'PipaWifiPcie.cpp'
    wifi_o = fp_dir / 'PipaWifiPcie.o'
    cxx(
        wifi_src,
        wifi_o,
        extra=(
            '-DNATIVE_LEGACY_MACOS=1',
            '-DQ706F_WIFI_HAVE_ATH11K=1',
            '-I', str(wireless_dir),
            '-I', str(ath11k_inc),
            '-Wno-overloaded-virtual',
            '-Wno-tautological-pointer-compare',
            '-Wno-address',
            '-Wno-unused-function',
            '-Wno-unused-variable',
        ),
    )
    objs.append(wifi_o)
    record_hash(wifi_src)
    print('PASS: TB-Q706F QCA6390 PCIe0 Stage 1..5 + PipaAirport Apple80211 + NGPUADD2 loader staged')

    ser_syms = entry_syms('com.apple.iokit.IOSerialFamily')
    sztv_va = ser_syms['__ZTV23IORS232SerialStreamSync']
    sslot_vas, sslot_divs = decode_vtable(sztv_va, 301, 'IORS232SerialStreamSync')
    ser_abi = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated statically from macOS 27.3 (26C5035r) IOSerialFamily IORS232SerialStreamSync.
#pragma once
#include <IOKit/IOService.h>
class IOSerialStreamSync : public IOService {
    OSDeclareDefaultStructors(IOSerialStreamSync)
    unsigned char originalSerialPrivate[0x98 - sizeof(IOService)];
public:
    using IOService::init;
    bool attach(IOService *provider) override;
    virtual IOReturn acquirePort(bool sleep);
    virtual IOReturn releasePort();
    virtual IOReturn setState(UInt32 state, UInt32 mask);
    virtual UInt32 getState();
    virtual IOReturn watchState(UInt32 *state, UInt32 mask);
    virtual UInt32 nextEvent();
    virtual IOReturn executeEvent(UInt32 event, UInt32 data);
    virtual IOReturn requestEvent(UInt32 event, UInt32 *data);
    virtual IOReturn enqueueEvent(UInt32 event, UInt32 data, bool sleep);
    virtual IOReturn dequeueEvent(UInt32 *event, UInt32 *data, bool sleep);
    virtual IOReturn enqueueData(UInt8 *buffer, UInt32 size, UInt32 *count, bool sleep);
    virtual IOReturn dequeueData(UInt8 *buffer, UInt32 size, UInt32 *count, UInt32 min);
    virtual bool init(OSDictionary *dictionary, void *refCon);
'''
    for si in range(16):
        ser_abi += f'    virtual void _RESERVEDIOSerialStreamSync{si}();\n'
    ser_abi += '''};
static_assert(sizeof(IOSerialStreamSync) == 0x98, "26C5035r IOSerialStreamSync size");
class IORS232SerialStreamSync : public IOSerialStreamSync {
    OSDeclareDefaultStructors(IORS232SerialStreamSync)
};
static_assert(sizeof(IORS232SerialStreamSync) == 0x98, "26C5035r IORS232SerialStreamSync size");
'''
    (fp_dir / 'OriginalSerialStreamABI.h').write_text(ser_abi, encoding='utf-8')

    bt_src = wireless_dir / 'PipaBluetooth.cpp'
    bt_o = fp_dir / 'PipaBluetooth.o'
    bt_lo = fp_dir / 'PipaBluetooth.late.o'
    cxx(
        bt_src,
        bt_o,
        extra=(
            '-DPIPA_BT_HAVE_MACOS27_SERIAL_ABI=1',
            '-DNATIVE_LEGACY_MACOS=1',
            '-I', str(fp_dir),
            '-I', str(wireless_dir),
            '-Wno-overloaded-virtual',
            '-Wno-tautological-pointer-compare',
            '-Wno-address',
        ),
    )
    stage_late_init(bt_o, bt_lo, 'PipaBluetooth.cpp')
    braw = bt_o.read_bytes()
    bsyms = obj_symbols(braw)
    bvt, bvsec, bcomp = obj_vtable_relocs(braw, bsyms, '__ZTV19PipaBluetoothSerial', 301)
    for si in range(301):
        w_val = struct.unpack_from('<Q', braw, bvsec['fileoff'] + (bvt + 16 + si * 8 - bvsec['va']))[0]
        got_div = (w_val >> 32) & 0xFFFF
        require(
            got_div == sslot_divs[si],
            f'PipaBluetoothSerial slot {si} ({bcomp[si]}) PAC div {got_div:#06x} != {sslot_divs[si]:#06x}',
        )
    bbind = {
        '__ZN23IORS232SerialStreamSyncC2EPK11OSMetaClass': ser_syms['__ZN23IORS232SerialStreamSyncC2EPK11OSMetaClass'],
        '__ZN23IORS232SerialStreamSyncD2Ev': ser_syms['__ZN23IORS232SerialStreamSyncD2Ev'],
        '__ZN23IORS232SerialStreamSync10gMetaClassE': ser_syms['__ZN23IORS232SerialStreamSync10gMetaClassE'],
        '__ZTV23IORS232SerialStreamSync': sztv_va,
    }
    for si, nm in enumerate(bcomp):
        if '18IOSerialStreamSync' in nm or '23IORS232SerialStreamSync' in nm:
            bbind[nm] = sslot_vas[si]
    bundef = {nm for nm, _, k, _ in bsyms if k == 1 and ('18IOSerialStreamSync' in nm or '23IORS232SerialStreamSync' in nm)}
    for nm in list(bundef):
        if nm not in bbind and nm in ser_syms:
            bbind[nm] = ser_syms[nm]
    require(not (bundef - set(bbind)), f'Unbound IOSerialStreamSync symbols: {sorted(bundef - set(bbind))}')
    objs += emit_trampolines(
        'bt-serial',
        {nm: bbind[nm] for nm in bundef},
        {'__ZN23IORS232SerialStreamSync10gMetaClassE', '__ZTV23IORS232SerialStreamSync'},
        slide,
    )
    objs.append(bt_lo)
    record_hash(bt_src)

    tty_src = wireless_dir / 'PipaBluetoothTty.c'
    tty_o = fp_dir / 'PipaBluetoothTty.o'
    cc(tty_src, tty_o, extra=('-I', str(wireless_dir)))
    objs.append(tty_o)
    record_hash(tty_src)
    print('PASS: 26C5035r QCA6390 Bluetooth 5.2 (301-slot PipaBluetoothSerial + /dev/cu.BLTH) staged')

    stubs_src = src_dir / 'Q706fDisplayStubs.c'
    stubs_o = fp_dir / 'Q706fDisplayStubs.o'
    cc(stubs_src, stubs_o)
    objs.append(stubs_o)
    record_hash(stubs_src)

    pwr_src = src_dir / 'Q706fPowerControl.c'
    pwr_o = fp_dir / 'Q706fPowerControl.o'
    cc(pwr_src, pwr_o)
    objs.append(pwr_o)
    record_hash(pwr_src)
    print('PASS: TB-Q706F PE_halt_restart PSCI/PM8150 power control (Q706fPowerControl) staged')

    # Inspect libAdreno650.a (built before us) and emit strong zero definitions for any
    # optional weak_import globals referenced by GpuProbe.cpp that libAdreno650.a does not define.
    adreno_archive = ROOT / 'build/adreno650/libAdreno650.a'
    adreno_defined: set[str] = set()
    if adreno_archive.is_file():
        nm_out = run(['xcrun', 'nm', '-gP', adreno_archive]).splitlines()
        adreno_defined = {ln.split()[0] for ln in nm_out if len(ln.split()) > 1 and ln.split()[1] in 'TSDBC'}

    ath11k_archive = ROOT / 'build/pipa-ath11k-wifi/libPipaAth11kWifi.a'
    ath11k_defined: set[str] = set()
    if ath11k_archive.is_file():
        nm_out = run(['xcrun', 'nm', '-gP', ath11k_archive]).splitlines()
        ath11k_defined = {ln.split()[0] for ln in nm_out if len(ln.split()) > 1 and ln.split()[1] in 'TSDBC'}

    opt_gpu_globals = {
        '_native_adreno_cache_stats': 'volatile uint64_t native_adreno_cache_stats[5];',
        '_native_adreno_coherence': 'volatile uint32_t native_adreno_coherence[8];',
        '_native_adreno_dram_read32': 'int (*native_adreno_dram_read32)(uint64_t, uint32_t *) = 0;',
        '_native_adreno_bank_fault_end': 'int (*native_adreno_bank_fault_end)(unsigned) = 0;',
        '_native_adreno_submit_phase': 'volatile uint64_t native_adreno_submit_phase[7];',
        '_native_adreno_wc_distrusted': 'volatile uint32_t native_adreno_wc_distrusted = 0;',
        '_native_adreno_wc_audit': 'volatile uint32_t native_adreno_wc_audit[6];',
        '_native_adreno_stall_mem': 'volatile uint32_t native_adreno_stall_mem[4 + 3 * 17 + 4];',
        '_native_adreno_unstick': 'volatile uint32_t native_adreno_unstick[15];',
        '_native_adreno_fence_wait': 'volatile uint32_t native_adreno_fence_wait[8];',
    }
    missing_opt_lines = ['#include <stdint.h>']
    for sym_name, decl in sorted(opt_gpu_globals.items()):
        if sym_name not in adreno_defined:
            missing_opt_lines.append(decl)
    if len(missing_opt_lines) > 1:
        opt_c = fp_dir / 'Q706fGpuOptStubs.c'
        opt_o = fp_dir / 'Q706fGpuOptStubs.o'
        opt_c.write_text('\n'.join(missing_opt_lines) + '\n', encoding='utf-8')
        cc(opt_c, opt_o)
        objs.append(opt_o)
        print(f'Emitted {len(missing_opt_lines) - 1} strong optional Adreno globals not in libAdreno650.a')

    strong_defs: set[str] = set()
    weak_defs: set[str] = set()
    for obj in objs:
        for nm, _va, n_type, n_desc in obj_symbols(obj.read_bytes()):
            is_ext = (n_type & 0x01) != 0
            is_sect = (n_type & 0x0E) == 0x0E
            if is_ext and is_sect:
                if (n_desc & 0x0080) != 0:
                    weak_defs.add(nm)
                else:
                    strong_defs.add(nm)
    dups = sorted((strong_defs & (adreno_defined | ath11k_defined)) - {'_g_kernel_kmod_info'})
    require(not dups, f'Duplicate strong symbols between libNativeLegacyDisplay.late.a and libAdreno650.a/libPipaAth11kWifi.a: {dups}')
    uncovered_c_weaks = sorted(nm for nm in (weak_defs - strong_defs - adreno_defined - ath11k_defined) if not nm.startswith('__Z'))
    require(
        not uncovered_c_weaks,
        f'Uncovered extern "C" N_WEAK_DEF symbols would break arm64e XnuPrelink: {uncovered_c_weaks}',
    )
    print(f'PASS: arm64e N_WEAK_DEF & cross-archive audit clean ({len(weak_defs)} weak defs, 0 dupes, 0 uncovered C weaks)')

    # Archive libNativeLegacyDisplay.late.a and emit build-report.json
    archive = OUT / 'libNativeLegacyDisplay.late.a'
    archive.unlink(missing_ok=True)
    run(['xcrun', 'ar', 'rcs', archive, *objs])
    (OUT / 'build-report.json').write_text(
        json.dumps(
            {
                'mode': 'q706f-macos-27.3-stage3-gpu',
                'archive_sha256': sha(archive),
                'source_sha256': src_hashes,
                'original_code_modified': False,
                'runtime_qualified': False,
            },
            indent=2,
        )
        + '\n',
        encoding='utf-8',
    )
    print(f'PASS: Built {archive} ({len(objs)} objects, sha256={sha(archive)[:16]}...)')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
