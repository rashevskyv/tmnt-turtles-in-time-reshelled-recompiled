// The game's compiled shaders (Data/Cache/fxlist_360.fxl) -> the same two files a run dumps per shader
// (shader_<hash>.ucode.bin.<ext> and .ucode.<ext>), so a level nobody traced still has its DKSH.
//   fxl_dump <fxlist_360.fxl> <out dir>      (tools/fxl_dump.sh builds and runs it on Linux)
// A container: be32 flags 0x102A11xx (bit 0 = vertex), virtual size at +4, shader header offset at +24;
// that header starts with the microcode's offset in the physical part and its size in bytes.
// Pixel shaders are final: the game hands them to the GPU byte for byte. Vertex shaders are not: D3D writes
// the vertex declaration into their vfetch instructions first, so their hashes here are never asked for.
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <rex/graphics/pipeline/shader/shader.h>
#include <rex/string/buffer.h>

#include "../src/gpu/ucode_hash.h"

// The one cvar the analyzer reads (flags.cpp would pull in the renderer).
std::string& FLAGS_dump_shaders_storage_() {
  static std::string none;
  return none;
}

static uint32_t be(const std::vector<char>& d, size_t at) {
  uint32_t v = 0;
  for (int i = 0; i < 4; i++) v = v << 8 | (unsigned char)d.at(at + i);
  return v;
}

static void write(const std::string& path, const void* data, size_t size) {
  FILE* fp = std::fopen(path.c_str(), "wb");
  if (!fp || std::fwrite(data, 1, size, fp) != size) { std::perror(path.c_str()); std::exit(1); }
  std::fclose(fp);
}

int main(int argc, char** argv) {
  if (argc != 3) { std::fprintf(stderr, "fxl_dump <fxlist_360.fxl> <out dir>\n"); return 1; }
  std::ifstream in(argv[1], std::ios::binary);
  std::vector<char> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  int found = 0;
  for (size_t at = 0; at + 36 <= d.size(); at++) {
    const uint32_t flags = be(d, at);
    if ((flags & ~1u) != 0x102A1100) continue;
    const size_t header = at + be(d, at + 24);
    const size_t code = at + be(d, at + 4) + be(d, header), bytes = be(d, header + 4);
    if (!bytes || bytes % 4 || code + bytes > d.size()) { std::fprintf(stderr, "bad container at %zx\n", at); return 1; }
    std::vector<uint32_t> words(bytes / 4);
    std::memcpy(words.data(), d.data() + code, bytes);
    const auto type = flags & 1 ? rex::graphics::xenos::ShaderType::kVertex : rex::graphics::xenos::ShaderType::kPixel;
    rex::graphics::Shader shader(type, rex::graphics::tmnt::UcodeHash(words.data(), (uint32_t)words.size()), words.data(), words.size());
    rex::string::StringBuffer buffer;
    shader.AnalyzeUcode(buffer);
    char name[64];
    const char* ext = flags & 1 ? "vert" : "frag";
    std::snprintf(name, sizeof(name), "/shader_%016llX.ucode.", (unsigned long long)shader.ucode_data_hash());
    write(argv[2] + std::string(name) + "bin." + ext, shader.ucode_data().data(), bytes);
    write(argv[2] + std::string(name) + ext, shader.ucode_disassembly().data(), shader.ucode_disassembly().size());
    found++;
  }
  std::printf("%d containers\n", found);
  return found ? 0 : 1;
}
