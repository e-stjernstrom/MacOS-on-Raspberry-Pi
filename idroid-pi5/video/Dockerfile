# What build.sh needs: Debian 13 with Raspberry Pi's package source, whose ffmpeg drives the Pi 5's HEVC decoder.
# Copy raspberrypi-archive-keyring.pgp here first, from /usr/share/keyrings/ of a Raspberry Pi OS.
FROM debian:trixie
COPY raspberrypi-archive-keyring.pgp /usr/share/keyrings/
RUN printf 'Types: deb deb-src\nURIs: http://archive.raspberrypi.com/debian/\nSuites: trixie\nComponents: main\nSigned-By: /usr/share/keyrings/raspberrypi-archive-keyring.pgp\n' > /etc/apt/sources.list.d/raspi.sources \
 && apt-get update -qq && apt-get install -y -qq --no-install-recommends gcc libc6-dev libdrm-dev libudev-dev linux-libc-dev make pkg-config dpkg-dev xz-utils \
 && mkdir /src && cd /src && apt-get source ffmpeg=8:7.1.6-0+deb13u1+rpt1
