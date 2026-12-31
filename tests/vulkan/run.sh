#!/bin/sh
# Draws a picture with Vulkan, once as a native ARM64 program and once as an
# x86-64 program recompiled to ARM64 that reaches the same driver over the bridge.
# Then loads BC textures, which Mesa's driver has: unpacked by the bridge they have to
# look like those of the driver. And shaders that take liberties: the bridge repairs them.
# Needs libvulkan-dev, glslang-tools, spirv-tools and an ARM64 system with a Vulkan driver in
# QEMU_LD_PREFIX, for example the arm64 packages libvulkan1 and mesa-vulkan-drivers.
# Usage: run.sh <monarchc> <work dir>
set -eu
here=$(cd "$(dirname "$0")" && pwd)
monarchc=$(realpath "$1"); mkdir -p "$2"; cd "$2"
qemu=${QEMU:-qemu-aarch64-static}

mkdir -p include; rm -f shaders.h
[ -e include/vulkan ] || ln -s /usr/include/vulkan /usr/include/vk_video include
for kind in comp vert frag; do
  glslangValidator -V --vn "shader_$kind" -o "$kind.h" "$here/shader.$kind" > glslang.txt || { cat glslang.txt; exit 1; }
  cat "$kind.h" >> shaders.h
done
glslangValidator -V --vn shader_textures -o textures.h "$here/textures.comp" > glslang.txt || { cat glslang.txt; exit 1; }
glslangValidator -V -D -e main -S comp -fhlsl_functionality1 --vn shader_formats -o formats.h "$here/formats.comp.hlsl" > glslang.txt || { cat glslang.txt; exit 1; }
rm -f pipelines.h
for kind in comp vert frag; do
  glslangValidator -V --vn "pipelines_$kind" -o "$kind.h" "$here/pipelines.$kind" > glslang.txt || { cat glslang.txt; exit 1; }
  cat "$kind.h" >> pipelines.h
done
for kind in vert frag; do
  glslangValidator -V --vn "layers_$kind" -o "$kind.h" "$here/layers.$kind" > glslang.txt || { cat glslang.txt; exit 1; }
  cat "$kind.h" >> pipelines.h
done
spirv-as --target-env vulkan1.0 "$here/layers.geom.spvasm" -o layers.geom.spv; spirv-val --target-env vulkan1.1 layers.geom.spv
{ echo 'const uint32_t layers_geom[] = {'; od -An -v -tx4 layers.geom.spv | sed 's/ *\([0-9a-f]\{8\}\)/0x\1,/g'; echo '};'; } >> pipelines.h
gcc -O2 -Wall -Wextra -Wno-missing-field-initializers -I. -Iinclude "$here/pipelines.c" -o pipelines-x86
gcc -O2 -Wall -Wextra -Wno-missing-field-initializers -I. -Iinclude "$here/formats.c" -o formats-x86 -lm
gcc -O2 -Wall -Wextra -Wno-missing-field-initializers -I. -Iinclude "$here/textures.c" -o textures-x86 -lm
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -Wno-missing-field-initializers -I. -Iinclude "$here/textures.c" -o textures-arm -lm
gcc -O2 -Wall -Wextra -Wno-missing-field-initializers -I. -Iinclude "$here/draw.c" -o draw-x86 -lm
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -Wno-missing-field-initializers -I. -Iinclude "$here/draw.c" -o draw-arm -lm
"$here/../common/build-runner.sh" monarch-run
"$here/../../bridge/build-guest.sh" modules
"$here/../../tools/recompile.py" "$monarchc" modules "$PWD/draw-x86" "$PWD/textures-x86" "$PWD/formats-x86" "$PWD/pipelines-x86" "$PWD/modules/bridge/libvulkan.so.1"

"$qemu" ./draw-arm native.ppm > native.txt 2>&1 || { cat native.txt; exit 1; }
"$qemu" ./monarch-run modules ./draw-x86 bridge.ppm > bridge.txt 2>&1 || { cat bridge.txt; exit 1; }
cmp native.txt bridge.txt
cmp native.ppm bridge.ppm
echo "vulkan: $(grep -c . bridge.txt) lines of output and all pixels are identical"

"$qemu" ./textures-arm native.bin > native.txt 2>&1 || { cat native.txt; exit 1; }
"$qemu" ./monarch-run modules ./textures-x86 bridge.bin > bridge.txt 2>&1 || { cat bridge.txt; exit 1; }
cmp native.txt bridge.txt
cmp native.bin bridge.bin
MONARCH_BC=unpack "$qemu" ./monarch-run modules ./textures-x86 unpacked.bin > unpacked.txt 2> notes.txt || { cat unpacked.txt notes.txt; exit 1; }
cmp native.txt unpacked.txt
grep -q "are unpacked by Monarch" notes.txt
./textures-x86 native.bin unpacked.bin > compared.txt || { cat compared.txt; exit 1; }
echo "vulkan: textures in $(grep -c format compared.txt) BC formats look the same when the bridge unpacks them"

# repaired <abilities> <shader> <what must be in it> <what must not>
g++ -std=c++20 -O2 -Wall -Wextra -Werror "$here/repair.cpp" "$here/../../bridge/vulkan/shaders.cpp" -o repair
glslangValidator -V -D -e main -S comp -fhlsl_functionality1 -o formats.spv "$here/formats.comp.hlsl" > glslang.txt
glslangValidator -V -D -e main -S vert -fhlsl_functionality1 -o layer.spv "$here/layer.vert.hlsl" > glslang.txt
repaired() {
  ./repair "$1" "$2" repaired.spv
  spirv-val --target-env vulkan1.1 repaired.spv
  spirv-dis repaired.spv > repaired.txt
  grep -q "$3" repaired.txt || { echo "$2 with $1: no $3"; exit 1; }
  ! grep "$4" repaired.txt || { echo "$2 with $1: $4 is still there"; exit 1; }
}
repaired 111 formats.spv "StorageImageWriteWithoutFormat" "Rgba32f\|R32f\|GOOGLE\|DecorateString"
repaired 001 formats.spv "2D 0 0 0 2 Rgba32f" "Buffer 0 0 0 1 Rgba32f\|WithoutFormat"
repaired 111 layer.spv "BuiltIn Layer" "GOOGLE"
repaired 110 layer.spv "_layer Location 1" "BuiltIn Layer\|ViewportIndexLayer"
"$qemu" ./monarch-run modules ./formats-x86 > formats.txt 2>&1 || { cat formats.txt; exit 1; }
echo "vulkan: repaired shaders keep to the rules, $(cat formats.txt)"

# A driver that refuses pipelines, and what the bridge makes of it.
mkdir -p strict
aarch64-linux-gnu-gcc -O2 -shared -fPIC -fvisibility=hidden -Wall -Wextra -Iinclude "$here/strict.c" -o strict/libvulkan.so.1 -ldl
for name in vert frag; do glslangValidator -V -o "$name.spv" "$here/pipelines.$name" > glslang.txt; done
./repair link vert.spv frag.spv linked.spv; spirv-val --target-env vulkan1.1 linked.spv
for kind in 0 4 5; do ./repair empty $kind empty.spv; spirv-val --target-env vulkan1.1 empty.spv; done
for at in - 1; do ./repair geometry $at layers.geom.spv geometry.spv; spirv-val --target-env vulkan1.1 geometry.spv; done
glslangValidator -V -o layers.frag.spv "$here/layers.frag" > glslang.txt
./repair layer 1 layers.frag.spv layered.spv; spirv-val --target-env vulkan1.1 layered.spv
refused() {  # <what the driver does not like> <what comes out> <what the log says> [<argument>]
  STRICT=$1 REAL_VULKAN=$real LD_LIBRARY_PATH=$PWD/strict "$qemu" -E LD_LIBRARY_PATH="$PWD/strict" ./monarch-run modules ./pipelines-x86 $4 > pipelines.txt 2> notes.txt || { cat pipelines.txt notes.txt; exit 1; }
  grep -qx "$2" pipelines.txt || { echo "$1: $(cat pipelines.txt), not $2"; cat notes.txt; exit 1; }
  [ -z "$3" ] || grep -q "$3" notes.txt || { echo "$1: the log does not say: $3"; cat notes.txt; exit 1; }
}
real=$(find -L "${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}" -name libvulkan.so.1 2> /dev/null | head -n 1)
refused nothing "color 255 102 0, number 42" "" ""
refused inputs "color 255 102 0, number 42" "" ""
refused names "color 255 102 0, number 42" "the driver takes it without names" ""
refused pixel "color 0 0 255, number 42" "the vertex shader alone works, with an empty pixel shader works" ""
refused compute "color 255 102 0, number 0" "computes nothing, the game goes on" ""
refused nothing "layers 51 102 153" "" layers
refused arrays "layers 51 102 153" "the driver takes it with a plain geometry shader$" layers
refused layers "layers 51 102 153" "that hands on the layer" layers
refused pixel "layers 255 255 255" "with an empty pixel shader works, without a pixel shader works, without the geometry shader fails" layers
echo "vulkan: a driver that refuses pipelines does not stop the game"

# A graphics processor that stops, and what the log says about it.
STRICT=stops REAL_VULKAN=$real "$qemu" -E MONARCH_VULKAN_WATCH=1 -E LD_LIBRARY_PATH="$PWD/strict" ./monarch-run modules ./pipelines-x86 > pipelines.txt 2> notes.txt && { echo 'the graphics processor did not stop'; exit 1; }
grep -q 'the graphics processor is lost, says vkQueueSubmit' notes.txt && grep -q 'command buffer 1: 5 commands, 4 have ended, 5 have begun: BeginRenderPass Draw([-0-9a-f]*) EndRenderPass CopyImageToBuffer \[ended\] Dispatch([0-9a-f]*)$' notes.txt || { cat pipelines.txt notes.txt; exit 1; }
echo "vulkan: the log says at which command the graphics processor stopped"
