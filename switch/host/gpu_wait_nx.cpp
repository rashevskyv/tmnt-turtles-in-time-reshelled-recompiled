// The guest's D3D library waits for the GPU by polling: every such loop (the fence wait sub_82129F58 and five others) calls
// sub_82123950 once per round, which is 32 db16cyc hints (no-ops after recompiling) and a hang check. The main thread
// burned a whole core there, and the "CPU" number of the counter showed the wait as work.
// Now: poll at full speed for the first 30 us of a wait, then sleep 50 us a round, and count the time as waited.
// The GPU command thread writes the fence, so nothing depends on this thread being awake.
#include <rex/hook.h>

#include <chrono>
#include <cstdint>
#include <thread>

#ifdef __SWITCH__
extern "C" void rex_nx_waited_add(uint64_t ticks);  // switch_nx.cpp, armGetSystemTick units
#endif

REX_EXTERN(__imp__sub_82123950);
REX_HOOK_RAW(sub_82123950) {
  using namespace std::chrono_literals;
  using Clock = std::chrono::steady_clock;
  static thread_local Clock::time_point wait_start, last_round;
  const auto entry = Clock::now();
  // Rounds of one wait follow each other within microseconds; a longer gap is a new wait. 100 us leaves room for a slow
  // loop body on the console: a gap taken for a new wait every round would mean no sleep at all.
  if (entry - last_round > 100us) wait_start = entry;
  __imp__sub_82123950(ctx, base);
  if (ctx.r3.u32 && entry - wait_start > 30us) std::this_thread::sleep_for(50us);
  last_round = Clock::now();
#ifdef __SWITCH__
  rex_nx_waited_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(last_round - entry).count()) * 12 / 625);
#endif
}
