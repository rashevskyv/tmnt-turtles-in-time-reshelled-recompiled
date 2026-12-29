// Guest functions that cost the main thread more than their work: the C library's memcpy (2.7 % of a fight frame on the
// console: 700 lines of loops, a byte swap and a dirty mark for every store) and XInputGetState (0.9 %: 11 calls a frame
// through the SDK's device list and its locks), two walks over cold lists, and the parallel update of the characters.
#include <rex/hook.h>

#include <unistd.h>
#include <initializer_list>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#ifdef __SWITCH__
extern "C" void rex_nx_mark_range(uint32_t guest, uint32_t length);  // memory_nx.cpp: pages the GPU side must look at again
extern "C" volatile int rex_nx_waitprof;  // switch_nx.cpp: the file sdmc:/switch/tmnt/prof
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

// Walks over lists of pointers. Each element is one or more loads from memory that is not in a cache, and the game does them one after
// the other: about 1.5 ms of a fight frame stand at a dozen such loads (stacks of 0.168 on the console). Here the next elements are
// asked for early. Off, to compare: file sdmc:/switch/tmnt/nowalks (PC: TMNT_WALK_OFF).
static bool WalksOff() {
#ifdef __SWITCH__
  static const bool off = access("sdmc:/switch/tmnt/nowalks", F_OK) == 0;
#else
  static const bool off = std::getenv("TMNT_WALK_OFF") != nullptr;
#endif
  return off;
}
static uint32_t Word(uint8_t* base, uint32_t ea) {
  uint32_t v;
  std::memcpy(&v, Host(base, ea), 4);
  return __builtin_bswap32(v);
}
static void SetWord(uint8_t* base, uint32_t ea, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(Host(base, ea), &v, 4);
  if (ea >= 0xA0000000u) rex_nx_mark_range(ea, 4);
}
static void Soon(uint8_t* base, uint32_t ea) { __builtin_prefetch(Host(base, ea)); }

// The engine's list of pointers: {array, step, -, count}. The game's own loop follows.
static void SoonAll(uint8_t* base, uint32_t list, std::initializer_list<uint32_t> fields) {
  if (WalksOff()) return;
  const uint32_t at = Word(base, list), step = Word(base, list + 4), count = Word(base, list + 12);
  for (uint32_t i = 0; i < count; i++)
    for (const uint32_t field : fields) Soon(base, Word(base, at + i * step) + field);
}
REX_EXTERN(__imp__sub_822A5560);
REX_HOOK_RAW(sub_822A5560) {  // (owner): asks every element whether it has parts, 37 lists of 40 a frame
  SoonAll(base, ctx.r3.u32 + 76, {52});
  __imp__sub_822A5560(ctx, base);
}
REX_EXTERN(__imp__sub_82271050);
REX_HOOK_RAW(sub_82271050) {  // (scene, list, camera): what is near enough
  SoonAll(base, ctx.r4.u32, {4});
  __imp__sub_82271050(ctx, base);
}
REX_EXTERN(__imp__sub_8226B2B8);
REX_HOOK_RAW(sub_8226B2B8) {  // (game): the nodes that moved, for the renderer
  SoonAll(base, ctx.r3.u32 + 0x29760, {24, 116, 144});
  __imp__sub_8226B2B8(ctx, base);
}

// (physics scene, 0 = to PhysX or 1 = from it, flags): one call for each actor, 231 of them, twice a frame. What a call reads:
// actor -> its data (+4) -> node (+24) and shape (+32) -> the node's matrix. The getters are PhysX' own: only the known ones.
REX_EXTERN(__imp__sub_823145A0);
REX_HOOK_RAW(sub_823145A0) {
  if (WalksOff()) return __imp__sub_823145A0(ctx, base);
  const uint32_t scene = ctx.r3.u32 ? Word(base, ctx.r3.u32 + 4) : 0;
  const auto walk = [&](uint32_t list) {
    const uint32_t at = Word(base, list), count = (Word(base, list + 4) - at) / 4;
    const auto data = [&](uint32_t i) { return Word(base, Word(base, at + 4 * i) + 4); };
    constexpr uint32_t kStep = 3;
    for (uint32_t i = 0; i < count + 3 * kStep; i++) {
      if (i < count) Soon(base, Word(base, at + 4 * i) + 4);
      if (i - kStep < count) Soon(base, data(i - kStep) + 24);
      if (i - 2 * kStep < count)
        if (const uint32_t d = data(i - 2 * kStep)) {
          Soon(base, Word(base, d + 24));
          Soon(base, Word(base, d + 32) + 68);
        }
      if (i - 3 * kStep < count)
        if (const uint32_t d = data(i - 3 * kStep))
          if (const uint32_t node = Word(base, d + 24)) {
            const uint32_t matrix = Word(base, node);
            Soon(base, matrix + 64);
            Soon(base, matrix + 104);
            Soon(base, matrix + 128);
          }
    }
  };
  if (scene && Word(base, Word(base, scene) + 252) == 0x8276C2A0) {
    walk(scene + 752);
    if (!(ctx.r5.u32 & 0x10)) walk(scene + 932);
  }
  __imp__sub_823145A0(ctx, base);
}

// (node, only the children): a node moved, so its matrix and those of everything below it are old (0x08000000 in the flags at +24).
// Children: node +12 -> {array, count}; a child whose link (+8 -> +8) has 0x10000 does not follow its parent.
constexpr uint32_t kOld = 0x08000000, kGame = 0x82AB2C24, kOldCount = 0x2B7D8;
REX_EXTERN(sub_82120028);
REX_EXTERN(sub_8226A8B8);
static uint32_t MarkOld(PPCContext& ctx, uint8_t* base, uint32_t node, bool children_only, bool count_only) {
  uint32_t marked = 0;
  if (!children_only) {
    if (Word(base, node + 24) & kOld) return 0;
    marked = 1;
    if (!count_only) {
      ctx.r3.u64 = node;
      ctx.r4.u64 = 2;
      if ((Word(base, node + 144) & 2) == 0) sub_82120028(ctx, base);
      if (Word(base, node + 140) && !(Word(base, node + 24) & 0x40)) {
        ctx.r3.u64 = Word(base, kGame);
        ctx.r4.u64 = node;
        sub_8226A8B8(ctx, base);
      }
      SetWord(base, node + 24, Word(base, node + 24) | kOld);
      const uint32_t counter = Word(base, kGame) + kOldCount;
      SetWord(base, counter, Word(base, counter) + 1);
    }
  }
  const uint32_t children = Word(base, node + 12);
  if (!children) return marked;
  const uint32_t array = Word(base, children), count = Word(base, children + 4);
  for (uint32_t first = 0; first < count; first += 8) {
    const uint32_t end = first + 8 < count ? first + 8 : count;
    const uint32_t early = count > 2 ? end : first;  // one or two children (six nodes of seven): nothing to win
    for (uint32_t i = first; i < early; i++) Soon(base, Word(base, array + 4 * i) + 24);
    for (uint32_t i = first; i < early; i++) {
      const uint32_t child = Word(base, array + 4 * i);
      if (Word(base, child + 24) & kOld) continue;
      Soon(base, child + 140);
      Soon(base, Word(base, child + 8) + 8);
      Soon(base, Word(base, child + 12));
    }
    for (uint32_t i = first; i < end; i++) {
      const uint32_t child = Word(base, array + 4 * i);
      if (Word(base, child + 24) & kOld) continue;  // four of five are: the game looks at the link first, one more slow load
      if (!(Word(base, Word(base, child + 8) + 8) & 0x10000)) marked += MarkOld(ctx, base, child, false, count_only);
    }
  }
  return marked;
}
REX_EXTERN(__imp__sub_82271E68);
REX_HOOK_RAW(sub_82271E68) {
  if (WalksOff()) return __imp__sub_82271E68(ctx, base);
  const uint32_t node = ctx.r3.u32;
  const bool children_only = ctx.r4.u32 != 0;
#ifndef __SWITCH__
  // TMNT_WALK_CHECK=1: the same walk counts what it would mark, then the guest's own code marks, and the counts must agree.
  static const bool check = std::getenv("TMNT_WALK_CHECK") != nullptr;
  static thread_local bool inside = false;
  static thread_local uint32_t marks;
  if (check) {
    if (!children_only && !(Word(base, node + 24) & kOld)) marks++;
    if (inside) return __imp__sub_82271E68(ctx, base);
    static uint64_t calls = 0, nodes = 0, bad = 0;
    const uint32_t want = MarkOld(ctx, base, node, children_only, true);
    marks = !children_only && !(Word(base, node + 24) & kOld);
    inside = true;
    __imp__sub_82271E68(ctx, base);
    inside = false;
    if (marks != want && ++bad < 20) std::printf("[walk] nodes DIFFERENT: %u, the game marks %u\n", want, marks);
    nodes += want;
    if (++calls % 20000 == 0) std::printf("[walk] nodes: %llu calls, %llu nodes, %llu different\n", (unsigned long long)calls, (unsigned long long)nodes, (unsigned long long)bad);
    return;
  }
#endif
  ctx.r1.u32 -= 112;  // the game's own frame here: what is called below writes its arguments into its caller's
  MarkOld(ctx, base, node, children_only, false);
  ctx.r1.u32 += 112;
}

// The game updates its characters in parallel (sub_82364A50: pool r4, item list r5, count r6): the list is cut into as many equal
// parts as there are threads (two workers and the caller), and the caller spins until the last part is done, about 0.7 ms a swap in
// a fight, because the parts do not cost the same. Now every thread takes the next item when it is free, and the caller sleeps
// after 20 us: it has core 0 and a higher priority, so its spinning kept a preempted worker off that core.
// Measured only, never in a normal run: with the file prof both ways take turns, 64 calls each, and the log compares them. Before it
// may stay on: a character that hangs on another one refreshes that one's bones (sub_82272760 walks up the parents). The game's parts
// keep two neighbours of the list in order, this does not.
static uint32_t Get(uint8_t* base, uint32_t ea) { return __builtin_bswap32(__atomic_load_n(reinterpret_cast<uint32_t*>(Host(base, ea)), __ATOMIC_ACQUIRE)); }
static void Put(uint8_t* base, uint32_t ea, uint32_t v) {  // the guest's stack only: the GPU never reads it, no dirty mark
  __atomic_store_n(reinterpret_cast<uint32_t*>(Host(base, ea)), __builtin_bswap32(v), __ATOMIC_RELEASE);
}
constexpr uint32_t kJob = 0x823649F8, kNextItem = 0xFFFFFFFFu;  // the job function, and the argument that means "take the next item"
static struct { std::atomic<uint32_t> next; uint32_t items, count; } item_loop;  // one caller, once a frame: sub_82278298

REX_EXTERN(__imp__sub_823649F8);  // (job = {items, count}): calls the method at +52 of every item's table
REX_HOOK_RAW(sub_823649F8) {
  if (ctx.r3.u32 != kNextItem) return __imp__sub_823649F8(ctx, base);
  const uint32_t sp = ctx.r1.u32, job = sp - 112 + 80;
  const uint64_t lr = ctx.lr;
  Put(base, sp - 112, sp);
  ctx.r1.u32 = sp - 112;
  for (uint32_t i; (i = item_loop.next.fetch_add(1, std::memory_order_relaxed)) < item_loop.count;) {
    Put(base, job, item_loop.items + 4 * i);
    Put(base, job + 4, 1);
    ctx.r3.u64 = job;
    __imp__sub_823649F8(ctx, base);
  }
  ctx.r1.u32 = sp;
  ctx.lr = lr;
}

REX_EXTERN(sub_824D9760);  // (pool, {function, argument}): one more job, wakes a worker
REX_EXTERN(sub_824D97E0);  // (pool): runs jobs until the queue is empty
static void NextItemLoop(PPCContext& ctx, uint8_t* base) {
  const uint32_t pool = ctx.r4.u32, sp = ctx.r1.u32, job = sp - 176 + 80;
  const uint64_t lr = ctx.lr;
  item_loop.items = ctx.r5.u32;
  item_loop.count = ctx.r6.u32;
  item_loop.next.store(0, std::memory_order_release);
  Put(base, sp - 176, sp);
  ctx.r1.u32 = sp - 176;
  for (uint32_t left = Get(base, pool + 144) + 1; left; left--) {
    Put(base, job, kJob);
    Put(base, job + 4, kNextItem);
    ctx.r3.u64 = pool;
    ctx.r4.u64 = job;
    sub_824D9760(ctx, base);
  }
  while (int32_t(Get(base, pool + 4)) > 0) {
    ctx.r3.u64 = pool;
    sub_824D97E0(ctx, base);
  }
  using namespace std::chrono_literals;
  const auto start = std::chrono::steady_clock::now();
  while (int32_t(Get(base, pool + 12)) > 0)
    if (std::chrono::steady_clock::now() - start > 20us) std::this_thread::sleep_for(20us);
  ctx.r1.u32 = sp;
  ctx.lr = lr;
}

REX_EXTERN(__imp__sub_82364A50);
REX_HOOK_RAW(sub_82364A50) {
#ifdef __SWITCH__
  static const bool compare = rex_nx_waitprof;
#else
  static const bool compare = std::getenv("TMNT_LOOP_COMPARE") != nullptr;
#endif
  if (!compare) return __imp__sub_82364A50(ctx, base);
  static unsigned calls = 0, n[2];
  static double ms[2];
  static uint64_t items = 0;
  const uint32_t count = ctx.r6.u32;
  const bool mine = count > 1 && !(calls & 64);
  const auto start = std::chrono::steady_clock::now();
  mine ? NextItemLoop(ctx, base) : __imp__sub_82364A50(ctx, base);
  if (count > 1 && (calls & 63) > 1) {
    ms[mine] += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    n[mine]++;
    items += count;
  }
  if (++calls % 512 || !n[0] || !n[1]) return;
  std::printf("[loop] characters: %.1f a call, in equal parts %.3f ms, one by one %.3f ms (means of %u and %u calls)\n", double(items) / (n[0] + n[1]),
              ms[0] / n[0], ms[1] / n[1], n[0], n[1]);
  ms[0] = ms[1] = items = n[0] = n[1] = 0;
}

// The movie reader has a pool with one worker, and the game queues one job {sub_821D66B0, movie + 244} for it at each frame call. In PC
// runs that draw from the first swap two waits of the game did not end: the worker slept while a job was queued (cause not found), or
// no job was queued while the buffer was short. Not seen on the console. So both waits are done here first: the worker is woken again
// after 100 ms, and a missing job is queued.
REX_EXTERN(sub_824F0188);  // (pool): sets the event its worker sleeps on

// Wakes the pool's worker, or queues the job of `movie`. The caller's registers stay.
static void Nudge(PPCContext& ctx, uint8_t* base, uint32_t pool, uint32_t movie) {
  const auto r3 = ctx.r3, r4 = ctx.r4, r5 = ctx.r5;
  const uint32_t sp = ctx.r1.u32;
  const uint64_t lr = ctx.lr;
  ctx.r1.u32 = sp - 176;
  Put(base, sp - 176, sp);
  ctx.r3.u64 = pool;
  if (movie) {
    Put(base, sp - 96, 0x821D66B0);
    Put(base, sp - 92, movie + 244);
    ctx.r4.u64 = sp - 96;
    sub_824D9760(ctx, base);
  } else {
    sub_824F0188(ctx, base);
  }
  static unsigned n;
  if (n++ < 8) std::printf("[movie] the game waits: %s\n", movie ? "no job is queued, one more" : "a job is queued, the worker is woken again");
  ctx.r1.u32 = sp;
  ctx.r3 = r3, ctx.r4 = r4, ctx.r5 = r5;
  ctx.lr = lr;
}

REX_EXTERN(__imp__sub_82204450);
REX_HOOK_RAW(sub_82204450) {  // (file, destination, bytes): the next bytes of the movie
  const uint32_t movie = Get(base, 0x82B06E6C), need = ctx.r5.u32;
  if (movie && Get(base, movie + 292) && Get(base, movie + 304) && Get(base, movie + 308)) {
    using Clock = std::chrono::steady_clock;
    const uint32_t pool = Get(base, movie + 308);
    // Signed, as the game compares: at the start `loaded` (+296) is 0 and `position` (+160) is past the header.
    auto more = [&] { return int32_t(Get(base, movie + 296) - Get(base, movie + 160) - need) < 0 && Get(base, movie + 296) < Get(base, movie + 252); };
    for (auto due = Clock::now() + std::chrono::milliseconds(100); more(); std::this_thread::sleep_for(std::chrono::milliseconds(1))) {
      const bool none = !Get(base, pool + 12);
      if (!none && (Clock::now() < due || !Get(base, pool + 4))) continue;  // the worker is reading
      Nudge(ctx, base, pool, none ? movie : 0);
      due = Clock::now() + std::chrono::milliseconds(100);
    }
  }
  __imp__sub_82204450(ctx, base);
}

REX_EXTERN(__imp__sub_821D6A58);
REX_HOOK_RAW(sub_821D6A58) {  // (movie, ...): the close waits until the pool has no job
  using Clock = std::chrono::steady_clock;
  const uint32_t pool = Get(base, ctx.r3.u32 + 308);
  for (auto due = Clock::now() + std::chrono::milliseconds(100); pool && int32_t(Get(base, pool + 12)) > 0; std::this_thread::sleep_for(std::chrono::milliseconds(1))) {
    if (Clock::now() < due || !Get(base, pool + 4)) continue;
    Nudge(ctx, base, pool, 0);
    due = Clock::now() + std::chrono::milliseconds(100);
  }
  __imp__sub_821D6A58(ctx, base);
}
