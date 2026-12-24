#!/usr/bin/env bash
# End-to-end Raspberry Pi 5 (DietPi / Debian 13 arm64, 16 KB pages) installer
# for macOS 27.2.1 (26B131, MacBookAir10,1) via tiann/iDroid HLE.
#
# Run directly on the Raspberry Pi 5 as root:
#   sudo ./install-on-pi5.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
IDROID_SRC="/opt/idroid-src"
IDROID_ROOT="/opt/idroid/root"
IDROID_BUILD="/opt/idroid-build"

if [ "$(id -u)" -ne 0 ]; then
  echo "Please run as root (sudo $0)" >&2
  exit 1
fi

echo "=== [1/6] Checking Pi 5 environment ==="
PAGESIZE="$(getconf PAGESIZE)"
echo "Arch: $(uname -m) | Kernel: $(uname -r) | Page size: ${PAGESIZE} bytes"
if [ "$PAGESIZE" != "16384" ]; then
  echo "WARNING: Apple Silicon macOS binaries require 16 KB host pages (kernel_2712.img on Pi 5)." >&2
fi

echo "=== [2/6] Installing build & runtime dependencies ==="
apt-get update
apt-get install -y --no-install-recommends \
  git curl ca-certificates build-essential cmake ninja-build \
  zlib1g-dev python3 python3-pil libsdl2-dev libdrm-dev libegl-dev libgles-dev \
  mesa-vulkan-drivers vulkan-tools zram-tools

echo "=== [3/6] Installing Go 1.26 (for fwprep) ==="
if ! command -v go >/dev/null 2>&1; then
  curl -fsSL "https://go.dev/dl/go1.26.0.linux-arm64.tar.gz" -o /tmp/go.tar.gz
  rm -rf /usr/local/go && tar -C /usr/local -xzf /tmp/go.tar.gz
  rm -f /tmp/go.tar.gz
fi
export PATH="/usr/local/go/bin:$PATH"

echo "=== [4/6] Getting ikernel with the Raspberry Pi 5 changes, and building ikernel + fwprep ==="
# The branch pi5-v3d is tiann/iDroid with the Pi 5 work merged in; both programs must come from the same source.
# It is looked for beside the repository this script came from (same owner, name iDroid), then in the fork it was made in.
# IDROID_REPO and IDROID_BRANCH name another place.
IDROID_BRANCH="${IDROID_BRANCH:-pi5-v3d}"
if [ -z "${IDROID_REPO:-}" ]; then
  HERE_FROM="$(git -c safe.directory='*' -C "$SCRIPT_DIR" remote get-url origin 2>/dev/null || true)"
  IDROID_REPO="https://github.com/e-stjernstrom/iDroid.git"
  if GIT_TERMINAL_PROMPT=0 git ls-remote --exit-code --heads "${HERE_FROM%/*}/iDroid.git" "$IDROID_BRANCH" >/dev/null 2>&1; then
    IDROID_REPO="${HERE_FROM%/*}/iDroid.git"
  fi
fi
[ -d "$IDROID_SRC/.git" ] || git clone --depth 1 --branch "$IDROID_BRANCH" "$IDROID_REPO" "$IDROID_SRC"

cmake -S "$IDROID_SRC" -B "$IDROID_BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C "$IDROID_BUILD" ikernel
install -m 755 "$IDROID_BUILD/ikernel" /usr/local/bin/ikernel
rm -rf "$IDROID_BUILD"

cd "$IDROID_SRC/tools/fwprep"
go build -o /usr/local/bin/fwprep .
chmod 755 /usr/local/bin/fwprep
install -d /opt/idroid && install -m 755 /usr/local/bin/fwprep /opt/idroid/fwprep  # start-macos.sh asks this one for the table of devices

echo "=== [5/6] Building 71 KB direct HDMI KMS/DRM viewer + installing web panel & services ==="
mkdir -p /opt/idroid /opt/idroid/gpu/bin /opt/idroid/gpu/lib
install -m 755 "$SCRIPT_DIR/mac-web-panel.py" /opt/idroid/mac-web-panel.py
install -m 755 "$SCRIPT_DIR/start-macos.sh" /opt/idroid/start-macos.sh
install -m 755 "$SCRIPT_DIR/gpu/patch-guest-bundle.py" /opt/idroid/patch-guest-bundle.py
for f in webkit-plain.py learn-shaders.py set-network.py sound-link.py wifi-link.py mac-admin.py power-end.sh; do
  install -m 755 "$SCRIPT_DIR/$f" "/opt/idroid/$f"
done
install -m 644 "$SCRIPT_DIR/hdmi-panel.c" /opt/idroid/hdmi-panel.c
gcc -O2 -Wall -I"$SCRIPT_DIR/v3d" -I/usr/include/libdrm /opt/idroid/hdmi-panel.c -o /opt/idroid/hdmi-panel $(sdl2-config --cflags --libs) -ldrm -lEGL -lGLESv2 -lpthread -lm

# The video decoder is built apart (video/build.sh); without it macOS decodes on the CPU
[ -f "$SCRIPT_DIR/video/out/video-link" ] && install -m 755 "$SCRIPT_DIR/video/out/video-link" /opt/idroid/video-link

install -m 644 "$SCRIPT_DIR/systemd/idroid-macos.service" /etc/systemd/system/idroid-macos.service
install -m 644 "$SCRIPT_DIR/systemd/idroid-hdmi.service" /etc/systemd/system/idroid-hdmi.service
systemctl daemon-reload

echo "=== [6/6] Next Steps ==="
cat << 'EOF'
Core binaries (/usr/local/bin/ikernel, /usr/local/bin/fwprep, /opt/idroid/hdmi-panel) are installed!

Remaining steps (see README.md for full details):
  1. Prepare the macOS 27.2.1 (MacBookAir10,1) rootfs (on Pi 5 or an x86_64/WSL2 build host):
       python3 /opt/idroid-src/docker/fetch-firmware.py --device MacBookAir10,1 --out /opt/idroid/firmware
       fwprep install -device MacBookAir10,1 -firmware /opt/idroid/firmware -root /opt/idroid/root -ldar -nopauth
     (NOTE: Do NOT run 'fwprep cache' a second time after 'fwprep install' — rebases are not idempotent.)

  2. Build & deploy the Linux arm64 Metal-over-Vulkan host (reims-vgpu + gpu-host):
       Run idroid-pi5/gpu/build-reims-and-gpuhost.sh on an x86_64 Linux/WSL2 host,
       copy out/{bin,lib} to /opt/idroid/gpu/, and extract assets/gpu-mac/reims-graphics.bundle
       from the iDroid v0.6 APK into /opt/idroid/root/System/Library/Extensions/.

  3. Apply Pi 5 macOS tweaks (AutoLogin, disable leaking QuickLook/audiomxd, Tahoe wallpaper, Reduce Transparency):
       sudo ./configure-macos-root.sh /opt/idroid/root

  4. Boot macOS 27.2.1:
       sudo /opt/idroid/start-macos.sh
       # Optional auto-boot on power-on:
       sudo systemctl enable --now idroid-macos.service idroid-hdmi.service
EOF
