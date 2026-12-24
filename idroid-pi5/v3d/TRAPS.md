# Traps of macOS on the Raspberry Pi 5

Faults met on a Pi 5 with 4 GB, macOS 27.2.1 (`26B131`) and a 2560x1440 screen, with `GPU_MODE=v3d`. Each entry says what you
see, why, and what helps. Unless a line says otherwise, the fix is in this repository or in the branch `pi5-v3d` of the iDroid fork.

- [The desktop picture](#the-desktop-picture)
- [HDMI](#hdmi)
- [Speed of the desktop](#speed-of-the-desktop)
- [Applications' own Metal](#applications-own-metal)
- [Large shaders of effects](#large-shaders-of-effects)
- [Video](#video)
- [Instructions the Cortex-A76 does not have](#instructions-the-cortex-a76-does-not-have)
- [Programs that hang or do not come back](#programs-that-hang-or-do-not-come-back)
- [Start and login](#start-and-login)
- [Memory](#memory)
- [Network, sound, accounts](#network-sound-accounts)
- [Working on it](#working-on-it)

## The desktop picture

The desktop goes WindowServer, `RavynV3DMetal.bundle`, two named pipes, `malum_gpud`, V3D 7.1.

| What you see | Why | What helps |
| --- | --- | --- |
| Black corners, title bars and whole windows after a few Finder windows | `malum_gpud` kept 1,024 textures at most (`texture table full`) | A table of 16,384 with a direct lookup |
| A window fills the screen for a frame or two, often as stripes | The plug-in took every surface of 640x400 or more for the screen | Only the screen's own size counts (`ravyn_is_screen`) |
| Slower and slower, memory fills, then it swaps | A command buffer kept 8 completion handlers and dropped the rest. CoreAnimation gives its textures back in them | A list that grows (`ravyn_room`) |
| Memory of closed windows never comes back | The guest's mapping of a buffer outlived `FREE_BO`. V3D buffers are pinned and cannot be swapped | `v3d_bridge.cpp` releases the mapping too |
| The clock jumps between two minutes, old frames come back | Several buffers take turns, and only the changed part of one was copied | Keep the changed area for each buffer |
| Flicker, windows without contents, the Dock gone for a moment | CoreAnimation gives a frame in several command buffers, and each was shown | Show the frame at the display's `SwapEnd` (method 32 of the V3D client) |
| The whole screen is black for one frame, now and then | CoreAnimation also draws groups of windows into surfaces as large as the screen, and the plug-in showed them | Only surfaces the display has swapped to are shown (`gScanSids`). To look for flicker: `touch /tmp/malum-flicker`, use the desktop, remove it, `flicker.py /tmp/flicker.bin` |
| A window stays white (Terminal, one time in three) | The compositor read the window's picture before the GPU had drawn it, kept the empty one and never read it again | All programs share one copy of a surface now, and a CPU lock waits for the GPU's unfinished writes (`surface_copy` in iDroid's `gpu-host.cpp`) |
| Nothing is redrawn until the mouse moves | WindowServer waits until each frame is reported as shown, also a queued one that a newer one replaces | `kernel/iokit.cpp` reports both kinds |
| Streaks or black instead of a desktop | The plug-in lost `malum_gpud`: `F_SETNOSIGPIPE` on a named pipe answered EINVAL | `kernel/bsd.cpp` accepts it |
| Single draws are missing, others each frame | A shader declares a larger argument than is bound, near the end of a buffer | 256 KB of room behind each buffer (`POOL_TAIL`) |
| Draws into alpha-only textures are lost | V3D cannot render to A8 | Keep them as RGBA8 |
| Specks at rounded corners and in shadows | QuartzCore tests halves for NaN by their bits. The translator widens halves to floats, and the test read the wrong bits | `w16_views` writes such changes out through `pack_half`. It leaves `mov`, `vec` and `bcsel` alone |
| A draw is missing for good, also after a restart | A wrong line in the list of learnt shaders | `learn-shaders.py --lib` checks names. Look for `refusal:` in `malum_gpud.log` |
| The Dock has no grey background and no dots | It was started while the login was still busy. The cause is not known | `start-macos.sh` starts the Dock once more when the processor is calm. `DOCK_AGAIN=0` leaves it |

## HDMI

- **Black though SDL reports success.** SDL picks desktop OpenGL on KMS. Use `SDL_RENDER_DRIVER=opengles2`.
- **Red and blue changed places.** When the display hardware reads the picture itself, its format is `XRGB8888`. Through EGL, V3D's
  own tiled picture is `XB24` (`0x34324258`), because its last copy swaps them.
- **Black after a restart of macOS, error -22.** The first frame for the display hardware has another pixel format than SDL's picture.
  `hdmi-panel` puts SDL's picture back when macOS ends and ends itself if that fails; systemd starts it again.
- The Pi 5's display hardware does not read V3D's tiled layout (UIF). The frame must lie in rows.
- Turn the direct way off: `touch /opt/idroid/no-scanout`, or `HDMI_PANEL_GPU=1` for the viewer.

## Speed of the desktop

**First find who waits.** A cool processor with a high load means waiting. Then time each GPU job (`MALUM_JOBTIME=1`): sixty small passes
looked like the problem and cost 0.02 ms each.

GPU time per frame of one recording, pictures compared pixel by pixel:

| Step | Before | After |
| --- | --- | --- |
| `samples = 1` means 4x multisampling to V3D. Use 0 | 47.2 ms | 30.5 ms |
| Every buffer bound as SSBO counts as written, so each draw was a job of its own. Only shaders with `writes_memory` need that (`mesa-v3d-read-only-ssbo.patch`). 41 jobs became 13 | 30.5 ms | 9.4 ms |
| CoreAnimation gives no scissor, so all tiles were loaded and stored. The daemon works out the touched 64-pixel squares (`mesa-v3d-partial-tiles.patch`). Whole recording | 7.8 s | 3.6 s |

- **Each small change drew the whole screen.** The display did not say that it has no compressed framebuffer, so CoreAnimation expected one,
  got a linear one, and made a new framebuffer for every frame. ikernel now answers `IOMFBCompressionSupport = 0` (branch `pi5-v3d` of the
  iDroid fork). Draws in a frame: typing a letter 240 before, 65 after; moving the pointer 112 before, 30 after. Check it with
  `/tmp/malum-draws`.
- `resource_copy_region` copies **with the CPU**, 30 to 130 ms for 2560x1440. `blit` runs on the GPU.
- A copy of the whole screen by the TFU takes 6 ms. Only changed squares are copied. `MALUM_CHECK=1` compares every copy; `MALUM_CHECK=2` breaks
  copies on purpose and must report errors.
- Mesa's fast blit joins a job that is still open. If that job covers a part of the target only, the rest is not written. The patch extends it.
- The viewer drew each frame a second time, 23 % of the GPU. Frames now lie in linear buffers of the display driver, one atomic commit per
  refresh, with the pointer on its own plane. Four buffers are needed: shown, next, newest, being drawn.
- The daemon waited for the GPU inside `present`. A thread waits now while the next frame is prepared. `MALUM_SYNC=1` brings the old order back.
- Arguments were sent whole, 17 KB a draw. The daemon tells the plug-in once per pipeline how far each shader reads (`MG_NEEDS`).
- The daemon was swapped out. It uses `mlockall(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT)`.
- Mesa's `debugoptimized` keeps its checks, a third of the drawing time. Build with `-Db_ndebug=true`.
- **The start.** The daemon makes 244 pipelines, 45 s on three processors. 98 % was the translation from AIR to NIR, and each shader was
  translated twice, the second time only to list its textures. The result is kept on disk now, in `$MESA_SHADER_CACHE_DIR/air-<hash of the
  program>`. A replay with 122 pipelines: 13.8 s with an empty store, 2.5 s with a filled one, same pictures. `RWA_NO_KEEP=1` switches it off.
- CoreAnimation's one large shader (25,417 instructions) is specialised at each new use, 40 to 150 ms.

## Applications' own Metal

An application goes through `reims-graphics.bundle`, `gpu-host`, `metal2vulkan` and the patched `v3dv`. `malum_gpud` knows only QuartzCore's shaders.

- **A program that is not on the `app-metal` list has no Metal device.** Some do not check, and Weather reads a null pointer. Use `all`.
- **16 lanes ask for 16 textures, 15 get the first one's.** The TMU takes an address from a register in lane 0 only. The patch moves it
  there (`BALLOT`, `SHUFFLE`). `vktest/t.c` checks it.
- **Never give imported memory to a CPU job of the V3D kernel driver** (indirect dispatch, copy of time stamps). It reads a null pointer.
- **After a GPU reset nothing draws right.** Vulkan's device is lost for good. `gpu-host` ends (`RVG_EXIT_WHEN_LOST=1`) and is started again.
  Background programs that drew with it end too. `loginwindow`, applications and the wallpaper stay. Tested by ending `gpu-host` only.
- **Empty folder icons.** `iconservicesagent` draws them with Metal. macOS keeps empty ones too
  (`/Library/Caches/com.apple.iconservices.store`): clear them when the way changes.
- `Depth32Float_Stencil8` needs `D24_UNORM_S8_UINT`: the chip has no 32-bit depth with stencil.

## Large shaders of effects

- **Weather stopped the machine for minutes.** One particle shader of 52,000 instructions was compiled on two processors with 1.1 GB, while the
  GPU was idle. `mesa-v3d-compiler-speed.patch`: identical compiles wait for the first one, copy propagation is no longer quadratic, and
  variables are numbered again before the registers are given out.
- A draw is left out while its pipeline compiles for more than 2.5 seconds, with a line in the log. A refused pipeline is not tried again.
- `gpu-host` needs `HOME` or `MESA_SHADER_CACHE_DIR`. Without them Mesa switches its disk cache off without a message.

## Video

- The Pi 5 decodes only HEVC in hardware. `video-link` does it for `ikernel --hevc-decoder`, with the option `HEVC=0` to leave it to the CPU.
- The decoder's pictures lie in columns of 128 bytes, brightness and colour in two pieces of memory. The height of a column stands in the
  plane's `pitch`. In 10 bits a column holds 96 samples, three in each 32-bit word.

## Instructions the Cortex-A76 does not have

Scope: Arm boards before Armv8.5 and without pointer authentication. macOS's programs are built for newer Macs and do not look at
`hw.optional.arm.*`. `ikernel` does each missing instruction in software, about 200 times slower.

| What you see | Instruction | What helps |
| --- | --- | --- |
| Web pages stay white, WebContent ends | `FRINT32Z`, `FJCVTZS` in code that JavaScriptCore writes | `webkit-plain.py` changes nine words, `ikernel` branches to plain code. `WEBKIT_PLAIN=off` puts the old words back |
| JavaScript is slow | `BLRAB`, `RETAB`, `BRAB` at each call | `ikernel` writes the plain form at the first trap. Two million times `%`: 2669 to 60 ms |
| TLS and signatures are slow | The same in `libcorecrypto`, left alone because `cc_fips_test` hashes it | Plain words only in the memory of programs that use it much. 20 P-256 signatures and checks: 2485 to 36 ms |
| Everything is a little slow | `PACGA` in hot paths | 733 places in the shared cache become a plain `EOR`. This weakens a check against memory corruption a little. `PLAIN_CHECKS=0` turns it off |

Look for `trapped, the 100000th of its kind` in `ikernel.log`. Two such lines at the start come from the self-test. Measure on the board
itself: another Arm computer may have these instructions without listing them in `/proc/cpuinfo`.

## Programs that hang or do not come back

- **Finder shows no icons and a wheel that never stops.** Twelve programs were closed with `chmod 000`, but launchd still promised to start
  them. Take the job out instead, in **both** places: `System/Library/xpc/launchd.plist` and the folders `LaunchAgents` and `LaunchDaemons`.
  Search `launchd.log` for `Missing executable`.
- **A service never comes back: "Abandoning service instance".** `proc_info` calls 7 and 0x11 to 0x14 were missing in `ikernel`.
- **The desktop stays black after a wallpaper extension crashed.** `WallpaperAgent` keeps asking the closed connection. Both are restarted.
- Leave `SetStoreUpdateService.xpc` and `com.apple.BTServer.cloudpairing` on. Others wait for them, or ask without a pause.
- `launchd` ends idle services with signal 9. That is normal.
- A signal from Linux does not reach a macOS program. Use macOS's own `killall`.
- Finder's "Recents" needs the search index, which is off. New windows open the home folder.
- "Cannot Connect" over the chess board is Game Center. It is gone without the job `com.apple.gamed`.

## Start and login

- **launchd restarts for ever.** The table of devices that `fwprep` makes must fit the kernel. `start-macos.sh` makes the right one and gives up after a few tries.
- **60 seconds of nothing after the login.** loginwindow waits for a message that never comes. `start-macos.sh` changes its timer to 8 s.
- **No menu bar until someone clicks.** No program is the active one. A launch agent opens Finder once.
- `#!` files did not run, which broke Homebrew. The kernel reads the interpreter line now.
- The left menus need the feature flag `MenuBar/MenuBarQFA`.
- Settings look new after an update of the kernel: newer ones give each machine its own identity. `start-macos.sh` keeps the old one.
- macOS shows Pacific time until it is told otherwise.

## Memory

- About 200 processes take some 30 MB each. Siri's word index alone runs once per program, about 400 MB.
- macOS's pages compress about 5:1. With 6 GB of compressed swap the card stays out of it.
- `ikernel` keeps shared memory in files in `/opt/idroid/.ikernel-shm`. Mount a tmpfs there.
- **Safari stayed on "loading" and pages reloaded.** `ikernel` cleaned the instruction cache over the whole second view of JavaScriptCore's 512 MB code region, and that touches every page: up to 606 MB resident in a web page process, now at most 269 MB ([MEASUREMENTS.md](../MEASUREMENTS.md)). Fixed in the iDroid fork (`30170ad`). Cache maintenance over a range touches the whole range.
- **The desktop picture turns grey** below 12 % of free memory: the program that draws it is ended. macOS's own memory notices are sent first.

## Network, sound, accounts

- **No names for the first minute.** `configd` asks for the router's hardware address through `/dev/bpf` and got no answer. 69 s before, 8 s after.
- **A USB speaker plays nothing, `usb_set_interface failed (-32)`.** It started in a bad state. `sound-link.py` resets that device (not confirmed yet).
- `sudo` needs the setuid bits, which are lost when the system image is unpacked. `mac-admin.py` makes the first account an administrator once.

## Working on it

- **Never restart macOS while its screen saver runs.** It comes back locked and asks for the password.
- **Every letter is a menu command.** A Command key was held when the web panel's page lost the keyboard. The panel lets go of it now. `ikernel`
  counts held keys for each connection, so another program cannot let go of it.
- **Never start a second `ikernel` on a root that is in use.** It empties the shared files of the first.
- Send mouse reports (`IDPT`), not many touch events (`IDTC`): WindowServer stops.
- Killing `malum_gpud` alone ends the login session. Restart the whole service.
- Record what macOS sends (`MALUM_RECORD=FILE`) and replay it. Copy the recording away before you stop. A replay must ask for the pixels
  (`want` in the shared page) and clear the shared picture first, or it saves the picture of the run before.
- A system program writes a log when its label is in `/tmp/macos-diag` before a start: `/private/tmp/diag-LABEL.log`.
- `top`, `log show` and `timeout` of macOS do not work here.
