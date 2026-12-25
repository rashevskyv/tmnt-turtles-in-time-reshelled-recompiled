// The functions the console profile meets (tools/hot_order.py puts them in front of the ELF, about 5 MB) on 2 MB pages.
//
// hbloader maps the NRO from the start of its heap at any address, so virtual and physical addresses do not agree modulo 2 MB
// and the kernel takes 4 KB pages. Here the same bytes are copied to a place in the heap that does agree and mapped at the same
// address. From switch_code_blocks.cpp of the reNut port, which moves all the code (+2 to +4 % fps in the Torchlight port, for
// the size of the code in RAM). Two things differ: only the hot part moves, and the old copy comes back before the game returns
// to hbloader, whose own unmap needs it (rex_nx_quick_exit).
//
// The swap can not run from the code it unmaps: rex_nx_code_swap is the last entry of hot_functions.ld and starts a page, so
// its address is also the end of the range. No other thread may run: first line of userAppInit, and after the pause at the exit.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <unistd.h>

#include <switch.h>

extern "C" {
void _start(void);
// Unmaps [va, va + size) from old_src and maps it from new_src, executable. A refused step puts the old mapping back and returns
// the kernel's result; if that fails too nothing can run any more: brk.
Result rex_nx_code_swap(Handle process, u64 va, u64 old_src, u64 new_src, u64 size);
}

asm(R"(
    .section .text.rex_nx_code_swap,"ax",%progbits
    .balign 4096
    .global rex_nx_code_swap
    .type rex_nx_code_swap, %function
rex_nx_code_swap:
    stp x19, x20, [sp, #-48]!
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    mov w19, w0
    mov x20, x1
    mov x21, x2
    mov x22, x3
    mov x23, x4
    mov x3, x23
    svc #0x78               // svcUnmapProcessCodeMemory(process, va, old_src, size)
    cbnz w0, 3f
    mov w0, w19
    mov x1, x20
    mov x2, x22
    mov x3, x23
    svc #0x77               // svcMapProcessCodeMemory(process, va, new_src, size)
    mov w24, w0
    cbnz w0, 1f
    mov w0, w19
    mov x1, x20
    mov x2, x23
    mov x3, #5
    svc #0x73               // svcSetProcessMemoryPermission(process, va, size, Rx)
    mov w24, w0
    cbz w0, 3f
    mov w0, w19
    mov x1, x20
    mov x2, x22
    mov x3, x23
    svc #0x78
    cbnz w0, 4f
1:  mov w0, w19             // the old mapping again
    mov x1, x20
    mov x2, x21
    mov x3, x23
    svc #0x77
    cbnz w0, 4f
    mov w0, w19
    mov x1, x20
    mov x2, x23
    mov x3, #5
    svc #0x73
    cbnz w0, 4f
    mov w0, w24
3:  ldp x23, x24, [sp, #32]
    ldp x21, x22, [sp, #16]
    ldp x19, x20, [sp], #48
    ret
4:  brk #0x2b
    .size rex_nx_code_swap, . - rex_nx_code_swap
    .previous
)");

static u64 code_va, code_size, loader_copy, block_copy;
static char status[160] = "did not run";

extern "C" const char* rex_nx_code_blocks_status(void) { return status; }

extern "C" void rex_nx_code_blocks(void) {
    constexpr u64 block = 0x200000;
    const auto stay = [](const char* why, u64 value) {
        std::snprintf(status, sizeof(status), "left where it is: %s (0x%llX)", why, (unsigned long long)value);
    };
    const Handle self = envGetOwnProcessHandle();
    const u64 va = reinterpret_cast<u64>(&_start), size = reinterpret_cast<u64>(&rex_nx_code_swap) - va;
    if (access("sdmc:/switch/tmnt/nocodeblocks", F_OK) == 0) return stay("switched off by sdmc:/switch/tmnt/nocodeblocks", 0);
    if (self == INVALID_HANDLE) return stay("no process handle from the loader", 0);
    if ((va | size) & 0xFFF || size > 32 * 1024 * 1024) return stay("the hot functions are not in front of the code", size);
    // The loader's copy is the start of the heap, lent to the kernel. A wrong guess changes nothing: the unmap compares the pages.
    MemoryInfo old;
    u32 page_info;
    u64 heap = 0;
    if (R_FAILED(svcGetInfo(&heap, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0)) ||
        R_FAILED(svcQueryMemory(&old, &page_info, heap)) || !(old.attr & MemAttr_IsBorrowed))
        return stay("the loader's copy is not at the start of the heap", heap);
    char* raw = static_cast<char*>(memalign(block, size + block + 0x1000));  // a page free behind it: whole pages are lent
    if (!raw) return stay("no memory", size);
    const u64 copy = reinterpret_cast<u64>(raw) + (va & (block - 1));
    std::memcpy(reinterpret_cast<void*>(copy), reinterpret_cast<const void*>(va), size);
    armDCacheFlush(reinterpret_cast<void*>(copy), size);
    if (const Result rc = rex_nx_code_swap(self, va, heap, copy, size)) {
        std::free(raw);
        return stay("the kernel refused", rc);
    }
    code_va = va, code_size = size, loader_copy = heap, block_copy = copy;
    const u64 first = (va + block - 1) & ~(block - 1), last = (va + size) & ~(block - 1);
    std::snprintf(status, sizeof(status), "%llu KB of hot functions in line with 2 MB pages, %llu whole ones",
                  (unsigned long long)(size >> 10), (unsigned long long)(last > first ? (last - first) / block : 0));
}

// Before the return to hbloader, every other thread paused. False: the old copy is not back, the process has to end.
extern "C" bool rex_nx_code_blocks_undo(void) {
    if (!code_size) return true;
    if (R_FAILED(rex_nx_code_swap(envGetOwnProcessHandle(), code_va, block_copy, loader_copy, code_size))) return false;
    code_size = 0;
    return true;
}
