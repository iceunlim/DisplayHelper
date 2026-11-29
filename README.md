# DisplayHelper

English | [简体中文](README_zh.md)

**DisplayHelper** is a pure kernel-mode Lilu kext for **x86_64 Hackintosh (OpenCore)** that brings native macOS brightness, volume, and mute control to external displays over **DDC/CI** — with **zero user-space apps, LaunchAgents, or background daemons**.

## Features

- **Zero Configuration Out of the Box**: Automatically discovers external `AppleDisplay` instances and enables brightness/volume based on real hardware DDC/CI capabilities — no EDID whitelists or source edits required.
- **Native macOS Brightness**: Works seamlessly with Control Center, System Settings brightness slider, native OSD, and keyboard brightness keys. Automatically yields when native brightness is already present (e.g., built-in or HDR-native) and takes over when it disappears.
- **Native Volume & Mute**: Supports external display HDA audio engines and injects controls only when VCP `0x62` is confirmed (never creates phantom sliders for speakerless monitors). Automatically adapts to MCCS `0x8D` mute semantics (`1/2`, `0/1`, or `0x62=0` fallback).
- **Multi-Monitor Ready Architecture**: Independent `DisplayContext` per display (static slot reuse, isolated locks, coalesced write queue, rate-limited multi-I2C bus probing). Audio pairing uses a 3-tier topology matcher (`audio-selector` → `GlobalUniqueID` EDID fingerprint + port index → single-display fallback) and safely skips ambiguous topologies.
- **Hot-Plug & Input Source Recovery**: Using `CapabilityCache` and non-blocking pre-`registerService()` injection, recognized displays automatically restore native brightness sliders, volume sliders, and media keys after DP hot-plug or OSD input switching without `killall`.
- **Two-Phase Split DDC Read**: Moves the 40ms monitor reply wait outside `IOFramebuffer::fbLock`, reducing steady-state lock hold time to **3.2–3.5ms** on RX 6900 XT + RV300 Pro Max (down from ~46–47ms), falling back only if the driver rejects read-only transactions.
- **Fail-Safe by Design**: Forces no-op in Safe Mode (`-x`) and with `-dhoff`; keeps SIP enabled; gracefully falls back to passive mode on any initialization failure without blocking boot.

## Compatibility & Verification Status

Current version: **0.4.4** (supports **macOS Ventura – Tahoe** on **x86_64**; Apple Silicon is not supported)

- **Verified on Real Hardware (Single Display)**: macOS 26.7.3 / OpenCore + Lilu 1.7.2 / **AMD RX 6900 XT** / **RV300 Pro Max** (DisplayPort, two-phase split read steady-state 3.2–3.5ms, Tier 1 `selector` audio match, boot SDR→HDR auto-sync, **hot-plug and OSD input-switch recovery without `killall`**).
- **Pending Community Testing**:
  - Other monitor brands/models, HDMI, and USB-C connections;
  - Multi-display and identical-model multi-display setups (unit tests cover DDC codec, startup policy, and topology matching; real multi-GPU/multi-monitor reports welcome);
  - Intel iGPU / NVIDIA / MST daisy-chaining.

Feel free to run `tools/collect-topology.sh` and attach the output in an Issue to help expand multi-display and multi-GPU coverage.

## Quick Start

### 1. Download Release or Build from Source

You can download prebuilt `DisplayHelper.kext` archives directly from [GitHub Releases](https://github.com/iceunlim/DisplayHelper/releases), or build from source:

```bash
git clone https://github.com/iceunlim/DisplayHelper.git
cd DisplayHelper

./scripts/fetch-vendor.sh
```

`vendor/` holds build dependencies (MacKernelSDK headers and Lilu's `plugin_start.cpp`) and is not committed to the repository.

### 2. Build

```bash
cd DisplayHelper/driver
./build.sh Release
```

Output: `DisplayHelper/driver/build/Release/DisplayHelper.kext`.

The build script also runs all host-side pure-logic unit tests:
- `ddc-test`: DDC/CI encoding/decoding, non-continuous VCP, and three `0x8D` mute modes
- `safety-test`: Default enablement, Safe Mode, and per-subsystem disable policies
- `topology-test`: Single, multi-distinct, identical-model (zero-serial), and ambiguous topology matching
- `capability-test`: `(EDID + physical port)` isolated hot-plug capability and value cache
- `state-test`: Brightness state machine and debouncing (echo filtering, pre-register debounce, SDR↔HDR transitions)

### 3. Install in OpenCore

Copy `DisplayHelper.kext` into `EFI/OC/Kexts/DisplayHelper.kext` and add it to `Kernel → Add` in `config.plist` **after Lilu**:

```xml
<dict>
  <key>Arch</key>
  <string>x86_64</string>
  <key>BundlePath</key>
  <string>DisplayHelper.kext</string>
  <key>Comment</key>
  <string>DisplayHelper</string>
  <key>Enabled</key>
  <true/>
  <key>ExecutablePath</key>
  <string>Contents/MacOS/DisplayHelper</string>
  <key>MaxKernel</key>
  <string></string>
  <key>MinKernel</key>
  <string></string>
  <key>PlistPath</key>
  <string>Contents/Info.plist</string>
</dict>
```

### 4. Optional Boot Arguments (Not Needed for Daily Use)

Both brightness and audio are enabled by default. Use these only for troubleshooting or recovery:

| Boot Arg | Effect |
|---|---|
| `-dhoff` | Completely disable the kext (standard Lilu kill-switch) |
| `-dhnobrightness` | Disable brightness injection only; keep audio |
| `-dhnoaudio` | Disable audio injection only; keep brightness |
| `-dhtrace` | Publish per-display diagnostic properties in IORegistry |
| `-dhbeta` | Force enable on macOS versions newer than `KernelVersion::Tahoe` |
| `-x` | Force no-op in Safe Mode |

## Troubleshooting & Feedback

```bash
./tools/collect-topology.sh
```

Attach the generated topology and diagnostic report (including `DisplayHelper*` properties and `ddcprobe` output) to an Issue for quick diagnosis.

## Documentation

- [docs/INSTALL.md](docs/INSTALL.md): Installation and troubleshooting guide
- [docs/TESTING.md](docs/TESTING.md): Unit tests, multi-display DDC probing, and hardware checklist
- [docs/PRD.md](docs/PRD.md): Product scope, compatibility matrix, requirements, and milestones
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): Kernel architecture and concurrency model
- [docs/LIMITATIONS.md](docs/LIMITATIONS.md): Known boundaries and limitations

## License

MIT. See [LICENSE](LICENSE).
