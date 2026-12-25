#!/usr/bin/env python3
"""The functions the console profile meets, side by side in the ELF: a file for ld --section-ordering-file.

  tools/hot_order.py <tmnt.elf> <tmnt_stacks_<build id>.bin> [--from SWAP] [--keep OLD.ld] > NEW.ld   (switch/hot_functions.ld)

The code is 100 MB in the generator's order, so every hot function sits on a page of its own among cold ones and the A57's
instruction TLB (48 entries) misses. Every function has its own section (-ffunction-sections); this only moves them. A name
that no longer exists is ignored by the linker. ELF and stacks must be of the same build (switch/logs).
--keep: the hot functions of an older list that this run did not meet stay, behind the others.
2 MB of cold functions lie in front of the hot ones and behind them: switch/host/code_blocks_nx.cpp says why.
"""
import collections
import re
import sys

from stacks import frames, namer, runs, symbols


def pages(funcs, own, share):
    """How many 4 KB pages hold this share of the samples, when the functions lie as (address, name)."""
    c = collections.Counter()
    for a, b, n in funcs:
        if own[n]:
            first, last = a >> 12, (b - 1) >> 12
            for p in range(first, last + 1):
                c[p] += own[n] / (last - first + 1)
    need, k = share * sum(c.values()), 0
    for _, v in c.most_common():
        if need <= 0:
            break
        need -= v
        k += 1
    return k


PAD = 0x200000 * 5 // 4  # a quarter more: the sizes change with the compiler flags (switch/build.sh checks the result)


def line(n):
    """The section of a function: the generated ones (guest code and its register helpers, a copy per module) have a prefix."""
    return '  *(.text.%s%s)' % ('__imp__' if n.startswith(('sub_', '__rest', '__save')) else '', n.replace('.localalias', ''))


def main():
    elf, stacks = sys.argv[1:3]
    first = int(sys.argv[sys.argv.index('--from') + 1]) if '--from' in sys.argv else 0
    syms = symbols(elf)
    size = {n: b - a for a, b, n in syms}
    name = namer(syms)
    own, seen = collections.Counter(), collections.Counter()
    for run in runs(open(stacks, 'rb').read()):
        for s in run:
            if s[0] < first:
                continue
            f = frames(s[2], name)
            own[f[0]] += 1
            seen.update(set(f))
    hot = [n for n in seen if n in size and not n.startswith('svc')]
    hot.sort(key=lambda n: (-own[n] / size[n], -seen[n], n))
    if '--keep' in sys.argv:
        old = open(sys.argv[sys.argv.index('--keep') + 1]).read()
        old = old[max(old.find('/* hot */'), 0):old.rfind('/* cold */') if '/* cold */' in old else None]
        have = set(hot)
        hot += [n for n in re.findall(r'\*\(\.text\.(?:__imp__)?([^)]+)\)', old) if n in size and n not in have and n != 'rex_nx_code_swap']
    cold, pads = iter(sorted(((size[n], n) for n in set(size) - set(hot) if n.startswith('sub_')), reverse=True)), []
    for _ in range(2):
        pad, room = [], PAD
        while room > 0:
            s, n = next(cold)
            pad.append(n)
            room -= s
        pads.append(pad)
    at, laid = 0, []
    for n in hot:
        laid.append((at, at + size[n], n))
        at += (size[n] + 15) & ~15
    msg = '%d functions, %d KB; 4 KB pages with 90 %% / 99 %% of the samples: %d / %d -> %d / %d' % (
        len(hot), at >> 10, pages(syms, own, .9), pages(syms, own, .99), pages(laid, own, .9), pages(laid, own, .99))
    print(msg, file=sys.stderr)
    print('/* tools/hot_order.py: %s */\n.text : {\n  KEEP(*(.crt0))' % msg)  # the NRO starts with _start
    print('\n'.join(['  /* cold */', *map(line, pads[0]), '  /* hot */', *map(line, hot), '  /* cold */', *map(line, pads[1])]))
    print('  *(.text.rex_nx_code_swap)  /* the last one: switch/host/code_blocks_nx.cpp */\n}')


if __name__ == '__main__':
    main()
