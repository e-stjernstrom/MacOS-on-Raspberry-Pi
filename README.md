# macOS 27 on Raspberry Pi 5

Booting **unmodified macOS 27.2.1 (`26B131`, `MacBookAir10,1`)** natively on a **Raspberry Pi 5** (4 GB or 8 GB RAM, Broadcom BCM2712, 4× Cortex-A76 ARMv8.2-A, 16 KB pages) using **[tiann/iDroid](https://github.com/tiann/iDroid)** HLE (`ikernel`) + **Metal-over-Vulkan** (`reims-vgpu` + `metal2vulkan` + Mesa `llvmpipe` Vulkan 1.4), with a **71 KB direct HDMI KMS/DRM fullscreen viewer** and a **Pointer Lock + USB HID browser remote desktop**.

**No QEMU, no KVM, no CPU emulation.** macOS arm64e userspace binaries (`launchd`, `WindowServer`, `Finder`, `Dock`, `ControlCenter`, `System Settings`, `TextEdit`, `Terminal`) run directly as Linux processes on the Pi 5's Cortex-A76 cores via `ikernel`'s `seccomp` HLE.

> **Honest Expectations:** This is a working proof-of-concept, not a daily driver. Because Mesa's stock Vulkan driver for the Pi 5's built-in VideoCore VII (`V3D 7.1.7`) GPU lacks the Vulkan 1.4 features `metal2vulkan` requires (`shaderInt64`, 196K bindless descriptors), **`GPU_MODE=hybrid` (default)** keeps `WindowServer` / `Dock` / `Finder` on CPU `llvmpipe` (clean, ~20–28 FPS at 2.8 GHz) while routing macOS apps (`Terminal`, `System Settings`, `Calculator`, `Activity Monitor`, `TextEdit`, `Notes`, and `metal_*` Metal apps) directly to Pi 5's **hardware VideoCore VII GPU** (`/dev/dri/renderD128`) via `v3d_bridge` + `RavynV3DMetal.bundle`. See [Hardware V3D 7.1.7 Hybrid GPU Support](#hardware-v3d-717-hybrid-gpu-support) for exact numbers and limits.

![macOS 27.2.1 Tahoe Desktop on Raspberry Pi 5](idroid-pi5/screenshots/macos27-tahoe-live.jpg)

## Live Captures from Raspberry Pi 5 (4 GB)

| Apple Boot Progress Bar | Live Terminal (`zsh`) + TextEdit | Hardware V3D 7.1.7 3D Metal (`487.7 FPS` @ 720p) |
| :---: | :---: | :---: |
| ![Apple Boot](idroid-pi5/screenshots/macos27-apple-boot.png) | ![Terminal and TextEdit](idroid-pi5/screenshots/macos27-terminal-textedit.jpg) | ![V3D 7.1.7 3D Metal Showcase](idroid-pi5/screenshots/macos27-v3d-3d-hardware-showcase.png) |

## Repository Structure

```text
.
├── idroid-pi5/
│   ├── install-on-pi5.sh                         # Step-by-step Pi 5 installer (ikernel, fwprep, HDMI viewer, systemd)
│   ├── configure-macos-root.sh                   # AutoLogin, take unneeded services out of launchd's list, Tahoe wallpaper, Reduce Transparency
│   ├── patches/
│   │   └── idroid-pi5-cortex-a76-macos27.patch   # Cortex-A76 ISA compat (CNTVCTSS, SB, DIT, SHA3) + MacBookAir10,1 IPSW fetch
│   ├── gpu/
│   │   ├── build-reims-and-gpuhost.sh            # Cross-compile reims-vgpu + Linux arm64 gpu-host
│   │   ├── display_out_linux_stub.hpp            # Non-Android DisplayOut stub for iDroid's gpu-host.cpp
│   │   └── sdl3-headless.cmake                   # Headless SDL3 CMake toolchain (SDL_UNIX_CONSOLE_BUILD=ON)
│   ├── v3d/
│   │   ├── v3d_bridge.h / v3d_bridge.cpp         # Direct Linux DRM V3D 7.1.7 (/dev/dri/renderD128) bridge for ikernel
│   │   ├── ikernel-v3d-hybrid.patch              # iDroid v0.9 patch: --v3d, per-app hybrid routing, F_SETNOSIGPIPE, cursor fix
│   │   ├── malum_gpud_linux.c                    # Linux aarch64 port of ProjectMalum AIR->NIR->V3D QPU daemon
│   │   ├── malum_gpu_proto.h / dtvdrm.h          # FIFO wire protocol & Linux DRM V3D shim headers
│   │   ├── mesa-v3dv-metal.patch                 # Mesa Vulkan driver (v3dv): what metal2vulkan asks for, on V3D 7.1
│   │   ├── build-v3dv.sh / vktest/               # Builds that driver; checks of what the patch adds
│   │   ├── TRAPS.md                             # Known traps of the V3D desktop: symptom, cause, fix
│   │   └── metal_v3d_demo.c                      # Native macOS Metal.framework V3D hardware test (50 passes in 3.3 ms)
│   ├── mac-web-panel.py                          # Browser remote desktop (:8081, Pointer Lock mouse + USB HID keyboard)
│   ├── hdmi-panel.c                              # 71 KB native C/SDL2 KMS/DRM fullscreen HDMI viewer (Ctrl+Alt+Q exits)
│   ├── start-macos.sh                            # Clean launcher (gpu-host + web panel + ikernel)
│   ├── webkit-plain.py                           # Web pages: takes an instruction the Pi lacks out of the code WebKit writes
│   ├── wifi-link.py                              # macOS's Wi-Fi menu -> NetworkManager on the Pi (scan, join, on/off)
│   ├── set-network.py / sound-link.py            # Name servers and address for macOS; macOS's sound -> USB, Bluetooth or HDMI
│   ├── systemd/
│   │   ├── idroid-macos.service                  # Auto-boot macOS 27.2.1 on power-on
│   │   └── idroid-hdmi.service                   # Auto-attach fullscreen HDMI viewer
│   └── screenshots/                              # Unedited captures directly from Raspberry Pi 5
├── extras/
│   └── hailo-8l/                                 # Optional: local OpenAI API bridge (127.0.0.1:8080) for Hailo-8L NPU
├── video/                                        # HyperFrames 1080p 3D showcase video project
└── agent-log.md                                  # Full engineering log
```

## Complete Step-by-Step Build & Install Guide

> **Prerequisites:**
> - Raspberry Pi 5 (4 GB or 8 GB RAM; **8 GB recommended** to avoid swap thrashing) running 64-bit Debian 13 / DietPi with **16 KB pages** (`getconf PAGESIZE` must print `16384` — default on Pi 5 `kernel_2712.img`).
> - At least **32 GB SD card / NVMe** (64 GB+ recommended if you don't want to trim the 30 GB macOS rootfs). On 4 GB Pi 5, configure at least 2 GiB LZ4 zram + 4 GiB swapfile.
> - An x86_64 Linux or WSL2 machine with `rustup`, `gcc-aarch64-linux-gnu`, `g++-aarch64-linux-gnu`, and `cmake` for cross-compiling `reims-vgpu` + `gpu-host`.
> - **No Apple firmware, IPSWs, or macOS binaries are included in this repo.**

### Step 1 — Install `ikernel`, `fwprep`, HDMI Viewer & Services on the Pi 5
```bash
git clone https://github.com/yrlmz14/MacOS-on-Raspberry-Pi.git
cd MacOS-on-Raspberry-Pi/idroid-pi5
sudo ./install-on-pi5.sh
```
This installs dependencies, clones `tiann/iDroid`, applies [`idroid-pi5-cortex-a76-macos27.patch`](idroid-pi5/patches/idroid-pi5-cortex-a76-macos27.patch) (emulating `CNTPCTSS_EL0`/`CNTVCTSS_EL0`, `SB`, `MSR/MRS DIT`, and ARMv8.2-SHA3 for Cortex-A76), builds `/usr/local/bin/ikernel` + `/usr/local/bin/fwprep`, compiles the 71 KB KMS/DRM HDMI viewer `/opt/idroid/hdmi-panel`, and installs the `systemd` units.

### Step 2 — Fetch & Prepare macOS 27.2.1 (`MacBookAir10,1`) RootFS
Run on the Pi 5 (if you have 64 GB+ storage) or on a fast x86_64 Linux/WSL2 host and transfer `/opt/idroid/root` to the Pi 5:
```bash
python3 /opt/idroid-src/docker/fetch-firmware.py --device MacBookAir10,1 --out /opt/idroid/firmware
fwprep install -device MacBookAir10,1 -firmware /opt/idroid/firmware -root /opt/idroid/root -ldar -nopauth
```
> **Important:** Do **not** run `fwprep cache` a second time after `fwprep install` — shared cache pointer rebases are not idempotent.

### Step 3 — Cross-Compile Linux arm64 `reims-vgpu` + `gpu-host`
On your x86_64 Linux / WSL2 host:
```bash
git clone --depth 1 https://github.com/tiann/iDroid.git ~/iDroid
cd MacOS-on-Raspberry-Pi/idroid-pi5/gpu
IDROID_REPO=~/iDroid ./build-reims-and-gpuhost.sh
```
Deploy `out/{bin,lib}` to `/opt/idroid/gpu/` on the Pi 5:
```bash
tar -C out -cf - bin lib | ssh root@<PI5_IP> 'mkdir -p /opt/idroid/gpu && tar -C /opt/idroid/gpu -xf -'
```
Extract the prebuilt macOS guest Metal driver **`assets/gpu-mac/reims-graphics.bundle`** from the official [`iDroid` v0.6 release APK](https://github.com/tiann/iDroid/releases/tag/v0.6) into `/opt/idroid/root/System/Library/Extensions/reims-graphics.bundle` on the Pi 5.

### Step 4 — Apply Pi 5 macOS Tweaks & Boot
On the Pi 5:
```bash
cd MacOS-on-Raspberry-Pi/idroid-pi5
sudo ./configure-macos-root.sh /opt/idroid/root
sudo /opt/idroid/start-macos.sh
```
- **Browser Desktop:** Open `http://<PI5_IP>:8081` (click screen for Pointer Lock mouse + full USB HID keyboard; `Esc` unlocks).
- **Direct HDMI + USB Mouse/Keyboard:** Plug in HDMI and run `/opt/idroid/hdmi-panel 27042` (`Ctrl+Alt+Q` exits).
- **Auto-Boot on Power-On:**
  ```bash
  sudo systemctl enable --now idroid-macos.service idroid-hdmi.service
  ```

### Wi-Fi from the macOS menu
Click the Wi-Fi icon in macOS, choose a network, type its password. The Pi joins it through NetworkManager, and macOS gets the new address.
- It needs the `ikernel` of the branch `pi5-v3d` and NetworkManager on the Pi.
- **Wi-Fi off in macOS switches the Pi's Wi-Fi off. A remote connection (SSH) over Wi-Fi ends then.**
- `WIFI=0` in `/boot/firmware/idroid.txt` goes back to the old way: macOS sees the ready connection as Ethernet.
- Tested with a made-up radio on another computer (menu, passwords, WPA2, WPA3, on and off). On a Pi 5: address, scan, joins through NetworkManager. The menu on the Pi's own desktop is not tested yet.

## Hardware V3D 7.1.7 Hybrid GPU Support

Pi 5's VideoCore VII (`V3D 7.1.7`, `/dev/dri/renderD128`) cannot run `metal2vulkan` (`reims-vgpu`) with Mesa's stock driver (for a patched one see [Applications on the GPU](#applications-on-the-gpu-through-vulkan-experimental)), because `V3DV` lacks `shaderInt64`, bindless descriptor arrays (`16` vs `196,608` required), and `maxComputeWorkGroupInvocations` (`256` vs `1,024` required).

To bypass Vulkan limits, `idroid-pi5/v3d/` adds a **direct Linux DRM V3D bridge** (`v3d_bridge.{h,cpp}`) and a **Linux aarch64 port of `malum_gpud`** (from [ProjectMalum](https://github.com/Cam396/ProjectMalum)) into `ikernel`, supporting three launch modes via `GPU_MODE`:

- **`GPU_MODE=hybrid` (default):**
  - `WindowServer`, `Dock`, and `Finder` stay on `reims-graphics` (`llvmpipe` @ 2.8 GHz) so the desktop stays crisp and responsive without AIR-to-NIR glass/blur artifacts.
  - User apps (`Terminal`, `System Settings`, `Calculator`, `Activity Monitor`, `TextEdit`, `Notes`, and `metal_*` / `v3d_*` binaries) are routed in `ikernel` (`v3d_for_here()`) directly to **Broadcom VideoCore VII (`RavynV3DMetal.bundle` → `/dev/dri/renderD128`)**.
  - **Honest benchmarks & verification on Pi 5 `Broadcom VideoCore VII (V3D 7.1.7)`:**
    - **ProjectMalum 3D Metal Showcase (`malum_v3d_3d_game.m`, 3,276 triangles/frame — Blinn-Phong lit torus, bilinear-textured cube, orbiting Z-buffered spheres, Liquid Glass HUD):**
      - **`1280×720` (60 frames):** **`487.7 FPS`** (`522.5 HW-FPS`, `1.60 Mtris/s`)
      - **`1920×1080` (30 frames):** **`219.1 FPS`** (`228.9 HW-FPS`, `0.72 Mtris/s`)
      - **Hardware Compute (`MTLComputeCommandEncoder` SAXPY, 262,144 floats / 1 MiB):** **`332 µs`** HW QPU, `0/262144` errors (bit-exact)
      - Verified via `/proc/interrupts` `v3d_core0` (`0` → `361` hardware interrupts on fresh boot).
    - **Minimal Metal Render Pass Test (`idroid-pi5/v3d/metal_v3d_demo.c`):** 50 render passes (`256×256 BGRA8`) in `3.33 ms` (`0.07 ms/pass`), exact VRAM readback `(191, 127, 63, 255)`, `+50` `v3d_core0` interrupts per run.
    - **Standard 2D AppKit apps (`Terminal`, `System Settings`, `Calculator`, `Activity Monitor`):** open `/dev/dri/renderD128` cleanly (`v3d: opened /dev/dri/renderD128`) and render without glitches (their 2D CoreGraphics UI widgets do not submit 3D/compute shaders, so `v3d_core0` interrupts only increment on real Metal render/compute workloads).
  - Build the universal `RavynV3DMetal.bundle` directly from `Cam396/ProjectMalum` with [`idroid-pi5/v3d/build-v3d-bundle.sh`](idroid-pi5/v3d/build-v3d-bundle.sh).
- **`GPU_MODE=v3d` (experimental):** Routes `WindowServer` itself to `malum_gpud` + `V3D 7.1.7` (compiles `43/43` QuartzCore AIR pipelines to V3D QPU shaders and executes hardware `v3d_core0` jobs, but currently exhibits upstream AIR-to-NIR glass/blur white-out and Dock `pf=115` artifacts).
  See [`TRAPS.md`](idroid-pi5/v3d/TRAPS.md) for the causes found on a 4 GB Pi 5 at 2560×1440 (black windows, full-screen flashes, memory growth, missing Finder icons) and what fixes each.
- **`GPU_MODE=llvmpipe`:** Pure CPU `reims-graphics` (`llvmpipe`) fallback.

### Applications on the GPU through Vulkan (experimental)

`GPU_MODE=v3d` gives the GPU to `WindowServer` only. With a patched `v3dv` the other programs get iDroid's complete Metal on the same GPU:
program → `reims-graphics.bundle` → `gpu-host` → `metal2vulkan` → `v3dv` → V3D 7.1.

1. Use the branch `pi5-v3d` of the iDroid fork (the repository `iDroid` of the same account as this one) for `ikernel`, `gpu-host` and `libreims_vgpu.so`.
2. Check out Mesa at `fea34854`, apply `idroid-pi5/v3d/mesa-v3dv-metal.patch`, run `idroid-pi5/v3d/build-v3dv.sh`.
3. Put `gpu-host`, `reims-vgpu-compile`, `libreims_vgpu.so`, `libvulkan_broadcom.so` and an ICD file `v3dv.json` that names the driver into `/opt/idroid/`.
4. Write `all` (or program names) into `/opt/idroid/app-metal`. `cpu` in `/opt/idroid/app-vulkan` goes back to drawing on the CPU.

**State on 24 December 2026.** On a Pi 5: folder icons, a Metal check program and the lock screen draw this way, with `all` set. On another
Arm64 computer with a CPU renderer in place of the GPU: Safari (Wikipedia, apple.com), Weather, Chess and eight more applications open and do not
crash. Not tested yet: those applications on the Pi's own GPU, and long use. The GPU was reset three times on 23 December. A race in the
driver was fixed since, but it is not proven to be the cause.

## Credits & License

- Built on **[tiann/iDroid](https://github.com/tiann/iDroid)** (GPL-3.0-or-later), **[steelbrain/reims-vgpu](https://github.com/steelbrain/reims-vgpu)**, **[steelbrain/metal2vulkan](https://github.com/steelbrain/metal2vulkan)**, and **[Cam396/ProjectMalum](https://github.com/Cam396/ProjectMalum)** (`v3d_bridge` / `malum_gpud` / `RavynV3DMetal`).
- Licensed under **GPL-3.0-or-later**.
