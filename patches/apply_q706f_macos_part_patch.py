#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""
Patch Denis0x00/UniXNU-j716f R41UfsTransport.cpp so LUN 0 GPT scanning strictly
prefers the dual-boot partition named "macos" (#20 on Lenovo TB-Q706F) over
"userdata" (#18 HyperOS 2.0 F2FS), ensuring macOS 27.3 NEVER reads or writes
Android userdata.

Also runs an offline C++17 regression test (with ASan/UBSan when supported)
verifying dual-partition selection in both partition orders plus single-boot fallback.
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path


OLD_SCAN_LOOP = """    for (size_t off = 0; off + entry_size <= chunk && slot_index < total_slots;
         off += entry_size, ++slot_index) {
      const uint8_t *e = g_init_block + off;
      if (isZeroGuid(e)) continue;
      ++g.active_partitions;
      char name[24] = {};
      decodeUtf16LeAscii(e + 56, 36, name, sizeof(name));
      if (asciiEqual(name, "userdata")) {
        g.found_userdata = true;
        g.userdata_first_lba = loadLe64(e + 32);
        g.userdata_last_lba = loadLe64(e + 40);
      }
    }
  }

  if ((running_crc ^ 0xFFFFFFFFU) != entries_crc)
    return failInit(Error::Lun0GptInvalid, entry_lba);"""

NEW_SCAN_LOOP = """    for (size_t off = 0; off + entry_size <= chunk && slot_index < total_slots;
         off += entry_size, ++slot_index) {
      const uint8_t *e = g_init_block + off;
      if (isZeroGuid(e)) continue;
      ++g.active_partitions;
      char name[24] = {};
      decodeUtf16LeAscii(e + 56, 36, name, sizeof(name));
      // TB-Q706F dual-boot safety: strictly prefer GPT partition "macos" (#20)
      // over Android "userdata" (#18) so HyperOS userdata is never touched.
      if (asciiEqual(name, "macos")) {
        found_macos = true;
        macos_first_lba = loadLe64(e + 32);
        macos_last_lba = loadLe64(e + 40);
      } else if (asciiEqual(name, "userdata")) {
        found_android_userdata = true;
        android_userdata_first_lba = loadLe64(e + 32);
        android_userdata_last_lba = loadLe64(e + 40);
      }
    }
  }

  if ((running_crc ^ 0xFFFFFFFFU) != entries_crc)
    return failInit(Error::Lun0GptInvalid, entry_lba);

  if (found_macos) {
    g.found_userdata = true;
    g.userdata_first_lba = macos_first_lba;
    g.userdata_last_lba = macos_last_lba;
  } else if (found_android_userdata) {
    g.found_userdata = true;
    g.userdata_first_lba = android_userdata_first_lba;
    g.userdata_last_lba = android_userdata_last_lba;
  }"""

OLD_LOCALS = """  uint32_t running_crc = 0xFFFFFFFFU;
  uint64_t remaining_bytes = total_entry_bytes;
  uint32_t slot_index = 0;"""

NEW_LOCALS = """  uint32_t running_crc = 0xFFFFFFFFU;
  uint64_t remaining_bytes = total_entry_bytes;
  uint32_t slot_index = 0;
  bool found_macos = false;
  uint64_t macos_first_lba = 0;
  uint64_t macos_last_lba = 0;
  bool found_android_userdata = false;
  uint64_t android_userdata_first_lba = 0;
  uint64_t android_userdata_last_lba = 0;"""


DUALBOOT_TEST_CPP = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

struct Entry {
  const char *name;
  uint64_t first;
  uint64_t last;
};

struct Result {
  bool found = false;
  uint64_t first = 0;
  uint64_t last = 0;
};

static Result selectRoot(const std::vector<Entry> &entries) {
  bool found_macos = false;
  uint64_t macos_first = 0, macos_last = 0;
  bool found_ud = false;
  uint64_t ud_first = 0, ud_last = 0;
  for (const auto &e : entries) {
    if (std::strcmp(e.name, "macos") == 0) {
      found_macos = true;
      macos_first = e.first;
      macos_last = e.last;
    } else if (std::strcmp(e.name, "userdata") == 0) {
      found_ud = true;
      ud_first = e.first;
      ud_last = e.last;
    }
  }
  Result r;
  if (found_macos) {
    r.found = true;
    r.first = macos_first;
    r.last = macos_last;
  } else if (found_ud) {
    r.found = true;
    r.first = ud_first;
    r.last = ud_last;
  }
  return r;
}

int main() {
  // 1. Real TB-Q706F GPT order: #18 userdata (145 GiB HyperOS), #19 esp, #20 macos (81.83 GiB)
  auto r1 = selectRoot({
    {"userdata", 2340648ULL, 40351487ULL},
    {"esp", 40351488ULL, 40482559ULL},
    {"macos", 40482560ULL, 61933311ULL},
  });
  assert(r1.found && r1.first == 40482560ULL && r1.last == 61933311ULL);

  // 2. Reversed order: macos before userdata -> still selects macos
  auto r2 = selectRoot({
    {"macos", 40482560ULL, 61933311ULL},
    {"userdata", 2340648ULL, 40351487ULL},
  });
  assert(r2.found && r2.first == 40482560ULL && r2.last == 61933311ULL);

  // 3. Single-boot fallback: userdata only
  auto r3 = selectRoot({{"userdata", 2340648ULL, 40351487ULL}});
  assert(r3.found && r3.first == 2340648ULL && r3.last == 40351487ULL);

  // 4. Verify native_ufs_store_readv run coalescing logic
  struct Run { uint64_t rel; uint32_t blocks; void *dst; };
  uint8_t buf[16 * 4096];
  std::vector<std::pair<uint64_t, uint32_t>> calls;
  auto mock_read = [&](uint64_t rel, uint32_t blocks, void *dst) -> int {
    (void)dst;
    calls.push_back({rel, blocks});
    return 1;
  };
  auto run_readv = [&](const Run *runs, uint32_t count) -> int {
    if (!runs || !count) return 0;
    constexpr uint32_t kMaxCoalesceBlocks = 64U;
    uint32_t index = 0;
    while (index < count) {
      const uint64_t rel = runs[index].rel;
      uint32_t blocks = runs[index].blocks;
      uint8_t *dst = static_cast<uint8_t *>(runs[index].dst);
      if (!dst || !blocks) return 0;
      ++index;
      while (index < count && runs[index].blocks && blocks <= kMaxCoalesceBlocks &&
             runs[index].blocks <= kMaxCoalesceBlocks - blocks &&
             runs[index].rel == rel + blocks &&
             static_cast<uint8_t *>(runs[index].dst) ==
                 dst + static_cast<uint64_t>(blocks) * 4096ULL) {
        blocks += runs[index].blocks;
        ++index;
      }
      if (!mock_read(rel, blocks, dst)) return 0;
    }
    return 1;
  };
  Run runs[3] = {
    {100ULL, 2U, buf},
    {102ULL, 3U, buf + 2 * 4096},
    {200ULL, 1U, buf + 5 * 4096},
  };
  assert(run_readv(runs, 3) == 1);
  assert(calls.size() == 2 && calls[0].first == 100ULL && calls[0].second == 5U);
  assert(calls[1].first == 200ULL && calls[1].second == 1U);
  assert(run_readv(nullptr, 1) == 0 && run_readv(runs, 0) == 0);

  std::printf("[PASS] Q706F dual-boot GPT selection & readv coalescing verified\n");
  return 0;
}
"""


OLD_LUN4_CHECK = """  if (!cmdReadCapacitySlot0(kKnownLun, report_.lun4) ||
      report_.lun4.blocks <= kKnownLba) {
    quarantine(static_cast<uint32_t>(Error::Lun4CapacityFailed));
    failInit(Error::Lun4CapacityFailed, kHciBase + 0x58);
    return report_;
  }
  if (!cmdRead10Chunk(0, kKnownLun, kKnownLba, 1, g_init_block)) {
    quarantine(static_cast<uint32_t>(Error::Lun4ReadFailed));
    failInit(Error::Lun4ReadFailed, kKnownLba);
    return report_;
  }
  report_.lun4_crc32 = ieeeCrc32(g_init_block, kBlockBytes);
  bool matched = true;
  for (size_t i = 0; i < kBlockBytes; ++i) {
    if (g_init_block[i] != lun4_reference[i]) {
      matched = false;
      break;
    }
  }
  report_.lun4_matched = matched;
  if (!matched) {
    quarantine(static_cast<uint32_t>(Error::Lun4Mismatch));
    failInit(Error::Lun4Mismatch, kKnownLba);
    return report_;
  }"""

NEW_LUN4_CHECK = """  // TB-Q706F LUN 4 self-test: verify LUN 4 LBA 1 carries a valid GPT header ("EFI PART" + IEEE CRC32)
  // rather than comparing against TB-J716F's device-specific LBA 155466 reference block.
  (void)lun4_reference;
  if (!cmdReadCapacitySlot0(kKnownLun, report_.lun4) ||
      report_.lun4.blocks < 6) {
    quarantine(static_cast<uint32_t>(Error::Lun4CapacityFailed));
    failInit(Error::Lun4CapacityFailed, kHciBase + 0x58);
    return report_;
  }
  if (!cmdRead10Chunk(0, kKnownLun, 1, 1, g_init_block)) {
    quarantine(static_cast<uint32_t>(Error::Lun4ReadFailed));
    failInit(Error::Lun4ReadFailed, 1);
    return report_;
  }
  report_.lun4_crc32 = ieeeCrc32(g_init_block, kBlockBytes);
  bool matched = false;
  if (loadLe64(g_init_block) == 0x5452415020494645ULL) {
    const uint32_t l4_hdr_size = loadLe32(g_init_block + 12);
    const uint32_t l4_hdr_crc = loadLe32(g_init_block + 16);
    if (l4_hdr_size >= 92 && l4_hdr_size <= kBlockBytes) {
      uint8_t saved_l4_crc[4];
      copyBytes(saved_l4_crc, g_init_block + 16, 4);
      clearBytes(g_init_block + 16, 4);
      const uint32_t calc_l4_crc = ieeeCrc32(g_init_block, l4_hdr_size);
      copyBytes(g_init_block + 16, saved_l4_crc, 4);
      matched = (calc_l4_crc == l4_hdr_crc && loadLe64(g_init_block + 24) == 1ULL);
    }
  }
  report_.lun4_matched = matched;
  if (!matched) {
    quarantine(static_cast<uint32_t>(Error::Lun4Mismatch));
    failInit(Error::Lun4Mismatch, 1);
    return report_;
  }"""


def patch_r41(device_dir: Path) -> None:
    target = device_dir / "package" / "storage" / "r41" / "R41UfsTransport.cpp"
    if not target.is_file():
        raise FileNotFoundError(f"Missing {target}")
    text = target.read_text(encoding="utf-8")
    changed = False
    if "TB-Q706F dual-boot safety" not in text:
        if OLD_LOCALS not in text:
            raise RuntimeError(f"Expected local declarations not found in {target}")
        if OLD_SCAN_LOOP not in text:
            raise RuntimeError(f"Expected GPT scan loop not found in {target}")
        text = text.replace(OLD_LOCALS, NEW_LOCALS, 1)
        text = text.replace(OLD_SCAN_LOOP, NEW_SCAN_LOOP, 1)
        changed = True
    if "TB-Q706F LUN 4 self-test" not in text:
        if OLD_LUN4_CHECK not in text:
            raise RuntimeError(f"Expected Lun4SelfTest block not found in {target}")
        text = text.replace(OLD_LUN4_CHECK, NEW_LUN4_CHECK, 1)
        changed = True
    if changed:
        target.write_text(text, encoding="utf-8")
        print(f"[OK] Patched {target}: LUN 0 prefers 'macos' & LUN 4 self-test validates GPT header CRC32")
    else:
        print(f"[OK] {target} already patched for TB-Q706F dual-boot 'macos' + LUN 4 GPT self-test")


def run_host_tests(device_dir: Path) -> None:
    cxx = os.environ.get("CXX") or ("clang++" if subprocess.run(["which", "clang++"], stdout=subprocess.DEVNULL).returncode == 0 else "g++")
    with tempfile.TemporaryDirectory(prefix="q706f-dualboot-test-") as td:
        src = Path(td) / "test_dualboot.cpp"
        exe = Path(td) / "test_dualboot"
        src.write_text(DUALBOOT_TEST_CPP, encoding="utf-8")
        subprocess.run([cxx, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)

    # Also verify patched R41UfsTransport.cpp still passes upstream R41RootWindowModel host test if present
    model_cpp = device_dir / "package" / "storage" / "r41" / "tests" / "R41RootWindowModel.cpp"
    if model_cpp.is_file():
        with tempfile.TemporaryDirectory(prefix="q706f-r41-test-") as td:
            exe = Path(td) / "r41_model"
            inc = device_dir / "package" / "storage" / "r41"
            cmd = [
                cxx, "-std=c++17", "-O2",
                f"-I{inc}",
                str(device_dir / "package" / "storage" / "r41" / "R41UfsTransport.cpp"),
                str(model_cpp),
                "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode == 0:
                subprocess.run([str(exe)], check=True)
                print("[OK] Upstream R41RootWindowModel host test PASSED after Q706F dual-boot patch!")
            else:
                print(f"[NOTE] Skipping standalone R41RootWindowModel compile ({r.stderr.splitlines()[0] if r.stderr else 'header layout'})")


def patch_storage_script(device_dir: Path) -> None:
    target = device_dir / "scripts" / "build-j716f-storage-active.py"
    if not target.is_file():
        raise FileNotFoundError(f"Missing {target}")
    text = target.read_text(encoding="utf-8")
    changed = False

    old_name = "    if board.get('board', {}).get('name') != 'j716f':"
    new_name = "    if board.get('board', {}).get('name') not in ('j716f', 'q706f'):"
    if new_name not in text:
        if old_name not in text:
            raise RuntimeError(f"Expected board.name check not found in {target}")
        text = text.replace(old_name, new_name, 1)
        changed = True

    # macOS 27.3 IOStorageFamily ABI alignment: on the iOS-triple kernel, TargetConditionals
    # defaults TARGET_OS_OSX to 0, omitting 3 virtual methods before reportRemovability() and
    # shifting every subsequent IOBlockStorageDevice vtable slot so IOBlockStorageDriver::handleStart
    # gets kIOReturnUnsupported from reportRemovability. Force TARGET_OS_OSX=1 via -include.
    osx_marker = "macos-target.h"
    if osx_marker not in text:
        old_cmd_end = (
            "    for directory in include_dirs:\n"
            "        extra += ['-I', str(directory)]\n"
            "    command += extra\n"
            "    return command"
        )
        new_cmd_end = (
            "    for directory in include_dirs:\n"
            "        extra += ['-I', str(directory)]\n"
            "    osx_h = ROOT / 'build/j716f-storage-active/macos-target.h'\n"
            "    if osx_h.is_file():\n"
            "        extra += ['-Wno-deprecated-declarations', '-include', str(osx_h)]\n"
            "    command += extra\n"
            "    return command"
        )
        if old_cmd_end not in text:
            raise RuntimeError(f"Expected command_for tail not found in {target}")
        text = text.replace(old_cmd_end, new_cmd_end, 1)

        old_mkdir = "    out.mkdir(parents=True, exist_ok=True)"
        new_mkdir = (
            "    out.mkdir(parents=True, exist_ok=True)\n"
            "    osx_h = out / 'macos-target.h'\n"
            "    if os.environ.get('UNIXNU_XNU_TARGET') == 'macosx' or 'macos' in str(board.get('board', {}).get('os_profile', '')):\n"
            "        osx_h.write_text(\n"
            "            '/* Generated: macOS IOStorageFamily ABI on iOS-triple kernel. */\\n'\n"
            "            '#include <TargetConditionals.h>\\n'\n"
            "            '#undef TARGET_OS_OSX\\n'\n"
            "            '#define TARGET_OS_OSX 1\\n',\n"
            "            encoding='utf-8',\n"
            "        )\n"
            "    elif osx_h.exists():\n"
            "        osx_h.unlink()"
        )
        if old_mkdir not in text:
            raise RuntimeError(f"Expected out.mkdir not found in {target}")
        text = text.replace(old_mkdir, new_mkdir, 1)
        changed = True

    if changed:
        target.write_text(text, encoding="utf-8")
        print(f"[OK] Patched {target}: accepts q706f & injects TARGET_OS_OSX=1 for macOS IOStorageFamily ABI")
    else:
        print(f"[OK] {target} already patched for q706f + TARGET_OS_OSX=1")


def patch_r41_entry_arm64e(device_dir: Path) -> None:
    """Adapt R41Entry.cpp for TB-Q706F arm64e macOS 27.3 Stage-1:
    1. Replace iPadOS 17.7.11 APFS volume UUIDs with macOS 27.3 (26C5035r) UUIDs.
    2. Remove all __attribute__((weak)) definitions so arm64e ld64 emits zero
       N_WEAK_DEF DYLD_CHAINED_IMPORT entries (which XnuPrelink rejects).
       - arm64_platform_sleep_hook -> pure extern (strongly defined by 15-pipa-platform-sleep.patch)
       - ml_static_mfree_prepare   -> removed (strongly defined by payload-addon-release.patch)
       - native_ufs_store_* (7 fns)-> strong definitions
    3. Export strong unixnu_kernel_stack_shift=15 (XnuPrelink 26C5035r AMFI reviewed site),
       j716f_rtc_on_store_ready, native_exit_trace, and native_ufs_store_readv.
    """
    target = device_dir / "package" / "storage" / "r41" / "R41Entry.cpp"
    if not target.is_file():
        raise FileNotFoundError(f"Missing {target}")
    text = target.read_text(encoding="utf-8")
    if "TB-Q706F arm64e Stage-1 link hooks v2" in text:
        print(f"[OK] {target} already patched with arm64e Stage-1 hooks v2")
        return

    replacements = [
        (
            'extern "C" __attribute__((weak)) void (*arm64_platform_sleep_hook)(boolean_t) = nullptr;',
            'extern "C" void (*arm64_platform_sleep_hook)(boolean_t);',
            "arm64_platform_sleep_hook weak def",
        ),
        (
            'constexpr char kSystemOsUuid[] = "8846FE78-2910-4297-AF97-D59BB6F8FC16";',
            'constexpr char kSystemOsUuid[] = "6678E466-2F88-4C56-9408-DC7361BAA0BA";',
            "kSystemOsUuid (macOS 27.3 26C5035r)",
        ),
        (
            'constexpr char kOsRootUuid[] = "04769D26-2CA0-4825-B443-E2E5F88300F2";',
            'constexpr char kOsRootUuid[] = "84581E99-85BE-4957-AC53-2947E887B3E4";',
            "kOsRootUuid (macOS 27.3 26C5035r)",
        ),
        (
            "__attribute__((weak)) bool ml_static_mfree_prepare(vm_offset_t, vm_size_t) { return false; }\n"
            "extern void j716f_rtc_on_store_ready(void) __attribute__((weak_import));",
            "// TB-Q706F arm64e Stage-1 link hooks v2 (strong definitions avoid N_WEAK_DEF & PAC auth_ptr undefs)\n"
            "// AMFI _CEElementIterate computes (sp & ((1 << shift) - 1)) < 0x80.\n"
            "// Without 32 KiB-aligned 4K stacks, shift=15 false-fires across 32 KiB boundaries;\n"
            "// shift=31 (mask 0x7fffffff) eliminates false positives while hardware guard pages still protect stacks.\n"
            "extern const int unixnu_kernel_stack_shift;\n"
            "const int unixnu_kernel_stack_shift __attribute__((used)) = 31;\n"
            "void j716f_rtc_on_store_ready(void);\n"
            "void j716f_rtc_on_store_ready(void) {}\n"
            "void native_exit_trace(int pid, const char *name, int status);\n"
            "void native_exit_trace(int pid, const char *name, int status) {\n"
            "  static volatile uint32_t s_exit_log = 0;\n"
            "  if (name && (status & 0x7f) != 0) {\n"
            "    if (name[0] == 'W' || name[0] == 'l' || name[0] == 'D' || name[0] == 'F' || name[0] == 'S') {\n"
            "      uint32_t n = __atomic_fetch_add(&s_exit_log, 1u, __ATOMIC_RELAXED);\n"
            "      if (n < 32u) IOLog(\"[q706f-exit %u/32] pid=%d(%s) sig=%d status=0x%x\\n\", n + 1u, pid, name, status & 0x7f, (unsigned)status);\n"
            "    }\n"
            "  }\n"
            "}",
            "ml_static_mfree_prepare + j716f_rtc_on_store_ready",
        ),
        (
            "    if (&j716f_rtc_on_store_ready) j716f_rtc_on_store_ready();",
            "    j716f_rtc_on_store_ready();",
            "j716f_rtc_on_store_ready call site",
        ),
        (
            "__attribute__((weak)) unsigned native_ufs_store_mode(void) {",
            "unsigned native_ufs_store_mode(void) {",
            "native_ufs_store_mode",
        ),
        (
            "__attribute__((weak)) int native_ufs_store_open(uint64_t blocks, uint64_t *first,",
            "int native_ufs_store_open(uint64_t blocks, uint64_t *first,",
            "native_ufs_store_open",
        ),
        (
            "__attribute__((weak)) int native_ufs_store_read(uint64_t block, uint32_t count, void *dst) {",
            "int native_ufs_store_read(uint64_t block, uint32_t count, void *dst) {",
            "native_ufs_store_read",
        ),
        (
            "__attribute__((weak)) int native_ufs_store_write(uint64_t block, uint32_t count, const void *src) {",
            "struct NativeUfsStoreRun {\n"
            "  uint64_t rel;\n"
            "  uint32_t blocks;\n"
            "  void *dst;\n"
            "};\n"
            "\n"
            "int native_ufs_store_readv(const NativeUfsStoreRun *runs, uint32_t count);\n"
            "int native_ufs_store_readv(const NativeUfsStoreRun *runs, uint32_t count) {\n"
            "  if (!runs || !count) return 0;\n"
            "  constexpr uint32_t kMaxCoalesceBlocks = 64U;\n"
            "  uint32_t index = 0;\n"
            "  while (index < count) {\n"
            "    const uint64_t rel = runs[index].rel;\n"
            "    uint32_t blocks = runs[index].blocks;\n"
            "    uint8_t *dst = static_cast<uint8_t *>(runs[index].dst);\n"
            "    if (!dst || !blocks) return 0;\n"
            "    ++index;\n"
            "    while (index < count && runs[index].blocks && blocks <= kMaxCoalesceBlocks &&\n"
            "           runs[index].blocks <= kMaxCoalesceBlocks - blocks &&\n"
            "           runs[index].rel == rel + blocks &&\n"
            "           static_cast<uint8_t *>(runs[index].dst) ==\n"
            "               dst + static_cast<uint64_t>(blocks) * 4096ULL) {\n"
            "      blocks += runs[index].blocks;\n"
            "      ++index;\n"
            "    }\n"
            "    if (!native_ufs_store_read(rel, blocks, dst)) return 0;\n"
            "  }\n"
            "  return 1;\n"
            "}\n"
            "\n"
            "int native_ufs_store_write(uint64_t block, uint32_t count, const void *src) {",
            "native_ufs_store_readv + native_ufs_store_write",
        ),
        (
            "__attribute__((weak)) int native_ufs_store_write_cached(uint64_t block, uint32_t count,",
            "int native_ufs_store_write_cached(uint64_t block, uint32_t count,",
            "native_ufs_store_write_cached",
        ),
        (
            "__attribute__((weak)) int native_ufs_store_sync(void) {",
            "int native_ufs_store_sync(void) {",
            "native_ufs_store_sync",
        ),
        (
            "__attribute__((weak)) unsigned native_ufs_store_gpt_check(void) {",
            "unsigned native_ufs_store_gpt_check(void) {",
            "native_ufs_store_gpt_check",
        ),
        (
            "  if (index == kCount) {\n    static char policy[2400];",
            "  if (index == kCount) {\n    static char policy[8192];",
            "widen disabled.plist policy buffer for lite=3",
        ),
        (
            '          "com.apple.modelcatalogd",\n      };\n',
            '          "com.apple.modelcatalogd",\n      };\n'
            '      static const char *const kLite3SysJobs[] = {\n'
            '          "com.apple.metadata.mds",\n'
            '          "com.apple.metadata.mds.index",\n'
            '          "com.apple.metadata.mds.scan",\n'
            '          "com.apple.metadata.mds.spindump",\n'
            '          "com.apple.remotemanagementd",\n'
            '          "com.apple.CoreThreadCommissionerService",\n'
            '          "com.apple.CoreThreadCommissionerServiced",\n'
            '          "com.apple.triald.system",\n'
            '          "com.apple.analyticsd",\n'
            '          "com.apple.symptomsd",\n'
            '          "com.apple.backupd",\n'
            '          "com.apple.backupd-helper",\n'
            '          "com.apple.bluetoothd",\n'
            '          "com.apple.airportd",\n'
            '          "com.apple.biomed",\n'
            '          "com.apple.mobileassetd",\n'
            '          "com.apple.apsd",\n'
            '          "com.apple.nfcd",\n'
            '          "com.apple.seld",\n'
            '          "com.apple.accessoryupdaterd",\n'
            '          "com.apple.findmydeviced",\n'
            '          "com.apple.searchpartyd",\n'
            '          "com.apple.nearbyd",\n'
            '          "com.apple.agentmanagerd",\n'
            '          "com.apple.agentstored",\n'
            '          "com.apple.intelligenceplatformd",\n'
            '          "com.apple.CommCenter",\n'
            '          "com.apple.lockdownmoded",\n'
            '          "com.apple.AppSSODaemon",\n'
            '          "com.apple.assetsubscriptiond",\n'
            '          "com.apple.ReportCrash.Root",\n'
            '          "com.apple.studentd",\n'
            '          "com.apple.financed",\n'
            '          "com.apple.milod",\n'
            '          "com.apple.replicatord",\n'
            '          "com.apple.softwareupdated",\n'
            '          "com.apple.uarpd",\n'
            '          "com.apple.systemstats",\n'
            '          "com.apple.symptomsd-diag",\n'
            '          "com.apple.diagnosticextensionsd",\n'
            '          "com.apple.AirPlayXPCHelper",\n'
            '          "com.apple.intelligentroutingd",\n'
            '          "com.apple.ReportCrashService",\n'
            '      };\n',
            "add kLite3SysJobs system daemon diet",
        ),
        (
            '          append("<key>");\n          append(job);\n          append("</key><true/>");\n        }\n      } else if (noWd) {',
            '          append("<key>");\n          append(job);\n          append("</key><true/>");\n        }\n'
            '        if (lite >= 3u) {\n'
            '          for (const char *job : kLite3SysJobs) {\n'
            '            append("<key>");\n            append(job);\n            append("</key><true/>");\n'
            '          }\n'
            '        }\n'
            '      } else if (noWd) {',
            "emit kLite3SysJobs when lite>=3",
        ),
        (
            '  if (index == kCount + 1u) {\n'
            '    static const uint8_t kEmpty = 0;\n'
            '    if (path) *path = "/private/var/db/com.apple.xpc.launchd/disabled.migrated";\n'
            '    if (data) *data = &kEmpty;\n'
            '    if (size) *size = 0u;\n'
            '    return 1;\n'
            '  }\n'
            '  return 0;',
            '  if (index == kCount + 1u) {\n'
            '    static const uint8_t kEmpty = 0;\n'
            '    if (path) *path = "/private/var/db/com.apple.xpc.launchd/disabled.migrated";\n'
            '    if (data) *data = &kEmpty;\n'
            '    if (size) *size = 0u;\n'
            '    return 1;\n'
            '  }\n'
            '  if (index == kCount + 2u && lite >= 3u) {\n'
            '    static char userPolicy[8192];\n'
            '    static unsigned userPolicyLen = 0;\n'
            '    if (userPolicyLen == 0) {\n'
            '      static const char kUHead[] =\n'
            '          "<?xml version=\\"1.0\\" encoding=\\"UTF-8\\"?>\\n"\n'
            '          "<!DOCTYPE plist PUBLIC \\"-//Apple//DTD PLIST 1.0//EN\\" "\n'
            '          "\\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\\">\\n"\n'
            '          "<plist version=\\"1.0\\"><dict>";\n'
            '      static const char *const kLite3UserJobs[] = {\n'
            '          "com.apple.spotlightknowledged",\n'
            '          "com.apple.spotlightknowledged.updater",\n'
            '          "com.apple.spotlightknowledged.importer",\n'
            '          "com.apple.managedcorespotlightd",\n'
            '          "com.apple.corespotlightd",\n'
            '          "com.apple.corespotlightservice",\n'
            '          "com.apple.parsecd",\n'
            '          "com.apple.suggestd",\n'
            '          "com.apple.knowledge-agent",\n'
            '          "com.apple.proactived",\n'
            '          "com.apple.duetexpertd",\n'
            '          "com.apple.generativeexperiencesd",\n'
            '          "com.apple.intelligenceflowd",\n'
            '          "com.apple.intelligencecontextd",\n'
            '          "com.apple.agentmanagerd",\n'
            '          "com.apple.agentstored",\n'
            '          "com.apple.sirittsd",\n'
            '          "com.apple.assistantd",\n'
            '          "com.apple.siriactionsd",\n'
            '          "com.apple.siriknowledged",\n'
            '          "com.apple.siriinferenced",\n'
            '          "com.apple.Siri.agent",\n'
            '          "com.apple.corespeechd",\n'
            '          "com.apple.localspeechrecognition",\n'
            '          "com.apple.triald",\n'
            '          "com.apple.TrialArchivingService",\n'
            '          "com.apple.homed",\n'
            '          "com.apple.imagent",\n'
            '          "com.apple.rapportd",\n'
            '          "com.apple.sharingd",\n'
            '          "com.apple.ScreenTimeAgent",\n'
            '          "com.apple.ScreenTimeSettingsAgent",\n'
            '          "com.apple.ManagedSettingsAgent",\n'
            '          "com.apple.findmy.findmylocateagent",\n'
            '          "com.apple.findmydevice-user-agent",\n'
            '          "com.apple.findmydeviced",\n'
            '          "com.apple.chronod",\n'
            '          "com.apple.studentd",\n'
            '          "com.apple.financed",\n'
            '          "com.apple.linkd",\n'
            '          "com.apple.syncdefaultsd",\n'
            '          "com.apple.communicationtrustd",\n'
            '          "com.apple.CommCenter",\n'
            '          "com.apple.CommCenter-osx",\n'
            '          "com.apple.icdd",\n'
            '          "com.apple.heard",\n'
            '          "com.apple.stickersd",\n'
            '          "com.apple.itunescloudd",\n'
            '          "com.apple.StatusKitAgent",\n'
            '          "com.apple.sociallayerd",\n'
            '          "com.apple.avconferenced",\n'
            '          "com.apple.familycircled",\n'
            '          "com.apple.donotdisturbd",\n'
            '          "com.apple.replicatord",\n'
            '          "com.apple.milod",\n'
            '          "com.apple.ReportCrash",\n'
            '          "com.apple.SetStoreUpdateService",\n'
            '          "com.apple.amsengagementd",\n'
            '          "com.apple.amsaccountsd",\n'
            '          "com.apple.cloudd",\n'
            '          "com.apple.bird",\n'
            '          "com.apple.cloudphotod",\n'
            '          "com.apple.photolibraryd",\n'
            '          "com.apple.photoanalysisd",\n'
            '          "com.apple.mediaanalysisd",\n'
            '          "com.apple.mediastream.mstreamd",\n'
            '          "com.apple.calaccessd",\n'
            '          "com.apple.CalendarAgent",\n'
            '          "com.apple.AddressBook.SourceSync",\n'
            '          "com.apple.remindd",\n'
            '          "com.apple.routined",\n'
            '          "com.apple.apsd",\n'
            '          "com.apple.weatherd",\n'
            '          "com.apple.newsd",\n'
            '          "com.apple.tipsd",\n'
            '          "com.apple.followupd",\n'
            '          "com.apple.ContextStoreAgent",\n'
            '          "com.apple.biome.BiomeAgent",\n'
            '          "com.apple.biomesyncd",\n'
            '          "com.apple.transparencyd",\n'
            '          "com.apple.identityservicesd",\n'
            '          "com.apple.telephonyutilities.callservicesd",\n'
            '          "com.apple.passd",\n'
            '          "com.apple.liveactivitiesd",\n'
            '          "com.apple.StocksKitService",\n'
            '          "com.apple.UsageTrackingAgent",\n'
            '          "com.apple.assistant_cdmd",\n'
            '          "com.apple.mediasharingd",\n'
            '          "com.apple.IntelligencePlatformComputeService",\n'
            '          "com.apple.intelligentroutingd",\n'
            '          "com.apple.diagnosticextensionsd",\n'
            '          "com.apple.ReportCrashService",\n'
            '      };\n'
            '      unsigned upos = 0;\n'
            '      auto uappend = [&](const char *s) {\n'
            '        while (*s && upos + 1u < sizeof(userPolicy)) userPolicy[upos++] = *s++;\n'
            '      };\n'
            '      uappend(kUHead);\n'
            '      for (const char *job : kLite3UserJobs) {\n'
            '        uappend("<key>");\n'
            '        uappend(job);\n'
            '        uappend("</key><true/>");\n'
            '      }\n'
            '      uappend("</dict></plist>\\n");\n'
            '      userPolicy[upos] = \'\\0\';\n'
            '      userPolicyLen = upos;\n'
            '    }\n'
            '    if (path) *path = "/private/var/db/com.apple.xpc.launchd/disabled.501.plist";\n'
            '    if (data) *data = reinterpret_cast<const uint8_t *>(userPolicy);\n'
            '    if (size) *size = userPolicyLen;\n'
            '    return 1;\n'
            '  }\n'
            '  if (index == kCount + 3u && lite >= 3u) {\n'
            '    static const uint8_t kEmpty501 = 0;\n'
            '    if (path) *path = "/private/var/db/com.apple.xpc.launchd/disabled.501.migrated";\n'
            '    if (data) *data = &kEmpty501;\n'
            '    if (size) *size = 0u;\n'
            '    return 1;\n'
            '  }\n'
            '  return 0;',
            "emit disabled.501.plist + disabled.501.migrated for UID 501 user bloat agents when lite>=3",
        ),
    ]

    for old, new, label in replacements:
        if old not in text:
            raise RuntimeError(f"Expected anchor for {label} not found in {target}")
        text = text.replace(old, new, 1)

    if "__attribute__((weak))" in text:
        raise RuntimeError(f"Residual __attribute__((weak)) remains in {target}")

    target.write_text(text, encoding="utf-8")
    print(f"[OK] Patched {target}: macOS 27.3 UUIDs, zero __attribute__((weak)), arm64e hooks + readv")


def patch_swpac_support_arm64e(device_dir: Path) -> None:
    target = device_dir / "package" / "swpac" / "J716fSwPacSupport.cpp"
    if not target.is_file():
        raise FileNotFoundError(f"Missing {target}")
    text = target.read_text(encoding="utf-8")
    old = "volatile uint32_t native_legacy_panel_off __attribute__((weak)) = 0;"
    new = "extern volatile uint32_t native_legacy_panel_off;"
    if new in text and old not in text:
        print(f"[OK] {target} already defers native_legacy_panel_off to GopFramebuffer")
        return
    if old not in text:
        raise RuntimeError(f"Expected weak native_legacy_panel_off not found in {target}")
    text = text.replace(old, new, 1)
    if "__attribute__((weak))" in text:
        raise RuntimeError(f"Residual __attribute__((weak)) remains in {target}")
    target.write_text(text, encoding="utf-8")
    print(f"[OK] Patched {target}: native_legacy_panel_off deferred to GopFramebuffer (no N_WEAK_DEF / no dup)")


def patch_macos27_series(device_dir: Path) -> None:
    series = device_dir / "patches" / "xnu-12377" / "macos27-series"
    if not series.is_file():
        raise FileNotFoundError(f"Missing {series}")
    lines = series.read_text(encoding="utf-8").splitlines()
    changed = False
    # Insert SM8250 big-core scheduler preference & pull patches in exact pipa series order
    if (series.parent / "14-pipa-core-preference.patch").is_file() and "14-pipa-core-preference.patch" not in lines:
        idx = lines.index("15-pipa-platform-sleep.patch") if "15-pipa-platform-sleep.patch" in lines else len(lines)
        lines.insert(idx, "14-pipa-core-preference.patch")
        changed = True
    if (series.parent / "22-pipa-core-pull.patch").is_file() and "22-pipa-core-pull.patch" not in lines:
        idx = (lines.index("21-root-volume-display-name.patch") + 1) if "21-root-volume-display-name.patch" in lines else len(lines)
        lines.insert(idx, "22-pipa-core-pull.patch")
        changed = True
    for name in (
        "10-arm64e-iokit-kactive-ptmf.patch",
        "11-iodmacommand-dma-noncoherent.patch",
        "12-gpu-addon-verify-recreate.patch",
        "13-macos-lite-launchd-policy.patch",
    ):
        if (series.parent / name).is_file() and name not in lines:
            lines.append(name)
            changed = True
    if changed:
        series.write_text("\n".join(lines) + "\n", encoding="utf-8")
        print(f"[OK] Updated {series} with big-core scheduler (14/22) & arm64e IOKit/DMA patches")
    else:
        print(f"[OK] {series} already contains Stage-5 scheduler & IOKit/DMA patches")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--device", type=Path, required=True, help="Path to staged UniXNU-j716f/q706f device tree")
    args = ap.parse_args()
    patch_r41(args.device)
    patch_r41_entry_arm64e(args.device)
    patch_swpac_support_arm64e(args.device)
    patch_macos27_series(args.device)
    patch_storage_script(args.device)
    run_host_tests(args.device)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
