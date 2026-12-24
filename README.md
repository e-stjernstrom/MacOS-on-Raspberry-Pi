# macOS 27 on a Raspberry Pi 5

macOS 27.2.1 (`26B131`, `MacBookAir10,1`) on a Raspberry Pi 5 with 4 or 8 GB. There is no virtual machine: `ikernel` from
[tiann/iDroid](https://github.com/tiann/iDroid) runs macOS's arm64e programs (`launchd`, `WindowServer`, `Finder`, …) as Linux processes on
the Pi's own processor. Two graphics routes bring the picture to the Pi's VideoCore VII.

**It is an experiment, not a computer for daily work.** It contains no Apple firmware and no macOS files; you fetch those yourself.

![macOS 27.2.1 on a Raspberry Pi 5](idroid-pi5/screenshots/macos27-tahoe-live.jpg)

| Start | Terminal and TextEdit | 3D test on the V3D |
| :---: | :---: | :---: |
| ![Apple logo with progress bar](idroid-pi5/screenshots/macos27-apple-boot.png) | ![Terminal and TextEdit](idroid-pi5/screenshots/macos27-terminal-textedit.jpg) | ![3D test program](idroid-pi5/screenshots/macos27-v3d-3d-hardware-showcase.png) |

- [What works](#what-works)
- [Install](#install)
- [Settings](#settings)
- [How the picture is made](#how-the-picture-is-made)
- [Applications on the GPU](#applications-on-the-gpu)
- [Video in hardware](#video-in-hardware)
- [Files](#files)
- [Credits and licence](#credits-and-licence)

## What works

State of 24 December 2026, on a Pi 5 with 4 GB and a 2560x1440 screen. Pictures and raw numbers: [MEASUREMENTS.md](idroid-pi5/MEASUREMENTS.md).

| Part | State |
| --- | --- |
| Desktop on the Pi's GPU (`GPU_MODE=v3d`) | Works. The Dock's grey background needs a second start of the Dock, which happens by itself |
| Finder, Terminal, Calculator, TextEdit, System Settings, Contacts, Font Book | Open and work |
| Chess, Maps, Photos, Music and about 40 more of Apple's apps | Opened once each in a survey with the version before the last merge |
| Weather | Opens and shows the cities with their weather. The large area on the right stays empty, and the app keeps one processor core busy |
| Safari | example.com, Wikipedia and apple.com open, five tabs together. Not tested: long use, scrolling speed, video, WebGL |
| Network | Works. macOS's Wi-Fi menu scans, joins and switches the Pi's radio |
| Sound | USB, Bluetooth or HDMI, chosen on the Linux side. No microphone |
| HDMI, keyboard, mouse | Work. A browser can show and control the desktop too |
| Bluetooth, USB sticks, camera, GPIO, sleep | Do not work in macOS |

## Install

You need:

- A Raspberry Pi 5 with 64-bit Debian 13 and **16 KB pages** (`getconf PAGESIZE` prints `16384`, the default of `kernel_2712.img`). 8 GB is better.
- 64 GB of storage. With 4 GB of memory also compressed swap (zram).
- A second Linux computer to build `reims-vgpu` and `gpu-host` for the GPU.

**1. Programs and services, on the Pi.** Clone this repository, then:

```bash
sudo ./idroid-pi5/install-on-pi5.sh
```

It installs the packages, fetches the branch `pi5-v3d` of the [iDroid fork](https://github.com/e-stjernstrom/iDroid/tree/pi5-v3d), builds `ikernel`, `fwprep` and
`hdmi-panel`, and installs the services. `IDROID_REPO` names another source.

**2. macOS's files.** On the Pi, or on a faster computer and then copied to `/opt/idroid/root`:

```bash
python3 /opt/idroid-src/docker/fetch-firmware.py --device MacBookAir10,1 --out /opt/idroid/firmware
fwprep install -device MacBookAir10,1 -firmware /opt/idroid/firmware -root /opt/idroid/root -ldar -nopauth
```

Do **not** run `fwprep cache` after `fwprep install`: it moves the pointers in the shared cache a second time.

**3. The Metal service, on the second computer.**

```bash
IDROID_REPO=~/iDroid ./idroid-pi5/gpu/build-reims-and-gpuhost.sh
```

Copy `out/bin` and `out/lib` to `/opt/idroid/gpu/` on the Pi. Take `assets/gpu-mac/reims-graphics.bundle` out of an
[iDroid release](https://github.com/tiann/iDroid/releases) and put it into `/opt/idroid/root/System/Library/Extensions/`.

**4. Prepare macOS and start it, on the Pi.**

```bash
sudo ./idroid-pi5/configure-macos-root.sh /opt/idroid/root
sudo systemctl enable --now idroid-macos.service idroid-hdmi.service
```

The desktop is on HDMI, and in a browser at port 8081 of the Pi. Click the picture there to give it the mouse; `Esc` gives it back.
**The page has no password.** Everybody in the same network can open it.

## Settings

`/boot/firmware/idroid.txt`, read at each start:

| Line | Meaning |
| --- | --- |
| `SCREEN=2560x1440@220` | Size and pixel density. `1920x1080@160` and `1280x720@120` are faster |
| `GPU_MODE=v3d` | Desktop on the GPU. `hybrid`: only applications' 3D. `llvmpipe`: everything on the CPU |
| `WIFI=1` | macOS's Wi-Fi menu works the Pi's radio through NetworkManager. `0`: macOS sees the ready connection as Ethernet |
| `SOUND=auto` | USB if there is one, else Bluetooth, else HDMI. Or `usb`, `bluetooth`, `hdmi`, `off` |
| `HEVC=1` | HEVC films on the Pi's decoder. `0`: on the CPU |
| `PLAIN_CHECKS=1`, `WEBKIT_PLAIN=on` | Replace instructions the Pi lacks, see [TRAPS.md](idroid-pi5/v3d/TRAPS.md#instructions-the-cortex-a76-does-not-have) |

**When Wi-Fi is switched off in macOS, the Pi's Wi-Fi is off, and a remote connection (SSH) over it ends.**

## How the picture is made

```mermaid
flowchart LR
  WS["WindowServer"] --> P1["RavynV3DMetal"] --> G1["malum_gpud<br/>AIR to NIR to V3D code"] --> GPU(["VideoCore VII"])
  APP["Applications"] --> P2["reims-graphics"] --> G2["gpu-host<br/>metal2vulkan"] --> VK["v3dv, patched"] --> GPU
  GPU --> HP["hdmi-panel"] --> TV["HDMI"]
```

- The desktop has a short route of its own. `malum_gpud` (from [ProjectMalum](https://github.com/Cam396/ProjectMalum)) knows the shaders of
  QuartzCore, redraws only what changed, and hands the finished frame straight to the display hardware.
- Applications take iDroid's complete Metal through Vulkan.
- `hybrid` draws the desktop with Mesa's `llvmpipe`, about 20 to 28 frames a second at 2.8 GHz.

What went wrong on the way, and why it is built like this: [TRAPS.md](idroid-pi5/v3d/TRAPS.md).

**Figures of the 3D test** (by the original author; its shaders are built into the driver, so it shows what the hardware can do, not what
applications get): 3,276 lit and textured triangles in 1280x720 at 487.7 frames a second, in 1920x1080 at 219.1. Compute, 262,144 floats: 332 µs,
every result right.

## Applications on the GPU

Mesa's `v3dv` lacks features that `metal2vulkan` asks for: 64-bit integers, textures by index, storage images without a format.
`mesa-v3dv-metal.patch` adds them for V3D 7.1.

1. Check out Mesa at `fea34854`. Apply `mesa-v3dv-metal.patch` and `mesa-v3d-compiler-speed.patch` from `idroid-pi5/v3d/`, and run `build-v3dv.sh` there.
2. Put `gpu-host`, `reims-vgpu-compile`, `libreims_vgpu.so`, `libvulkan_broadcom.so` and an ICD file `v3dv.json` into `/opt/idroid/`.
3. Write `all` into `/opt/idroid/app-metal`. `cpu` in `/opt/idroid/app-vulkan` goes back to the CPU.

The GPU was reset four times on 23 and 24 December. A race in the driver was fixed since; it is not proven to be the cause.

## Video in hardware

The Pi 5 decodes HEVC, but no H.264, VP9 or AV1. `video-link` receives macOS's video from `ikernel`, decodes it on the Pi's decoder and
returns the pictures. Build it with `idroid-pi5/video/build.sh` before the installer, which then puts it in place. `vclient.py` stands in for
`ikernel` and compares pictures with a software decoder.

A 4K HEVC movie plays at full speed with about 40 % of one processor core; before, macOS needed two cores for it.
**The screen saver's picture is still black:** its movie is decoded and reaches the desktop, but is not drawn yet.

## Files

| Place | What it is |
| --- | --- |
| `idroid-pi5/install-on-pi5.sh`, `configure-macos-root.sh`, `start-macos.sh` | Install, prepare macOS, start it |
| `idroid-pi5/v3d/` | Desktop driver, Mesa patches, tests, [TRAPS.md](idroid-pi5/v3d/TRAPS.md) |
| `idroid-pi5/gpu/` | Build of `reims-vgpu` and `gpu-host` |
| `idroid-pi5/video/` | HEVC decoder |
| `idroid-pi5/hdmi-panel.c`, `mac-web-panel.py` | The desktop on HDMI and in a browser |
| `idroid-pi5/wifi-link.py`, `set-network.py`, `sound-link.py`, `sound/` | Wi-Fi menu, name servers, sound |
| `idroid-pi5/webkit-plain.py`, `mac-admin.py`, `learn-shaders.py` | Changes to WebKit's code, the first administrator, new shaders of QuartzCore |
| `idroid-pi5/idroid-helper`, `install-helper.sh` | For development: installs and restarts without a password, ends by itself after three days |
| `idroid-pi5/patches/`, `v3d/ikernel-v3d-*.patch` | Older patches against iDroid 0.6 and 0.9, now part of the branch `pi5-v3d` |
| `idroid-pi5/MEASUREMENTS.md` | What was measured, how, and what was not |
| `extras/hailo-8l/` | A local OpenAI-style service for the Hailo-8L |
| `video/` | Project files of the presentation film |
| `agent-log.md` | The original author's log |

## Credits and licence

Built on [tiann/iDroid](https://github.com/tiann/iDroid) (GPL-3.0-or-later), [steelbrain/reims-vgpu](https://github.com/steelbrain/reims-vgpu),
[steelbrain/metal2vulkan](https://github.com/steelbrain/metal2vulkan) and [Cam396/ProjectMalum](https://github.com/Cam396/ProjectMalum). The Pi 5
port was started by the author of the repository this one is forked from.

Licensed under **GPL-3.0-or-later**.
