#!/bin/bash
# build.sh: makes video-link, with the few parts of Raspberry Pi's ffmpeg it needs inside (1.4 MB, nothing to install on the Pi).
#   docker build -t video-build . && docker run --rm -v "$PWD":/v:ro -v "$PWD/out":/o video-build bash /v/build.sh
# Result: out/video-link; it belongs in /opt/idroid/. Test on the Pi: vclient.py.
set -e
if [ ! -f /o/ff/lib/libavcodec.a ]; then
  cp -r /src/ffmpeg-* /tmp/ff; cd /tmp/ff
  ./configure --prefix=/o/ff --disable-everything --disable-programs --disable-doc --disable-autodetect --disable-network --enable-gpl --enable-version3 \
    --disable-avformat --disable-avfilter --disable-avdevice --disable-swscale --disable-swresample --disable-postproc --disable-shared --enable-static \
    --enable-libdrm --enable-libudev --enable-sand --enable-v4l2-request --enable-v4l2-m2m --enable-decoder=hevc --enable-parser=hevc \
    --enable-hwaccel=hevc_v4l2request --extra-cflags="-mcpu=cortex-a76 -O2" > /tmp/conf.txt 2>&1 || { command tail -n 20 /tmp/conf.txt ffbuild/config.log; exit 1; }
  grep -E "HWACCEL.*=yes|^CONFIG_(SAND|V4L2_REQUEST|LIBUDEV|LIBDRM|HEVC)" ffbuild/config.mak || true
  make -j12 > /tmp/make.txt 2>&1 || { grep -iE "error" -A3 /tmp/make.txt | head -30; exit 1; }
  make install > /dev/null 2>&1
fi
gcc -O3 -mcpu=cortex-a76 -Wall -Wextra -o /o/video-link /v/video-link.c -I/o/ff/include /o/ff/lib/libavcodec.a /o/ff/lib/libavutil.a -ldrm -ludev -lm -lpthread
strip /o/video-link; ls -la /o/video-link; ldd /o/video-link
