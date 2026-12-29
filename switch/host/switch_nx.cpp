// Nintendo Switch (libnx) start-up for the tmnt port: the log on the SD card, the clocks, the exit
// path and the crash report. Everything lives in sdmc:/switch/tmnt/. Adapted from the N64 port's
// host/switch/switch_nx.cpp (rashevskyv/CBFD-Recompiled, branch switch).
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <exception>
#include <iterator>
#include <malloc.h>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

#include <switch.h>

#include "tmnt_version.h"  // written by switch/build.sh: TMNT_VERSION, TMNT_BUILD_UTC

extern "C" {
// libnx's own exit (init.c): __appExit (userAppExit, then the services), then the function from
// envGetExitFuncPtr. No static destructors.
[[noreturn]] void __libnx_exit(int rc);
// The NRO's load address: _start, the first instruction (ELF address 0). Not __start__, which is an
// absolute 0 that is not relocated (the Xbox port). Crash addresses are given relative to it.
void _start(void);
// __libnx_exception_handler runs on this stack when a thread faults.
alignas(16) u8 __nx_exception_stack[0x4000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
// Report crashes even when a debugger is attached.
u32 __nx_exception_ignoredebug = 1;
// nvdrv's transfer memory: libnx gives 8 MB; the N64 port needed 32 MB on hardware.
u32 __nx_nv_transfermem_size = 0x2000000;
// membench_nx.cpp
void rex_nx_membench(void);
// memory_nx.cpp: the RAM behind the guest memory, taken first; the physical (0xA0000000) block.
void rex_nx_reserve_pool(void);
const uint8_t* rex_nx_physical_base(void);
unsigned rex_nx_release_memory(void);
// code_blocks_nx.cpp: the hot functions on 2 MB pages, and back again for hbloader.
void rex_nx_code_blocks(void);
bool rex_nx_code_blocks_undo(void);
const char* rex_nx_code_blocks_status(void);
// libnx's heap bounds (newlib.c).
extern char* fake_heap_start;
extern char* fake_heap_end;
// Counted by the SDK's command processor (sdk-edits.py, WAIT_REG_MEM), printed every 2 s here.
volatile uint64_t rex_nx_wait_polls = 0, rex_nx_wait_sleep_ms = 0, rex_nx_wait_yields = 0, rex_nx_wait_slept_ticks = 0;
// WAIT_REG_MEM polls spin this long (ticks at 19.2 MHz) before the 1 ms sleeps: file sdmc:/switch/tmnt/cpspin_us, default 300.
volatile uint64_t rex_nx_cp_spin_ticks = 0;
// The sleep of an unmet WAIT_REG_MEM poll after the spin (microseconds): file sdmc:/switch/tmnt/cpsleep_us, default 100
// (the SDK capped it at 1 ms). The guest's main thread waits for the command processor to pass these packets (console
// 0.187: 8 sleeping polls per frame), so the sleep is latency on the frame's critical path. Eden 0.231: 1000 -> 100 us
// took the stage from 35.5 to 37.9 fps and the frames under 17 ms from 29% to 39%.
volatile uint64_t rex_nx_cp_sleep_us = 100;
void rex_nx_wait_report(void);  // threading_switch.cpp (sdk-edits): per-object wait profile
void rex_nx_rm_spin_enable(int on);  // switch_compat.c: recursive mutexes without the kernel hand-off
extern volatile unsigned long long rex_nx_rm_contended, rex_nx_rm_sleeps, rex_nx_rm_yields;
// Counted by the SDK's multi-object wait (threading_switch.cpp): calls, and waits that ended by the 20 ms cap.
volatile unsigned long long rex_nx_multi_waits = 0, rex_nx_multi_timeouts = 0;
// Spin before a plain wait sleeps (sdk-edits, PosixConditionBase::Wait): nanoseconds, file sdmc:/switch/tmnt/waitspin_us.
volatile unsigned long long rex_nx_wait_spin_ns = 30000, rex_nx_wait_spin_hits = 0, rex_nx_wait_spin_misses = 0;
// The wait profile (threading_switch.cpp: two global mutexes on every wait and signal) and the PC sampler (it
// pauses the busy threads 100 times a second): only with the file sdmc:/switch/tmnt/prof.
volatile int rex_nx_waitprof = 0;
// memory_nx.cpp: dirty-page flushes asked by the command processor.
extern volatile uint64_t rex_nx_flush_calls, rex_nx_flush_pages;
}

namespace {

const char* const kDataDir = "sdmc:/switch/tmnt";

Thread log_flush_thread;
volatile bool log_flush_running = false;

// CPU 1785 MHz (the highest), GPU 768 MHz (docked's rate), memory 1600 MHz, as the Xbox ports do.
// The old rates come back on exit.
struct Clock {
    const char* name;
    PcvModuleId module;
    u32 wanted;
    ClkrstSession session;
    bool open;
    u32 old;
    volatile u32 set;
    bool lowered;  // keep_clocks found it below `set` at its last check
};
Clock clocks[] = {
    {"CPU", PcvModuleId_CpuBus, 1785000000},
    {"GPU", PcvModuleId_GPU, 768000000},
    {"memory", PcvModuleId_EMC, 1600000000},
};
bool clkrst_up = false;
// sys-clk runs (Kefir's vanilla build: it sets only the modules its profile names, every tick).
bool sysclk = false;

// Is another process serving this name? (sys-clk's own check.)
bool service_running(const char* name) {
    Handle handle;
    const Result rc = smRegisterService(&handle, smEncodeName(name), false, 1);
    if (R_SUCCEEDED(rc)) {
        smUnregisterService(smEncodeName(name));
        svcCloseHandle(handle);
        return false;
    }
    return rc == MAKERESULT(21, 4);
}

void raise_clocks() {
    // Horizon OC puts stock rates back every tick; fighting it froze consoles (NFSU2's port).
    if (service_running("hoc:clk")) {
        std::printf("[clock] Horizon OC is running: the clocks are left to it\n");
        return;
    }
    // Kefir's sys-clk leaves alone the modules its profile does not name, so the game sets its rates as without
    // it (HCU 0.330 left them to sys-clk: GPU 307 MHz, 20 FPS). A module the profile names goes to the profile
    // (keep_clocks).
    sysclk = service_running("sys:clk");
    if (sysclk) std::printf("[clock] sys-clk is running: the game sets its clocks, a sys-clk profile wins over them\n");
    if (!hosversionAtLeast(8, 0, 0) || R_FAILED(clkrstInitialize())) {
        std::printf("[clock] no clkrst: the clocks are unchanged\n");
        return;
    }
    clkrst_up = true;
    for (Clock& clock : clocks) {
        if (R_FAILED(clkrstOpenSession(&clock.session, clock.module, 3))) {
            std::printf("[clock] no clkrst session for the %s: unchanged\n", clock.name);
            continue;
        }
        clock.open = true;
        clkrstGetClockRate(&clock.session, &clock.old);
        // Never lower a rate (docked memory, or someone else's overclock).
        const Result rc = clock.old < clock.wanted ? clkrstSetClockRate(&clock.session, clock.wanted) : 0;
        u32 now = 0;
        clkrstGetClockRate(&clock.session, &now);
        clock.set = now;
        std::printf("[clock] %s %u -> %u MHz%s\n", clock.name, clock.old / 1000000, now / 1000000,
                    R_FAILED(rc) ? " (refused)" : "");
    }
    std::printf("[clock] the game set CPU %u, GPU %u, memory %u MHz\n", clocks[0].set / 1000000,
                clocks[1].set / 1000000, clocks[2].set / 1000000);
}

// HOME, docking and sleep put the system's clocks back: set ours again.
void keep_clocks() {
    for (Clock& clock : clocks) {
        u32 now = 0;
        if (clock.set == 0 || R_FAILED(clkrstGetClockRate(&clock.session, &now)) || now >= clock.set) {
            clock.lowered = false;
            continue;
        }
        // sys-clk: lower again 2 s after our re-set = its profile (it sets it every tick). The profile wins; the
        // old rate does not come back on exit either.
        if (sysclk && clock.lowered) {
            std::printf("[clock] %s held at %u MHz by a sys-clk profile: left to it\n", clock.name, now / 1000000);
            clock.set = clock.old = 0;
            continue;
        }
        clock.lowered = true;
        clkrstSetClockRate(&clock.session, clock.set);
        std::printf("[clock] %s was put back to %u MHz: set to %u MHz again\n", clock.name, now / 1000000,
                    clock.set / 1000000);
    }
}

void restore_clocks() {
    if (!clkrst_up) {
        return;
    }
    for (Clock& clock : clocks) {
        if (clock.open) {
            if (clock.old != 0 && clock.set != clock.old) {
                clkrstSetClockRate(&clock.session, clock.old);
            }
            clkrstCloseSession(&clock.session);
        }
    }
    clkrstExit();
    clkrst_up = false;
}

// libnx's exit ends here instead of returning to hbl, with the services closed. Returning to hbl
// unmapped the NRO while threads still ran (the probe's exit crash, 2026-10-21).
[[noreturn]] void end_process(int) {
    svcExitProcess();
}

// hbloader's return when hbmenu started the NRO (hbloader then loads hbmenu again), kept before end_process takes its
// place; null for Eden or an NSO, or with the file sdmc:/switch/tmnt/exithome (the old way out: the HOME menu).
LoaderReturnFn loader_return = nullptr;
Thread* main_thread = nullptr;
// An exit asked on another thread, for the UI loop (rex_nx_quick_exit); set once a thread is on its way out.
std::atomic<const char*> exit_request{nullptr};
std::atomic<bool> exit_claimed{false};

Thread exit_watch;
std::atomic<bool> exit_done{false};
u64 exit_start = 0;

// How many more threads this process may have, and one log line. Every way out to hbloader leaves its paused threads in
// the process, and the next program there (the Hub, the next game) has to live with the rest.
int thread_room(const char* when) {
    u64 limit = INVALID_HANDLE;
    s64 now = 0, most = 0;
    if (!envIsSyscallHinted(0x30) || !envIsSyscallHinted(0x31) || R_FAILED(svcGetInfo(&limit, InfoType_ResourceLimit, INVALID_HANDLE, 0)))
        return INT32_MAX;
    const bool known = R_SUCCEEDED(svcGetResourceLimitCurrentValue(&now, limit, LimitableResource_Threads)) &&
                       R_SUCCEEDED(svcGetResourceLimitLimitValue(&most, limit, LimitableResource_Threads));
    svcCloseHandle(limit);
    std::printf("[nx] %s: %d of %d threads in this process\n", when, int(now), int(most));
    return known ? int(most - now) : INT32_MAX;
}

// The log's last line: the game's part of the way out is done. fs alone, with a session of its own: the C library's file
// locks may belong to a paused thread.
void log_exit_done(unsigned plain) {
    char line[160];
    const int length = std::snprintf(line, sizeof(line), "[nx] exit: the services are closed after %u ms, %u uncached parts of the heap are plain again, hbloader goes on\n",
                                     unsigned(armTicksToNs(armGetSystemTick() - exit_start) / 1000000), plain);
    FsFileSystem sd;
    FsFile file;
    s64 size;
    if (R_FAILED(smInitialize())) return;
    if (R_SUCCEEDED(fsInitialize())) {
        if (R_SUCCEEDED(fsOpenSdCardFileSystem(&sd))) {
            if (R_SUCCEEDED(fsFsOpenFile(&sd, "/switch/tmnt/tmnt_log_" TMNT_BUILD_ID ".txt", FsOpenMode_Write | FsOpenMode_Append, &file))) {
                if (R_SUCCEEDED(fsFileGetSize(&file, &size))) fsFileWrite(&file, size, line, length, FsWriteOption_Flush);
                fsFileClose(&file);
            }
            fsFsClose(&sd);
        }
        fsExit();
    }
    smExit();
}

// nvExit takes the GPU's mappings away, but nobody destroys the deko3d blocks: their pages stay uncached (nvMapCreate).
// hbloader gives the next program the largest range of PLAIN heap pages only: 1599 of 3279 MB after 0.156.
unsigned plain_heap() {
    unsigned changed = 0;
    MemoryInfo mi;
    u32 pi;
    const u64 start = reinterpret_cast<u64>(envGetHeapOverrideAddr()), end = start + envGetHeapOverrideSize();
    bool device = true;  // nvservices lets go of the pages a moment after nvExit: up to 0.5 s for that
    for (int i = 0; device && i < 50; i++) {
        if (i) svcSleepThread(10'000'000);
        device = false;
        for (u64 at = start; at < end && R_SUCCEEDED(svcQueryMemory(&mi, &pi, at)); at = mi.addr + mi.size) {
            if ((mi.type & MemState_Type) != MemType_Heap) continue;
            device |= (mi.attr & MemAttr_IsDeviceMapped) != 0;
            if ((mi.attr & MemAttr_IsUncached) &&
                R_SUCCEEDED(svcSetMemoryAttribute(reinterpret_cast<void*>(mi.addr), mi.size, MemAttr_IsUncached, 0)))
                changed++;
        }
    }
    return changed;
}

// The way back to hbloader, after libnx's exit has closed the window, hid, the applet and fs: the GPU's nvdrv session
// (its mappings and the 32 MB transfer memory in the heap) and audout go too, as hbloader loads hbmenu into this
// process and its heap. A service exit is a no-op once its count is 0.
[[noreturn]] void return_to_loader(int rc) {
    for (int i = 0; i < 8; i++) nvExit();
    for (int i = 0; i < 8; i++) audoutExit();
    log_exit_done(plain_heap());
    exit_done = true;
    threadWaitForExit(&exit_watch);  // its code goes away with the NRO
    threadClose(&exit_watch);
    loader_return(rc);
}

// A way out that stands still (0.154 on 2026-12-25: a black screen until the user closed the game) ends after 15 s in a
// crash report, atmosphere/crash_reports: it has the registers and the calls of every thread.
void exit_watch_loop(void*) {
    for (int i = 0; i < 1500; i++) {
        if (exit_done) return;
        svcSleepThread(10'000'000);
    }
    svcBreak(BreakReason_User, 0x455849, 0);  // "EXI"
    svcExitProcess();
}

// Per-thread CPU time (svcGetInfo ThreadTickCount) for the 2-s profile line: which thread burns the
// time, the guest's, the GPU command processor's or another. Threads register in the create wrap
// (libnx's pthread_t is its Thread*), names come from the SDK's pthread_setname_np.
struct NxThread {
    Thread* thread;  // null = free
    Handle handle;
    char name[40];
    u64 last_ticks;
    u64 last_waited;  // rex_nx_waited_ticks at the last report
    u32 base_priority;   // the placement table's level for the name, or 0x3A for a job worker (rex_nx_thread_name)
    u32 guest_priority;  // the game's SetThreadPriority mapped to Horizon (rex_nx_guest_priority), 0 = none
    int guest_cpu;       // the game's XSetThreadProcessor hardware thread (0-5), -1 = none
    u8 prio_logs;        // "game priority" lines printed for this thread (capped: one thread toggles 7 times a second)
    bool counted;        // seen by the job-worker count (the SDK names a guest thread twice: with and without its handle)
};
NxThread nx_threads[64];
Mutex nx_threads_lock;
bool nx_threads_full = false;  // a thread found no slot: it is never paused, so the exit cannot return to hbloader
// Ticks each thread spent blocked in the SDK's wait primitives (threading_switch.cpp's WaitScope adds them
// through rex_nx_waited_add): busy = wall - waited, the CPU work measure that Eden can give (its
// ThreadTickCount is 0). Sleeps (svcSleepThread) and the guest's own spins count as busy.
extern "C" volatile u64 rex_nx_waited_ticks[64];
volatile u64 rex_nx_waited_ticks[64];
extern "C" volatile unsigned rex_nx_swaps;  // deko3d_backend.cpp: frames presented
volatile unsigned rex_nx_swaps = 0;
extern "C" volatile unsigned rex_nx_frame_draws;  // deko3d_backend.cpp: draws of the last guest frame
volatile unsigned rex_nx_frame_draws = 0;
extern "C" void rex_nx_print_guest_phases(unsigned frames);  // guest_times_nx.cpp
extern "C" volatile double rex_nx_main_busy_ms;  // the main thread's busy ms per frame of the last period (the HUD)
volatile double rex_nx_main_busy_ms = 0;

// deko3d's GPU command submits (linker --wrap, switch.cmake). Console 0.82 died in the first level frames with
// "deko3d error (1) in dkQueuePresentImage - gpu channel kickoff failed, but no error was reported": the submit
// ioctl failed, the channel had no error notification, the previous frame was still running on the GPU and no
// command of the rejected frame had run. The channel's gpfifo holds GPFIFO_QUEUE_SIZE (2048) entries; a full barrier
// costs two, and the dk_gpu_checkpoints marker (one barrier per draw) made those two frames about 1390 + 1000
// entries. libnx retries NvError_Busy only and the code was lost. So: a failed submit without a channel error is
// logged with its code and retried for 2 s while the GPU drains its queue. A channel error returns at once.
// ponytail: the cause (a full gpfifo) is inferred, not measured; the "kickoff" lines of the next console log decide.
extern "C" volatile unsigned rex_nx_kick_max;  // most gpfifo entries in one submit (the dk memory line)
volatile unsigned rex_nx_kick_max = 0;
extern "C" Result __real_nvGpuChannelKickoff(NvGpuChannel* c);
extern "C" Result __wrap_nvGpuChannelKickoff(NvGpuChannel* c) {
    const u32 entries = c->num_entries;
    if (entries > rex_nx_kick_max) rex_nx_kick_max = entries;
    Result rc = __real_nvGpuChannelKickoff(c);
    if (R_SUCCEEDED(rc)) return rc;
    NvNotification notif{};
    const bool channel_error = R_SUCCEEDED(nvGpuChannelGetErrorNotification(c, &notif)) && notif.status;
    std::printf("[nx] gpu: kickoff of %u gpfifo entries failed, rc 0x%X (module %u, description %u), channel error %d\n",
                entries, rc, R_MODULE(rc), R_DESCRIPTION(rc), int(channel_error));
    if (channel_error) {
        // Console 0.85 died at the second level frame with "channel error 1" and nothing more: the notification reads
        // once (deko3d's own read right after this one found no error and printed no detail), so its words and the
        // kernel's error record are printed here, raw. info32: 8 idle timeout, 13 GR software notify, 24 semaphore
        // timeout, 25 GR illegal notify, 31 MMU fault, 32 PBDMA error. Record type as deko3d reads it: 1 page fault
        // (word 1:2 = the GPU address, word 3 = 2 for a write), 2 method error ([word 4 : (word 1 & 0xFFFF) / 4] =
        // word 3), 3 rejected command list, 4 timeout. The block addresses are in the "[dk] gpu memory" line.
        NvError e{};
        const Result erc = nvGpuChannelGetErrorInfo(c, &e);
        std::printf("[nx] gpu: channel error notification: timestamp %llu info32 %u info16 %u status 0x%X\n",
                    (unsigned long long)notif.timestamp, notif.info32, unsigned(notif.info16), unsigned(notif.status));
        std::printf("[nx] gpu: channel error record: rc 0x%X type %u words %08X %08X %08X %08X %08X %08X %08X %08X\n", erc, e.type,
                    e.info[0], e.info[1], e.info[2], e.info[3], e.info[4], e.info[5], e.info[6], e.info[7]);
        // Console 0.86: words 00000400 00000005 7FFFF000 00000001 = a read of 57FFFF000. Word 0 is printed by deko3d
        // raw; read as nouveau's gk104 fault-info register it gives reason 0 (no page directory), GPC client 4 (a
        // texture / data cache unit, not the vertex fetch). That layout is an assumption, nobody measured it here.
        if (e.type == 1) std::printf("[nx] gpu: page fault: %s of GPU address %X%08X; word 0 by the nouveau gk104 layout (ASSUMED): reason %u, %s client %u\n",
                                     e.info[3] == 2 ? "write" : "read", e.info[1], e.info[2], e.info[0] & 0xF,
                                     (e.info[0] & 0x40) ? "hub" : "gpc", (e.info[0] >> 8) & 0x1F);
    }
    int tries = 0;
    for (; !channel_error && R_FAILED(rc) && tries < 400; tries++) {
        svcSleepThread(5'000'000);
        rc = __real_nvGpuChannelKickoff(c);
    }
    std::printf("[nx] gpu: kickoff %s after %d retries (%d ms), rc 0x%X\n", R_SUCCEEDED(rc) ? "passed" : "failed", tries, tries * 5, rc);
    std::fflush(stdout);
    fsync(fileno(stdout));
    return rc;
}
// libnx submits by itself when its entry array fills up (deko3d's AutoKick threshold): that call is inside libnx
// and is not wrapped, so the same submit is made here first.
extern "C" Result __real_nvGpuChannelAppendEntry(NvGpuChannel* c, iova_t start, size_t num_cmds, u32 flags, u32 flush_threshold);
extern "C" Result __wrap_nvGpuChannelAppendEntry(NvGpuChannel* c, iova_t start, size_t num_cmds, u32 flags, u32 flush_threshold) {
    if (flush_threshold < GPFIFO_QUEUE_SIZE && c->num_entries >= GPFIFO_QUEUE_SIZE - flush_threshold) {
        const Result rc = __wrap_nvGpuChannelKickoff(c);
        if (R_FAILED(rc)) return rc;
    }
    return __real_nvGpuChannelAppendEntry(c, start, num_cmds, flags, flush_threshold);
}

// The new thread and its creator both call this: the first one wins. A new thread at the address of an ended one takes
// its slot over.
void register_thread(Thread* thread, const char* name) {
    mutexLock(&nx_threads_lock);
    bool known = false;
    for (const NxThread& t : nx_threads) known |= t.thread == thread;
    for (NxThread& t : nx_threads) {
        if (t.thread == thread && t.handle == thread->handle) {
            mutexUnlock(&nx_threads_lock);
            return;
        }
        if (t.thread == (known ? thread : nullptr)) {
            t.thread = thread;
            t.handle = thread->handle;
            std::snprintf(t.name, sizeof(t.name), "%s", name);
            t.last_ticks = 0;
            t.last_waited = 0;
            t.base_priority = 0x3B;
            t.guest_priority = 0;
            t.guest_cpu = -1;
            t.prio_logs = 0;
            t.counted = false;
            rex_nx_waited_ticks[&t - nx_threads] = 0;
            mutexUnlock(&nx_threads_lock);
            return;
        }
    }
    nx_threads_full = true;
    mutexUnlock(&nx_threads_lock);
}

// The calling thread's slot in nx_threads, cached per thread (-1 = not a registered thread).
extern "C" void rex_nx_waited_add(u64 ticks) {
    static thread_local int slot = -2;
    if (slot == -2) {
        slot = -1;
        const Thread* self = threadGetSelf();
        mutexLock(&nx_threads_lock);
        for (const NxThread& t : nx_threads) {
            if (t.thread == self) {
                slot = int(&t - nx_threads);
                break;
            }
        }
        mutexUnlock(&nx_threads_lock);
    }
    if (slot >= 0) rex_nx_waited_ticks[slot] += ticks;
}

// One line per 2 s: each thread's busy time (wall minus the waits) per presented frame, and the share of
// the period. Comparable between Eden and the console as "work per frame", unlike the fps.
void print_busy_profile(u64 period_ticks, unsigned frames) {
    char line[1024];
    int n = std::snprintf(line, sizeof(line), "[nx] busy/frame (%u frames):", frames);
    double total_ms = 0;
    mutexLock(&nx_threads_lock);
    for (NxThread& t : nx_threads) {
        if (t.thread == nullptr) continue;
        // Guest threads and the command thread only: the host threads block outside the SDK's primitives
        // (the UI loop, the vsync worker's sleeps, the timer queue) and would show 100%.
        if (std::strstr(t.name, "XThread") == nullptr && std::strncmp(t.name, "GPU Commands", 12) != 0) continue;
        const u64 waited = rex_nx_waited_ticks[&t - nx_threads];
        const u64 dw = waited >= t.last_waited ? waited - t.last_waited : 0;
        t.last_waited = waited;
        const u64 busy = dw < period_ticks ? period_ticks - dw : 0;
        const double busy_ms = double(armTicksToNs(busy)) / 1e6;
        const double per_frame = frames ? busy_ms / frames : 0;
        if (std::strncmp(t.name, "Main XThread", 12) == 0) rex_nx_main_busy_ms = per_frame;
        const unsigned pct = (unsigned)(busy * 100 / period_ticks);
        if (dw == 0 && pct >= 99) {
            // Blocked outside the SDK's primitives for the whole period (its samples sit in the condvar svc): not busy.
            if (n < (int)sizeof(line) - 48) n += std::snprintf(line + n, sizeof(line) - n, " %s (no waits seen) |", t.name);
            continue;
        }
        if (pct >= 2) {
            total_ms += per_frame;
            if (n < (int)sizeof(line) - 48) n += std::snprintf(line + n, sizeof(line) - n, " %s %.1f ms (%u%%) |", t.name, per_frame, pct);
        }
    }
    mutexUnlock(&nx_threads_lock);
    n += std::snprintf(line + n, sizeof(line) - n, " sum %.1f ms", total_ms);
    if (rex_nx_waitprof) std::printf("%s\n", line);  // the HUD needs rex_nx_main_busy_ms in every run
}

// One line per 2 s: percent of one core per thread over the period (threads under 1% left out).
void print_cpu_profile(u64 period_ticks) {
    char line[1024];
    int n = std::snprintf(line, sizeof(line), "[nx] cpu:");
    unsigned threads = 0, unreadable = 0;
    Result last_rc = 0;
    mutexLock(&nx_threads_lock);
    for (NxThread& t : nx_threads) {
        if (t.thread == nullptr) continue;
        threads++;
        u64 ticks = 0;
        const Result rc = svcGetInfo(&ticks, InfoType_ThreadTickCount, t.handle, UINT64_MAX);
        if (R_FAILED(rc)) {
            // An exited thread (closed handle) or an emulator without this InfoType (Eden).
            unreadable++;
            last_rc = rc;
            continue;
        }
        const u64 delta = t.last_ticks ? ticks - t.last_ticks : 0;
        t.last_ticks = ticks;
        const unsigned pct = (unsigned)(delta * 100 / period_ticks);
        if (pct >= 1 && n < (int)sizeof(line) - 48) {
            // Horizon time-slices only priority 0x3B (sa2-nx's notes): the priority matters.
            s32 prio = 0;
            svcGetThreadPriority(&prio, t.handle);
            n += std::snprintf(line + n, sizeof(line) - n, " %s %u%% p%02X |", t.name, pct, prio);
        }
    }
    mutexUnlock(&nx_threads_lock);
    if (unreadable) {
        n += std::snprintf(line + n, sizeof(line) - n, " %u of %u threads unreadable (rc 0x%X)", unreadable,
                           threads, last_rc);
    }
    std::printf("%s\n", line);
}


// PC sampler: 100 times a second the busiest threads are paused for a few microseconds and their
// program counter read (svcSetThreadActivity + svcGetThreadContext3). Counts per 256-byte bucket
// of the NRO; the 2-s line prints the top buckets, addr2line on tmnt.elf names the functions.
struct SampledThread {
    const char* prefix;  // thread name prefix to sample
    int ordinal;         // the n-th thread with that prefix (the game's XThreads)
    char name[48];       // the matched thread's name, for the line
    struct Bucket {
        u64 key;  // (pc - _start) >> 8, 0 = free
        u32 count;
        u64 last_pc;  // the latest exact PC seen in the bucket (svc stubs are 16 bytes apart)
    } buckets[512];
    u32 samples, outside, failed;
    Result last_rc;
    // Samples parked in svcArbitrateLock: which mutex, who owns it, the caller chain (ELF offsets).
    struct LockWait {
        u64 mutex;
        u32 owner;  // owner thread handle
        u64 chain[4];
        u32 count;
    } locks[12];
};
// The main thread, the command processor, the audio worker and the game's first six other threads
// (named "XThread..." by the SDK): a loader thread that goes silent shows where it sits.
SampledThread sampled[9] = {{"Main XThread", 0}, {"GPU Commands", 0}, {"Audio Worker", 0}, {"XThread", 0},
                            {"XThread", 1},      {"XThread", 2},      {"XThread", 3},      {"XThread", 4},
                            {"XThread", 5}};
Thread sampler_thread;
volatile bool sampler_running = false;

// Cumulative histogram per thread over the whole run, 4 KB buckets (one recompiled function or a few): the 2-s
// line keeps only its top 6, and guest code is spread over thousands of 256-byte buckets, so no profile of the
// workers' guest code could be read from it. Every 30 s: [nx] pctop <thread> (N samples): +0xOFF P% ... (top 24).
struct CumBucket {
    u64 key;  // (thread index << 48) | ((pc - base) >> 12) + 1, 0 = free
    u32 count;
};
CumBucket cum_buckets[16384];
u32 cum_samples[9];

void cum_add(u32 thread_index, u64 off) {
    const u64 key = (u64(thread_index) << 48) | ((off >> 12) + 1);
    cum_samples[thread_index]++;
    for (u32 i = (u32)(key * 2654435761u) % 16384, n = 0; n < 16384; i = (i + 1) % 16384, n++) {
        if (cum_buckets[i].key == key) {
            cum_buckets[i].count++;
            return;
        }
        if (cum_buckets[i].key == 0) {
            cum_buckets[i].key = key;
            cum_buckets[i].count = 1;
            return;
        }
    }
}

void print_pc_cumulative() {
    for (u32 t = 0; t < 9; t++) {
        if (cum_samples[t] == 0) continue;
        const SampledThread& st = sampled[t];
        char line[1024];
        int n = std::snprintf(line, sizeof(line), "[nx] pctop %s (%u samples):", st.name[0] ? st.name : st.prefix, cum_samples[t]);
        // top 24 by count (a 16384-entry scan per pick: 24 scans every 30 s)
        u32 floor = 0xFFFFFFFFu;
        for (int top = 0; top < 24; top++) {
            const CumBucket* best = nullptr;
            for (const CumBucket& b : cum_buckets) {
                if (b.key == 0 || (b.key >> 48) != t || b.count >= floor) continue;
                if (best == nullptr || b.count > best->count) best = &b;
            }
            if (best == nullptr || best->count * 1000 < cum_samples[t]) break;  // under 0.1%: stop
            floor = best->count;
            if (n > (int)sizeof(line) - 32) break;
            n += std::snprintf(line + n, sizeof(line) - n, " +0x%llX %.1f%% |", (unsigned long long)(((best->key & 0xFFFFFFFFFFFFull) - 1) << 12),
                               best->count * 100.0 / cum_samples[t]);
        }
        std::printf("%s\n", line);
    }
}

void sample_pc(SampledThread& st, u64 pc) {
    const u64 base = reinterpret_cast<u64>(&_start);
    st.samples++;
    if (pc < base || pc - base >= 0x10000000ull) {
        st.outside++;
        return;
    }
    cum_add(u32(&st - sampled), pc - base);
    const u64 key = ((pc - base) >> 8) + 1;
    for (u32 i = (u32)(key * 2654435761u) % 512, n = 0; n < 512; i = (i + 1) % 512, n++) {
        if (st.buckets[i].key == key) {
            st.buckets[i].count++;
            st.buckets[i].last_pc = pc - base;
            return;
        }
        if (st.buckets[i].key == 0) {
            st.buckets[i].key = key;
            st.buckets[i].count = 1;
            st.buckets[i].last_pc = pc - base;
            return;
        }
    }
}

// A thread parked in svcArbitrateLock: x0 = owner handle, x1 = the mutex word (libnx: the owner's
// handle, plus bit 30 when threads wait). Keyed by mutex + owner + the first caller addresses.
void record_lock_wait(SampledThread& st, const ThreadContext& ctx) {
    const u64 base = reinterpret_cast<u64>(&_start);
    u64 chain[4] = {ctx.lr - base, 0, 0, 0};
    u64 fp = ctx.fp, sp = ctx.sp;
    for (int i = 1; i < 4; i++) {
        if (fp < sp || fp - sp > 0x200000 || (fp & 15) != 0) break;
        const u64* frame = reinterpret_cast<const u64*>(fp);
        chain[i] = frame[1] - base;
        fp = frame[0];
    }
    const u64 mutex = ctx.cpu_gprs[1].x;
    const u32 owner = (u32)ctx.cpu_gprs[0].x;
    for (SampledThread::LockWait& w : st.locks) {
        if (w.count != 0 && w.mutex == mutex && w.owner == owner && w.chain[0] == chain[0] && w.chain[1] == chain[1]) {
            w.count++;
            return;
        }
    }
    for (SampledThread::LockWait& w : st.locks) {
        if (w.count == 0) {
            w.mutex = mutex;
            w.owner = owner;
            std::memcpy(w.chain, chain, sizeof(chain));
            w.count = 1;
            return;
        }
    }
}

// The main thread's whole call stack at every sample, for time per guest function with all it calls (tools/stacks.py):
// sdmc:/switch/tmnt/tmnt_stacks_<build id>.bin. GCC keeps the frame chain (x29) in every function that calls another.
struct StackSample {
    u32 swap, ms;
    u32 at[62];  // pc, lr, then the return addresses, as ELF offsets; 0 = end
} stack_ring[256];
volatile u32 stack_head = 0, stack_tail = 0;

// Called while the thread is paused; end = the end of its stack.
void record_stack(const ThreadContext& ctx, u64 stack, u64 end) {
    const u64 base = reinterpret_cast<u64>(&_start);
    const u32 head = stack_head;
    if (ctx.sp < stack || ctx.sp >= end || head - stack_tail >= std::size(stack_ring)) return;
    StackSample& s = stack_ring[head % std::size(stack_ring)];
    s = {rex_nx_swaps, u32(armTicksToNs(armGetSystemTick()) / 1'000'000), {u32(ctx.pc.x - base), u32(ctx.lr - base)}};
    u64 fp = ctx.fp;
    for (u32 i = 2; i < std::size(s.at) && fp >= ctx.sp && fp + 16 <= end && (fp & 15) == 0; i++) {
        const u64* frame = reinterpret_cast<const u64*>(fp);
        s.at[i] = u32(frame[1] - base);
        if (frame[0] <= fp) break;
        fp = frame[0];
    }
    __atomic_store_n(&stack_head, head + 1, __ATOMIC_RELEASE);
}

void write_stacks() {
    static FILE* file = std::fopen("sdmc:/switch/tmnt/tmnt_stacks_" TMNT_BUILD_ID ".bin", "ab");
    const u32 head = __atomic_load_n(&stack_head, __ATOMIC_ACQUIRE);
    // 25 KB a second; the file stops growing at 32 MB
    for (; stack_tail != head; stack_tail = stack_tail + 1) {
        if (file && std::ftell(file) < (32 << 20)) std::fwrite(&stack_ring[stack_tail % std::size(stack_ring)], sizeof(StackSample), 1, file);
    }
    if (file) std::fflush(file);
}

void sampler_loop(void*) {
    while (sampler_running) {
        svcSleepThread(10'000'000LL);
        for (SampledThread& st : sampled) {
            Handle handle = INVALID_HANDLE;
            u64 stack = 0, stack_end = 0;
            mutexLock(&nx_threads_lock);
            int seen = 0;
            for (const NxThread& t : nx_threads) {
                if (t.thread != nullptr && std::strncmp(t.name, st.prefix, std::strlen(st.prefix)) == 0) {
                    if (seen++ < st.ordinal) continue;
                    handle = t.handle;
                    stack = reinterpret_cast<u64>(t.thread->stack_mirror);
                    stack_end = stack + t.thread->stack_sz;
                    std::strncpy(st.name, t.name, sizeof(st.name) - 1);
                    break;
                }
            }
            mutexUnlock(&nx_threads_lock);
            if (handle == INVALID_HANDLE) continue;
            if (R_FAILED(svcSetThreadActivity(handle, ThreadActivity_Paused))) {
                st.failed++;
                continue;
            }
            ThreadContext ctx;
            const Result rc = svcGetThreadContext3(&ctx, handle);
            if (R_SUCCEEDED(rc) && &st == sampled) record_stack(ctx, stack, stack_end);
            svcSetThreadActivity(handle, ThreadActivity_Runnable);
            if (R_FAILED(rc)) {
                st.failed++;
                st.last_rc = rc;
                continue;
            }
            sample_pc(st, ctx.pc.x);
            const u64 fn = reinterpret_cast<u64>(&svcArbitrateLock);
            const u64 cv = reinterpret_cast<u64>(&svcWaitProcessWideKeyAtomic);
            // memcpy too (mutex 0 in the line): its callers name which copy costs the command thread 17-30%.
            const u64 mc = reinterpret_cast<u64>(&std::memcpy);
            if ((ctx.pc.x >= fn && ctx.pc.x < fn + 16) || (ctx.pc.x >= cv && ctx.pc.x < cv + 16) ||
                (ctx.pc.x >= mc && ctx.pc.x < mc + 0x400)) record_lock_wait(st, ctx);
        }
    }
}

// The top buckets of each sampled thread since the last report, as ELF offsets.
void print_pc_profile() {
    for (SampledThread& st : sampled) {
        if (st.samples == 0 && st.failed == 0) continue;
        char line[512];
        int n = std::snprintf(line, sizeof(line), "[nx] pc %s (%u samples):", st.name[0] ? st.name : st.prefix, st.samples);
        for (int top = 0; top < 6; top++) {
            SampledThread::Bucket* best = nullptr;
            for (SampledThread::Bucket& b : st.buckets) {
                if (b.key != 0 && (best == nullptr || b.count > best->count)) best = &b;
            }
            if (best == nullptr || best->count == 0) break;
            n += std::snprintf(line + n, sizeof(line) - n, top == 0 ? " +0x%llX %u%% (pc +0x%llX) |" : " +0x%llX %u%% |",
                               (unsigned long long)((best->key - 1) << 8), best->count * 100 / st.samples,
                               (unsigned long long)best->last_pc);
            best->key = 0;
            best->count = 0;
        }
        if (st.outside) n += std::snprintf(line + n, sizeof(line) - n, " outside %u%%", st.outside * 100 / st.samples);
        if (st.failed) n += std::snprintf(line + n, sizeof(line) - n, " (%u failed, rc 0x%X)", st.failed, st.last_rc);
        std::printf("%s\n", line);
        for (int top = 0; top < 3; top++) {
            SampledThread::LockWait* best = nullptr;
            for (SampledThread::LockWait& w : st.locks) {
                if (w.count != 0 && (best == nullptr || w.count > best->count)) best = &w;
            }
            if (best == nullptr) break;
            char owner[40] = "?";
            mutexLock(&nx_threads_lock);
            for (const NxThread& t : nx_threads) {
                if (t.thread != nullptr && t.handle == (best->owner & ~0x40000000u)) std::snprintf(owner, sizeof(owner), "%s", t.name);
            }
            mutexUnlock(&nx_threads_lock);
            std::printf("[nx] lockwait %s: %u of %u samples, mutex 0x%llX (elf +0x%llX) owner %s (0x%X) callers +0x%llX +0x%llX +0x%llX +0x%llX\n",
                        st.name[0] ? st.name : st.prefix, best->count, st.samples, (unsigned long long)best->mutex,
                        (unsigned long long)(best->mutex - reinterpret_cast<u64>(&_start)), owner, best->owner,
                        (unsigned long long)best->chain[0], (unsigned long long)best->chain[1],
                        (unsigned long long)best->chain[2], (unsigned long long)best->chain[3]);
            best->count = 0;
        }
        std::memset(st.locks, 0, sizeof(st.locks));
        std::memset(st.buckets, 0, sizeof(st.buckets));
        st.samples = st.outside = st.failed = 0;
    }
}

// What the threads, the waits and the uploads did in the last 2 s: measurement runs only (file prof).
void print_diagnostics(u64 period, unsigned frames) {
    print_cpu_profile(period);
    rex_nx_print_guest_phases(frames);
    print_pc_profile();
    {
        static unsigned reports = 0;
        if (++reports % 15 == 0 && sampler_running) print_pc_cumulative();  // every 30 s
    }
    rex_nx_wait_report();
    {
        static unsigned long long last_c = 0, last_s = 0, last_y = 0;
        const unsigned long long c = rex_nx_rm_contended, s = rex_nx_rm_sleeps, y = rex_nx_rm_yields;
        std::printf("[nx] wait spin: %llu hits, %llu misses (total)\n", rex_nx_wait_spin_hits, rex_nx_wait_spin_misses);
        std::printf("[nx] rmutex: %llu contended locks, %llu yields, %llu 20 us sleeps in 2 s\n", c - last_c, y - last_y, s - last_s);
        last_c = c;
        last_s = s;
        last_y = y;
    }
    {
        // The GPU register window 0x7FC80000 folds onto physical 0xC80000: a guest store that
        // codegen did not recognise as MMIO lands there instead of in the command processor.
        // CP_RB_RPTR is register 0x1C4, CP_RB_WPTR 0x1C5.
        const uint8_t* phys = rex_nx_physical_base();
        if (phys != nullptr) {
            const u32 rptr = __builtin_bswap32(*reinterpret_cast<const volatile u32*>(phys + 0xC80710));
            const u32 wptr = __builtin_bswap32(*reinterpret_cast<const volatile u32*>(phys + 0xC80714));
            std::printf("[nx] mmio probe: RAM behind CP_RB_RPTR 0x%08X, CP_RB_WPTR 0x%08X\n", rptr, wptr);
        }
    }
    {
        // The command processor's WAIT_REG_MEM polls since the last line (command_processor.cpp).
        static u64 last_polls = 0, last_sleep = 0, last_yields = 0, last_slept = 0;
        const u64 polls = rex_nx_wait_polls, sleep = rex_nx_wait_sleep_ms, yields = rex_nx_wait_yields;
        const u64 slept = rex_nx_wait_slept_ticks;
        if (polls != last_polls || yields != last_yields) {
            std::printf("[nx] gpu waits: %llu sleeping polls (%llu ms asked, %llu ms really slept), %llu yield polls\n",
                        (unsigned long long)(polls - last_polls), (unsigned long long)(sleep - last_sleep),
                        (unsigned long long)(armTicksToNs(slept - last_slept) / 1000000ULL),
                        (unsigned long long)(yields - last_yields));
        }
        last_polls = polls;
        last_sleep = sleep;
        last_yields = yields;
        last_slept = slept;
        static unsigned long long last_mw = 0, last_mt = 0;
        const unsigned long long mw = rex_nx_multi_waits, mt = rex_nx_multi_timeouts;
        if (mw != last_mw) std::printf("[nx] multi waits: %llu calls, %llu ended by the 20 ms cap\n", mw - last_mw, mt - last_mt);
        last_mw = mw;
        last_mt = mt;
        static u64 last_fc = 0, last_fp = 0;
        const u64 fc = rex_nx_flush_calls, fp = rex_nx_flush_pages;
        if (fc != last_fc) {
            std::printf("[nx] dirty pages: %llu flushes, %llu pages re-marked for upload\n",
                        (unsigned long long)(fc - last_fc), (unsigned long long)(fp - last_fp));
        }
        last_fc = fc;
        last_fp = fp;
    }
}

// The picture stands still: where every thread is, once per standstill. Console 2026-12-29: the menu stopped for good, and
// no line of the log told which thread held the game's sound lock. The numbers are ELF offsets (addr2line on tmnt.elf). x0 and
// x1 name what a thread waits for: svcArbitrateLock(owner's handle, mutex), svcWaitProcessWideKeyAtomic(condition, mutex).
void dump_threads(unsigned seconds) {
    const u64 base = reinterpret_cast<u64>(&_start);
    std::printf("[nx] no new picture for %u s after swap #%u; the threads:\n", seconds, rex_nx_swaps);
    for (size_t i = 0; i < std::size(nx_threads); i++) {
        mutexLock(&nx_threads_lock);
        const NxThread t = nx_threads[i];
        mutexUnlock(&nx_threads_lock);
        if (t.thread == nullptr) continue;
        Result rc = 0;
        // The sampler may hold the thread at this moment: a few tries.
        for (int n = 0; n < 5 && R_FAILED(rc = svcSetThreadActivity(t.handle, ThreadActivity_Paused)); n++) svcSleepThread(1'000'000);
        if (R_FAILED(rc)) continue;  // it has ended
        // Nothing may print or allocate here: the paused thread can hold those locks.
        ThreadContext ctx{};
        rc = svcGetThreadContext3(&ctx, t.handle);
        u64 at[24]{};
        const u64 stack = reinterpret_cast<u64>(t.thread->stack_mirror), end = stack + t.thread->stack_sz;
        if (R_SUCCEEDED(rc) && ctx.sp >= stack && ctx.sp < end) {
            u64 fp = ctx.fp;
            for (size_t n = 0; n < std::size(at) && fp >= ctx.sp && fp + 16 <= end && (fp & 15) == 0; n++) {
                const u64* frame = reinterpret_cast<const u64*>(fp);
                at[n] = frame[1] - base;
                if (frame[0] <= fp) break;
                fp = frame[0];
            }
        }
        svcSetThreadActivity(t.handle, ThreadActivity_Runnable);
        std::printf("[nx] still: %s handle 0x%X rc 0x%X x0 0x%llX x1 0x%llX at +0x%llX +0x%llX <-", t.name, t.handle, rc,
                    (unsigned long long)ctx.cpu_gprs[0].x, (unsigned long long)ctx.cpu_gprs[1].x,
                    (unsigned long long)(ctx.pc.x - base), (unsigned long long)(ctx.lr - base));
        for (size_t n = 0; n < std::size(at) && at[n]; n++) std::printf(" +0x%llX", (unsigned long long)at[n]);
        std::printf("\n");
    }
}

// The log is buffered and flushed twice a second; fsync commits it to the card (after a hang and
// a hard reboot, a log that was only flushed ended in garbage). Every 2 s a line gives the time
// and the memory, so a hang shows when it happened.
void log_flush_loop(void*) {
    const u64 start = armGetSystemTick();
    u64 last_profile = start;
    for (unsigned tick = 1; log_flush_running; tick++) {
        svcSleepThread(500'000'000LL);
        if (sampler_running) write_stacks();
        static unsigned seen = 0, still = 0, dumps = 0;
        still = rex_nx_swaps == seen ? still + 1 : 0;
        seen = rex_nx_swaps;
        if ((seen != 0 && still == 10 && dumps < 3) || (tick == 20 && rex_nx_waitprof)) {  // 5 s; at most three times a run; with `prof` once to see that it works
            dumps++;
            dump_threads(still / 2);
        }
        if (tick % 4 == 0) {
            u64 used = 0;
            svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
            const u64 now = armGetSystemTick();
            std::printf("[nx] %llu s, %llu MB used\n",
                        (unsigned long long)(armTicksToNs(now - start) / 1'000'000'000ULL),
                        (unsigned long long)(used >> 20));
            static unsigned last_swaps = 0;
            const unsigned swaps = rex_nx_swaps;
            print_busy_profile(now - last_profile, swaps - last_swaps);
            if (rex_nx_waitprof) print_diagnostics(now - last_profile, swaps - last_swaps);
            last_swaps = swaps;
            last_profile = now;
            keep_clocks();
        }
        std::fflush(stdout);
        fsync(fileno(stdout));
    }
}

void open_log() {
    mkdir("sdmc:/switch", 0777);
    mkdir(kDataDir, 0777);
    char path[256];
    // One log per build (TMNT_BUILD_ID = version + build time, switch/build.sh): two builds of one commit do not
    // write over each other's log.
    std::snprintf(path, sizeof(path), "%s/tmnt_log_" TMNT_BUILD_ID ".txt", kDataDir);
    // A new start appends (up to 4 MB): on 2026-12-24 a second short start wiped the log of the level run before it.
    struct stat st{};
    const bool append = stat(path, &st) == 0 && st.st_size < (4 << 20);
    if (std::freopen(path, append ? "a" : "w", stdout) == nullptr) {
        return;
    }
    // Buffered on the card (each flush costs); line-buffered in no-GPU runs (Eden, a host file), so
    // an abort keeps every line.
    const bool line_buffered = access("sdmc:/switch/tmnt/nogpu", F_OK) == 0;
    std::setvbuf(stdout, nullptr, line_buffered ? _IOLBF : _IOFBF, 64 * 1024);
    // stderr goes to the same file, through stdout's buffer, so the lines stay in order.
    std::fclose(stderr);
    stderr = stdout;
    log_flush_running = true;
    // Above the game's threads. Not on core 0: the main thread runs there, and it is the limit in a fight (never core 3).
    if (R_SUCCEEDED(threadCreate(&log_flush_thread, log_flush_loop, nullptr, nullptr, 0x4000, 0x20, 2))) {
        threadStart(&log_flush_thread);
    }
    {
        // Default 0 since 0.207: the 300 us spin of 0.189-0.206 held core 1 at priority 0x28 for up to 8 polls a frame
        // and is the one scheduling change between 0.187 (smooth ~50 fps) and 0.200 (40-45, 17/33 ms alternation).
        unsigned us = 0;
        if (FILE* f = std::fopen("sdmc:/switch/tmnt/cpspin_us", "r")) {
            if (std::fscanf(f, "%u", &us) != 1) us = 0;
            std::fclose(f);
        }
        rex_nx_cp_spin_ticks = uint64_t(us) * 192 / 10;  // armGetSystemTick: 19.2 MHz
        std::printf("[nx] WAIT_REG_MEM polls spin %u us before they sleep (file sdmc:/switch/tmnt/cpspin_us, 0 = off)\n", us);
        unsigned sleep_us = 100;
        if (FILE* f = std::fopen("sdmc:/switch/tmnt/cpsleep_us", "r")) {
            if (std::fscanf(f, "%u", &sleep_us) != 1 || sleep_us < 10) sleep_us = 100;
            std::fclose(f);
        }
        rex_nx_cp_sleep_us = sleep_us;
        std::printf("[nx] WAIT_REG_MEM polls sleep %u us each (file sdmc:/switch/tmnt/cpsleep_us)\n", sleep_us);
    }
    rex_nx_waitprof = access("sdmc:/switch/tmnt/prof", F_OK) == 0;
    std::printf("[nx] wait profile and PC sampler %s\n", rex_nx_waitprof ? "on (file sdmc:/switch/tmnt/prof)" : "off (file sdmc:/switch/tmnt/prof turns them on)");
    sampler_running = rex_nx_waitprof;
    if (sampler_running && R_SUCCEEDED(threadCreate(&sampler_thread, sampler_loop, nullptr, nullptr, 0x4000, 0x1C, 2))) {
        threadStart(&sampler_thread);
    }
}

}  // namespace

// Thread placement by name (see place_thread below); sdmc:/switch/tmnt/nopin turns it off.
bool pinning = true;
// The guest's other threads run on cores 0-2 (console 0.177 stage: core 0 was 93% idle under the waiting main thread
// while the workers and GPU Commands filled cores 1-2). sdmc:/switch/tmnt/core12 keeps them on cores 1-2 (A/B).
bool all_cores = true;
// The game's own thread priorities (SetThreadPriority -> KeSetBasePriorityThread) reach Horizon only with the file
// sdmc:/switch/tmnt/gameprio (the SDK ignores them: cvar ignore_thread_priorities). Eden 0.241-0.244: honouring them
// puts the audio mixer (TIME_CRITICAL) above the workers and main; the workers' busy time per frame rose from
// 6.0-6.4 ms (0.233/0.237) to 7.2-7.5 ms and the stage lost 3-4 fps in the same window. Logged either way.
bool guest_priorities = false;
// The game's four job workers (the frame's critical path) run at 0x3A, above the time-sliced background guest
// threads, with the file sdmc:/switch/tmnt/boost. Off by default: Eden 0.246 (boost alone) ran the stage at 29.4 fps
// against 35.7 for 0.237 in the same window, the workers' busy time 7.5-8.6 ms per frame against 6.3 (more spin
// contention between workers that now run side by side, or Eden's scheduler model); the console A/B decides.
bool worker_boost = false;

// An uncaught C++ exception ends in std::terminate -> abort -> libnx's exit, with nothing in the log.
// Name it first.
[[noreturn]] void terminate_handler() {
    std::printf("[nx] std::terminate called");
    if (std::exception_ptr ex = std::current_exception()) {
        try {
            std::rethrow_exception(ex);
        } catch (const std::exception& e) {
            std::printf(": uncaught exception: %s", e.what());
        } catch (...) {
            std::printf(": uncaught exception of an unknown type");
        }
    }
    std::printf("\n");
    std::fflush(stdout);
    fsync(fileno(stdout));
    std::abort();
}

extern "C" void userAppInit(void) {
    rex_nx_code_blocks();  // first: no other thread may exist yet
    open_log();
    std::set_terminate(terminate_handler);
    std::printf("[nx] TMNT: Turtles in Time Re-Shelled, version " TMNT_VERSION ", built " TMNT_BUILD_UTC "\n");
    // The NRO is not a registered module, so an Atmosphere crash report shows its addresses without a name:
    // ELF offset = address - this base (addr2line on /root/tmnt/elf/tmnt-<version>.elf).
    std::printf("[nx] nro base 0x%llX\n", (unsigned long long)reinterpret_cast<uintptr_t>(&_start));
    thread_room("start");
    std::printf("[nx] code: %s\n", rex_nx_code_blocks_status());
    AppletType type = appletGetAppletType();
    const bool application = type == AppletType_Application || type == AppletType_SystemApplication;
    std::printf("[nx] launch: %s (applet type %d)\n",
                application ? "application (title takeover)" : "APPLET: not the full memory, start with title "
                                                               "takeover (hold R while starting a game)",
                (int)type);
    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    // "used" counts libnx's heap, which takes almost all of the pool at start (fake_heap_*).
    std::printf("[nx] memory: pool %llu MB, %llu MB used at start (the heap itself: %llu MB)\n",
                (unsigned long long)(total >> 20), (unsigned long long)(used >> 20),
                (unsigned long long)((fake_heap_end - fake_heap_start) >> 20));
    // The RAM behind the guest memory: the first allocation of the program (memory_nx.cpp).
    rex_nx_reserve_pool();
    appletSetAutoSleepDisabled(true);
    raise_clocks();
    // Only the game's own quit and EXIT GAME go back to hbloader (rex_nx_quick_exit); every other end of the process
    // (HOME -> Close, abort, a fatal error) stays svcExitProcess.
    if (envHasNextLoad() && access("sdmc:/switch/tmnt/exithome", F_OK) != 0) loader_return = envGetExitFuncPtr();
    std::printf("[nx] the game's quit goes back to %s\n",
                loader_return ? "hbmenu (sdmc:/switch/tmnt/exithome = the HOME menu)" : "the HOME menu");
    envSetExitFuncPtr(end_process);
    main_thread = threadGetSelf();
    register_thread(main_thread, "main");
    const bool rm_spin = access("sdmc:/switch/tmnt/nospin", F_OK) != 0;
    rex_nx_rm_spin_enable(rm_spin);
    if (FILE* f = std::fopen("sdmc:/switch/tmnt/waitspin_us", "r")) {
        unsigned us = 0;
        if (std::fscanf(f, "%u", &us) == 1) rex_nx_wait_spin_ns = (unsigned long long)us * 1000;
        std::fclose(f);
    }
    std::printf("[nx] wait spin: %llu us before a plain wait sleeps (sdmc:/switch/tmnt/waitspin_us, 0 = off)\n", rex_nx_wait_spin_ns / 1000);
    std::printf("[nx] recursive mutexes: %s (sdmc:/switch/tmnt/nospin restores libnx's)\n", rm_spin ? "spin then 20 us sleeps" : "libnx kernel hand-off");
    pinning = access("sdmc:/switch/tmnt/nopin", F_OK) != 0;
    guest_priorities = access("sdmc:/switch/tmnt/gameprio", F_OK) == 0;
    worker_boost = access("sdmc:/switch/tmnt/boost", F_OK) == 0;
    std::printf("[nx] game thread priorities %s (file sdmc:/switch/tmnt/gameprio = honour them: above normal -> 0x3A, time critical -> 0x39)\n",
                guest_priorities ? "honoured (gameprio)" : "logged, not applied");
    std::printf("[nx] job workers (the first four game threads) %s (file sdmc:/switch/tmnt/boost = 0x3A, above the other game threads)\n",
                worker_boost ? "at 0x3A, above the other game threads (boost)" : "time-sliced at 0x3B with the other game threads");
    all_cores = access("sdmc:/switch/tmnt/core12", F_OK) != 0;
    std::printf("[nx] guest threads on cores %s (file sdmc:/switch/tmnt/core12 = 1-2)\n", all_cores ? "0-2" : "1-2");
    std::printf("[nx] thread placement %s\n", pinning ? "on (sdmc:/switch/tmnt/nopin turns it off)" : "off (nopin)");
    // Is the guest arena's memory as fast as malloc memory? (membench_nx.cpp, ~1 s, once; in a measurement run only.)
    if (rex_nx_waitprof) rex_nx_membench();
}

// Cores and priorities by thread name (Horizon: lower number = more urgent; only 0x3B is time-sliced,
// in 10 ms slices; svcSleepThread(0) yields only to the same priority). The guest's main thread owns
// core 0 at 0x3A: it preempts the time-sliced workers that share the core when it wakes (in the stage it
// waits 80% of the time for them); the command processor polls the guest's values in 1 ms sleeps and
// must preempt the guest at once, so it sits above every guest thread on core 1; the vsync worker and
// audio go to core 2; the other guest threads start on cores 0, 2, 1 in turn and may run on all three.
// sdmc:/switch/tmnt/nopin turns this off (A/B). ponytail: a fixed table; revisit with the cpu line.
struct Placement {
    const char* prefix;
    u32 priority;
    int core;
    u64 mask;
};
const Placement placements[] = {
    {"Main XThread", 0x3A, 0, 0x1},
    {"GPU Commands", 0x28, 1, 0x2},
    {"GPU VSync", 0x27, 2, 0x4},
    {"Audio Worker", 0x2A, 2, 0x4},
    {"XMA", 0x2B, 2, 0x4},
    {"XThread", 0x3B, -1, 0x6},  // the game's other threads, time-sliced; mask 0x7 unless core12
};

// The Horizon priority for a game thread's SetThreadPriority increment (XDK: TIME_CRITICAL = 16/17, HIGHEST = 2,
// ABOVE_NORMAL = 1, NORMAL = 0, below normal negative, IDLE = -16). Only 0x3B is time-sliced. Eden 0.241/0.242: the
// game asks TIME_CRITICAL for its audio mixer (3 ms per frame) and for a streaming thread that toggles 16/0 seven
// times a second, HIGHEST for one helper, NORMAL for everything else, the four job workers included. Above normal
// becomes cooperative 0x3A, time critical 0x39; below normal stays 0x3B (a lower non-sliced level invites
// inversion against the game's spin locks).
u32 horizon_priority_for(int increment) {
    if (increment >= 15) return 0x39;
    if (increment >= 1) return 0x3A;
    return 0x3B;
}

// The placement table's default for a thread name (0x3B for an unlisted one).
u32 placement_priority(const char* name) {
    for (const Placement& p : placements)
        if (std::strncmp(name, p.prefix, std::strlen(p.prefix)) == 0) return p.priority;
    return 0x3B;
}

// A thread's level: its base (the table, or the worker boost) raised by the game's request, never lowered by it
// (a thread reset to NORMAL keeps its base: main stays at 0x3A).
u32 effective_priority(const NxThread& t) {
    return std::min(t.base_priority, t.guest_priority ? t.guest_priority : 0x3Fu);
}

extern "C" void rex_nx_guest_priority(void* pthread, int increment, const char* name) {
    const u32 mapped = horizon_priority_for(increment);
    Handle handle = INVALID_HANDLE;
    u32 before = 0, after = 0;
    bool log = true;
    mutexLock(&nx_threads_lock);
    for (NxThread& t : nx_threads) {
        if (t.thread == static_cast<Thread*>(pthread)) {
            before = effective_priority(t);
            if (guest_priorities) t.guest_priority = mapped;  // place_thread keeps it if it runs after us
            after = effective_priority(t);
            handle = t.handle;
            if (t.prio_logs < 8) {
                t.prio_logs++;
            } else {
                log = false;
                if (t.prio_logs == 8) {
                    t.prio_logs++;
                    std::printf("[nx] game priority \"%s\": further changes not logged\n", name);
                }
            }
            break;
        }
    }
    mutexUnlock(&nx_threads_lock);
    const bool applied = guest_priorities && handle != INVALID_HANDLE && pinning && before != after;
    Result rc = applied ? svcSetThreadPriority(handle, after) : 0;
    if (!log) return;
    std::printf("[nx] game priority \"%s\": increment %d -> 0x%X%s%s%s\n", name, increment, mapped,
                applied ? "" : guest_priorities ? " (no change)" : " (not applied: no gameprio file)",
                handle == INVALID_HANDLE ? ", thread not registered" : "", R_FAILED(rc) ? ", svc failed" : "");
    std::fflush(stdout);
}

// The game's XSetThreadProcessor (the 360's six hardware threads: 0-1 core 0, 2-3 core 1, 4-5 core 2). Logged and
// kept per thread; the placement does not follow it (Eden 0.242: the game spreads workers and helpers alike over
// hardware threads 0-5, the four workers on 0-3 next to main; the dealer's spread over cores 0-2 is as good).
extern "C" void rex_nx_guest_cpu(void* pthread, int cpu_index, const char* name) {
    mutexLock(&nx_threads_lock);
    for (NxThread& t : nx_threads) {
        if (t.thread == static_cast<Thread*>(pthread)) {
            if (t.guest_cpu == cpu_index) {
                mutexUnlock(&nx_threads_lock);
                return;
            }
            t.guest_cpu = cpu_index;
            break;
        }
    }
    mutexUnlock(&nx_threads_lock);
    std::printf("[nx] game cpu \"%s\": hardware thread %d\n", name, cpu_index);
    std::fflush(stdout);
}

void place_thread(Handle handle, const char* name) {
    if (!pinning) return;
    for (const Placement& p : placements) {
        if (std::strncmp(name, p.prefix, std::strlen(p.prefix)) == 0) {
            u32 priority = p.priority;
            mutexLock(&nx_threads_lock);
            for (const NxThread& t : nx_threads) {
                if (t.thread && t.handle == handle) priority = effective_priority(t);
            }
            mutexUnlock(&nx_threads_lock);
            svcSetThreadPriority(handle, priority);
            const u64 mask = (all_cores && p.mask == 0x6) ? 0x7 : p.mask;
            static const int deal[3] = {0, 2, 1};
            static unsigned dealt = 0;
            const int core = p.core >= 0 ? p.core : all_cores ? deal[dealt++ % 3] : 1 + int(dealt++ % 2);
            svcSetThreadCoreMask(handle, core, mask);
            std::printf("[nx] thread \"%s\": priority 0x%X, core %d (mask 0x%llX)\n", name, priority, core,
                        (unsigned long long)mask);
            return;
        }
    }
}

// The SDK names its threads through pthread_setname_np (switch_compat.c sends it here). The game's first four
// threads (handles F8000040/44/48/50 in every Eden run; 7 ms of work per frame each, main waits for them 80% of
// its time on the console) are its job workers: they get base 0x3A so a worker that wakes for a job preempts the
// time-sliced background threads (audio mixer, helpers) on its core instead of queueing behind their 10 ms
// slices. ponytail: creation order identifies them; a name or start-address check if another build reorders them.
extern "C" void rex_nx_thread_name(void* pthread, const char* name) {
    static unsigned game_threads = 0;
    Handle handle = INVALID_HANDLE;
    bool worker = false;
    mutexLock(&nx_threads_lock);
    for (NxThread& t : nx_threads) {
        if (t.thread == static_cast<Thread*>(pthread)) {
            std::snprintf(t.name, sizeof(t.name), "%s", name);
            if (std::strncmp(name, "XThread", 7) == 0 && !t.counted) {
                t.counted = true;
                if (game_threads++ < 4 && worker_boost) worker = true;
            }
            if (t.base_priority == 0x3B || !worker_boost) t.base_priority = placement_priority(name);
            if (worker) t.base_priority = 0x3A;
            handle = t.handle;
            break;
        }
    }
    mutexUnlock(&nx_threads_lock);
    if (worker) std::printf("[nx] job worker \"%s\": base priority 0x3A\n", name);
    if (handle != INVALID_HANDLE) place_thread(handle, name);
}

extern "C" void userAppExit(void) {
    static bool done = false;  // rex_nx_quick_exit runs it before libnx's exit does
    if (done) return;
    done = true;
    if (sampler_running) {
        sampler_running = false;
        threadWaitForExit(&sampler_thread);
        threadClose(&sampler_thread);
    }
    log_flush_running = false;
    threadWaitForExit(&log_flush_thread);
    threadClose(&log_flush_thread);
    appletSetAutoSleepDisabled(false);  // hbmenu may run on in this process
    restore_clocks();
    std::fflush(stdout);
    fsync(fileno(stdout));
}

// The way out (the settings menu's EXIT GAME, HOME -> Close, the game's own title end), from hcu-switch 8703eba and
// 613eed9. Neither the SDK's teardown nor a plain libnx exit may run with the other threads alive: _exit(0)
// (0.248-0.254) closed nvdrv/audout/hid under the GPU command thread and the audio threads (console 0.254: the error
// screen after "[nx] menu: exit game"); a bare svcExitProcess (0.256-0.272) skipped libnx's exit, so the applet
// session was never closed and the system showed "the software was closed because an error occurred" (console 0.272,
// hcu-switch 0.250: the same). So: the log and the clocks first, then every other registered thread is paused
// (svcSetThreadActivity), the applet's Exit is sent (libnx sends ISelfController::Exit only as an NSO; as an NRO it
// leaves that to hbloader, and a title-takeover application that ends without it gets the error screen), then libnx's
// own exit closes the services and ends the process.
// to_menu (the game's quit, EXIT GAME) with hbloader's return kept (loader_return): no ISelfController::Exit, the
// paused threads' stacks and the guest memory give their heap pages back, and libnx's exit ends in return_to_loader,
// which hands the process back to hbloader: it loads hbmenu. hbloader goes on with the thread that returns to it as its
// main thread, so another thread hands the exit to the UI loop (windowed_app_context_nx.cpp, every 16 ms) and is
// paused there; if the loop does not take it within 2 s, that thread ends the process the old way.
extern "C" const char* rex_nx_exit_request(void) { return exit_request.load(); }

extern "C" [[noreturn]] void rex_nx_quick_exit(const char* why, bool to_menu) {
    if (to_menu && loader_return && threadGetSelf() != main_thread) {
        exit_request.store(why);
        svcSleepThread(2'000'000'000LL);
        std::printf("[nx] exit: the UI loop did not take \"%s\" within 2 s\n", why);
    }
    if (exit_claimed.exchange(true))
        for (;;) svcSleepThread(INT64_MAX);  // another thread is on its way out
    exit_start = armGetSystemTick();
    std::printf("[nx] exit: %s: the other threads are paused, then libnx's exit\n", why);
    if (R_SUCCEEDED(threadCreate(&exit_watch, exit_watch_loop, nullptr, nullptr, 0x4000, 0x20, 2))) threadStart(&exit_watch);
    userAppExit();  // waits for the log thread, so for the card: the watch runs already
    const Handle self = threadGetCurHandle();
    unsigned paused = 0, ended = 0, failed = 0, stacks = 0;
    bool was_paused[64] = {};
    // A paused thread keeps its locks for good, and the way out needs two of them: printf's (below) and malloc's (nvExit
    // frees nvdrv's transfer memory). So this thread takes both first and never gives them back; they are recursive.
    mutexLock(&nx_threads_lock);
    if (access("sdmc:/switch/tmnt/exit_nolocks", F_OK) != 0) {  // the file: the way out as it was up to 0.154, to compare
        flockfile(stdout);
        __malloc_lock(_REENT);
    }
    for (NxThread& t : nx_threads) {
        if (!t.thread || t.handle == self) continue;
        // InvalidState = it has ended and nobody joined it: its stack and its place in the thread limit are still taken.
        // InvalidHandle = it was joined, nothing is left of it.
        const Result rc = svcSetThreadActivity(t.handle, ThreadActivity_Paused);
        const bool over = rc == KERNELRESULT(InvalidState) && R_SUCCEEDED(svcWaitSynchronizationSingle(t.handle, 0));
        was_paused[&t - nx_threads] = R_SUCCEEDED(rc) || rc == KERNELRESULT(InvalidState);
        (R_SUCCEEDED(rc) ? paused : over ? ended : failed)++;
        if (over) svcCloseHandle(t.handle);
    }
    // Less room than a game needs: the HOME menu, so the next start gets a new process. A bench run starts the Hub next,
    // for FTP: that needs less.
    const bool room = thread_room("exit") >= (std::strcmp(why, "the bench is over") == 0 ? 16 : 40);
    bool to_loader = to_menu && loader_return && threadGetSelf() == main_thread && !nx_threads_full && room;
    std::printf("[nx] exit: on to %s\n", to_loader ? "hbloader (hbmenu)" : "the HOME menu");
    // None of these threads runs again: the stack mirror (svcMapMemory, threadCreate) goes, its heap pages come back.
    for (NxThread& t : nx_threads) {
        MemoryInfo mi;
        u32 pi;
        if (to_loader && was_paused[&t - nx_threads] &&
            R_SUCCEEDED(svcQueryMemory(&mi, &pi, reinterpret_cast<u64>(t.thread->stack_mirror))) &&
            mi.addr == reinterpret_cast<u64>(t.thread->stack_mirror) &&
            R_SUCCEEDED(svcUnmapMemory(t.thread->stack_mirror, t.thread->stack_mem, mi.size)))
            stacks++;
    }
    mutexUnlock(&nx_threads_lock);
    std::printf("[nx] exit: %u threads paused, %u had ended, %u not\n", paused, ended, failed);
    if (to_loader) {
        const unsigned held = rex_nx_release_memory();
        std::printf("[nx] exit: %u thread stacks released, %u guest memory blocks still held%s\n", stacks, held,
                    held ? ": to the HOME menu instead" : "");
        to_loader = held == 0 && rex_nx_code_blocks_undo();
        if (!held && !to_loader) std::printf("[nx] exit: the old code is not back: to the HOME menu instead\n");
    }
    std::fflush(stdout);
    fsync(fileno(stdout));
    close(fileno(stdout));  // log_exit_done opens the file again: fs may refuse a second writer
    const AppletType type = appletGetAppletType();
    if (to_loader)
        envSetExitFuncPtr(return_to_loader);
    else if (type == AppletType_Application || type == AppletType_SystemApplication)
        serviceDispatch(appletGetServiceSession_SelfController(), 0);  // ISelfController::Exit
    __libnx_exit(0);
}

// libnx gives a thread made without a stack size only 128 KB (every std::thread). The linker
// sends pthread_create's call here (CMakeLists.txt, --wrap) to raise it to 2 MB.
constexpr size_t min_thread_stack = 2 * 1024 * 1024;

extern "C" int __real___syscall_thread_create(void** thread, void* (*func)(void*), void* arg, void* stack_addr,
                                              size_t stack_size);

// Every new thread starts on its creator's core (0) in libnx: deal them over cores 0-2 (never 3, the
// system's), as the Xbox port's xbox_nx_spread_thread does. ponytail: round robin; pin the GPU
// command processor and the guest's main thread to their own cores once the profile says where
// the time goes.
struct ThreadStart {
    void* (*func)(void*);
    void* arg;
};

static void* spread_and_run(void* p) {
    ThreadStart start = *static_cast<ThreadStart*>(p);
    delete static_cast<ThreadStart*>(p);
    // Named (and placed) by the creator before this ran? Then keep that placement; otherwise deal
    // the thread over cores 0-2 round robin.
    char name[40] = "thread";
    Thread* self = threadGetSelf();
    // rex_nx_quick_exit pauses the registered threads. A thread that comes later must not run: its code goes away.
    register_thread(self, "thread");
    if (exit_claimed) for (;;) svcSleepThread(INT64_MAX);
    mutexLock(&nx_threads_lock);
    for (const NxThread& t : nx_threads) {
        if (t.thread == self) {
            std::snprintf(name, sizeof(name), "%s", t.name);
            break;
        }
    }
    mutexUnlock(&nx_threads_lock);
    if (std::strcmp(name, "thread") != 0 && pinning) {
        place_thread(CUR_THREAD_HANDLE, name);
    } else {
        static std::atomic<int> next{1};
        const int core = next.fetch_add(1, std::memory_order_relaxed) % 3;
        svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 0x7);
    }
    return start.func(start.arg);
}

extern "C" int __wrap___syscall_thread_create(void** thread, void* (*func)(void*), void* arg, void* stack_addr,
                                              size_t stack_size) {
    if (stack_addr == nullptr && stack_size < min_thread_stack) {
        stack_size = min_thread_stack;
    }
    const int rc = __real___syscall_thread_create(thread, spread_and_run, new ThreadStart{func, arg},
                                                  stack_addr, stack_size);
    if (rc == 0 && thread != nullptr && *thread != nullptr) {
        // libnx's pthread_t is its Thread*; the SDK names it right after this call.
        register_thread(static_cast<Thread*>(*thread), "thread");
    }
    return rc;
}

extern "C" void __libnx_exception_handler(ThreadExceptionDump* ctx) {
    const uintptr_t base = reinterpret_cast<uintptr_t>(&_start);
    std::fprintf(stdout,
                 "[nx] crash: exception 0x%X, pc 0x%llX (ELF +0x%llX), lr 0x%llX (ELF +0x%llX), far 0x%llX, "
                 "sp 0x%llX\n",
                 ctx->error_desc, (unsigned long long)ctx->pc.x, (unsigned long long)(ctx->pc.x - base),
                 (unsigned long long)ctx->lr.x, (unsigned long long)(ctx->lr.x - base),
                 (unsigned long long)ctx->far.x, (unsigned long long)ctx->sp.x);
    for (int i = 0; i < 29; i++) {
        std::fprintf(stdout, "  x%-2d 0x%016llX%s", i, (unsigned long long)ctx->cpu_gprs[i].x,
                     (i % 4 == 3) ? "\n" : "");
    }
    std::fprintf(stdout, "\n  fp 0x%016llX\n", (unsigned long long)ctx->fp.x);
    std::fflush(stdout);
    fsync(fileno(stdout));
}

// Name of the calling thread as registered by the thread-create wrap (xobject.cpp's wait profile).
extern "C" void rex_nx_current_thread_name(char* out, unsigned long size) {
    out[0] = 0;
    const Thread* self = threadGetSelf();
    mutexLock(&nx_threads_lock);
    for (const NxThread& t : nx_threads) {
        if (t.thread == self) {
            std::snprintf(out, size, "%s", t.name);
            break;
        }
    }
    mutexUnlock(&nx_threads_lock);
    if (out[0] == 0) std::snprintf(out, size, "?");
}
