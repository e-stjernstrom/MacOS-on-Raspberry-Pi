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
