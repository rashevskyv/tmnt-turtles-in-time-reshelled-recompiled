#!/usr/bin/env python3
"""Time per function, with everything it calls, from the console profiler's call stacks of the main thread.

  tools/stacks.py <tmnt.elf> <tmnt_stacks_<build id>.bin> [--run N] [--from SWAP] [--to SWAP] [--tree FUNC] [--callers FUNC]
                  [--depth N] [--min PERCENT]
  tools/stacks.py --selftest

The file comes with `switch/deploy.sh logs` when sdmc:/switch/tmnt/prof exists (switch/host/switch_nx.cpp, record_stack).
Default: the functions by inclusive time, with their own time. --tree: what FUNC calls. --callers: who calls FUNC.
A new start of the game appends to the file: --run picks one (default: the last), by the swap counter that starts again.
"""
import argparse
import bisect
import collections
import mmap
import struct
import sys

RECORD = 256


def symbols(path):
    """[(address, end, name)] of the ELF's functions; the svc stubs have no size and become one name each."""
    with open(path, 'rb') as f:
        m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    shoff, = struct.unpack_from('<Q', m, 0x28)
    shnum, = struct.unpack_from('<H', m, 0x3C)
    sections = [struct.unpack_from('<IIQQQQIIQQ', m, shoff + i * 64) for i in range(shnum)]
    out = {}
    for s in sections:
        if s[1] != 2:
            continue
        names = sections[s[6]][4]
        for name, info, _, shndx, value, size in struct.iter_unpack('<IBBHQQ', m[s[4]:s[4] + s[5]]):
            if (info & 15) == 2 and size:
                key = (value, value + size)
            elif (info & 15) in (0, 2) and shndx and m[names + name:names + name + 3] == b'svc':
                key = (value, value + 8)
            else:
                continue
            text = m[names + name:m.find(b'\0', names + name)].decode()
            if key not in out or text.startswith('sub_'):  # a guest function has the names __imp__sub_X and sub_X
                out[key] = text.replace('__imp__', '')
    return sorted((a, b, n) for (a, b), n in out.items())


def namer(syms):
    starts = [s[0] for s in syms]
    cache = {}

    def name(a):
        if a not in cache:
            i = bisect.bisect_right(starts, a) - 1
            cache[a] = syms[i][2] if i >= 0 and a < syms[i][1] else '?%X' % (a & ~0xFFF)
        return cache[a]
    return name


def frames(at, name):
    """Function names from the inside out. A return address points behind the call: -4 stays in the caller."""
    chain = [name(at[0])]
    rest = [name(a - 4) for a in at[2:] if a]
    link = name(at[1] - 4)
    # A function without its own frame: x29 is still the caller's, so only lr names the caller.
    if link != chain[0] and rest[:1] != [link] and not link.startswith('?'):
        chain.append(link)
    return chain + rest


def runs(data):
    out, last = [[]], 0
    for i in range(0, len(data) - RECORD + 1, RECORD):
        r = struct.unpack_from('<64I', data, i)
        if r[0] < last:
            out.append([])
        last = r[0]
        out[-1].append((r[0], r[1], r[2:]))
    return out


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('elf')
    p.add_argument('stacks')
    p.add_argument('--run', type=int, default=-1)
    p.add_argument('--from', dest='first', type=int, default=0)
    p.add_argument('--to', type=int, default=1 << 32)
    p.add_argument('--tree')
    p.add_argument('--callers')
    p.add_argument('--depth', type=int, default=6)
    p.add_argument('--min', type=float, default=0.7)
    a = p.parse_args()
    every = runs(open(a.stacks, 'rb').read())
    print('runs:', ', '.join('%d samples, swaps %d-%d' % (len(r), r[0][0], r[-1][0]) for r in every if r))
    samples = [s for s in every[a.run] if a.first <= s[0] <= a.to]
    if not samples:
        sys.exit('no samples in this range')
    name = namer(symbols(a.elf))
    stacks = [frames(s[2], name) for s in samples]
    n = len(stacks)
    swaps = max(1, samples[-1][0] - samples[0][0])
    frame_ms = (samples[-1][1] - samples[0][1]) / swaps
    print('%d samples, %d swaps, %.1f ms a swap; 1 %% = %.2f ms' % (n, swaps, frame_ms, frame_ms / 100))
    if a.tree or a.callers:
        root = collections.Counter()
        for s in stacks:
            f = a.tree or a.callers
            if f not in s:
                continue
            if a.tree:
                path = s[len(s) - 1 - s[::-1].index(f)::-1]  # from the outermost FUNC inwards
            else:
                path = s[s.index(f):]
            for d in range(1, min(len(path), a.depth + 1) + 1):
                root[tuple(path[:d])] += 1

        def show(prefix):
            for path, c in sorted(((q, c) for q, c in root.items() if q[:-1] == prefix), key=lambda x: -x[1]):
                if 100 * c / n >= a.min:
                    print('%6.1f %% %6.2f ms %s%s' % (100 * c / n, frame_ms * c / n, '  ' * len(prefix), path[-1]))
                    show(path)
        show(())
        return
    own = collections.Counter(s[0] for s in stacks)
    total = collections.Counter(f for s in stacks for f in set(s))
    print('  with callees      own')
    for f, c in total.most_common():
        if 100 * c / n < a.min:
            break
        print('%6.1f %% %6.2f ms %5.1f %%  %s' % (100 * c / n, frame_ms * c / n, 100 * own[f] / n, f))


def selftest():
    name = namer([(0x1000, 0x1100, 'main'), (0x2000, 0x2100, 'render'), (0x3000, 0x3100, 'leaf'), (0x4000, 0x4008, 'svc')])
    pad = [0] * 58
    assert frames([0x2050, 0x2044, 0x1024, 0] + pad, name) == ['render', 'main']           # own frame, lr from an earlier call
    assert frames([0x2004, 0x1024, 0x1024, 0] + pad, name) == ['render', 'main']           # own frame, no call yet
    assert frames([0x3010, 0x2044, 0x1024, 0] + pad, name) == ['leaf', 'render', 'main']   # no frame: lr names the caller
    assert frames([0x3010, 0x1100, 0, 0] + pad, name) == ['leaf', 'main']                  # a call as the last instruction
    data = b''.join(struct.pack('<64I', s, 0, *([1] * 62)) for s in (0, 5, 9, 0, 3))
    assert [len(r) for r in runs(data)] == [3, 2]
    print('ok')


if __name__ == '__main__':
    selftest() if sys.argv[1:] == ['--selftest'] else main()
