#!/bin/sh
# Collect anonymized IORegistry display/I2C/audio topology and DDC probe info
# for DisplayHelper compatibility testing and GitHub issue reports.
set -eu

OUT_FILE="${1:-}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

collect() {
    echo "=== DisplayHelper Topology Report ==="
    echo "Date: $(date -u '+%Y-%m-%dT%H:%M:%SZ')"
    echo ""
    echo "=== 1. System & Loaded Kext ==="
    sw_vers
    uname -m
    echo "Kernel: $(uname -r)"
    echo "Boot-args: $(nvram boot-args 2>/dev/null || echo '(unavailable)')"
    kmutil showloaded 2>/dev/null | grep -iE 'DisplayHelper|Lilu|WhateverGreen' || true
    echo ""

    echo "=== 2. Framebuffers, I2C Interfaces & AppleDisplay ==="
    ioreg -r -l -w0 -c IOFramebuffer | awk '
        /\+-o / { print; next }
        /"(IOFBDependentIndex|audio-selector|audio-codec-info|connector-type|av-signal-type|IOFBI2CInterfaceInfo|IOI2CTransactionTypes|IOI2CBusType|DisplayVendorID|DisplayProductID|DisplaySerialNumber|IODisplayCapabilityString|IODisplayParameters|DisplayHelper[^"]*)" =/ { print }
    '
    echo ""

    echo "=== 3. Display Audio Engines & Selector Controls ==="
    for cls in AppleGFXHDAEngineOutputDP AppleGFXHDAEngineOutputHDMI AppleHDAEngineOutputDP AppleHDAEngineOutputHDMI; do
        out="$(ioreg -r -l -w0 -c "$cls" 2>/dev/null || true)"
        if [ -n "$out" ]; then
            echo "--- Class: $cls ---"
            printf '%s\n' "$out" | awk '
                /\+-o / { print; next }
                /"(IOAudioEngineDescription|IOAudioEngineGlobalUniqueID|IOAudioEngineGlobalUniqueIDLegacy|IOAudioDeviceTransportType|IOAudioControlValue|IOAudioControlType|IOAudioControlSubType|IOAudioLevelControlMaxValue|IOAudioSelectorControlSelectionValue|IOAudioSelectorControlSelectionDescriptionKey|DisplayHelper[^"]*)" =/ { print }
            '
        fi
    done
    echo ""

    echo "=== 4. All IOAudioEngine Summary ==="
    ioreg -r -l -w0 -c IOAudioEngine | awk '
        /\+-o .*<class .*Engine/ { print; next }
        /"(IOAudioEngineDescription|IOAudioEngineGlobalUniqueID)" =/ { print }
    '
    echo ""

    echo "=== 5. DDC/CI Probe (All Connected External Displays) ==="
    if [ -f "$SCRIPT_DIR/ddcprobe.c" ] && command -v clang >/dev/null 2>&1; then
        tmpbin="/tmp/dh_ddcprobe_$$"
        if clang -O2 -o "$tmpbin" "$SCRIPT_DIR/ddcprobe.c" -framework IOKit -framework CoreFoundation 2>/dev/null; then
            "$tmpbin" 2>&1 || true
            rm -f "$tmpbin"
        else
            echo "(ddcprobe build failed)"
        fi
    elif [ -x "$SCRIPT_DIR/ddcprobe" ]; then
        "$SCRIPT_DIR/ddcprobe" 2>&1 || true
    else
        echo "(ddcprobe unavailable)"
    fi
}

if [ -n "$OUT_FILE" ]; then
    collect > "$OUT_FILE"
    printf 'Saved topology report to %s\n' "$OUT_FILE"
else
    collect
fi
