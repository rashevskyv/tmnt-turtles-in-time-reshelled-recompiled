// The engine gives out the Xenos' 10 MB EDRAM (2048 tiles) itself. The level's scene does not fit: depth and three colour
// targets need 2880 tiles. So the engine draws the scene twice (two tiles: 384 and 336 rows), and it throws surfaces out
// to memory and draws them back later. The host has no EDRAM, a target is an ordinary image: here the engine gets 4096
// tiles, the most its 12-bit bases can name (the renderer reads bit 11, see EdramBase in deko3d_backend.cpp).
// The file sdmc:/switch/tmnt/dk_edram_2048 brings the real size back; on the PC: TMNT_EDRAM_2048=1.
#include <rex/hook.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#ifdef __SWITCH__
#include <unistd.h>
#endif

namespace {

bool BigEdram() {
#ifdef __SWITCH__
  static const bool big = access("sdmc:/switch/tmnt/dk_edram_2048", F_OK) != 0;
#else
  static const bool big = std::getenv("TMNT_EDRAM_2048") == nullptr;
#endif
  return big;
}

uint32_t Load(uint8_t* base, uint32_t ea) { return __builtin_bswap32(*reinterpret_cast<uint32_t*>(base + ea)); }
void Store(uint8_t* base, uint32_t ea, uint32_t v) { *reinterpret_cast<uint32_t*>(base + ea) = __builtin_bswap32(v); }

}  // namespace

// (heap, first tile): makes the list of free blocks, one node {u16 first tile, u16 tiles}
REX_EXTERN(__imp__sub_82221528);
REX_HOOK_RAW(sub_82221528) {
  const uint32_t heap = ctx.r3.u32, first = ctx.r4.u32;
  __imp__sub_82221528(ctx, base);
  const bool made = Load(base, heap + 4) == 1 && Load(base, Load(base, heap)) == (first << 16 | (2048 - first));
  if (made && BigEdram()) Store(base, Load(base, heap), first << 16 | (4096 - first));
  std::printf("[nx] guest EDRAM: %s tiles\n", !made ? "unknown list, 2048" : BigEdram() ? "4096" : "2048");
  std::fflush(stdout);
}

// (pass, rectangles {x0, y0, x1, y1}, count): how many tiles the pass needs. Two tiles of at most 2048 fit into 4096 as
// one; with three or more the surfaces might not fit, so those stay as they are.
REX_EXTERN(__imp__sub_82214FD0);
REX_HOOK_RAW(sub_82214FD0) {
  const uint32_t rects = ctx.r4.u32, count = ctx.r5.u32;
  __imp__sub_82214FD0(ctx, base);
  if (!BigEdram() || Load(base, count) != 2) return;
  const uint32_t x1 = Load(base, rects + 24), y1 = Load(base, rects + 28);  // the last tile ends where the pass ends
  Store(base, rects + 0, 0);
  Store(base, rects + 4, 0);
  Store(base, rects + 8, x1);
  Store(base, rects + 12, y1);
  Store(base, count, 1);
}

#ifndef __SWITCH__
// The PC test host counts what the size costs: surfaces thrown out (sub_822186A8) and whole resets (sub_82214CB0).
REX_EXTERN(__imp__sub_822186A8);
REX_HOOK_RAW(sub_822186A8) {
  static uint32_t n = 0;
  if (++n <= 20 || n % 100 == 0) std::printf("[edram] make room #%u: %d tiles\n", n, ctx.r4.s32);
  __imp__sub_822186A8(ctx, base);
}
REX_EXTERN(__imp__sub_82214CB0);
REX_HOOK_RAW(sub_82214CB0) {
  static uint32_t n = 0;
  if (++n <= 20 || n % 100 == 0) std::printf("[edram] reset #%u\n", n);
  __imp__sub_82214CB0(ctx, base);
}
#endif
