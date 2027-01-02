#!/bin/bash
# Turns these shaders into spirv.inc, which the headset is built with (so a build needs no shader compiler).
cd "$(dirname "$0")" || exit 1
GLSL=${GLSL:-glslangValidator}; out=../spirv.inc
echo "// Made by shaders/make.sh from the shaders beside it." > $out
for s in quad.vert quad.frag sky.vert sky.frag; do
    $GLSL -V --target-env vulkan1.0 -g0 --vn "SPV_${s/./_}" -o "$out.$s" $s > /dev/null || exit 1
    grep -vE '^[[:space:]]*(//|#pragma)' "$out.$s" | sed 's/^const uint32_t/constexpr uint32_t/' >> $out; mv "$out.$s" /tmp/
done
