#!/bin/bash
# Links the Xbox 360 ADK's host for ahead-of-time compiled apps with ui_hook.c in it, called before each present, to
# time the motion compensation beside an app's interface. Works on copies; the ADK and the runtime stay as they are.
#
#   ADK=<Xbox360ADK checkout> RUNTIME=<dotnet-runtime-xenon checkout> xsdk/tests/mcgpu/ui_host.sh
#
# Then copy the ADK's runtime/xenon folder, put the XEX this makes in the copy as aot/host.xex, and build an app with
# -p:Adk360RuntimeProfile=<the copy> -p:Adk360SingleFile=false. A line env:MC_EVERY=1 in the package's app.txt, before
# the arguments, predicts a frame at every present; 2 at every second one; without it nothing is drawn.
# The ADK's tools/New-RuntimeProfile.ps1 -Aot must have run: this links what it built.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
adk=$(cd "${ADK:?set ADK to an Xbox360ADK checkout}" && pwd)
runtime=$(cd "${RUNTIME:?set RUNTIME to a dotnet-runtime-xenon checkout}" && pwd)
xsdk=${XSDK:-$HOME/xsdk}
built=${AOT_OUT:-$HOME/build/dotnet-xenon-mono-aot}
mouse=${MOUSE_OUT:-$HOME/build/adk-usbmouse}
out=${1:-$HOME/build/mcgpu-host}

rm -rf "$out/native" "$out/link"
mkdir -p "$out/native" "$out/link"
for folder in "$built"/*/; do ln -s "${folder%/}" "$out/link/"; done
find "$built" -name 'libmono-component-*-static.a' -exec ln -s {} "$out/link/" \;
cp -r "$adk"/native/*.c "$adk"/native/*.h "$adk/native/usbmouse" "$out/native/"
cp "$here"/{mc.c,mc.h,scene.h,ui_hook.c,shaders.h} "$out/native/"
python3 - "$out/native/xenon_display.c" <<'EOF'
import sys
path = sys.argv[1]
text = open(path, newline='').read()
line = '\tVkResult result = vkQueuePresentKHR(display.queue, &present);'
assert text.count(line) == 1, 'xenon_gpu_present has changed'
open(path, 'w', newline='').write(text.replace(line, '\textern void mc_ui_frame(void);\n\tmc_ui_frame();\n' + line))
EOF
cd "$runtime"
n="$out/native"
NATIVE="$n/xenon_display.c $n/xenon_display_shaders.c $n/xenon_mouse.c $mouse/usb_mouse.s $mouse/hid_mouse.s $n/mc.c $n/ui_hook.c" \
	NATIVE_REGISTER='adk_native_register adk_mouse_register' SKIA=1 SKIA_OUT="${SKIA_OUT:-$HOME/build/skia-xsdk-vk}" V4X=1 CRYPTO=1 \
	JIT_POOL=0x200000 OUT="$out/link" TITLE=host.c XSDK="$xsdk" bash src/mono/xsdk/link_check.sh
python3 "$xsdk/tools/elf2xex.py" "$out/link/link_check.elf" "$out/host.xex" > /dev/null
echo "$out/host.xex"
