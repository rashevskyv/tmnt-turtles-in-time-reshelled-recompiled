// Xenos shader microcode (the ReXGlue SDK's disassembly text) -> GLSL, on the console: a C++ copy of
// tools/xenos2glsl.py for the shaders that are not in the NRO (the game patches the vertex fetches with its
// vertex declarations, so those exist only once the game runs). Change both together; tools/xenos2glsl_check.sh
// compares them. Not copied: the pixel shader variants, the cube shortcut and the one shadow filter: they only
// make known shaders faster, and those come from the NRO.
#pragma once
#include <string>

namespace tmnt {

// Part of the card cache's folder name: raise it when the generated text changes.
inline constexpr int kXenos2GlslVersion = 1;

struct XenosGlsl {
  std::string glsl;
  std::string geom;   // vertex shaders: the rectangle-list geometry shader
  std::string inst;   // instancing vertex shaders: the .vert.inst line
  std::string tsize;  // pixel shaders that read TexSize: the .frag.tsize line
  std::string error;  // not empty: not translated, glsl is not usable
};

// name: "shader_<HASH>.vert" or ".frag" (goes into the header comment).
XenosGlsl TranslateXenos(const std::string& disassembly, bool vertex, const std::string& name);

}  // namespace tmnt
