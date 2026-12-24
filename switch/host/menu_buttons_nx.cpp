// The pad map (input/nx_input_driver.cpp) is by position, as on the 360 pad: Switch B = 360 A, Switch A = 360 B. A fight
// reads it that way. In a menu the Switch's rule holds: A confirms, B cancels (the user's word, 2026-12-25). So the
// engine's readers "just pressed" and "just released" swap A and B when a menu asks, known by the return address.
// Every FIRE movie menu gets its buttons through sub_822E74D0; a few scripts of TMNT_r ask by themselves.
// The engine's own confirm/cancel swap (a callback at game + 0x2F6BC, empty on the 360) stays empty: with it the game would
// also load the PS3 button pictures (sub_82276FC8), and script 87598AB8 would swap twice.
// Needs ctx.lr at the calls: a codegen flag that drops the lr stores (elide_lr_stores) breaks this without a sound.
#include <rex/hook.h>

#include <cstdint>

#ifndef __SWITCH__
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <utility>
#endif

namespace {

// The engine's masks: A = 1, B = 2.
constexpr uint32_t SwapAB(uint32_t mask) { return (mask & ~3u) | (mask & 1u) << 1 | (mask & 2u) >> 1; }
static_assert(SwapAB(1) == 2 && SwapAB(2) == 1 && SwapAB(3) == 3 && SwapAB(0x20F) == 0x20F && SwapAB(0x204) == 0x204);

constexpr struct {
  uint32_t begin, end;
} kMenus[] = {
    {0x822E74D0, 0x822E76B8},  // the buttons of the FIRE movies
    {0x87598AB8, 0x87599008},  // the hero choice of a player in the level's HUD
    {0x875CAC08, 0x875CB6E0},  // the pause menu script
    {0x876B44A8, 0x876B47F8},  // "A or START goes on" between two levels
};

constexpr bool IsMenu(uint32_t lr) {
  for (const auto& m : kMenus) {
    if (lr > m.begin && lr < m.end) return true;
  }
  return false;
}
static_assert(IsMenu(0x822E7534) && IsMenu(0x822E75EC) && !IsMenu(0x8754C100));

inline uint32_t Mask(uint32_t lr, uint32_t mask) {
#ifndef __SWITCH__  // the PC test host: its keyboard means 360 buttons, and the test wants to see who asks
  static const bool on = std::getenv("TMNT_MENU_AB") != nullptr;
  if (!on) return mask;
#endif
  return IsMenu(lr) ? SwapAB(mask) : mask;
}

inline void Trace([[maybe_unused]] const char* what, [[maybe_unused]] uint32_t lr, [[maybe_unused]] uint32_t mask,
                  [[maybe_unused]] uint32_t hit) {
#ifndef __SWITCH__
  static std::mutex mutex;
  static std::set<std::pair<uint32_t, uint32_t>> seen;
  std::lock_guard<std::mutex> lock(mutex);
  if (!seen.insert({lr, mask}).second && !hit) return;
  std::printf("[buttons] %s from %08X mask %04X%s%s\n", what, lr, mask, IsMenu(lr) ? " menu" : "", hit ? " HIT" : "");
  std::fflush(stdout);
#endif
}

}  // namespace

// (pad, mask) -> 1 when a button of the mask went down in this frame
REX_EXTERN(__imp__sub_824BE7F8);
REX_HOOK_RAW(sub_824BE7F8) {
  const uint32_t lr = uint32_t(ctx.lr), mask = ctx.r4.u32;
  ctx.r4.u64 = Mask(lr, mask);
  __imp__sub_824BE7F8(ctx, base);
  Trace("pressed", lr, mask, ctx.r3.u32);
}

// (pad, mask) -> 1 when a button of the mask went up in this frame
REX_EXTERN(__imp__sub_824BE880);
REX_HOOK_RAW(sub_824BE880) {
  const uint32_t lr = uint32_t(ctx.lr), mask = ctx.r4.u32;
  ctx.r4.u64 = Mask(lr, mask);
  __imp__sub_824BE880(ctx, base);
  Trace("released", lr, mask, ctx.r3.u32);
}
