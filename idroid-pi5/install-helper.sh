#!/bin/bash
# install-helper.sh [DAYS]: run on the Pi with sudo; the helper then starts at each boot and ends by itself after DAYS (3)
set -e
[ "$(id -u)" = 0 ] && [ -d /opt/idroid ] || { echo "run this on the Pi, with sudo"; exit 1; }
D=$(cd "$(dirname "$0")" && pwd); N=${1:-3}
install -m755 -o root -g root "$D/idroid-helper" /usr/local/sbin/idroid-helper
echo "${SUDO_USER:?run it with sudo}" > /etc/idroid-helper.user
echo $(( $(date +%s) + N * 86400 )) > /etc/idroid-helper.until
cat > /etc/systemd/system/idroid-helper.service <<"UNIT"
[Unit]
Description=Fixed test actions for macOS on the Pi (ends by itself)
After=local-fs.target
[Service]
ExecStart=/usr/local/sbin/idroid-helper
[Install]
WantedBy=multi-user.target
UNIT
systemctl daemon-reload
systemctl enable --now idroid-helper.service
echo "DONE: the helper starts at boot until $(date -d "@$(cat /etc/idroid-helper.until)")"
