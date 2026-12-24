#!/usr/bin/env python3
"""Which generated functions read cr0-cr7, ctr, xer.ca or the reservation before they write them, or after a call that may
have changed them? Under cr/ctr/xer/reserved_as_local these are C++ locals (0 at entry, kept over a call), so such a read
gets another value than with the registers in ctx. Every function found needs `share_registers` or a closer look.

    python3 tools/special_audit.py generated/default [generated/tmnt_r ...]     (exit code 1 = something found)

A forward data flow over the labels and gotos of each function; works on code generated with or without the flags. Not
flagged: the summary overflow bit that every compare copies from xer, and mfcr (it saves the whole register, the
prologue's copy of cr2-cr4 is read back only by the same function).
"""
import glob
import os
import re
import sys

FUNC = re.compile(r'^DEFINE_REX_FUNC\((\w+)\)')
LABEL = re.compile(r'^\s*(loc_[0-9A-F]+):')
GOTO = re.compile(r'\bgoto (loc_[0-9A-F]+)')
CALL = re.compile(r'\b(?:sub_[0-9A-F]+|tail_target_\w+|__imp__\w+)\s*\(ctx, base\)|REX_CALL_INDIRECT|REX_CALL_FUNC|\bPPC_CALL')
REG = re.compile(r'\b(?:ctx\.)?(cr[0-7]|ctr|reserved|xer\.ca)\b')
WRITE = re.compile(r'\b(?:ctx\.)?(cr[0-7])\.(?:compare|setFromMask)\w*(?:<[^>]*>)?\(|\b(?:ctx\.)?(ctr|reserved|xer\.ca)(?:\.\w+)? = '
                   r'|\b(?:ctx\.)?(cr[0-7])\.(?:eq|lt|gt|so|un|raw) = ')
VOLATILE = {'cr0', 'cr1', 'cr5', 'cr6', 'cr7', 'ctr', 'reserved', 'xer.ca'}
ALL = VOLATILE | {'cr2', 'cr3', 'cr4'}


def blocks_of(lines):
    """[(first line, [text...], [successor labels], falls through)], label -> block"""
    blocks, at, cur = [], {}, [0, [], [], True]
    for ln, text in lines:
        m = LABEL.match(text)
        if m or cur[3] is False:
            blocks.append(cur)
            cur = [ln, [], [], True]
            if m:
                at[m.group(1)] = len(blocks)
        cur[1].append((ln, text))
        g = GOTO.search(text)
        cond = re.match(r'\s*(if|case|default)\b', text) or re.match(r'\s*\S.*\bif \(', text)
        if g:
            cur[2].append(g.group(1))
            if not cond:
                cur[3] = False
            else:  # a conditional branch ends the block as well
                blocks.append(cur)
                cur = [ln, [], [], True]
        elif re.match(r'\t?return;', text):  # a deeper one sits in an if block (a conditional tail call)
            cur[3] = False
    blocks.append(cur)
    return blocks, at


def step(state, ln, text, found):
    if re.search(r'^\s*(?:PPC\w+|\w*Register) \w+\{\}', text) or text.lstrip().startswith('//'):
        return state
    writes = {a or b or c for a, b, c in WRITE.findall(text)}
    mfcr = text.count('.lt ?') + text.count('.gt ?') > 1 or '|= ' in text and 'cr' in text
    partial = {c for c in writes if c.startswith('cr') and re.search(rf'\b{c}\.(?:eq|lt|gt|so|un) = ', text)}
    rhs = WRITE.sub(' ', text)
    if found is not None and not mfcr:
        for r in {m.group(1) for m in REG.finditer(rhs)}:
            if r not in state:
                found.append((ln, r, text.strip()[:140]))
    if CALL.search(text):
        state = state - VOLATILE
    return state | writes | partial


def audit(path, out):
    fn, body = None, []

    def flush():
        if fn is None:
            return
        blocks, at = blocks_of(body)
        into = [None] * len(blocks)
        into[0] = frozenset()
        work = [0]
        while work:
            i = work.pop()
            state = into[i]
            for ln, text in blocks[i][1]:
                state = frozenset(step(state, ln, text, None))
            nxt = [at[t] for t in blocks[i][2] if t in at] + ([i + 1] if blocks[i][3] and i + 1 < len(blocks) else [])
            for n in nxt:
                new = state if into[n] is None else into[n] & state
                if new != into[n]:
                    into[n] = new
                    work.append(n)
        seen = set()
        for i, b in enumerate(blocks):
            if into[i] is None:
                continue  # not reached
            state, found = into[i], []
            for ln, text in b[1]:
                state = step(state, ln, text, found)
            for ln, r, text in found:
                if r not in seen:
                    seen.add(r)
                    out.append(f'{os.path.basename(path)}:{ln} {fn} reads {r}: {text}')

    with open(path, encoding='utf-8', errors='replace') as fp:
        for ln, line in enumerate(fp, 1):
            m = FUNC.match(line)
            if m:
                flush()
                fn, body = m.group(1), []
            elif fn:
                body.append((ln, line))
    flush()


def selftest():
    import tempfile
    src = ('DEFINE_REX_FUNC(sub_1) {\n\tctx.cr6.compare<int32_t>(ctx.r3.s32, 0, ctx.xer);\n\tif (ctx.cr6.eq) goto loc_2;\n'
           '\tsub_9(ctx, base);\nloc_2:\n\tif (!ctx.cr6.eq) goto loc_3;\n\treturn;\nloc_3:\n\treturn;\n}\n'
           'DEFINE_REX_FUNC(sub_2) {\n\tif (ctx.cr6.eq) goto loc_4;\n\tctx.ctr.u64 = 1;\nloc_4:\n\treturn;\n}\n'
           'DEFINE_REX_FUNC(sub_4) {\n\tctx.cr6.eq = true;\n\tif (ctx.cr6.eq) {\n\t\tsub_9(ctx, base);\n\t\treturn;\n\t}\n'
           '\tif (ctx.cr5.eq) return;\n}\n'
           'DEFINE_REX_FUNC(sub_3) {\n\tctx.cr0.compare<int32_t>(1, 0, ctx.xer);\n\tif (ctx.cr0.eq) goto loc_5;\nloc_5:\n\treturn;\n}\n')
    src = src.replace('sub_9', 'sub_00000009')
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, 'x_recomp.0.cpp')
        open(p, 'w').write(src)
        out = []
        audit(p, out)
    assert [o.split(' ')[1] for o in out] == ['sub_1', 'sub_2', 'sub_4'], out


if __name__ == '__main__':
    selftest()
    from multiprocessing import Pool

    def one(p):
        o = []
        audit(p, o)
        return o

    files = [f for d in sys.argv[1:] for f in sorted(glob.glob(os.path.join(d, '*recomp*.cpp')))]
    with Pool(6) as pool:
        res = [l for part in pool.imap_unordered(one, files, 4) for l in part]
    print('\n'.join(sorted(res)))
    print(f'{len(res)} reads before a write in {len(files)} files')
    sys.exit(1 if res else 0)
