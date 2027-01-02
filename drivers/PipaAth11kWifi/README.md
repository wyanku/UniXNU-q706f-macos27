# PipaAth11kWifi

QCA6390 hw2.0 (`ath11k_pci`, PCI `17cb:1101`) Wi-Fi 6 driver component for SM8250 boards (`TB-Q706F` / `pipa`) under UniXNU (macOS 27.3).

## Architecture

`PipaAth11kWifi` reuses `UniXNU/Ath12kWifi`'s shared upper wireless stack (`cfg80211`, `mac80211`, `nw_mainline`, `nw_control` / `org.unixnu.wifi.control`, `wpa_supplicant 2.12`, QRTR, QMI, MHI core, and portable AES/CCM/GCM/CMAC/SIV crypto) and pairs it with the QCA6390 (`ath11k_pci`) transport layer:

- `package/display27/wireless/WifiPcieBoard.h`: SM8250 PCIe0 (`0x01c00000` PARF, `0x01c06000` QMP Gen3x1 PHY, `0x60000000` DBI/ELBI, `0x60001000` iATU, `0x60100000` config, `0x60300000` 61 MiB MEM), GCC clocks/GDSC/resets, TLMM NORTH pins (`GPIO 20` `wlan-en`, `GPIO 79` `PERST#`, `GPIO 80` `CLKREQ#`, `GPIO 81` `WAKE#`), RPMh VRM rails + `SN12` BCM vote, and `apps_smmu` SIDs (`0x1c00`/`0x1c01`).
- `package/display27/wireless/PipaWifiPcie.cpp` / `.h`: Staged XNU/IOKit bring-up driver (`pipa-wifi=<1..5>`) implementing `struct lx_platform` and `struct nw_board` (binary-compatible with `UniXNU/Ath12kWifi/include/nw_abi.h`).
- `drivers/PipaAth11kWifi/src/`:
  - `nw_qca6390_mhi.c`: QCA6390 MHI controller (IPCR CH 20/21 with `auto_queue = true` on CH 21, ER 0 CTRL / ER 1 DATA, 512 KiB SBL/FBC, `RDDM_DUMP_SIZE = 0x420000`).
  - `nw_qca6390_pci.c`: `ath11k_pci` PCIe endpoint shim over `nw_board` (`0x17cb:0x1101`, BAR0, 32-vector MSI, 128-byte MRRS clamp).
  - `nw_qca6390_wifi.c`: `nw_wifi_start`/`nw_wifi_step`/`nw_wifi_stop` entry points wiring `ath11k_pci_init()` into `Ath12kWifi`'s `cfg80211`/`mac80211`/`org.unixnu.wifi.control` runtime.

## Firmware Loading (Never Committed to Git)

On macOS 27.3, `libPipaAth11kWifi.a` builds with 0-byte `__DATA` firmware placeholders and `PipaWifiPcie.cpp` inflates QCA6390 firmware (`amss.bin`, `m3.bin`, `board-2.bin`, `board.bin`) from local `NGPUADD2` (`kernel.macho.gpuaddon`) at boot before `boot-payload-release=1` frees the addon payload.
