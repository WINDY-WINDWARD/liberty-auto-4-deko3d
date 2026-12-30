#!/usr/bin/env python3
"""Store-card pass for the GTA IV generated code (Switch store write tracking).

Renut proves cached vertex and index copies by exact hashing. With the store
cards, every guest store outside the stack also marks its 4 KB texture page
cards and its 64-byte stream line cards through the runtime marker. Renut then
reads the cards instead of hashing clean data.

The pass renames stores that may write outside the stack to their `_C` forms:
    REX_STORE_U32(ea, x)  -> REX_STORE_U32_C(ea, x)
    simde_mm_store_si128((simde__m128i*)REX_RAW_ADDR(ea), ...)
                          -> REX_CARD_RANGE(ea, 16u), simde_mm_store_si128(...)
    memset((void*)REX_RAW_ADDR(ea), 0, 32|128)
                          -> REX_CARD_RANGE(ea, 32u|128u), memset(...)
    __sync_bool_compare_and_swap(...REX_RAW_ADDR(ea)...)
                          -> (REX_CARD_RANGE(ea, 8u), __sync_bool_compare_and_swap(...))

Stores through the guest stack pointer (r1, or an ea derived from it) stay
plain. The marker declaration and macros are added to the generated gta4_init.h.

Usage: store_cards_generated.py <gta4-recomp>/generated [--restore] [--check]
Idempotent. --restore returns the generated tree to the plain stores.
"""
import argparse
import glob
import os
import re
import sys

R1 = re.compile(r'(?<![\w.])(?:ctx\.r1|r1l|l_r1|ll_r1|r1)\.[us](?:32|64)\b')
STORE = re.compile(r'\b(REX_STORE_U(?:8|16|32|64))\(')
VEC = 'simde_mm_store_si128((simde__m128i*)REX_RAW_ADDR(ea),'
VEC_CARD = 'REX_CARD_RANGE(ea, 16u), ' + VEC
DCBZ = re.compile(r'(?<![\w,] )\bmemset\(\(void\*\)REX_RAW_ADDR\(ea\), 0, (32|128)\);')
SYNC_CAS = '__sync_bool_compare_and_swap(reinterpret_cast<'
EA_SET = re.compile(r'^\s*ea = (.*);\s*$')
INSN = re.compile(r'^\s*// ')
R1_PLUS = re.compile(r'\s*(?:ctx\.)?(?:l{1,2}_)?r1\.(?:s64|u64|u32|s32) \+ -?\d+\s*')
REG_USE = re.compile(r'(?<![\w.])((?:ctx\.)?(?:l{1,2}_)?r\d+)\.(?:u32|s32|u64|s64)\b')
STRAIGHT_END = re.compile(r'^loc_|\(ctx, base|REX_CALL|REX_LOOP_|REX_LR_|[{}]')

MARKER = '// gta4nx: store cards (scripts/store_cards_generated.py)'
END = '// (end of store cards)\n'
MACROS = MARKER + '''
// The Switch store cards for Renut's cached vertex and index copies. The
// runtime keeps the card tables (xmemory.cpp). A card is 0 when the guest
// wrote it since Renut proved it clean. rex_cards_mark_ marks the 4 KB card of
// every texture page and the 64-byte card of every stream line that the store
// bytes touch, so each call passes the store's exact byte size: 1, 2, 4 or 8
// for a scalar, 16 for a vector, 32 or 128 for a memset, and 8 for a
// compare-and-swap. Stack and heap stores stay plain.
extern "C" void rex_cards_mark_(unsigned int guest_address, unsigned int bytes);
#define REX_CARD_RANGE(ea, n) rex_cards_mark_((u32)(ea), (u32)(n))
#define REX_CARD(ea) REX_CARD_RANGE((ea), 16u)
#define REX_STORE_U8_C(x, y) ({ const u32 rex_card_ea_ = (u32)(x); REX_CARD_RANGE(rex_card_ea_, 1u); REX_STORE_U8(rex_card_ea_, y); })
#define REX_STORE_U16_C(x, y) ({ const u32 rex_card_ea_ = (u32)(x); REX_CARD_RANGE(rex_card_ea_, 2u); REX_STORE_U16(rex_card_ea_, y); })
#define REX_STORE_U32_C(x, y) ({ const u32 rex_card_ea_ = (u32)(x); REX_CARD_RANGE(rex_card_ea_, 4u); REX_STORE_U32(rex_card_ea_, y); })
#define REX_STORE_U64_C(x, y) ({ const u32 rex_card_ea_ = (u32)(x); REX_CARD_RANGE(rex_card_ea_, 8u); REX_STORE_U64(rex_card_ea_, y); })
''' + END

UNDO = [
    (re.compile(r'\b(REX_STORE_U(?:8|16|32|64))_C\('), r'\1('),
    (re.compile(r'REX_CARD(?:_RANGE)?\(ea(?:, \d+u?)?\), (?=simde_mm_store_si128|memset\()'), ''),
    (re.compile(r'\(REX_CARD(?:_RANGE)?\(ea(?:, \d+u?)?\), (__sync_bool_compare_and_swap\([^\n;]+)\)(?=\s*;)'), r'\1'),
]


def restore_text(text):
    for rx, rep in UNDO:
        text = rx.sub(rep, text)
    return text


def first_arg(text, start):
    depth = 0
    i = start
    while i < len(text):
        c = text[i]
        if c in '([':
            depth += 1
        elif c in ')]':
            if depth == 0:
                return text[start:i]
            depth -= 1
        elif c == ',' and depth == 0:
            return text[start:i]
        i += 1
    return text[start:]


def stack_ea(lines, k):
    j = k
    while j >= 0:
        m = EA_SET.match(lines[j])
        if m:
            return bool(R1.search(m.group(1))) or derived_from_r1(lines, j, m.group(1))
        if j < k and INSN.match(lines[j]):
            return False
        j -= 1
    return False


def derived_from_r1(lines, j, expr):
    regs = set(REG_USE.findall(expr))
    if len(regs) != 1:
        return False
    reg = regs.pop()
    define = re.compile(r'^\t+' + re.escape(reg) + r'\.(?:u32|s32|u64|s64) = (.*);$')
    other_write = re.compile(r'(?<![\w.])' + re.escape(reg) + r'(?:\.\w+)?\s*=[^=]')
    for q in range(j - 1, max(-1, j - 400), -1):
        line = lines[q]
        if STRAIGHT_END.search(line):
            return False
        d = define.match(line)
        if d:
            return R1_PLUS.fullmatch(d.group(1)) is not None
        if other_write.search(line):
            return False
    return False


def stack_arg(arg, lines, k):
    arg = arg.strip()
    if arg == 'ea' or arg.startswith('ea ') or arg.startswith('(ea'):
        return stack_ea(lines, k)
    return bool(R1.search(arg))


def call_end(line, open_paren):
    depth = 0
    for i in range(open_paren, len(line)):
        if line[i] == '(':
            depth += 1
        elif line[i] == ')':
            depth -= 1
            if depth == 0:
                return i + 1
    return -1


def apply_line(lines, k, counts):
    line = lines[k]
    if INSN.match(line):
        return line
    out = []
    pos = 0
    for m in STORE.finditer(line):
        name = m.group(1)
        arg = first_arg(line, m.end())
        if stack_arg(arg, lines, k):
            counts['stack'] += 1
            continue
        out.append(line[pos:m.start()])
        out.append(name + '_C(')
        pos = m.end()
        counts[name] += 1
    out.append(line[pos:])
    line = ''.join(out)
    if VEC in line and VEC_CARD not in line:
        if stack_ea(lines, k):
            counts['stack'] += 1
        else:
            line = line.replace(VEC, VEC_CARD)
            counts['vector'] += 1
    m = DCBZ.search(line)
    dcbz_card = 'REX_CARD_RANGE(ea, %su), ' % (m.group(1) if m else '')
    if m and dcbz_card + 'memset' not in line:
        if stack_ea(lines, k):
            counts['stack'] += 1
        else:
            line = line[:m.start()] + dcbz_card + line[m.start():]
            counts['dcbz'] += 1
    if SYNC_CAS in line and 'REX_RAW_ADDR(ea)' in line and 'REX_CARD' not in line:
        start = line.index(SYNC_CAS)
        end = call_end(line, start + len('__sync_bool_compare_and_swap'))
        if end != -1 and line[end:].lstrip().startswith(';'):
            if stack_ea(lines, k):
                counts['stack'] += 1
            else:
                line = line[:start] + '(REX_CARD_RANGE(ea, 8u), ' + line[start:end] + ')' + line[end:]
                counts['cas'] += 1
    return line


def update_header(path, restore, check):
    text = open(path, encoding='utf-8').read()
    new = text
    if MARKER in new:
        start = new.index(MARKER)
        new = new[:start] + new[new.index(END, start) + len(END):]
    if not restore:
        anchor = '#define REX_LOAD_U8(x)'
        if anchor not in new:
            sys.exit('store_cards: no REX_LOAD_U8 anchor in ' + path)
        new = new.replace(anchor, MACROS + anchor, 1)
    if new != text and not check:
        open(path, 'w', encoding='utf-8', newline='\n').write(new)
    return new != text


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('gen')
    ap.add_argument('--restore', action='store_true')
    ap.add_argument('--check', action='store_true')
    a = ap.parse_args()
    counts = {'REX_STORE_U8': 0, 'REX_STORE_U16': 0, 'REX_STORE_U32': 0,
              'REX_STORE_U64': 0, 'vector': 0, 'dcbz': 0, 'cas': 0, 'stack': 0}
    changed = 0
    files = sorted(glob.glob(os.path.join(a.gen, 'gta4_recomp.*.cpp')))
    if not files:
        sys.exit('store_cards: no gta4_recomp.*.cpp under ' + a.gen)
    for path in files:
        text = open(path, encoding='utf-8').read()
        base = restore_text(text)
        if a.restore:
            new = base
        else:
            lines = base.split('\n')
            new = '\n'.join(apply_line(lines, k, counts) for k in range(len(lines)))
        if new != text:
            changed += 1
            if not a.check:
                open(path, 'w', encoding='utf-8', newline='\n').write(new)
    header = os.path.join(a.gen, 'gta4_init.h')
    header_changed = update_header(header, a.restore, a.check)
    if a.restore:
        print('store_cards: plain stores restored (%d files)' % changed)
    else:
        print('store_cards%s: %d stores U8, %d U16, %d U32, %d U64, %d vector, %d dcbz, %d cas; '
              '%d stack stores left plain (%d files, header %s)'
              % (' (check only)' if a.check else '', counts['REX_STORE_U8'], counts['REX_STORE_U16'],
                 counts['REX_STORE_U32'], counts['REX_STORE_U64'], counts['vector'], counts['dcbz'],
                 counts['cas'], counts['stack'], changed, 'changed' if header_changed else 'same'))


if __name__ == '__main__':
    main()
