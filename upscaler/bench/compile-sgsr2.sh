#!/bin/sh
# Compiles Qualcomm's SGSR 2 shaders for the bench.
# Usage: compile-sgsr2.sh CHECKOUT_OF_snapdragon-gsr OUTPUT_DIR
set -eu
src=$1/sgsr/v2/include
out=$2
mkdir -p "$out"
for pass in convert activate upscale; do
  glslangValidator -V --quiet -DREQUEST_NDC_Y_UP "$src/glsl_3_pass_cs/sgsr2_$pass.comp" -o "$out/3_$pass.spv"
done
# The two-pass shaders use OpenGL numbering, where textures, images and buffers count separately.
sed -e 's/binding = 1, r32ui/binding = 5, r32ui/' -e 's/binding = 0, rgba16f/binding = 4, rgba16f/' \
  "$src/glsl_2_pass_cs/sgsr2_convert.comp" > "$out/2_convert.comp"
sed -e 's/binding = 7/binding = 1/' -e 's/binding = 8/binding = 2/' -e 's/binding = 9/binding = 3/' \
  -e 's/binding = 1, rgba16f/binding = 4, rgba16f/' -e 's/binding = 0, rgba16f/binding = 5, rgba16f/' \
  "$src/glsl_2_pass_cs/sgsr2_upscale.comp" > "$out/2_upscale.comp"
for pass in convert upscale; do
  glslangValidator -V --quiet -DREQUEST_NDC_Y_UP "$out/2_$pass.comp" -o "$out/2_$pass.spv"
done
