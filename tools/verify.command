#!/bin/sh
set -u
echo "== OS =="
sw_vers
echo
echo "== Loaded kexts =="
kmutil showloaded 2>/dev/null | grep -iE "Lilu|IOAudioFamily|AppleGFXHDA|DisplayHelper" || true
echo
echo "== AppleDisplay parameters =="
ioreg -lw0 -c AppleDisplay 2>/dev/null | grep -E '"(DisplayHelper|IODisplayParameters)' | head -40 || true
echo
echo "== Audio controls =="
ioreg -lw0 -c IOAudioLevelControl 2>/dev/null | grep -E '"IOAudioControl(Type|SubType|Value|Channel|Usage)' | head -20 || true
ioreg -lw0 -c IOAudioToggleControl 2>/dev/null | grep -E '"IOAudioControl(Type|SubType|Value|Channel|Usage)' | head -20 || true
echo
echo "== Logs =="
log show --last 10m --style compact --predicate 'eventMessage CONTAINS "DisplayHelper"' 2>/dev/null | tail -40 || true
echo
echo "== No user-space helper =="
ps aux 2>/dev/null | grep -i displayhelper | grep -v grep || true
launchctl list 2>/dev/null | grep -i displayhelper || true
echo
echo "Done. Check Control Center / menu bar / keyboard HUD next."
