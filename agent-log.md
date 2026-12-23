\# READ THIS FIRST — Persistent Porting Log (`UniXNU` -> Pi 5 DietPi KVM)



\## Verified Facts

\- Target Hardware: 4 GB Raspberry Pi 5 (BCM2712, 4x Cortex-A76 ARMv8.2-A, native 16 KB pages, 54 MHz generic timer, NO hardware arm64e PAC) + Hailo-8L PCIe HAT.

\- Host Strategy: DietPi 64-bit (`kernel\_2712`, `PAGESIZE=16384`, `/dev/kvm`, zram + 4 GB `/swapfile`).

\- Deployment State: Pi 5 is NOT flashed yet. Work offline in WSL2 first (Gate 0 -> Gate 2) without attempting SSH to `pi5-xnu.local`.



\## Current Status

\- \*\*Active Gate:\*\* Gate 0 (Generate DietPi automated first-boot install bundle) -> Gate 1 (WSL2 workspace \& smoke test).

\- \*\*Next Action:\*\* Create `./dietpi-setup/` automation files, clone missing repos (`./UniXNU`, `./UniXNU-qemu`, `./macOS-DroidVM`), and run scouts + WSL2 smoke test.



---

## Session Log — 2026-12-07 (Offline WSL2 Preparation: Gate 0, Gate 1, Gate 2 Pre-Stage)

### 1. Gate 0 — DietPi Automated First-Boot Bundle (`./dietpi-setup/`)
- Created `./dietpi-setup/dietpi-overrides.txt` with headless automation keys (`AUTO_SETUP_AUTOMATED=1`, `AUTO_SETUP_NET_HOSTNAME=pi5-xnu`, `AUTO_SETUP_GLOBAL_PASSWORD=unixnu_pi5`, `AUTO_SETUP_LOCALE=en_US.UTF-8`, `AUTO_SETUP_TIMEZONE=Europe/Istanbul`, `AUTO_SETUP_SSH_SERVER_INDEX=-2`, `AUTO_SETUP_CUSTOM_SCRIPT_EXEC=1`, `AUTO_SETUP_APT_INSTALLS=qemu-system-arm qemu-utils libvirt-daemon-system bridge-utils zram-tools vulkan-tools mesa-vulkan-drivers python3-pip python3-venv git tmux`).
- Created `./dietpi-setup/apply-dietpi-config.py` (+ `.bat` and `.ps1` wrappers) to safely patch `dietpi.txt` in-place (preserving remaining DietPi defaults and LF line endings) and install `Automation_Custom_Script.sh` onto the FAT32 boot partition. Verified with a mock `dietpi.txt` test (`EXIT: 0`).
- Created `./dietpi-setup/Automation_Custom_Script.sh` (LF line endings, `bash -n` verified): configures LZ4 zram (50%), creates 4 GB `/swapfile` in `/etc/fstab`, adds `dietpi` to `kvm,render,video`, creates `/opt/unixnu/`, and stages a systemd-enabled FastAPI Hailo-8L bridge skeleton at `/opt/unixnu/hailo-bridge/` (`hailo-bridge.service` on `0.0.0.0:8080`).
- Created `./dietpi-setup/FLASH-README.md` with SD card flashing, patching, and post-boot `/dev/kvm` + `PAGESIZE=16384` verification steps.

### 2. Gate 1 — WSL2 Workspace & Read-Only Scout Findings
- Cloned into WSL2 `~/unixnu/`:
  - `https://github.com/UniXNU/UniXNU.git` -> `~/unixnu/UniXNU`
  - `https://github.com/xVanTuring/UniXNU-qemu.git` -> `~/unixnu/UniXNU-qemu` (note: lives under `xVanTuring`, not `UniXNU` org)
  - `https://github.com/Droid-VM/macOS-DroidVM.git` -> `~/unixnu/macOS-DroidVM`
  - `https://github.com/microsoft/mu_basecore.git` (`release/202608` + `brotli`, `libfdt`, `mipisyst` submodules) -> `~/unixnu/UniXNU/package/Mu_Basecore`
- **Scout A (`UniXNU`):**
  - `package/build.sh` builds all 6 UEFI binaries (`UniXNU.efi`, `UniXNUDxe.efi`, `UniXNURamDiskDxe.efi`, `HelloPayload.efi`, `SampleDriver.efi`, `XnuTest.efi`) using `TOOLCHAIN=GCC` (or `CLANGPDB` when `lld` is installed).
  - `scripts/qemu-entry/make-dt.py` currently only supports `--qemu-accel {tcg,hvf}` (`62500000` Hz for `tcg`, `sysctl -n hw.tbfrequency` for `hvf`); needs a `54000000` Hz / `kvm` option for Pi 5.
  - `timebase-hz=24000000` boot-arg in XNU (`pexpert/arm/pe_identify_machine.c`, `osfmk/arm64/machine_routines.c`) scales `54 MHz -> 24 MHz` cleanly (`num=4, den=9`, `USER_TIMEBASE_NONE` trap fallback).
  - `GopFramebuffer` (`drivers/GopFramebuffer`) builds `libGopFramebuffer.late.a` / `libNativeLegacyDisplay.late.a` via `CONFIG_XNU_NATIVE_MOBILE_DISPLAY=y` / `CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y`.
- **Scout B (`UniXNU-qemu`):**
  - Uses `-M virt,virtualization=off,secure=off,gic-version=3` with `-device ramfb` + `QemuRamfb.efi` + `-fw_cfg name=opt/org.unixnu/ramfb-size,string=1376x1024` (NOT `virtio-gpu`).
  - Uses VirtIO MMIO input (`-global virtio-mmio.force-legacy=false -device virtio-tablet-device -device virtio-keyboard-device`) because `package/VirtioInput.cpp` matches `"virtio,mmio"` nodes (NOT `virtio-*-pci`).
  - HVF assumptions to replace for Linux KVM: `sysctl -n hw.tbfrequency` -> `54000000`, `6144M` RAM -> `3400M`, `hdiutil` -> raw `file` blockdev for `044-76040-038.dmg`, Homebrew `edk2-aarch64-code.fd` -> `/usr/share/AAVMF/AAVMF_CODE.fd`, `cocoa` -> `-display none -vnc :0`.
- **Scout C (`macOS-DroidVM` — Gate 4):**
  - Uses `droidvm-timebase-hz=24000000`, `arm64e-compat=1` (`virt_arm64e_compat_handle` in `osfmk/arm64/sleh.c` for in-place patching/emulation of non-hint PAC & ARMv8.3+ instructions on Cortex-A76), `GIGACAGE_ENABLED=no`, `vm_compression_limit=1572864`, and `LaunchDaemons` stripping (`disabled.plist` + `k27-deny-exec=/usr/libexec/mobileactivationd`).
- **WSL2 Build & Smoke Test Output:**
  - `cd ~/unixnu/UniXNU/package && ./build.sh -t GCC` **PASSED** (exit 0, 6s) — produced all 6 `.efi` artifacts in `Build/Out/AARCH64-DEBUG/`.
  - `package/Scripts/smoke.sh` could not complete QEMU execution yet because `qemu-system-aarch64`, `qemu-efi-aarch64`, and `mtools` are not installed in WSL2 and `sudo` requires an interactive password.

### 3. Gate 2 — Pre-Staged Pi 5 KVM Scripts (`./scripts/`)
- Created `./scripts/run-pi5-kvm.sh` (`bash -n` passed): `-M virt,virtualization=off,secure=off,gic-version=3 -accel kvm -cpu host -m 3400M`, AAVMF PFlash, `ramfb` + VNC `:0`, `qemu-xhci` + `usb-kbd`, VirtIO MMIO input (`virtio-tablet-device` + `virtio-keyboard-device`), `virtio-net-pci` user-net, optional `os`/`systemos` DMGs, and `-serial file:/opt/unixnu/serial.log`.
- Created `./scripts/pi5-kvm-iter.sh` (`bash -n` and `--dry-run` passed): ready for `scp`/`ssh` deploy-and-capture against `root@pi5-xnu.local` once Pi 5 is online.

### 4. Next Single Action
- In WSL2, install QEMU/AAVMF (`sudo apt update && sudo apt install -y qemu-system-arm qemu-efi-aarch64 mtools`) and run `cd ~/unixnu/UniXNU/package && ./Scripts/smoke.sh` (with `TOOLCHAIN=GCC` or `CLANGPDB` + `lld`) to complete the QEMU TCG smoke test, while flashing the Pi 5 SD card with `./dietpi-setup/`.

### 5. Gate 1 QEMU Smoke Test Update (2026-12-07)
- Installed `qemu-system-arm`, `qemu-efi-aarch64`, `mtools`, `lld` in WSL2.
- Ran all 6 QEMU TCG smoke scenarios (`Scripts/smoke.sh` scenarios 1–6) against the `GCC`-built binaries in `Build/Out/AARCH64-DEBUG/`:
  - **Scenario 1 (default boot, DT/overlay/driver/initrd/var):** `SMOKE PASS` (5/5 checks).
  - **Scenario 2 (keyboard menu selection):** `SMOKE PASS`.
  - **Scenario 3 (no GOP, no config):** 6/7 expectations passed (`degraded.clean.log` confirms `UniXNU` booted cleanly and printed `shown 4 entries` due to the upstream `4. Tools` entry; `smoke.sh` line 73 still checks for `shown 3 entries`).
  - **Scenario 4 (GPT block slice passthrough):** `SMOKE PASS`.
  - **Scenario 5 (13 synthetic kext / XNU protocol variants):** `SMOKE PASS` (all 13 passed).
  - **Scenario 6 (portrait 1080x2400 & landscape 800x1000 layout):** `SMOKE PASS`.
- **Gate 1 Status:** **PASSED.** Ready to flash Pi 5 SD card with `./dietpi-setup/` or begin adapting `UniXNU-qemu` (`make-dt.py` / `54 MHz` KVM support) for Gate 2/3.

### 6. SD Card Patched (`D:\`) — 2026-12-11
- Applied `./dietpi-setup/apply-dietpi-config.py D:\` to the flashed DietPi boot partition:
  - Updated all 10 keys in-place in `D:\dietpi.txt` (backup at `D:\dietpi.txt.bak`).
  - Updated all 3 Wi-Fi keys (`Yorulmaz` / `10203040` / `WPA-PSK`) in-place in `D:\dietpi-wifi.txt` (backup at `D:\dietpi-wifi.txt.bak`).
  - Installed `D:\Automation_Custom_Script.sh` with LF line endings.
- **Next Action:** User ejects SD card and boots Pi 5; once `pi5-xnu.local` is online, verify `/dev/kvm` + `PAGESIZE=16384` and begin Gate 2/3 live KVM deployment.

### 7. Live Pi 5 Host Provisioned & Verified (`192.168.1.43`) — 2026-12-11
- Flashed `DietPi_RPi5-ARMv8-Trixie.img.xz` via Raspberry Pi Imager and patched `D:\` with `apply-dietpi-config.py`.
- Pi 5 booted to `pi5-xnu` (`192.168.1.43`, kernel `6.18.65+rpt-rpi-2712 aarch64`).
- Installed `qemu-system-arm`, `qemu-efi-aarch64`, `qemu-utils`, `libvirt-daemon-system`, `bridge-utils`, `zram-tools`, `vulkan-tools`, `mesa-vulkan-drivers`, `python3-pip`, `python3-venv`, `git`, `tmux`, `avahi-daemon`, and ran `/boot/Automation_Custom_Script.sh`.
- **Verified on Pi 5:**
  - `getconf PAGESIZE` = `16384`
  - `/dev/kvm` = `crw-rw---- 1 root kvm 10, 232`
  - `/usr/share/AAVMF/AAVMF_CODE.fd` -> `AAVMF_CODE.no-secboot.fd`
  - `/usr/bin/qemu-system-aarch64` present
  - Swap: `/dev/zram0` (2G, prio 100) + `/swapfile` (4G) = `6.0Gi` total
  - `dietpi` groups: `dietpi video kvm render`
  - `hailo-bridge.service`: `active` (listening on `0.0.0.0:8080`)
- **Next Action:** Proceed to Gate 2/3 — adapt `UniXNU-qemu` (`make-dt.py` 54 MHz / KVM support), build `UniXNU` + `iPadOS 17.7.11` payload in WSL2, deploy to `192.168.1.43:/opt/unixnu/`, and boot under Pi 5 KVM.

### 8. Live Pi 5 KVM UEFI + HelloPayload Boot Pass (`192.168.1.43`) — 2026-12-11
- **Critical Hardware Finding:** BCM2712 KVM rejects `gic-version=3` (`KVM does not support GICv3 emulation`); updated `scripts/run-pi5-kvm.sh` to `gic-version=2`.
- Updated `scripts/run-pi5-kvm.sh` networking to `-netdev user,id=net0 -device virtio-net-pci,netdev=net0,romfile=` (avoids missing `efi-virtio.rom`).
- Updated `scripts/pi5-kvm-iter.sh` to stream via `tar` over `ssh` (DietPi Dropbear has no `scp`/`sftp-server`).
- **Verified Live Pi 5 KVM Boot (`serial.log`):** `UniXNU 0.1.0` loaded `unixnu.toml`, `SampleDriver.efi`, `ramfb` graphics (`800x600`), installed DT, and ran `HelloPayload.efi` -> **`UNIXNU-HELLO: RESULT PASS 5 passed 0 failed`**.
- **Next Action:** User runs `sudo python3 ~/unixnu/UniXNU/scripts/linux/setup-toolchain.py` in WSL2 to install `/opt/unixnu-linux` (patched LLVM + cctools + mig + iig + lzfse), then check `UniXNU` GICv2 (`gic-version=2`) & 54 MHz timer support and build `iPadOS 17.7.11`.

### 9. XNU 23.6.0 (iPadOS 17.7.11) Booted to Root Mount on Pi 5 KVM — 2026-12-11
- Added GICv2 (`arm,cortex-a15-gic` / `arm,gic-400` / `arm,gic-v2`) support to `UniXNU/drivers/ArmCpu/ArmCpu.cpp` and `--gic-v2` + `--qemu-accel kvm` (`54000000 Hz`) to `UniXNU/scripts/qemu-entry/make-dt.py` and `UniXNU-qemu/scripts/make-qemu-adt.py`.
- Added `arm64_platform_sleep_hook` stub to `UniXNU-qemu/package/LinkStubs.c`; updated `UniXNU-qemu/board.toml` for Pi 5 (`dram_size = 0xD4800000`, `owned_memory_size = 0xA0000000`, `timebase-hz=24000000`, `panic_screen = false`).
- Built `kernel.macho` + `payload.img` + `DarwinBoot.efi` + `QemuRamfb.efi` in WSL2 (`~/unixnu/pi5-stage/esp`) and deployed to `192.168.1.43:/opt/unixnu/esp`.
- **Verified Live Pi 5 KVM Boot (`qemu_defconfig`):**
  - `armcpu_gic_ready=1`, `armcpu_timer_interrupts=3` (GICv2 + 54 MHz -> 24 MHz timer scaling verified).
  - `msgbuf` (`16958` bytes): `Darwin Kernel Version 23.6.0`, `corecrypto_kext_start`, `AppleImage4`, `AMFI`, `Sandbox`, `apfs_module_start`, `IOSurfaceRoot` all initialized cleanly and reached `Waiting on IOMedia UUID 04769D26-2CA0-4825-B443-E2E5F88300F2`.
- **Next Action:** Build `qemu_root_defconfig` (`build-os-root.py` + `VirtioInput` + `GopFramebuffer`) and attach the iPadOS 17.7.11 OS/SystemOS DMGs + data ramdisk to boot to SpringBoard on Pi 5 VNC `:0`.


### 10. Gate 4 (macOS 27) Inventory, `arm64e-compat` Check & Script Sync — 2026-12-12
- **WSL2 Inventory (`~/unixnu`):**
  - `~/unixnu/UniXNU-pi5-macos` already exists with `board.toml` configured for `macos-27.3-26C5035r` (`pi5_macos_defconfig`, `arm64e-compat=1`, `timebase-hz=24000000`, `vm_compression_limit=1572864`, `dram_size=0xD4800000`).
  - `~/unixnu/pi5-stage/disks/` already contains `os.raw` (14G), `systemos.raw` (2.8G), and `appos.raw` (52M), plus `setup_pi5_data.py` and `push_os_tcp.sh` / `push_disks.sh`.
- **`arm64e-compat` Check:** Verified that `~/unixnu/UniXNU/out/pi5-macos/macos-27.3-26C5035r/pi5_macos/tree/.cache/xnu-work/osfmk/arm64/sleh.c` and `locore.s` already include `virt_arm64e_compat`, `virt_arm64e_compat_handle`, and `virt_arm64e_compat_ec0_neon`.
- **Synced & Cleaned Up:**
  - Synced `./scripts/run-pi5-kvm.sh` with `~/unixnu/pi5-stage/run-pi5-kvm.sh` (attaches `disks/os.raw`, `disks/systemos.raw`, `disks/appos.raw`, and `disks/data.raw`).
  - Added `qemu-efi-aarch64` to `./dietpi-setup/dietpi-overrides.txt`.
  - Updated `./AGENTS.md` to reflect live Pi 5 status (`192.168.1.43`, `gic-version=2`, `tar`-over-`ssh`, Gate 3 deferred in favor of Gate 4).
- **Next Action:** Push `~/unixnu/pi5-stage/disks/` (`os.raw`, `systemos.raw`, `appos.raw`) + `data.raw` and `esp/` to `192.168.1.43:/opt/unixnu/` and run a timed macOS 27 KVM boot test.

---

## 2026-12-13 — Pivot to iDroid (`tiann/iDroid`) HLE: macOS 27.2.1 (`26B131`) Live on Raspberry Pi 5!

### What Changed
- Pivoted from QEMU/KVM XNU to **`tiann/iDroid`** HLE (`ikernel` + `fwprep`) on Pi 5 (`192.168.1.43`, 4 GB RAM + 6 GiB swap/zram, 32 GB SD card).
- Patched `iDroid/docker/fetch-firmware.py` for `MacBookAir10,1` (`UniversalMac_27.2.1_26B131_Restore.ipsw`, `DeviceTree.j313ap.im4p`, `141-12293-176.dmg.aea`, `141-12228-174.dmg.aea`) and `iDroid/kernel/isa_compat.cpp` for Cortex-A76 (`CNTPCTSS_EL0`/`CNTVCTSS_EL0`, `SB`, `MSR/MRS DIT`, ARMv8.2-SHA3 `EOR3`/`BCAX`/`RAX1`/`XAR`).
- Built `/usr/local/bin/ikernel` (1.5 MB static arm64) and `/usr/local/bin/fwprep` (7.2 MB arm64) natively on Pi 5.
- Prepared macOS 27.2.1 rootfs in WSL2 (`fwprep install -device MacBookAir10,1` + `-ldar -nopauth`), trimmed from 30 GB to 18 GB to fit the 32 GB SD card (5.1 GB still free on `/`), and streamed to `/opt/idroid/root` on Pi 5.
- Fixed double-rebased page-start pointers (26,774 pointers across `dyld_shared_cache_arm64e.{25,54,79}.dylddata`) caused by running `fwprep cache` a second time after `fwprep install`.
- Staged `/opt/idroid/start-macos.sh` running `ikernel --root /opt/idroid/root --panel-port 27042 --refresh 60 /sbin/launchd` + `web-panel.py` on port `8081` (port `8080` is used by the Hailo bridge).

### Build & Test Output
- Native macOS binaries verified on Pi 5:
  ```
  ProductName:    macOS
  ProductVersion: 27.2.1
  BuildVersion:   26B131
  Darwin Mac 27.2.0 ... RELEASE_ARM64_T8103 arm64
  ```
- Full `launchd` boot active on Pi 5 with **853 MiB RAM used / 3.1 GiB available / 5.7 MiB swap** and **zero `SIGILL` faults**: `WindowServer`, `loginwindow`, `opendirectoryd`, `coreservicesd`, `launchservicesd`, `UserEventAgent`, `mDNSResponder`, `configd`, `tccd`, `trustd`, `authd`, `storagekitd`, `cupsd` all running.
- Pi 5 Vulkan verified: Mesa `26.2.8` (`llvmpipe` Vulkan `1.4.354` + `broadcom_icd.json`).

### Root Cause of GUI Blocker
- `WindowServer` aborts after 30 s with `SkyLight's message: No suitable Metal devices present after 30 seconds.` because macOS `WindowServer` has no CPU-only QuartzCore patch and requires `--gpu SOCKET` (`reims-vgpu` + `gpu-host` + `reims-graphics.bundle`).

### Next Single Action
- Wire `reims-vgpu` + Linux-adapted `gpu-host` (stubbing Android-only `DisplayOut` since `--panel-port` serves frames directly over TCP to `web-panel.py`) on Pi 5's Vulkan 1.4 (`llvmpipe` / `V3DV`), drop `reims-graphics.bundle` into `/opt/idroid/root/System/Library/Extensions/`, and boot `ikernel --gpu /tmp/idroid-gpu.sock` to display the macOS 27.2.1 login screen & desktop at `http://192.168.1.43:8081`.

---

## 2026-12-13 — macOS 27.2.1 (`26B131`) GUI Framebuffer Live on Raspberry Pi 5!

### What Changed
- Extracted prebuilt macOS `reims-graphics.bundle` from `iDroid-v0.6.apk` (`assets/gpu-mac/reims-graphics.bundle`) and deployed to `/opt/idroid/root/System/Library/Extensions/reims-graphics.bundle` on Pi 5.
- Cross-compiled `libreims_vgpu.so` (22 MB stripped) and `reims-vgpu-compile` (1.7 MB stripped) for `aarch64-unknown-linux-gnu` in WSL2 (`nightly-2026-11-03`, `RVG_COMMITTED_METALLIBS=1`, headless `sdl3-sys` CMake toolchain with `SDL_UNIX_CONSOLE_BUILD=ON`).
- Built Linux arm64 `gpu-host` (195 KB stripped) with a minimal non-Android `DisplayOut` stub so frames stay in IOSurface memory for `ikernel --panel-port 27042`.
- Deployed GPU runtime to `/opt/idroid/gpu/` on Pi 5 and updated `/opt/idroid/start-macos.sh` to run `gpu-host --surface-ram 512 /tmp/idroid-gpu.sock` + `web-panel.py` on `:8081` + `ikernel --gpu /tmp/idroid-gpu.sock --panel-port 27042 --refresh 30 /sbin/launchd`.

### Build & Test Output
- `gpu-host` initialized on Pi 5 Mesa `26.2.8` Vulkan `1.4.354` (`llvmpipe`): `wire 3, region 1024 MiB, features 0x35a093be1ff73804 ext 0x2d`.
- `WindowServer`, `loginwindow`, `SecurityAgent`, `Installer Progress`, `PreloginSystemBuddy` all running; `/api/status` reports `{"connected": true, "power": true, "width": 2560, "height": 1600, "frames": 1}`.
- Memory: **2.3 GiB used / 1.7 GiB available / 8.1 MiB swap**.

### Next Single Action
- Let user open `http://192.168.1.43:8081` in their browser to interact with macOS 27.2.1; optionally switch to `--panel 1280x800` for 4x faster rendering on `llvmpipe` (or test Pi 5 Broadcom `V3DV` hardware Vulkan).

---

## 2026-12-13 — MILESTONE COMPLETE: macOS 27.2.1 (`26B131`) Full Desktop Running on Raspberry Pi 5!

### What Changed
- Fixed `SecurityAgent` loop (`LoginUIKit + 0x27088` `initFileURLWithPath: nil`) by enabling macOS AutoLogin for user `darwin` (`/opt/idroid/root/Library/Preferences/com.apple.loginwindow.plist` `autoLoginUser=darwin` + XOR-encoded `/opt/idroid/root/private/etc/kcpassword`).
- Updated `/opt/idroid/start-macos.sh` to cleanly kill all prior `ikernel` child processes via `/proc/*/exe` and run at `--panel 1280x800 --refresh 30`.

### Verified Output
- **Live macOS 27.2.1 Desktop** rendered and verified in `macos27-desktop.jpg` (`frames: 235`, `1280x800`):
  - Cursor, `Macintosh HD` desktop icon, and macOS Dock (**Finder, Terminal, TextEdit, Calculator, Activity Monitor, System Settings, Trash**) all live.
  - Zero crashes in `/opt/idroid/ikernel.log`.
  - Memory: **1.8 GiB used / 2.1 GiB available / 19 MiB swap**.
  - Accessible in any browser at **`http://192.168.1.43:8081`**.

---

## 2026-12-13 — Direct HDMI Fullscreen Viewer, Real macOS Web Desktop & Auto-Boot Complete

### What Changed
- Tested Pi 5 VideoCore VII (`dtoverlay=vc4-kms-v3d-pi5`, `/dev/dri/renderD128`, `V3D 7.1.7.0` Vulkan 1.3.354): `metal2vulkan-runtime` rejected it due to missing hardware `shaderInt64`, bindless descriptors (16 vs 196,608), `tessellationShader`, and compute workgroup size (256 vs 1,024). Pinned `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json` (`llvmpipe` Vulkan 1.4.354, running `WindowServer` at 30 FPS / ~5% CPU at `1280×800`).
- Disabled leaking `QuickLook` binaries (`ThumbnailsAgent`, `QuickLookUIService`, `quicklookd`) and crash-looping `audiomxd`.
- Fixed 143 corrupted Swift immortal string `high8 = 0x80` page-start pointers across `dyld_shared_cache_arm64e.{25,54,79}.dylddata` (fixed `SFSymbols` / `ControlCenter` / `System Settings` / `Terminal` launches).
- Updated `Users/darwin/Library/Application Support/com.apple.wallpaper/Store/Index.plist` (`Linked` key) and respawned `WallpaperAgent` to replace the yellow fallback with a sleek dark desktop.
- Replaced `web-panel.py` with `/opt/idroid/mac-web-panel.py`: Pointer Lock normal mouse + right-click + scroll wheel, full USB HID keyboard forwarding, Mac shortcut toolbar (`Spotlight`, `Open Terminal`, `⌘Q`, `⌘W`, `⌘Tab`), and zero-lag native `1280×800` `/frame.jpg` loop.
- Built `/opt/idroid/hdmi-panel` (71 KB native C/SDL2 `kmsdrm` fullscreen HDMI viewer with direct USB mouse/keyboard forwarding, `Ctrl+Alt+Q` exit) and enabled `idroid-macos.service` + `idroid-hdmi.service` to auto-boot macOS 27.2.1 on power-on.

## 2026-12-15 — Phase 2: Per-App Hybrid VideoCore VII (`V3D 7.1.7`) GPU Support + Native Metal Demo
- **What changed:**
  - Wired `v3d_bridge.{h,cpp}` (`DRM_IOCTL_V3D_*` on `/dev/dri/renderD128`) and `v3d_for_here()` per-app hybrid routing into `ikernel` (`iDroid v0.9`, `kernel/iokit.cpp`, `kernel/main.cpp`, `kernel/bsd.cpp` with `F_SETNOSIGPIPE`/`F_GETNOSIGPIPE` and `cursor_only=false`).
  - Ported ProjectMalum's `malum_gpud` + `air2nir` (Mesa 27.0 + HakiOS AIR-to-NIR) to Linux aarch64 on Pi 5 (`43/43` QuartzCore pipelines compiled & cached, `9,435` hardware `v3d_core0` interrupts verified in experimental `GPU_MODE=v3d`).
  - Made `GPU_MODE=hybrid` the default in `/opt/idroid/start-macos.sh`: `WindowServer`/`Dock`/`Finder` stay on CPU `reims-graphics` (`llvmpipe` @ 2.8 GHz, ~20–28 FPS, `36.7°C`, `0 B` swap), while `Terminal`, `System Settings`, `Calculator`, `Activity Monitor`, `TextEdit`, `Notes`, and `metal_*`/`v3d_*` route directly to `RavynV3DMetal.bundle` (`/dev/dri/renderD128`).
  - Built and ran a native macOS arm64 `Metal.framework` demo (`idroid-pi5/v3d/metal_v3d_demo.c`) using `MTLCreateSystemDefaultDevice()`.
- **Exact test output:**
  - `Terminal` (`uname -a` dark mode, zero white-screen bug), `System Settings`, `Calculator`, and `Activity Monitor` all opened `/dev/dri/renderD128` (`v3d: opened /dev/dri/renderD128`) and rendered cleanly.
  - `metal_v3d_demo` under hybrid `--gpu /tmp/idroid-gpu.sock --v3d`:
    - `Metal Device : Broadcom VideoCore VII (V3D 7.1.7)` (`Registry ID : 0x10000027f`)
    - `Completed 50 Metal Render Passes (256x256 BGRA8) in 3.33 ms (0.07 ms/pass)`
    - `Readback pixel (0,0) BGRA = (191, 127, 63, 255)`
    - `/proc/interrupts` `v3d_core0` incremented by exact `+50` per run (`9435 -> 9485 -> 9535 -> 9585`).
- **Next single action:** Optional Phase 3 (Hailo-8L NPU bridge integration).

## 2026-12-16 — ProjectMalum `afdbce4` `RavynV3DMetal.bundle` + 3D Hardware Metal Showcase (`487.7 FPS` @ 720p)
- **What changed:**
  - Built universal `arm64`+`arm64e` `RavynV3DMetal.bundle` from `Cam396/ProjectMalum` (`afdbce4`, `SHA256: 5bb8030c...`) and deployed to `/opt/idroid/root/System/Library/Extensions/` and `/opt/idroid/root/Library/GPUBundles/` on Pi 5.
  - Cross-compiled and deployed ProjectMalum's freestanding 3D hardware Metal showcase (`malum_v3d_3d_game.m` → `/opt/idroid/root/usr/local/bin/metal_v3d_3d_game`).
  - Added reproducible `idroid-pi5/v3d/build-v3d-bundle.sh` and updated `README.md` with rendered 3D showcase screenshot (`idroid-pi5/screenshots/macos27-v3d-3d-hardware-showcase.png`).
- **Exact test output on Pi 5 (`Broadcom VideoCore VII V3D 7.1.7`):**
  - `1280x720` (60 frames, 3,276 tris/frame): **`487.7 FPS`** (`522.5 HW-FPS`, `1.60 Mtris/s`)
  - `1920x1080` (30 frames, 3,276 tris/frame): **`219.1 FPS`** (`228.9 HW-FPS`, `0.72 Mtris/s`)
  - `MTLComputeCommandEncoder` SAXPY (262,144 floats = 1 MiB): **`332 us` HW QPU**, `errs=0/262144` BIT-EXACT PASS
  - `/proc/interrupts` `v3d_core0`: `0` → `361` hardware interrupts on fresh boot.
- **Next single action:** Optional Phase 3 (Hailo-8L NPU bridge integration) or tracking upstream ProjectMalum fixes for `malum_gpud` glass/blur & `pf=115`.

## 2026-12-24 — GPU memory leak, overlapped frames, menu bar without a click
- **What changed (local only, not committed):**
  - `ikernel`: freeing a V3D buffer now also releases its mappings in the guest; `#!` scripts run through `posix_spawn`/`execve`; with `--v3d` and `--gpu-only`, programs that are not named keep the V3D device.
  - `MalumV3DMetal`: WindowServer textures no longer take a GPU buffer each.
  - `malum_gpud`: the next frame is prepared while the GPU draws the present one; the daemon stays in memory (`mlockall`, on fault). `MALUM_SYNC=1` gives the old order.
  - `start-macos.sh`: `SetStoreUpdateService.xpc` and `com.apple.biometrickitd` are back; `dev.idroid.activate` runs `open -b com.apple.finder` once after login.
- **Exact test output:**
  - Replay of 203 recorded frames: frames 60, 100, 140, 185, 200, 203 pixel-identical to the previous daemon; `29.1 ms a frame` → `18.7 ms a frame`.
  - `Unevictable` 2,383 MB → 135 MB after restart; `MemAvailable` 157 MB → 1,644 MB. Long use not tested yet.
  - Menu bar with Apple menu about 95 s after start without input (one run); before, it was missing after 5 minutes. The Dock plate is still missing.
  - launchd: `entering ondemand mode` 07:10:28, `exiting ondemand mode` 07:11:29.
- **Next single action:** find out why loginwindow does not get `com.apple.desktop.ready` and waits 60 s.

## 2026-12-24 — Partial tiles, display hardware reads the frame, pointer on its own plane
- **What changed:** `malum_gpud` (boxes of draws, changed squares, exchanged canvases), Mesa v3d (`mesa-v3d-partial-tiles.patch`), `hdmi-panel` (KMS planes), plug-in
  (`MG_NEEDS`), `ikernel` and `start-macos.sh` (`PLAIN_CHECKS`), more fixed actions in `idroid-helper`.
- **Exact test output:**
  - Replay: frames 20, 60, 100, 140, 187, 200 of one recording and 900 to 1350 of a second one identical to the build before; `MALUM_CHECK=1`: all copies equal; `MALUM_CHECK=2`: 271 differences.
  - Drag of a Finder window by its title bar: median `40 ms` a frame with GPU 91 to 96 % before, `17.8 ms` (90 %: `43 ms`) with GPU 32 % after (not the same number of windows, so compare it roughly).
  - Pointer moving over a still desktop: 0 render jobs.
- **Not tested:** other screen sizes, a screen with 10-bit colour, two screens, a second start of the viewer by hand.
- **Next single action:** a way to the GPU for applications' own Metal shaders.
