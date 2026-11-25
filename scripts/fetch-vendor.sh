#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
VENDOR="$ROOT/DisplayHelper/driver/vendor"

LILU_URL="https://github.com/acidanthera/Lilu.git"
LILU_COMMIT="e4748cc081bf060302c7d3c44a643ce1d11b7e1d"

MKS_URL="https://github.com/acidanthera/MacKernelSDK.git"
MKS_COMMIT="3f750085caa17ec3a7880f11c11bf4f48cd6a164"

mkdir -p "$VENDOR"

fetch() {
  url=$1
  dir=$2
  commit=$3
  if [ -d "$dir/.git" ]; then
    git -C "$dir" fetch --all --tags --prune
  else
    rm -rf "$dir"
    git clone "$url" "$dir"
  fi
  git -C "$dir" checkout --detach "$commit"
}

fetch "$LILU_URL" "$VENDOR/Lilu-master" "$LILU_COMMIT"
fetch "$MKS_URL" "$VENDOR/MacKernelSDK-master" "$MKS_COMMIT"

printf 'Vendor ready in %s\n' "$VENDOR"
