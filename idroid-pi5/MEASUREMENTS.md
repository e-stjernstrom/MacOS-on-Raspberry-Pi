# Measurements

What stands behind the claims in the README. All of it is from one Raspberry Pi 5 with 4 GB, a 2560x1440 screen over HDMI,
macOS 27.2.1 and `GPU_MODE=v3d`, on 24 December 2026. The outputs are copied as the tools printed them. Most tests ran once or a
few times on one machine, so small differences mean nothing.

- [Only what changed is drawn](#only-what-changed-is-drawn)
- [Safari: memory of a web page](#safari-memory-of-a-web-page)
- [Web pages](#web-pages)
- [Where the drawing process spends its time](#where-the-drawing-process-spends-its-time)
- [What does not work, or was not measured](#what-does-not-work-or-was-not-measured)

## Only what changed is drawn

CoreAnimation made a new framebuffer for each frame, because the display did not say that it has no compressed surfaces. `ikernel`
now says so (iDroid fork, `4b9b02b`), and only the changed part is drawn.

A script moves the pointer the same way each time and counts the draws of each frame (median).

| Part of the test | Draws before | Draws after | After, repeated an hour later |
| --- | --- | --- | --- |
| Pointer over the desktop | 181 | 38 | 42 |
| Pointer over the Dock | 180 | 37 | 41 |

```text
before, 07:14 GMT
part         frames  gap50 gap90  idle build  busy   tex(n)    draw(n)   present wait  KB/frame
pointer         33   28.0 223.3   0.0  26.9   7.6   0.0(  0)   6.9( 181)   0.8   0.0       0
dock            24  127.7 537.8   0.0 127.4   7.9   0.0(  0)   7.6( 180)   0.2   0.0       0

after, 07:17 GMT
pointer         35   25.3 214.5   0.0  25.1   4.4   0.0(  0)   4.2(  38)   0.1   0.0       0
dock            25  121.5 546.6   0.0 121.3   6.2   0.0(  0)   6.1(  37)   0.2   0.0       0

after, repeated 08:16 GMT
pointer         52   37.4 164.7   0.0  33.2   4.5   0.0(  0)   4.0(  42)   0.7   0.0       0
dock            30  123.7 534.6   0.1 102.6   6.0   0.0(  0)   5.8(  41)  21.3   0.0       0
```

`draw(n)`: milliseconds and number of draws in a frame. `gap50` is the time between two frames; the script moves slowly, so it is
not a frame rate, and it did not become shorter in a reliable way. The menu and window parts are left out: other windows were in
front in the repeat, so they cannot be compared.

## Safari: memory of a web page

`ikernel` cleaned the instruction cache over a 512 MB region that JavaScriptCore maps a second time, and that touched every page of
it. Since iDroid fork `30170ad` it does not. Each line is one moment while Safari opens a page: `pid:/age/CPU:own of resident MB`.
Only the web page processes that load the page are shown, and not every line.

```text
before, 07:45 GMT                              after, 07:49 GMT
570127:/1/22.3:28of553                         582870:/2/7.3:31of128
570127:/3/12.0:31of506                         582870:/4/5.7:31of139
570127:/8/7.1:31of517                          582870:/6/4.6:31of223
570127:/10/6.7:36of606                         582870:/8/4.3:35of269
570590:/9/63.5:29of590                         582870:/15/2.5:35of266
ikernel: thread_suspend: thread 570590
  did not stop in a second
```

| | Before | After |
| --- | --- | --- |
| Most resident memory of a web page process | 606 MB | 269 MB |
| Reads from the card, 13 to 19 s after the page was asked for | 53 to 63 MB/s | 1 to 4 MB/s |

One run each, with a plain page of the example domains. A large page still reads much: Wikipedia read 33 to 77 MB/s for 16 s after the
change, then 2 to 4. The message about the thread did not come again in the runs after the change.

## Web pages

| example.com | Wikipedia, five tabs open |
| :---: | :---: |
| ![example.com in Safari](screenshots/macos27-safari-example.jpg) | ![Wikipedia in Safari](screenshots/macos27-safari-wikipedia.jpg) |

Both are pictures of the running Pi, only made smaller. apple.com opened as well.

## Where the drawing process spends its time

`touch /tmp/malum-prof`, wait, remove the file: `malum_gpud` then writes where its drawing thread was in each millisecond of processor
time. Weather was open.

```text
1166 samples
 53.8% library                 from util_resource_copy_region 63%, library 23%, rwa_texture_read 6%
 15.4% v3d_store_tiled_image   from v3d_resource_transfer_unmap 100%
  8.2% v3d_load_tiled_image    from v3d_resource_transfer_map 100%
  2.2% on_draw                 from on_draw 73%, dispatch 26%
```

So most of its processor time goes into copying pictures, not into preparing draws. **This is not repaired yet.**

## What does not work, or was not measured

- **Weather:** the cities show their weather. The large area on the right stays empty, and the app keeps one processor core busy.
- **Screen saver:** its movie is decoded in hardware, but the picture stays black.
- The corners of a window that becomes inactive are about 9 % too dark until the next larger redraw.
- Not measured: scrolling and video in Safari, WebGL, long use, a Pi with 8 GB, other screens.
