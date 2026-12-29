#!/usr/bin/env python3
"""GCC/Horizon fixes for this repository's patches/rexglue-sdk, run by switch/build.sh after the shared
switch/sdk-edits.py (cvhd-recomp's SDK has none of these patches). The same fixes as hcu-switch's
sdk-edits-hcu.py: Hard Corps: Uprising Recompiled has the same patch baseline.

    python3 switch/sdk-edits-tmnt.py /root/tmntu/rexglue-sdk

Idempotent: an edit whose new text is already there is skipped.
"""
import os
import sys

SDK = sys.argv[1]
NL = chr(10)
changed = []


def edit(rel, pairs):
    path = os.path.join(SDK, rel)
    s = open(path, encoding='utf-8').read()
    orig = s
    for old, new in pairs:
        if new in s:
            continue
        if old not in s:
            raise SystemExit(f'{rel}: anchor not found:\n{old}')
        s = s.replace(old, new, 1)
    if s != orig:
        open(path, 'w', encoding='utf-8', newline=NL).write(s)
        changed.append(rel)


# The static module TMNT_r (the game's compiled scripts). sdk-edits.py has this too, but patch 0082 rewrote the text it looks for,
# so up to 0.168 no Switch build ever loaded it ("no dynamic libraries on the Switch") and the console interpreted every script.
edit('src/system/kernel_state.cpp', [
    ('    if (!library_local.Load(RecompiledModuleLibraryPath(recomp->shared_lib_name),' + NL,
     '    // The file switches the compiled scripts off: the engine interprets them, as in every build up to 0.168.' + NL +
     '    const bool nx_static = recomp->static_register && access("sdmc:/switch/tmnt/no_tmnt_r", F_OK) != 0;' + NL +
     '    if (!nx_static &&' + NL +
     '        !library_local.Load(RecompiledModuleLibraryPath(recomp->shared_lib_name),' + NL),
    ('          library_local.GetRawSymbol("ReXModule_Register"));' + NL,
     '          nx_static ? recomp->static_register : library_local.GetRawSymbol("ReXModule_Register"));' + NL),
    ('          reinterpret_cast<GetImageInfoFn>(library_local.GetRawSymbol("ReXModule_GetImageInfo"));' + NL,
     '          nx_static ? reinterpret_cast<GetImageInfoFn>(recomp->static_image_info)' + NL +
     '                    : reinterpret_cast<GetImageInfoFn>(library_local.GetRawSymbol("ReXModule_GetImageInfo"));' + NL),
    ('#include <dlfcn.h>' + NL, '#include <dlfcn.h>' + NL + '#include <unistd.h>' + NL),
])
# A call from one module into another (every engine call of a compiled script) took a lock and searched a hash map of 37,000
# functions. The modules' own tables in guest memory hold the same pointers: read them first.
edit('src/system/function_dispatcher.cpp', [
    ('PPCFunc* ResolveIndirectFunction(uint32_t guest_address) {' + NL,
     '// The function tables of the loaded modules, read without a lock. size is written last and is 0 for a module that is gone.' + NL +
     'static struct { uint32_t code_base; PPCFunc** slots; std::atomic<uint32_t> size; } g_module_slots[4];' + NL + NL +
     'PPCFunc* ResolveIndirectFunction(uint32_t guest_address) {' + NL +
     '  for (const auto& m : g_module_slots) {' + NL +
     '    const uint32_t size = m.size.load(std::memory_order_acquire), at = guest_address - m.code_base;' + NL +
     '    if (at < size && m.slots[at / 4]) return m.slots[at / 4];' + NL +
     '  }' + NL),
    ('  if (is_entrypoint) {' + NL + '    entrypoint_code_base_ = code_base;' + NL + '  }' + NL,
     '  for (auto& m : g_module_slots) {' + NL +
     '    if (m.size.load(std::memory_order_relaxed)) continue;' + NL +
     '    m.code_base = code_base;' + NL +
     '    m.slots = memory_->TranslateVirtual<PPCFunc**>(new_table_base);' + NL +
     '    m.size.store(code_size + kThunkReserveSize, std::memory_order_release);' + NL +
     '    break;' + NL +
     '  }' + NL + NL +
     '  if (is_entrypoint) {' + NL + '    entrypoint_code_base_ = code_base;' + NL + '  }' + NL),
    ('  for (uint32_t addr : it->second.addresses) {' + NL + '    function_table_.erase(addr);' + NL,
     '  for (auto& m : g_module_slots)' + NL +
     '    if (m.code_base == it->second.code_base) m.size.store(0, std::memory_order_release);' + NL +
     '  for (uint32_t addr : it->second.addresses) {' + NL + '    function_table_.erase(addr);' + NL),
    ('#include <rex/assert.h>' + NL, '#include <atomic>' + NL + '#include <rex/assert.h>' + NL),
])

# 0009 guest_wake.cpp: REX_PLATFORM_LINUX is also set on the Switch, which has no <linux/futex.h>.
# Nothing on the Switch blocks on a guest word, so the wake stays a no-op there.
edit('src/graphics/guest_wake.cpp', [
    ('#elif REX_PLATFORM_LINUX' + NL + '#include <climits>' + NL,
     '#elif REX_PLATFORM_LINUX && !REX_PLATFORM_SWITCH' + NL + '#include <climits>' + NL),
    ('#elif REX_PLATFORM_LINUX' + NL + '  std::atomic_thread_fence',
     '#elif REX_PLATFORM_LINUX && !REX_PLATFORM_SWITCH' + NL + '  std::atomic_thread_fence'),
])

# 0006 RtlEnterCriticalSection spin: __builtin_arm_yield is clang's; GCC (devkitA64) takes the instruction.
edit('src/kernel/xboxkrnl/xboxkrnl_rtl.cpp', [
    ('#elif defined(__aarch64__)' + NL + '  __builtin_arm_yield();' + NL,
     '#elif defined(__aarch64__)' + NL + '  __asm__ volatile("yield");' + NL),
])

# 0045 ImGui mouse cursors through SDL: the Switch has no SDL and no mouse cursor.
edit('src/ui/imgui_drawer.cpp', [
    ('#include <SDL3/SDL.h>' + NL,
     '#if !REX_PLATFORM_SWITCH' + NL + '#include <SDL3/SDL.h>' + NL + '#endif' + NL),
    ('void ApplyMouseCursor() {' + NL,
     'void ApplyMouseCursor() {' + NL + '#if REX_PLATFORM_SWITCH' + NL + '  return;' + NL + '#else' + NL),
    ('    SDL_SetCursor(cursors[cursor]);' + NL + '    applied = cursor;' + NL + '  }' + NL + '}' + NL,
     '    SDL_SetCursor(cursors[cursor]);' + NL + '    applied = cursor;' + NL + '  }' + NL + '#endif' + NL + '}' + NL),
])

# 0071 audio callback pacing sleeps with SDL_DelayNS: no SDL on the Switch, the same sleep through libstdc++.
edit('src/audio/audio_system.cpp', [
    ('#include <SDL3/SDL_timer.h>' + NL,
     '#if REX_PLATFORM_SWITCH' + NL + '#include <thread>' + NL +
     'static inline void SDL_DelayNS(uint64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }' + NL +
     '#else' + NL + '#include <SDL3/SDL_timer.h>' + NL + '#endif' + NL),
])

# Guest addresses without a test (0.134). The 0x7F, 0x90, 0xC0 and 0xE0 views are real mirrors of their blocks
# (switch/host/memory_nx.cpp), so a load or a store goes to base + guest address. Loads and stores must agree on that: the
# loads are not volatile, and one guest address at two host addresses could give GCC a reason to keep an old value. A
# store into physical memory (0xA0000000 and up) also marks its page for the GPU; through r1 (the guest stack,
# 0x70000000-0x7EFFFFFF) it never does. Up to 0.133 a branch on the top address bits stood in front of every access.
# Guest loads without `volatile` (0.129): GCC may keep a value in a register and fold the address into the load. A guest
# loop that polls memory then needs REX_LOOP_BARRIER() at its header (switch/build.sh runs the base's
# tools/loop_barriers.py on the generated code; the marker line below tells that tool the macro is here). Stores stay
# volatile: plain ones saved no instructions, and the dirty mark must come after its store. TMNT_KEEP_VOLATILE: as before.
# The block only redefines the macros: sdk-edits.py's own text must stay, or its next run can not find its anchors.
edit('resources/templates/codegen/pch_h.inja', [
    ('#define REX_MEMORY_SIZE 0x100000000ull' + NL, '''#if defined(__SWITCH__)
// "ctx.r1.u32 + 80": the macro argument's text tells a stack access at compile time. With an index register
// ("ctx.r1.u32 + ctx.r11.u32", 4 places) the sum can be anywhere: not a stack access.
#define REX_NX_STACK(s) ((s)[0] == 'c' && (s)[3] == '.' && (s)[4] == 'r' && (s)[5] == '1' && (s)[6] == '.' && \\
                         !((s)[10] == ' ' && (s)[13] == 'c'))
static_assert(REX_NX_STACK("ctx.r1.u32") && REX_NX_STACK("ctx.r1.u32 + -16") && !REX_NX_STACK("ctx.r11.u32 + 8") &&
              !REX_NX_STACK("ctx.r1.u32 + ctx.r11.u32"));
// "REX_STORE_U32(ea, ctx.r1.u32)": stwu/stwux r1, the store at the entry of every function with a frame. The codegen
// prints its address as `ea`, but it is always the new r1 (30,099 of 30,099 places): a stack access too.
#define REX_NX_FRAME(x, y) ((x)[0] == 'e' && (x)[1] == 'a' && (x)[2] == 0 && (y)[0] == 'c' && (y)[4] == 'r' && \\
                            (y)[5] == '1' && (y)[6] == '.' && (y)[10] == 0)
static_assert(REX_NX_FRAME("ea", "ctx.r1.u32") && !REX_NX_FRAME("ea", "ctx.r11.u32") && !REX_NX_FRAME("ea", "ctx.r10.u32"));
// The 4 KB page of physical memory behind a guest address from 0xA0000000 up.
static constexpr u32 rex_nx_page(u32 a) { return ((a >> 12) + (a >= 0xE0000000u)) & 0x1FFFFu; }
static inline __attribute__((always_inline)) void rex_nx_mark_store(u32 a, bool stack) {
  if (!stack && __builtin_expect(a >= 0xA0000000u, 0)) {
    const u32 page = rex_nx_page(a);
    rex_nx_dirty[page] = 1;
    rex_nx_dirty_coarse[page >> 8] = 1;
  }
}
static inline __attribute__((always_inline)) u8* rex_nx_store_addr(u8* base, u32 a, bool stack) {
  rex_nx_mark_store(a, stack);
  return base + a;
}
template <typename T>
static inline __attribute__((always_inline)) void rex_nx_store(u8* base, u32 a, T v, bool stack) {
  *(volatile T*)(base + a) = v;
  rex_nx_mark_store(a, stack);
}
static_assert([] {  // the same page as the host code's fold table, and no other view of physical memory is missed
  for (u32 i = 0; i < 256; i++) {
    const u32 a = (i << 24) + 0x123456u, f = a + (u32)rex_nx_offsets.v[i];
    if (a >= 0xA0000000u && rex_nx_page(a) != (f - 0xA0000000u) >> 12) return false;
    // 0x7F000000 is not marked: this game keeps only D3D's locked L2 cache there (KeLockL2), and the GPU would look for
    // that at physical 0x1F000000, not at the block's start where the view points.
    if (a < 0xA0000000u && f >= 0xA0000000u && i != 0x7F) return false;
  }
  return true;
}());
// sa2-nx optimised codegen: loop barrier (tools/loop_barriers.py)
#if defined(TMNT_KEEP_VOLATILE)
#define REX_GUEST_VOLATILE volatile
#define REX_LOOP_BARRIER() ((void)0)
#else
#define REX_GUEST_VOLATILE
#define REX_LOOP_BARRIER() __asm__ __volatile__("" : "+m"(*(uint8_t (*)[0x100000000ull])base))
#endif
#undef REX_PHYS_HOST_OFFSET
#undef REX_RAW_ADDR
#undef REX_RAW_STORE_ADDR
#undef REX_LOAD_U8
#undef REX_LOAD_U16
#undef REX_LOAD_U32
#undef REX_LOAD_U64
#undef REX_STORE_U8
#undef REX_STORE_U16
#undef REX_STORE_U32
#undef REX_STORE_U64
#define REX_PHYS_HOST_OFFSET(addr) 0u
#define REX_RAW_ADDR(x) (base + (u32)(x))
#define REX_RAW_STORE_ADDR(x) rex_nx_store_addr(base, (u32)(x), REX_NX_STACK(#x))
#define REX_LOAD_U8(x) (*(REX_GUEST_VOLATILE u8*)REX_RAW_ADDR(x))
#define REX_LOAD_U16(x) __builtin_bswap16(*(REX_GUEST_VOLATILE u16*)REX_RAW_ADDR(x))
#define REX_LOAD_U32(x) __builtin_bswap32(*(REX_GUEST_VOLATILE u32*)REX_RAW_ADDR(x))
#define REX_LOAD_U64(x) __builtin_bswap64(*(REX_GUEST_VOLATILE u64*)REX_RAW_ADDR(x))
#define REX_STORE_U8(x, y) rex_nx_store<u8>(base, (u32)(x), (y), REX_NX_STACK(#x))
#define REX_STORE_U16(x, y) rex_nx_store<u16>(base, (u32)(x), __builtin_bswap16(y), REX_NX_STACK(#x))
#define REX_STORE_U32(x, y) rex_nx_store<u32>(base, (u32)(x), __builtin_bswap32(y), REX_NX_STACK(#x) || REX_NX_FRAME(#x, #y))
#define REX_STORE_U64(x, y) rex_nx_store<u64>(base, (u32)(x), __builtin_bswap64(y), REX_NX_STACK(#x))
#endif

#define REX_MEMORY_SIZE 0x100000000ull
'''),
])

print('changed (tmnt):', *changed, sep=NL + '  ')
