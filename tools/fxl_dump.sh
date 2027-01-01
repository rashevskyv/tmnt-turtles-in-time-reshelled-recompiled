#!/bin/bash
# fxl_dump.sh <ReXGlue SDK built for Linux> <fxlist_360.fxl> <out dir>: builds tools/fxl_dump.cpp with the SDK's two
# shader analyzer files (librexgpu-xenos does not export them) and writes the dumps. Only the pixel shaders belong
# in the dump folder of a build.
set -e
SDK=$1; HERE=$(dirname "$(readlink -f "$0")"); LIB=$SDK/out/linux-amd64
[ -f "$LIB/librexgpu-xenos.so" ] || LIB=$(dirname "$(find "$SDK/out" -name 'librexgpu-xenos.so' | head -1)")
"${CXX:-clang++-20}" -std=c++23 -O1 -DNDEBUG -I"$SDK/include" -I"$SDK/thirdparty/fmt/include" -I"$SDK/thirdparty/spdlog/include" \
    -I"$SDK/out/build/linux-amd64/include" -I"$SDK/thirdparty/tomlplusplus/include" -I"$SDK/thirdparty/simde" -DSPDLOG_COMPILED_LIB -DSPDLOG_FMT_EXTERNAL "$HERE/fxl_dump.cpp" "$SDK/src/graphics/pipeline/shader/shader.cpp" \
    "$SDK/src/graphics/pipeline/shader/translator_disasm.cpp" "$SDK/src/graphics/pipeline/shader/translator.cpp" \
    "$SDK/src/graphics/format/ucode.cpp" \
    -L"$LIB" -lrexruntime -Wl,-rpath,"$LIB" -Wl,--allow-shlib-undefined -o /tmp/fxl_dump
mkdir -p "$3"
/tmp/fxl_dump "$2" "$3"
