# Traps of the desktop on the Pi's own GPU (`GPU_MODE=v3d`)

Found on a Raspberry Pi 5 with 4 GB, macOS 27.2.1 (`26B131`), a 2560×1440 screen, 22–24 December 2026.
Each entry says what you see, why it happens and what helps. "Checked" says how far the fix was tested.

## Picture

| What you see | Why | What helps | Checked |
| --- | --- | --- | --- |
| Black corners, title bars and whole windows after a few Finder windows | `malum_gpud` kept at most 1,024 textures (`texture table full` in its log). Two or three Finder windows need more | A table of 16,384 and a direct lookup by ID | Same recording replayed: 965 errors before, 0 after; on the Pi: 0 with five windows more |
| For a frame or two a window fills the screen, often as stripes | The Metal plug-in took every IOSurface of 640×400 or more for the screen, so a window's snapshot was shown | Only a surface of the screen's own size counts (`ravyn_is_screen`) | Built and installed; not seen again so far |
| The desktop gets slower the longer it runs, memory fills, then it swaps | A command buffer of the plug-in had room for 8 completion handlers and dropped the rest without a word. CoreAnimation gives its textures back in those handlers: 50–100 textures were made a frame, about 8–14 released. 3,032 textures, 761 MB after five windows | A list that grows (`ravyn_room`) | See the log entry of 24 December |
| The clock jumps between two minutes, old frames come back | Only the changed rectangle of one buffer was copied, while several buffers take turns | Keep the changed area for every buffer | Replay and on the Pi |
| Redraws are missing until the mouse moves | macOS waits for the display driver to report each frame as shown (IOMobileFramebuffer methods 72, 73, 74, message 53). `ikernel` never answered | Answer them in `kernel/iokit.cpp` | Nothing is left owed when the screen is still |
| Red and blue swapped on HDMI when the frame goes straight from the GPU | The dmabuf is `XB24` (`0x34324258`), not `XR24` | Give that fourcc to EGL | Screenshot |
| HDMI stays black though SDL reports success | SDL picks desktop `opengl` on KMS | `SDL_RENDER_DRIVER=opengles2` | On the Pi |
| Single draws are missing now and then, different ones each frame | A shader declares an argument larger (128 KB) than what is bound. When the argument lay near the end of its 4 MB buffer the draw was refused (`buffer 7 is 16896 bytes after the offset … declares it as 131072`) | 256 KB of room behind every buffer (`POOL_TAIL`) | Seen on the Pi before; the recording has no such draw. No refusal since |
| Draws into alpha-only textures are lost | V3D cannot render to A8 | Keep them as RGBA8 | On the Pi |

## Programs that wait for ever

`configure-macos-root.sh` made twelve programs unrunnable with `chmod 000`, but their jobs stayed in launchd's list.
launchd then promises to start them and never can, so the caller waits for ever. Finder's icon thread waited for
`com.apple.quicklook.ThumbnailsAgent`: no icons and an endless spinner, with nothing in the logs of Finder itself.

- **Never switch a service off with `chmod 000`.** Take its job out, so that asking fails at once.
- The job is in **two** places: `System/Library/xpc/launchd.plist` and the folders `System/Library/LaunchAgents` and
  `LaunchDaemons`. Removing it from one is not enough.
- What launchd thinks is in `/opt/idroid/root/private/var/log/com.apple.xpc.launchd/launchd.log`. Search it for
  `Missing executable` first when a program hangs.
- After the change the menus, the Dock's plate and all icons come by themselves, about 75 s after a restart.
- Finder's "Recents" needs the search index, which is off, and never ends loading. New windows open the home folder now.
- A job in the user's session only starts by `RunAtLoad` or `KeepAlive` about a minute after login: until then launchd
  starts nothing but what is asked for.

## Speed

- `resource_copy_region` of Mesa's V3D driver copies **with the CPU**. A 2560×1440 copy took 30–130 ms. `blit` runs on the GPU.
- Reading the picture back costs about 15–30 ms a frame. Hand the dmabuf to the HDMI viewer and read only for the web page.
- **`pipe_framebuffer_state.samples = 1` means 4x multisampling to V3D** (`v3d_get_job_for_fbo`: `samples >= 1`). The shader
  library set it for every pass. With 0: GPU time per frame of a recording 47.2 → 30.5 ms.
- **Every draw was a GPU job of its own**, and each loaded and stored the 2560×1440 target. Mesa's V3D driver treats a buffer
  bound as SSBO as written, and flushes every job that uses it; all arguments of a frame lie in the same few buffers. Only
  shaders whose NIR has `writes_memory` need that (`mesa-v3d-read-only-ssbo.patch`). 41 → 13 jobs a frame, 30.5 → 9.4 ms.
  Eight frames compared pixel by pixel with the old build: no difference.
- On the Pi, dragging a window went from about 4 to about 13 frames a second. What is left is mostly WindowServer's own
  processor time, not the GPU.
- Meson's `debugoptimized` keeps Mesa's assertions and its shader checker on. In a sample of drawing time over a third was
  `nir_validate_shader`. Build with `-Db_ndebug=true`.
- CoreAnimation's one big shader (25,417 instructions) is specialised for each use on first sight, 70–150 ms and more each.
  That is most of the stutter when something appears for the first time.
- Every start builds about 93 pipelines, around 40 s on three threads.

## Memory (4 GB)

- About 200 macOS processes take some 30 MB each, whether they do anything or not. Every service that is not needed counts.
- `SetStoreUpdateService.xpc` (Siri's word index) runs once **per program**: 13 copies, about 400 MB. It has to stay, see below.
- macOS's pages compress about 5:1. With 2 GB of zram, 1 GB went to the swap file on the SD card and everything waited for it.
  With 4 GB more zram the card's swap stays empty.
- `ikernel` keeps shared memory in files in `/opt/idroid/.ikernel-shm`. On the SD card they are written out all the time:
  mount a tmpfs there before it starts.
- **Grey desktop picture:** below 12 % available memory `ikernel` ends all extensions, and the picture is drawn by one
  (`jetsam: … WallpaperImageExtension … shed` in `ikernel.log`).
- Do not drop `com.apple.BTServer.cloudpairing`: `audiomxd` asks for it without a pause and takes 80 % of a core.

## Chess

- Opens, draws its 3D board (on the CPU, through its OpenGL path, as far as we can tell) and plays (checked: e2–e4, answered e7–e5).
- "Cannot Connect" over the board is Game Center's sign-in page. Without the job `com.apple.gamed` it does not appear.

## Working on it

- **Never start a second `ikernel` on the same root while macOS runs.** It empties the shared files of the first.
- Do not send many touch events (`IDTC`) over the panel link: WindowServer stops. Send mouse reports (`IDPT`).
- Killing `malum_gpud` alone restarts WindowServer and ends the login session. Restart the whole service.
- Record what macOS sends (`MALUM_RECORD=FILE`) and replay it: it shows a broken frame again and again without macOS.
  Copy the recording away before you stop recording.
- `configd` needs `/dev/bpfN`, else there is no DNS. The left menus need the feature flag `MenuBar/MenuBarQFA`.
- macOS shows Pacific time until it is told otherwise. That is not an error of the clock.

## Found on 2026-12-24

- **GPU memory never came back.** The guest's mapping of a buffer outlived `FREE_BO`, so every closed window kept its memory.
  V3D buffers are pinned (they count as `Unevictable`) and can be neither compressed nor swapped: 2.4 GB of 4 GB after an hour.
  `v3d_bridge.cpp` remembers where a buffer is mapped and releases that too.
- **A cool CPU with a high load means waiting.** The GPU daemon had 199 of 210 MB swapped out, and Linux counts programs that wait for
  the disk as load. The daemon now uses `mlockall(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT)`.
- **CPU and GPU took turns.** The daemon waited for the GPU inside `present`. A thread waits now, and the next frame is prepared meanwhile.
  Textures and upload memory of the frame under way must stay until it is done. `MALUM_SYNC=1` brings the old order back for comparisons.
- **`--gpu-only` hid the GPU from WindowServer** ("No suitable Metal devices present after 30 seconds"): programs that are not named must
  still see the V3D device (`iokit.cpp`).
- **`#!` files did not run**, which broke Homebrew: the kernel has to read the interpreter line in `posix_spawn` and `execve`.
- **No menu bar until someone clicks.** After login no program is the active one. A launch agent runs `open -b com.apple.finder` once.
  `lsappinfo setfront` is refused (-54).
- **Do not remove `SetStoreUpdateService.xpc`** to save memory: MenuBarAgent and loginwindow each keep a thread waiting for its answer.
- **60 seconds of "ondemand mode" after login:** loginwindow waits for WindowServer's `kCGSServerPersistentCheckinComplete` with a fixed
  timer of 60 s; it never comes here. (`com.apple.desktop.ready` does come, after 13 s.) `start-macos.sh` changes the constant to 8 s.
- **A wrong line in the shader list leaves out draws for good.** `learn-shaders.py` had missed one "spec" line and stored a made function
  (`TcimXhf_Icir`) as if the library had it. malum_gpud then refuses each draw with it, in every frame and after every restart. Look for
  `refusal:` in `malum_gpud.log`. The learner now checks names against the library (`--lib`) and drops wrong lines at the start.
- **System programs tell what they do** with `OS_ACTIVITY_DT_MODE=YES` and a `StandardErrorPath` in their job. Write the labels into
  `/tmp/macos-diag` on the Pi before a start; the logs are `/private/tmp/diag-LABEL.log`.
- **Empty folder icons:** `iconservicesagent` puts them together with Metal (and lets go of the GPU after 3 s, so a look at its libraries
  shows nothing). The V3D plug-in serves WindowServer alone. It gets the software renderer now: `SOFT_METAL` in `start-macos.sh`.
- `ikernel` made the `RgfxAccelerator` node before the program's name was known, so `--gpu-only` never chose the other plug-in.
- macOS keeps the icons it made, empty ones too (`/Library/Caches/com.apple.iconservices.store`). Clear them when the way changes.
- **Half-drawn frames (flicker, windows without contents, the Dock or menu bar gone for a moment):** CoreAnimation gives a frame in
  several command buffers. The plug-in showed the screen texture at every commit. Now a commit only notes it, and the display's
  `SwapEnd`, which ikernel reports through method 32 of the V3D client, shows it.
- A replay must ask for the pixels (`want` in the shared page) and clear the shared picture first, or it saves the picture of the run before.
- **Specks at rounded corners and in shadows:** QuartzCore draws a map of distances to the corner and tests each result for NaN by its
  bits (`(x & 0x7c00) == 0x7c00` on a half). The translator widens halves to floats, so the test read the middle of a float's
  mantissa, and about one pixel in 32 became distance 0. `w16_views` now writes such changes of view out through `pack_half` before
  `widen_16bit`. It must leave `mov`, `vec` and `bcsel` alone: NIR types their operands uint, but they only carry the value.
  Checked: replay (137 to 29 marks at the Dock's corner, the rest are icon edges) and on the Pi, no draw refused.

## Speed on a tile GPU (24 December, second part)

Scope: any V3D 7.1 board with Mesa's Gallium driver, unless a line says otherwise.

- **Do not guess which pass is slow; time each job.** `MALUM_JOBTIME=1` prints the time of every job in a replay. Sixty small passes a
  frame looked like the problem and cost 0.02 ms each. Five passes over most of the screen took the time.
- **CoreAnimation gives no scissor rectangles.** A small change then loads and stores every tile of a 2560x1440 target. `malum_gpud`
  computes the box of each draw from its matrix and corner points, and hands Mesa the touched 64-pixel squares (`v3d_next_cover`,
  `mesa-v3d-partial-tiles.patch`). GPU time of a recorded stream: 7.8 s to 3.6 s, pictures identical.
- **Copies of the whole screen**: a TFU copy of 2560x1440 is about 6 ms, and there were two in a frame. Each screen-size texture now has a
  64x64 bitmap of the squares that changed; only those are copied. The two canvases CoreAnimation draws in turn change places.
  `MALUM_CHECK=1` compares every copy with the source byte by byte. `MALUM_CHECK=2` breaks copies on purpose: it must report errors.
- **Mesa's fast blit joins a job that is still open.** If that job covers only a part of the target, tiles outside it are not written.
  `v3d_blit.c` in the patch extends the job first.
- **The viewer drew every frame a second time**, and again for each move of the pointer: 23 % of the GPU. With `gpu_mod` 0 the frames now
  lie in linear buffers made by the display driver (vc4), and `hdmi-panel` puts them on the primary plane and the pointer on the cursor plane, in
  one atomic commit per refresh. The frame cannot stay in V3D's own tiled layout (UIF): the Pi 5's display hardware does not read it.
  Four buffers are needed (shown, next, newest, being drawn). Turn off: `touch /opt/idroid/no-scanout`, or `HDMI_PANEL_GPU=1` for the viewer.
- **Red and blue changed places after that:** format 80 (BGRA8) has blue first in memory, so the buffer is `XRGB8888`, not `XBGR8888`.
  The tiled path has the opposite order because its last copy swaps them. Compare a screenshot with a known colour after each change of path.
- **Arguments of a draw were sent whole** (4 KB for each bound buffer, 17 KB a draw). The daemon now tells the plug-in once per pipeline
  how far each shader reads (`MG_NEEDS`).
- **`PACGA` traps on a Cortex-A76 (Armv8.0 to 8.2 boards).** macOS signs data with it in hot paths, and each one went through a signal handler. `start-macos.sh`
  replaces 733 places in the shared cache by a plain `EOR` (`PLAIN_CHECKS`). This weakens a check of macOS against memory
  corruption a little. `PLAIN_CHECKS=0` in `idroid.txt` turns it off.
- **An application's own shaders do not run through `malum_gpud`** (they do through `gpu-host`, see the next part). The plug-in drops the library an application passes and answers with built-in shaders, so
  the 3D showcase and the 50 passes above only prove the way to the hardware, not that any application can draw.

## Applications' own Metal, web pages, and coming back after a crash (24 December, third part)

- **A program that is not on the `app-metal` list has no Metal device at all.** Some do not check: Weather reads a null pointer in the VFX
  framework at its start. Use `all`.
- **Web pages stay white, WebContent ends with an illegal instruction.** Scope: Arm boards before Armv8.5. JavaScriptCore is built for newer
  Macs and writes `FRINT32Z` and `FJCVTZS` into the code it makes, whatever `hw.optional.arm.*` says. `ikernel` does both in software. A
  trap costs about 200 times the instruction, so `webkit-plain.py` changes the nine places that write `FRINT32Z`, and `ikernel` replaces an
  `FJCVTZS` by a branch to plain code at its first trap. `WEBKIT_PLAIN=off` in `idroid.txt` puts the original words back.
  Checked: the test scripts give the same results as Node.
- **A service that ended never comes back; `launchd.log` says "Abandoning service instance".** `launchd` ends services through `proc_info`
  calls 7 and 0x11 to 0x14, and `ikernel` answered "not supported". Fixed in the iDroid fork: 30 such lines in a short session before, 0 after.
- **The desktop stays black after a wallpaper extension crashed.** `WallpaperAgent` goes on asking the dead connection. `ikernel` ends it with
  the extension, `launchd` starts both: back after 3 s.
- **After a GPU reset nothing draws right.** Vulkan's device is lost for good. `gpu-host` now ends (`RVG_EXIT_WHEN_LOST=1`) and is started again;
  background programs that drew with it end too, `loginwindow`, applications and the wallpaper stay. Tested by ending `gpu-host`, not with a
  real reset.
- **Programs ended while the compressed memory was almost empty.** `ikernel` looked at the available memory only. It now sends macOS's own
  memory pressure notices first.
- **Never give imported memory to a CPU job of the V3D kernel driver** (indirect dispatch, timestamp copy): it reads a null pointer. The
  driver patch copies through a buffer of its own.
- **16 lanes ask for 16 textures, 15 get the first one's.** The TMU takes a parameter from a register in lane 0 only. The patch moves the
  address there (`BALLOT`, `SHUFFLE`). `v3d/vktest/t.c` checks it.

## Signed branches, crypto and the first minute without a network (24 December, fourth part)

Scope: Arm boards without pointer authentication (FEAT_PAuth), such as every Cortex-A76. All figures are from a Pi 5.

- **Each call in JavaScript's compiled code trapped** (`BLRAB`, `RETAB`, `BRAB`, about 1.3 microseconds each). `ikernel` now writes the plain
  form over the word at its first trap. Two million times `%`: 2669 ms to 60 ms; array index from a double: 8553 to 379; `Math.round`: 1404 to
  38. Same results.
- **So did each call inside `libcorecrypto`.** iDroid leaves that library alone because `cc_fips_test` hashes it at each start. It still does:
  the file and the test's own memory stay as they are, and only programs that use it much get plain words, in their own memory. Twenty P-256
  signatures made and checked: 2485 ms to 36 ms; 20000 HMAC-SHA256: 713 to 19.
- **Measure speed on the board itself.** Another Arm computer may have these instructions in hardware without listing them in `/proc/cpuinfo`.
  Look for `trapped, the 100000th of its kind` in `ikernel.log`. Two such lines at the start come from the self-test.
- **No name lookups for the first minute.** `configd` asks for the router's hardware address through `/dev/bpf` before it publishes the network,
  and `ikernel`'s stand-in never answered. It now answers from Linux's table: network after 8 s, 69 s before.
- **`killall` failed** (`could not get size from sysctl(KERN_PROC)`): `ikernel` had no process list. It has now. `top` does not work yet.
