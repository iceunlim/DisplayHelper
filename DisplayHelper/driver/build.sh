#!/bin/sh
set -eu
cd "$(dirname "$0")"
sdk=$(xcrun --sdk macosx --show-sdk-path)
headers="$PWD/vendor/MacKernelSDK-master/Headers"
lilu="$PWD/vendor/Lilu-master/Lilu"
if [ ! -d "$headers" ] || [ ! -d "$lilu" ]; then
 printf 'Missing vendor dependencies. Run scripts/fetch-vendor.sh first.\n' >&2
 exit 1
fi
configuration=${1:-Release}
case "$configuration" in
 Release) set -- -O2 ;;
 Debug) set -- -O0 -g -DDEBUG=1 -fdebug-prefix-map="$PWD"=. -fdebug-prefix-map="$(cd vendor && pwd -P)"=vendor ;;
 *) printf 'Usage: %s [Release|Debug]\n' "$0" >&2; exit 2 ;;
esac
build_dir="build/$configuration"
mkdir -p "$build_dir"
compile(){
 source=$1
 object=$2
 shift 2
 xcrun clang++ -arch x86_64 -std=c++14 -mkernel -fapple-kext -fno-exceptions -fno-rtti \
  -mno-red-zone -mno-sse -mno-sse2 -mno-mmx -nostdinc -nostdinc++ -Wall -Wextra -Wno-unused-parameter -fno-stack-protector \
  -isysroot "$sdk" -I "$headers" -I "$headers/bsd" -I "$lilu" -I src \
  -DKERNEL -DKERNEL_PRIVATE -DPRODUCT_NAME=DisplayHelper -DMODULE_VERSION=0.4.1 \
  "$@" -c "$source" -o "$object"
}
compile src/DisplayContext.cpp "$build_dir/DisplayContext.o" "$@" >"$build_dir/DisplayContext.log" 2>&1
compile src/DDCTransport.cpp "$build_dir/DDCTransport.o" "$@" >"$build_dir/DDCTransport.log" 2>&1
compile src/BrightnessController.cpp "$build_dir/BrightnessController.o" "$@" >"$build_dir/BrightnessController.log" 2>&1
compile src/AudioController.cpp "$build_dir/AudioController.o" "$@" >"$build_dir/AudioController.log" 2>&1
compile src/Plugin.cpp "$build_dir/Plugin.o" "$@" >"$build_dir/Plugin.log" 2>&1
compile src/Kmod.cpp "$build_dir/Kmod.o" "$@" >"$build_dir/Kmod.log" 2>&1
compile vendor/Lilu-master/Lilu/Library/plugin_start.cpp "$build_dir/plugin_start.o" "$@" >"$build_dir/plugin_start.log" 2>&1

for test_name in ddc-test safety-test topology-test capability-test state-test; do
 xcrun clang++ -std=c++14 -Wall -Wextra -Werror -I src "tests/${test_name}.cpp" -o "$build_dir/$test_name"
 "$build_dir/$test_name"
done

bundle="$build_dir/DisplayHelper.kext/Contents"
mkdir -p "$bundle/MacOS"
cp Info.plist "$bundle/Info.plist"
xcrun clang++ -arch x86_64 -nostdlib -Wl,-kext -Wl,-undefined,dynamic_lookup \
 -Wl,-no_compact_unwind -Wl,-no_fixup_chains \
 "$build_dir/DisplayContext.o" "$build_dir/DDCTransport.o" "$build_dir/BrightnessController.o" \
 "$build_dir/AudioController.o" "$build_dir/Plugin.o" "$build_dir/Kmod.o" "$build_dir/plugin_start.o" \
 "$sdk/usr/lib/libkmod.a" \
 -o "$bundle/MacOS/DisplayHelper" >"$build_dir/link.log" 2>&1
plutil -lint "$bundle/Info.plist"
file "$bundle/MacOS/DisplayHelper"
if [ "$configuration" = Debug ]; then
 xcrun dsymutil "$bundle/MacOS/DisplayHelper" -o "$build_dir/DisplayHelper.kext.dSYM"
fi
printf 'Built %s\n' "$bundle/../"
