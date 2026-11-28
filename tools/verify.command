#!/bin/sh
# Quick interactive verification wrapper around collect-topology.sh.
set -eu
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

"$SCRIPT_DIR/collect-topology.sh"
echo ""
echo "=== 6. Zero User-Space Helper Check ==="
ps aux 2>/dev/null | grep -i displayhelper | grep -v grep | grep -v "verify.command" | grep -v "collect-topology" || echo "(none running)"
launchctl list 2>/dev/null | grep -i displayhelper || echo "(no LaunchAgent/Daemon)"
echo ""
echo "Done. Verify Control Center sliders and keyboard volume/mute HUD."
