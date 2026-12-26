// The main thread's time per guest frame, by phase of the game's main loop (sub_82279648): each direct callee is wrapped
// with a timer (waits included). switch_nx.cpp prints the line every 2 s. It says what a CPU-bound frame is made of:
// sub_82278110 = the simulation steps (ReadGuestClock in src/gpu/deko3d_backend.cpp), sub_82278418 = the actor lists.
// Measurement runs only (file prof). ponytail: diagnostics for the 60 fps work; delete the file when that is done.
#include <rex/hook.h>

#include <switch.h>

#include <algorithm>
#include <cstdio>

extern "C" volatile int rex_nx_waitprof;  // switch_nx.cpp

namespace {

struct Phase {
  const char* name;
  u64 ticks;
  unsigned calls;
};
Phase phases[24];
unsigned phase_count = 0;

struct Timer {
  Phase& phase;
  u64 start = armGetSystemTick();
  explicit Timer(Phase& p) : phase(p) {}
  ~Timer() {
    phase.ticks += armGetSystemTick() - start;
    phase.calls++;
  }
};

Phase& Register(const char* name) {
  Phase& p = phases[phase_count++];
  p.name = name;
  return p;
}

}  // namespace

#define TIMED(f)                               \
  REX_EXTERN(__imp__sub_##f);                  \
  static Phase& phase_##f = Register(#f);      \
  REX_HOOK_RAW(sub_##f) {                      \
    if (!rex_nx_waitprof) return __imp__sub_##f(ctx, base); \
    Timer timer(phase_##f);                    \
    __imp__sub_##f(ctx, base);                 \
  }

TIMED(82358438)
TIMED(824DDC58)
TIMED(824DE5A8)
TIMED(8228E788)
TIMED(82229BE8)
TIMED(823160F0)
TIMED(82278418)
TIMED(82278110)
TIMED(82315D30)
TIMED(82316440)
TIMED(823363E0)
TIMED(822A90C0)
TIMED(823178C0)
TIMED(822F06E0)
TIMED(822786B0)
TIMED(822105F8)
TIMED(82272760)
TIMED(82271E30)
TIMED(82274010)
TIMED(82275B80)
TIMED(8226ACA0)
TIMED(82279318)
TIMED(82553630)
TIMED(82129F58)  // not a callee: the fence wait inside the phases above, for every thread

// Phases of 0.2 ms and more per frame, longest first; clears the counters.
extern "C" void rex_nx_print_guest_phases(unsigned frames) {
  if (!frames) return;
  Phase sorted[24];
  std::copy(phases, phases + phase_count, sorted);
  for (unsigned i = 0; i < phase_count; i++) phases[i].ticks = phases[i].calls = 0;
  std::sort(sorted, sorted + phase_count, [](const Phase& a, const Phase& b) { return a.ticks > b.ticks; });
  char line[1024];
  int n = std::snprintf(line, sizeof(line), "[nx] main loop ms/frame:");
  for (unsigned i = 0; i < phase_count && n < (int)sizeof(line) - 48; i++) {
    const double ms = double(armTicksToNs(sorted[i].ticks)) / 1e6 / frames;
    if (ms < 0.2) break;
    n += std::snprintf(line + n, sizeof(line) - n, " %s %.1f (%u)", sorted[i].name, ms, sorted[i].calls);
  }
  std::printf("%s\n", line);
}
