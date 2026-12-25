// Two guest functions that cost the main thread more than their work: the C library's memcpy (2.7 % of a fight frame on the
// console: 700 lines of loops, a byte swap and a dirty mark for every store) and XInputGetState (0.9 %: 11 calls a frame
// through the SDK's device list and its locks).
#include <rex/hook.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef __SWITCH__
extern "C" void rex_nx_mark_range(uint32_t guest, uint32_t length);  // memory_nx.cpp: pages the GPU side must look at again
#else
static void rex_nx_mark_range(uint32_t, uint32_t) {}  // the PC sees writes by page protection
#endif
// Every view is a real mapping, on the Switch and on Linux: the 0xE0000000 view's 4 KB are in the mapping, not in the address.
static uint8_t* Host(uint8_t* base, uint32_t ea) { return base + ea; }

#ifndef __SWITCH__
// TMNT_MEMCPY_CHECK=1: the guest's own code copies too, and the bytes and the return value must be the same.
static void Check(PPCContext& ctx, uint8_t* base, PPCFunc* guest) {
  static uint64_t calls, bytes, bad, in_front, by_size[33];
  const uint32_t to = ctx.r3.u32, n = ctx.r5.u32, stack = ctx.r1.u32;
  const std::vector<uint8_t> want(Host(base, ctx.r4.u32), Host(base, ctx.r4.u32) + n);
  const std::vector<uint8_t> around(Host(base, to) - 128, Host(base, to));  // no cache line in front is cleared
  guest(ctx, base);
  if (std::memcmp(Host(base, to), want.data(), n) || ctx.r3.u32 != to)
    if (++bad < 20) std::printf("[memcpy] DIFFERENT: %08X <- %u bytes, returns %08X\n", to, n, ctx.r3.u32);
  // The guest's code writes its own r3 below the stack pointer: not next to a buffer of the caller's frame.
  if (to - stack > 256 && std::memcmp(Host(base, to) - 128, around.data(), 128))
    if (++in_front < 20) {
      uint32_t k = 0;
      while (Host(base, to)[int(k) - 128] == around[k]) k++;
      std::printf("[memcpy] in front of %08X (%u bytes, r1 %08X): byte %d changed, %02X to %02X\n", to, n, stack, int(k) - 128, around[k],
                  Host(base, to)[int(k) - 128]);
    }
  bytes += n;
  by_size[n ? 32 - __builtin_clz(n) : 0]++;
  if (++calls % 200000) return;
  std::printf("[memcpy] %llu calls, %llu MB, %llu different, %llu changed in front; calls below 2^k bytes:", (unsigned long long)calls, (unsigned long long)(bytes >> 20),
              (unsigned long long)bad, (unsigned long long)in_front);
  for (int k = 0; k <= 32; k++) if (by_size[k]) std::printf(" %d:%llu", k, (unsigned long long)by_size[k]);
  std::printf("\n");
  std::fflush(stdout);
}
#endif

REX_EXTERN(__imp__sub_825109C0);
REX_HOOK_RAW(sub_825109C0) {
  const uint32_t to = ctx.r3.u32, from = ctx.r4.u32, n = ctx.r5.u32;
  if (to - from < n || from - to < n) return __imp__sub_825109C0(ctx, base);  // overlap: whatever the guest's loops do
#ifndef __SWITCH__
  static const bool check = std::getenv("TMNT_MEMCPY_CHECK") != nullptr;
  if (check) return Check(ctx, base, __imp__sub_825109C0);
#endif
  std::memcpy(Host(base, to), Host(base, from), n);
  rex_nx_mark_range(to, n);
}

// (user, X_INPUT_STATE*): the answer stays good for 2 ms, so only a press shorter than that can be missed. An error leaves the
// guest's buffer alone, as the SDK does.
REX_EXTERN(__imp__sub_826EF030);
REX_HOOK_RAW(sub_826EF030) {
  using Clock = std::chrono::steady_clock;
  struct Answer { Clock::time_point at; uint32_t result; uint8_t state[16]; };
  static thread_local Answer answers[4];
  const uint32_t user = ctx.r3.u32, out = ctx.r4.u32;
  if (user >= 4 || !out) return __imp__sub_826EF030(ctx, base);
  Answer& a = answers[user];
  const auto now = Clock::now();
  if (now - a.at < std::chrono::milliseconds(2)) {
    if (!a.result) {
      std::memcpy(Host(base, out), a.state, sizeof(a.state));
      rex_nx_mark_range(out, sizeof(a.state));
    }
    ctx.r3.u64 = a.result;
    return;
  }
  __imp__sub_826EF030(ctx, base);
  a.result = ctx.r3.u32;
  std::memcpy(a.state, Host(base, out), sizeof(a.state));
  a.at = now;
}
