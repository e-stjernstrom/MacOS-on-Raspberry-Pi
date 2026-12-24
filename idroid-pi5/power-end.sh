#!/bin/sh
# macOS's own Shut Down and Restart end with ikernel writing "halt" or "restart" here; the Pi follows.
F="${1:-/opt/idroid/ikernel.reboot}"
for i in 1 2 3 4 5; do [ -s "$F" ] && break; sleep 0.2; done
how=$(cat "$F" 2>/dev/null); rm -f "$F"; sync
# macOS that asks for a restart within its first minute could not start. Restarting the Pi would only do it again, for ever.
age=$(( $(date +%s) - $(stat -c %Y /opt/idroid/ikernel.pid 2>/dev/null || echo 0) ))
if [ "$how" = restart ] && [ "$age" -lt 60 ]; then
  echo "macOS gave up $age s after its start: the Pi stays on. See /opt/idroid/ikernel.log" | tee -a /opt/idroid/ikernel.log; exit 0
fi
case "$how" in
  halt) exec systemctl poweroff ;;
  restart) exec systemctl reboot ;;
esac
