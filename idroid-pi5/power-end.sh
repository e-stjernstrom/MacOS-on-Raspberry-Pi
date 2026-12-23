#!/bin/sh
# macOS's own Shut Down and Restart end with ikernel writing "halt" or "restart" here; the Pi follows.
F="${1:-/opt/idroid/ikernel.reboot}"
for i in 1 2 3 4 5; do [ -s "$F" ] && break; sleep 0.2; done
how=$(cat "$F" 2>/dev/null); rm -f "$F"; sync
case "$how" in
  halt) exec systemctl poweroff ;;
  restart) exec systemctl reboot ;;
esac
