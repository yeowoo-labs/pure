#!/usr/bin/env python3
"""The stencils the emitter puts code together from (core/module-emit.c), made when Pure is built, not when it runs:
core/stencils-aarch64.inc, kept in the repository, so a build needs no more than a C compiler.

A stencil is the machine code of one small C function, compiled by gcc, with its holes found: the registers its
operands and its result are in, and its constants. The function calls what an instruction means (core/module-ops.h) on
arguments that are registers, and ends in a tail call of what follows:

    void f(i64 x0, ..., i64 x7) { i64 r; if (pure_op_i64(PURE_OP_I64_ADD, x0, x1, &r)) { lose2_9(); return; }
                                  return next(x0, x1, r, x3, ..., x7); }

so its body is the instruction's code and nothing of a call: `adds x2, x0, x1; b.vs lose2_9` (the branch to next, its
last word, is left out: what follows comes next). Nothing here knows an instruction's encoding:

  registers   the same function compiled with its operands in three placements; a field of five bits that follows a
              role through the three is that role's hole; the words rebuilt from the holes must be the compiler's
  constants   a class of them (S: a shift's amount, 1..63; I: a small amount, 1..4095; O: a slot's number, 0..4095;
              U: a constant to set, 0..65535): compiled with other values, the bits of a word that move are bits of
              the value, or of v - 1, 64 - v, ...: one form a word (a run of them the form's lowest bits). Every value of the class is compiled and compared
              (the stencils of one operation; the pairs on a sample and on pairs of values with structure); a value the
              compiler treats apart is the hole's exception, and has a stencil of its own with the constant written in
  pairs       two operations in one stencil, kept only where the compiler's body is shorter than its parts' together:
              which two this machine joins is not written here
  aliases     where a stencil writes its result before it has read an operand, a second body compiled with the result
              in that operand's register

A fault leaves by a branch to lose<site>_<kind> (site: which of the stencil's operations, 0 and 1 its operands', 2 its
own; kind: the PureFault), the work running out to fail, a loop's or a branch's other way to head.

  tools/stencils.py build [OUT]     core/stencils-aarch64.inc (or OUT) made again: gcc 14, nine minutes on a Pi 5
  tools/stencils.py same            made again and compared with the file kept: the same bytes, or it says what moved
  tools/stencils.py probe PROBE     the file kept is what the compiler makes now; each stencil filled by the C that the
                                    emitter fills it with (build/stencil-probe), for registers and constants drawn,
                                    is the compiler's own code for the same function with those constants written in;
                                    and each stencil of two constants is, on pairs of them (two shift amounts on
                                    every pair, the others on 2,000 drawn); and that C (a filler: code written here
                                    of where a stencil's holes are) gives the words the holes give, on every value a
                                    one-constant hole takes and on those pairs

The compiler is pinned (gcc's major version is written in the file): another one makes other code, and then the file is
made again and looked at.
"""
import bisect, json, os, random, re, struct, subprocess, sys, tempfile, time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
KEPT = ROOT / 'core' / 'stencils-aarch64.inc'
CC = os.environ.get('STENCIL_CC', 'gcc')
FIXED = [9, 10, 11, 12, 13, 14, 15, 18]  # not the compiler's to use: a stencil's own are x8, x16 and x17
# (Of the registers of numbers none is fixed: with any fixed, gcc 14 copies an operand to d31 before it compares or
# stores it. A stencil's own are then d16 to d31, which a call does not keep; values live in d0 to d15.)
FLAGS = ['-O2', '-std=c17', '-fno-asynchronous-unwind-tables', '-ffunction-sections', '-w', '-fno-ipa-icf',
         *[f'-ffixed-x{r}' for r in FIXED]]
# (-fno-ipa-icf: gcc folds a function into another that computes the same with its operands in another order, and the
# body is then the other's: a stencil's code would depend on what was compiled beside it)
PARAMS = ', '.join([f'i64 x{i}' for i in range(8)] + [f'double d{i}' for i in range(8)])
ARGS = [f'x{i}' for i in range(8)] + [f'd{i}' for i in range(8)]
# Three placements of a stencil's registers, each keeping their order (a compiler may order a commutative instruction's
# operands by register: the placements must agree on it). A role is an i64's register (x) or a number's (d), and the
# two are placed apart: a field of five bits that follows one role through the three placements follows no other.
PLACE = {'x': (lambda j: j, lambda j: j + 1, lambda j: j + 2), 'd': (lambda k: k + 1, lambda k: k + 3, lambda k: k + 2)}
JUMP26, CONDBR19, TSTBR14, CALL26 = 282, 280, 279, 283
RELOCS = {JUMP26: 0, CONDBR19: 1, TSTBR14: 2, CALL26: 3}


def places(kinds, placement):
    """Each role's register in a placement: (x or d, its number)."""
    out, seen = [], {'x': 0, 'd': 0}
    for kind in kinds:
        out.append((kind, PLACE[kind][placement](seen[kind])))
        seen[kind] += 1
    return out
CHUNK = 2000

# ---- What an instruction means: the function of core/module-ops.h, and the faults it may give (core/module.h's PureFault)
FAULT = {'DIVIDE': 1, 'NON_FINITE': 2, 'CLAMP': 3, 'LIMIT': 4, 'NOT_FOUND': 5, 'MEMORY': 8, 'OVERFLOW': 9, 'WORK': 10}
QUIET = {'cmp', 'cmn', 'tst', 'fcmp', 'fcmpe', 'ccmp', 'ccmn', 'fccmp', 'fccmpe', 'cbz', 'cbnz', 'tbz', 'tbnz', 'str', 'strb', 'strh', 'stur', 'stp', 'nop', 'ret', 'br'}  # what writes no register
OTHER = 15  # no fault: the exit of what a stencil leaves to the executor's step (the emitter writes the step's code there)
STOP = 14   # no fault: the exit of a check that only the checking builds make (the process stops there)
OPS = ('+', '-', '*', '&', '|', '^', '<<', '>>')
MEANS = {'+': ('pure_op_i64(PURE_OP_I64_ADD, {a}, {b}, &{r})', ('OVERFLOW',)),
         '-': ('pure_op_i64(PURE_OP_I64_SUB, {a}, {b}, &{r})', ('OVERFLOW',)),
         '*': ('pure_op_i64(PURE_OP_I64_MUL, {a}, {b}, &{r})', ('OVERFLOW',)),
         '&': ('pure_op_i64_bits(PURE_BITS_AND, {a}, {b}, &{r})', ()),
         '|': ('pure_op_i64_bits(PURE_BITS_OR, {a}, {b}, &{r})', ()),
         '^': ('pure_op_i64_bits(PURE_BITS_XOR, {a}, {b}, &{r})', ()),
         '<<': ('pure_op_i64_bits(PURE_BITS_LEFT, {a}, {b}, &{r})', ('LIMIT', 'OVERFLOW')),
         '>>': ('pure_op_i64_bits(PURE_BITS_RIGHT, {a}, {b}, &{r})', ('LIMIT',))}
# The instructions with a stencil of their own and none of two operations: the call of the meaning, its faults.
ALONE = {'neg': ('pure_op_i64_neg({a}, &{r})', ('OVERFLOW',)),
         'div': ('pure_op_i64_divide(PURE_OP_I64_DIV, {a}, {b}, &{r})', ('DIVIDE', 'OVERFLOW')),
         'mod': ('pure_op_i64_divide(PURE_OP_I64_MOD, {a}, {b}, &{r})', ('DIVIDE', 'OVERFLOW')),
         'min': ('(({r} = pure_op_i64_least(PURE_OP_I64_MIN, {a}, {b})), PURE_FAULT_NONE)', ()),
         'max': ('(({r} = pure_op_i64_least(PURE_OP_I64_MAX, {a}, {b})), PURE_FAULT_NONE)', ())}
# A number's instructions (binary64): pure_op_number's, each with the faults it may give.
NUMBER = {'+': ('PURE_OP_ADD', ('NON_FINITE',)), '-': ('PURE_OP_SUB', ('NON_FINITE',)), '*': ('PURE_OP_MUL', ('NON_FINITE',)),
          '/': ('PURE_OP_DIV', ('DIVIDE', 'NON_FINITE')), 'min': ('PURE_OP_MIN', ('NON_FINITE',)), 'max': ('PURE_OP_MAX', ('NON_FINITE',)),
          '<': ('PURE_OP_LT', ()), '<=': ('PURE_OP_LE', ()), '>': ('PURE_OP_GT', ()), '>=': ('PURE_OP_GE', ()), '==': ('PURE_OP_EQ', ()),
          '!=': ('PURE_OP_NE', ()), 'and': ('PURE_OP_AND', ()), 'or': ('PURE_OP_OR', ())}
RELATIONS = {'<': 'PURE_LESS', '<=': 'PURE_LESS_EQUAL', '>': 'PURE_GREATER', '>=': 'PURE_GREATER_EQUAL', '==': 'PURE_EQUAL',
             '!=': 'PURE_NOT_EQUAL'}

CLASSES = {'S': (1, 63), 'I': (1, 4095), 'O': (0, 4095), 'U': (0, 65535)}
CLASS_NUMBER = {'S': 1, 'I': 2, 'O': 3, 'U': 4}
RIGHT = {'+': ('I',), '-': ('I',), '<<': ('S',), '>>': ('S',)}    # the classes an operation's right operand may be
NAMED = {'&': (0xFFFFFFFF, 0xFFFF, 0xFF), '^': (-1,)}             # constants written into a shape as they are
BASE = {'S': (7, 13), 'I': (21, 37), 'O': (5, 9), 'U': (0x1234, 0x2345)}
R = ('r',)
D = ('d',)  # a number's register
# A leaf's number in the table an operand is looked up by (core/module-stencil.h): a register, a class, a named constant.
LEAVES = [R, ('c', 'S'), ('c', 'I'), ('c', 'O'), ('c', 'U'), ('n', 0xFFFFFFFF), ('n', 0xFFFF), ('n', 0xFF), ('n', -1)]


def lit(value):
    return '(-INT64_C(9223372036854775807) - 1)' if value == -2 ** 63 else f'(-INT64_C({-value}))' if value < 0 else f'INT64_C({value})'


# ---- A shape's C

def code_of(tree, roles, consts, body, site=2):
    """A tree's C: the expression of its value, its operations' statements added to body (each calls its meaning and
    leaves by its fault's exit). roles: its register leaves, in order; consts: the classes of its constant holes."""
    t = tree[0]
    if t in ('r', 'd'):
        roles.append('x' if t == 'r' else 'd')
        return f'p{len(roles) - 1}'
    if t == 'c':
        consts.append(tree[1])
        return f'k{tree[1]}{len(consts) - 1}'
    if t == 'n':
        return lit(tree[1])
    if t in ('op', 'alone'):
        a = code_of(tree[2], roles, consts, body, 0)
        b = code_of(tree[3], roles, consts, body, 1) if len(tree) > 3 else None
        call, kinds = (MEANS if t == 'op' else ALONE)[tree[1]]
        r = f't{len(body)}'
        text = f'i64 {r}; PureFault f{r} = {call.format(a=a, b=b, r=r)}; '
        if kinds:
            text += f'if (__builtin_expect(f{r} != PURE_FAULT_NONE, 0)) {{ '
            for kind in kinds[:-1]:
                text += f'if (f{r} == PURE_FAULT_{kind}) {{ lose{site}_{FAULT[kind]}(); return; }} '
            text += f'lose{site}_{FAULT[kinds[-1]]}(); return; }}'
        else:
            text += f'(void)f{r};'
        body.append(text)
        return r
    if t == 'num':  # a number's instruction of two numbers
        a, b = code_of(tree[2], roles, consts, body, 0), code_of(tree[3], roles, consts, body, 1)
        op, kinds = NUMBER[tree[1]]
        r = f't{len(body)}'
        text = f'double {r}; PureFault f{r} = pure_op_number({op}, {a}, {b}, &{r}); '
        if kinds:
            text += f'if (__builtin_expect(f{r} != PURE_FAULT_NONE, 0)) {{ '
            for kind in kinds[:-1]:
                text += f'if (f{r} == PURE_FAULT_{kind}) {{ lose{site}_{FAULT[kind]}(); return; }} '
            text += f'lose{site}_{FAULT[kinds[-1]]}(); return; }}'
        else:
            text += f'(void)f{r};'
        body.append(text)
        return r
    if t == 'from':  # I64_FROM (a number an i64) and NUM_FROM (an i64 a number)
        a = code_of(tree[2], roles, consts, body, 0)
        r = f't{len(body)}'
        body.append(f'{"i64" if tree[1] == "i64" else "double"} {r}; if (__builtin_expect(pure_op_{tree[1]}_from({a}, &{r}) != PURE_FAULT_NONE, 0)) '
                    f'{{ lose{site}_{FAULT["LIMIT"]}(); return; }}')
        return r
    if t == 'raw':  # C as it is: the expression, its roles' kinds (p0.. in it), its constants' classes (kC0..), statements before it
        base = len(roles)
        renumber = lambda text: re.sub(r'\bp(\d+)\b', lambda m: f'p{base + int(m.group(1))}', text)
        roles.extend(tree[2])
        consts.extend(tree[3] if len(tree) > 3 else ())
        if len(tree) > 4:
            body.append(renumber(tree[4]))
        return renumber(tree[1])
    if t == 'place':  # 16 bits at a place of 64, the rest 0
        return f'(i64)((uint64_t)({code_of(tree[2], roles, consts, body)}) << {tree[1]})'
    if t == 'keep':  # 16 bits put at a place of a value, the rest of it kept
        a, k = code_of(tree[2], roles, consts, body), code_of(tree[3], roles, consts, body)
        return f'(i64)(((uint64_t)({a}) & ~(UINT64_C(0xFFFF) << {tree[1]})) | (uint64_t)({k}) << {tree[1]})'
    kids = [code_of(k, roles, consts, body, n) for n, k in enumerate(tree[1:])] if t not in ('if2', 'un', 'rel') else []
    if t == 'un':  # NEG, NOT, FLOOR
        return f'pure_op_{tree[1]}({code_of(tree[2], roles, consts, body, 0)})'
    if t == 'rel':  # I64_COMPARE's value: a bool, which is a number
        a, b = code_of(tree[2], roles, consts, body, 0), code_of(tree[3], roles, consts, body, 1)
        return f'(double)pure_op_i64_related({RELATIONS[tree[1]]}, {a}, {b})'
    if t == 'zero':  # what JZ branches on: a number that is 0
        return f'({kids[0]}) == 0'
    if t == 'whole':  # a position that is no whole number
        return f'pure_op_whole({kids[0]}) != PURE_FAULT_NONE'
    if t == 'outside':  # a position outside a count
        return f'pure_op_within({kids[0]}, (double)(uint64_t)({kids[1]})) != PURE_FAULT_NONE'
    if t == 'bits':  # a number of its bits, and back
        return f'number_of({kids[0]})'
    if t == 'bits_of':
        return f'bits_of({kids[0]})'
    if t == 'loadd':
        return f'((const double *){kids[0]})[{kids[1]}]'
    if t == 'stored':
        return f'((double *){kids[0]})[{kids[1]}] = {kids[2]}'
    if t == 'load':
        return f'((const i64 *){kids[0]})[{kids[1]}]'
    if t == 'byte':
        return f'(i64)((const unsigned char *){kids[0]})[{kids[1]}]'
    if t == 'store':
        return f'((i64 *){kids[0]})[{kids[1]}] = {kids[2]}'
    if t == 'ge':  # an unsigned comparison: a position at or past a count
        return f'(uint64_t)({kids[0]}) >= (uint64_t)({kids[1]})'
    if t == 'lt':
        return f'({kids[0]}) < ({kids[1]})'
    assert t == 'if2', tree  # two of them, a branch when either (|) or both (&) hold
    return f'(({code_of(tree[2], roles, consts, body)}) {tree[1]} ({code_of(tree[3], roles, consts, body)}))'


def spec(kind, tree, **more):
    roles, consts, body = [], [], []
    text = tree if isinstance(tree, str) else code_of(tree, roles, consts, body)
    if kind == 'charge' and isinstance(tree, str):
        roles, consts = ['x'] * more.pop('n', 1), list(more.pop('classes', ['I']))
    return dict(kind=kind, text=text, body=body, n=len(roles), kinds=roles, classes=consts, tree=tree, **more)


def kinds_of(s, alias):
    """A spec's roles: its operands', then its result's (out: x, or d for a number's) where that is not an operand's."""
    return list(s['kinds']) + ([s.get('out', 'x')] if s['kind'] == 'set' and alias is None else [])


def key_of(s, alias=None):
    return f'{s["kind"]}|{"" if alias is None else alias}|{" ".join(s["body"])} {s["text"]}|{s.get("fault", "")}|{"".join(s["kinds"])}{s.get("out", "")}'


def function(name, s, alias, placement, values):
    """The C function of a spec: its registers in a placement, its constant holes given values."""
    kind, n = s['kind'], s['n']
    regs = places(kinds_of(s, alias), placement)
    name_of = lambda role: f'{regs[role][0]}{regs[role][1]}'
    sub = lambda t: re.sub(r'\bk[SIOU](\d+)\b', lambda m: lit(values[int(m.group(1))]), re.sub(r'\bp(\d+)\b', lambda m: name_of(int(m.group(1))), t))
    text, body, call = sub(s['text']), sub(' '.join(s['body'])), ', '.join(ARGS)
    body = body.replace('@head@', f'{{ TAIL return head({call}); }}')  # the stencil's other way: what it does not do itself
    if kind == 'ret':
        return f'void {name}(void) {{ }}'
    if kind == 'jump':   # to head
        return f'void {name}({PARAMS}) {{ TAIL return head({call}); }}'
    if kind == 'call':   # the one word that calls: taken out of a function that does nothing else
        return f'void {name}(void) {{ callee(); callee(); }}'  # twice: the last call of a function is a jump
    if kind == 'check':  # the fault's exit when the text holds
        return f'void {name}({PARAMS}) {{ {body} if (__builtin_expect({text}, 0)) {{ lose2_{s["fault"]}(); return; }} TAIL return next({call}); }}'
    if kind == 'branch':  # to head when the text holds
        return f'void {name}({PARAMS}) {{ {body} if (__builtin_expect({text}, 0)) {{ TAIL return head({call}); }} TAIL return next({call}); }}'
    out = list(ARGS)
    if kind == 'charge':  # role 0 is the work left: to fail below the amount (the registers as they are), else less the amount
        out[ARGS.index(name_of(0))] = f'{name_of(0)} - {text}'
        return (f'void {name}({PARAMS}) {{ if (__builtin_expect((uint64_t){name_of(0)} < (uint64_t){text}, 0)) {{ TAIL return fail({call}); }} '
                f'TAIL return next({", ".join(out)}); }}')
    if kind == 'store':
        return f'void {name}({PARAMS}) {{ {body} {text}; TAIL return next({call}); }}'
    assert kind == 'set', kind
    out[ARGS.index(name_of(alias if alias is not None else n))] = text
    return f'void {name}({PARAMS}) {{ {body} TAIL return next({", ".join(out)}); }}'


# ---- The compiler's code

def read_elf(path):
    """A relocatable aarch64 object's functions: their words and relocations (word index, type, symbol)."""
    data = Path(path).read_bytes()
    assert data[:4] == b'\x7fELF' and data[4] == 2 and data[5] == 1
    shoff, = struct.unpack_from('<Q', data, 0x28)
    shentsize, shnum, _ = struct.unpack_from('<HHH', data, 0x3A)
    secs = []
    for i in range(shnum):
        name, typ, _, _, off, size, link, info, _, _ = struct.unpack_from('<IIQQQQIIQQ', data, shoff + i * shentsize)
        secs.append({'name': name, 'type': typ, 'off': off, 'size': size, 'link': link, 'info': info})
    text = lambda sec, o: data[sec['off'] + o:data.index(b'\0', sec['off'] + o)].decode()
    symtab = next(s for s in secs if s['type'] == 2)
    syms = []
    for i in range(symtab['size'] // 24):
        name, info, _, shndx, value, size = struct.unpack_from('<IBBHQQ', data, symtab['off'] + i * 24)
        syms.append({'name': text(secs[symtab['link']], name), 'info': info, 'shndx': shndx, 'value': value, 'size': size})
    funcs, by_sec = {}, {}
    for s in syms:
        if s['info'] & 0xF == 2:
            sec = secs[s['shndx']]
            f = {'words': list(struct.unpack_from(f'<{s["size"] // 4}I', data, sec['off'] + s['value'])), 'relocs': [],
                 'sec': s['shndx'], 'value': s['value'], 'size': s['size']}
            funcs[s['name']] = f
            by_sec.setdefault(s['shndx'], []).append(f)
    for r in secs:
        if r['type'] == 4:
            for i in range(r['size'] // 24):
                off, info, _ = struct.unpack_from('<QQq', data, r['off'] + i * 24)
                for f in by_sec.get(r['info'], ()):
                    if f['value'] <= off < f['value'] + f['size']:
                        f['relocs'].append(((off - f['value']) // 4, info & 0xFFFFFFFF, syms[info >> 32]['name']))
    return funcs


LABEL = re.compile(r'^(\.L\w+):\s*(//.*)?$')
STUB = re.compile(r'^\s+b\s+(next|head|fail|lose\d_\d+)\s*$')
GONE = re.compile(r'^\s+(b|ret|br)\b(?!\.)')
NAME = re.compile(r'(?<![\w.])\.L\w+')
FLAG_OTHER = {a: b for pair in ('eq ne', 'cs cc', 'hs lo', 'mi pl', 'vs vc', 'hi ls', 'ge lt', 'gt le') for a, b in (pair.split(), pair.split()[::-1])}
FLAG_OVER = re.compile(r'^\s+b\.?(' + '|'.join(FLAG_OTHER) + r')\s+next\s*$')


def threaded(asm):
    """The compiler's assembly with every stub (a local label, then one unconditional branch out of the function, not
    fallen into) taken out, and the branches to it sent where it went. It reads a label's line and the mnemonic `b`."""
    lines = asm.split('\n')
    code = [k for k, l in enumerate(lines) if l.strip() and not l.strip().startswith(('.', '//', '#')) and not re.match(r'^[\w.$]+:', l.strip())]
    to, kill = {}, set()
    for at, line in enumerate(lines):
        m = LABEL.match(line)
        if not m:
            continue
        i = bisect.bisect_right(code, at)
        if i == 0 or i >= len(code):
            continue
        if any(l.strip() and not l.strip().startswith(('//', '#')) for l in lines[at + 1:code[i]]):
            continue  # something between the label and the branch (a function's end, the next one's name): not a stub
        t = STUB.match(lines[code[i]])
        if t and GONE.match(lines[code[i - 1]]):
            to[m.group(1)] = t.group(1)
            kill |= {at, code[i]}
    lines = ['' if k in kill else NAME.sub(lambda m: to.get(m.group(0), m.group(0)), l) if '.L' in l else l for k, l in enumerate(lines)]
    # A function that ends `b.cc next; b there` ends `b.!cc there; b next`: the compiler does not turn a comparison
    # of numbers about (a < b is not the other way of a >= b where one is no number), but a condition of the flags has
    # its exact other, whatever set them.
    code = [k for k, l in enumerate(lines) if l.strip() and not l.strip().startswith(('.', '//', '#')) and not re.match(r'^[\w.$]+:', l.strip())]
    for i, k in enumerate(code[:-1]):
        over, last = FLAG_OVER.match(lines[k]), STUB.match(lines[code[i + 1]])
        ends = code[i + 2] if i + 2 < len(code) else len(lines)
        if over and last and any(l.strip() == '.cfi_endproc' for l in lines[code[i + 1]:ends]) and not any(l.strip() for l in lines[k + 1:code[i + 1]]):
            lines[k], lines[code[i + 1]] = f'\tb{FLAG_OTHER[over.group(1)]}\t{last.group(1)}', '\tb\tnext'
    return '\n'.join(lines)


class Compiler:
    def __init__(self, work):
        self.work, self.count, self.batches = Path(work), 0, 0
        self.version = subprocess.run([CC, '-dumpfullversion'], capture_output=True, text=True, check=True).stdout.strip()

    def one(self, at, bodies):
        source, text, obj = (self.work / f'stencils-{os.getpid()}-{at}.{e}' for e in 'cso')
        exits = sorted({m for b in bodies for m in re.findall(r'\blose\d_\d+\b', b)})
        head = ['#include "module-ops.h"', '#include "module-list-shape.h"', '#include "module-run.h"', '#include <string.h>', 'typedef int64_t i64;', '#define TAIL',
                f'extern void next({PARAMS}); extern void head({PARAMS}); extern void fail({PARAMS}); extern void callee(void);',
                'static inline double number_of(i64 bits) { double d; memcpy(&d, &bits, 8); return d; }',
                'static inline i64 bits_of(double d) { i64 bits; memcpy(&bits, &d, 8); return bits; }',
                # the runtime's reader of a number, within what calls it whatever else the unit holds: read_double the
                # compiler only may inline, and it left a call where many functions of one unit call it
                'static inline __attribute__((always_inline, flatten)) double number_at(const unsigned char *p) { return read_double(p); }',
                *[f'extern void {e}(void);' for e in exits]]
        source.write_text('\n'.join(head + bodies) + '\n')
        subprocess.run([CC, *FLAGS, f'-I{ROOT / "core"}', '-S', str(source), '-o', str(text)], check=True)
        asm = threaded(text.read_text())
        text.write_text(asm)
        subprocess.run([CC, '-c', str(text), '-o', str(obj)], check=True)
        funcs = read_elf(obj)
        # A stencil keeps nothing on the machine's stack: where the compiler ran out of registers (it has three of its
        # own) and made a frame, there is no stencil.
        name = None
        for line in asm.split('\n'):
            m = re.match(r'^(f\d+):', line)
            code = line.split('//')[0].strip()
            if m:
                name = m.group(1)
            elif name in funcs and code and not code.startswith('.') and not code.endswith(':'):
                if re.search(r'\b(sp|x29|x30)\b', code):
                    funcs[name]['framed'] = True
                mnemonic, _, rest = code.partition('\t')
                funcs[name].setdefault('asm', []).append((mnemonic.strip(), [o.strip() for o in rest.split(',')] if rest.strip() else []))
        for e in (source, text, obj):
            e.unlink()
        return funcs

    def run(self, jobs):
        """jobs: (spec, alias, placement, values) -> each one's words and relocations, in order."""
        chunks = [jobs[i:i + CHUNK] for i in range(0, len(jobs), CHUNK)]
        bodies = [[function(f'f{i}', *job) for i, job in enumerate(chunk)] for chunk in chunks]
        out = []
        with ThreadPoolExecutor(4) as pool:
            for chunk, funcs in zip(chunks, pool.map(self.one, range(self.batches, self.batches + len(chunks)), bodies)):
                out += [funcs[f'f{i}'] for i in range(len(chunk))]
        self.batches += len(chunks)
        self.count += len(jobs)
        return out


# ---- The holes

def samples(cls, exhaustive, extra=()):
    lo, hi = CLASSES[cls]
    if exhaustive or cls == 'S':
        return list(range(lo, hi + 1))
    rnd = random.Random(cls)
    s = {lo, lo + 1, lo + 2, hi, hi - 1, *BASE[cls]} | {v for k in range(17) for v in ((1 << k) - 1, 1 << k, (1 << k) + 1) if lo <= v <= hi}
    return sorted(s | {v for v in extra if lo <= v <= hi} | {rnd.randint(lo, hi) for _ in range(16)})


def base_values(s):
    seen, out = {}, []
    for cls in s['classes']:
        out.append(BASE[cls][seen.get(cls, 0)])
        seen[cls] = seen.get(cls, 0) + 1
    return out


def next_field(typ, words):
    """A branch's field (of a relocation's type) for a target so many words on."""
    return words & 0x3FFFFFF if typ in (JUMP26, CALL26) else (words & 0x7FFFF) << 5 if typ == CONDBR19 else (words & 0x3FFF) << 5


def kept_words(st, words):
    """A stencil's words as the file keeps them and stencil_put gives them: each branch to what follows it filled in."""
    words = list(words)
    for w, typ, sym in st['relocs']:
        if sym == 'next':
            words[w] |= next_field(typ, len(words) - w)
    return words


def instance(st, regs, values):
    """A stencil's words with its holes filled (as core/module-stencil.h's stencil_put fills them)."""
    words = list(st['words'])
    for k, v in zip(st['consts'], values):
        if 'table' in k:
            for w, x in k['table'][v]:
                words[w] ^= x
        else:
            for w, i, j, sign, c in k['fields']:
                words[w] = words[w] & ~(1 << i) | ((sign * v + c) >> j & 1) << i
    for w, p, role in st['holes']:
        words[w] = words[w] & ~(31 << p) | regs[role] << p
    return words


FORMS = [(1, 0)] + sorted(((sign, c) for sign in (1, -1) for c in range(-2, 66) if (sign, c) != (1, 0)), key=lambda f: (abs(f[1]), -f[0]))
SIGNS = {}


def signatures(values):
    """For each form of a value (sign * v + c): the bit of it that gives each pattern over these values."""
    if values not in SIGNS:
        out = []
        for sign, c in FORMS:
            by = {}
            for j in range(16, -1, -1):
                by[tuple((sign * v + c) >> j & 1 for v in values)] = j
            out.append(((sign, c), by))
        SIGNS[values] = out
    return SIGNS[values]


def exit_of(sym):
    return sym in ('next', 'head', 'fail') or re.fullmatch(r'lose\d_\d+', sym)


def derive(s, alias, base, variants, cross):
    """The holes of one stencil from its compilations: base (three placements of its registers), variants (for each
    constant hole, (value, compiled) at the first placement), cross ((values, compiled) at the third)."""
    kind, n = s['kind'], s['n']
    kinds = [] if kind in ('ret', 'call', 'jump') else kinds_of(s, alias)
    roles = len(kinds)
    regs = [[number for _, number in places(kinds, placement)] for placement in range(3)]
    a, b, c = base
    if kind == 'call':  # the word with the call's relocation, nothing of the frame around it
        at = [w for w, typ, sym in a['relocs'] if typ == CALL26 and sym == 'callee']
        if not at:
            return None, 'no call'
        return {'words': [a['words'][at[0]]], 'relocs': [[0, CALL26, 'callee']], 'holes': [], 'consts': [], 'n': 0}, None
    if any(f.get('framed') for f in base):
        return None, 'the compiler gave it a frame'
    # What a stencil leaves to the executor's step (its other way out, no fault) it leaves with every register as it
    # was but its result's: the emitter writes the values to their slots from their registers there. An exit takes no
    # arguments, so the compiler is free to use an argument's register on the way to one: the assembly before the last
    # branch to that exit is read for an instruction that writes one (its first operand; both of an ldp).
    for placement, f in enumerate(base):
        lines = f.get('asm', [])
        last = max((i for i, (_, ops) in enumerate(lines) if ops and ops[-1] == f'lose2_{OTHER}'), default=-1)
        if last < 0:
            continue
        placed = places(kinds, placement)
        free = {f'{placed[-1][0]}{placed[-1][1]}'} if kind == 'set' and alias is None else set()
        for mnemonic, ops in lines[:last]:
            if mnemonic in QUIET or re.fullmatch(r'b(\.?(eq|ne|cs|cc|hs|lo|mi|pl|vs|vc|hi|ls|ge|lt|gt|le))?', mnemonic):
                continue
            for op in ops[:2 if mnemonic == 'ldp' else 1]:
                m = re.fullmatch(r'([xwdsv])(\d+)', op)
                if m and int(m.group(2)) <= 7 and f'{"x" if m.group(1) in "xw" else "d"}{m.group(2)}' not in free:
                    return None, 'its other way does not keep a register'
    same = lambda f, g: len(f['words']) == len(g['words']) and f['relocs'] == g['relocs']
    if not (same(a, b) and same(a, c)):
        return None, 'the placements differ in shape'
    for w, typ, sym in a['relocs']:
        if typ not in (JUMP26, CONDBR19, TSTBR14) or not exit_of(sym):
            return None, f'relocation {typ} to {sym}'
    holes = []
    for w, word in enumerate(a['words']):
        fields = [(p, role) for role in range(roles) for p in range(28)
                  if (word >> p) & 31 == regs[0][role] and (b['words'][w] >> p) & 31 == regs[1][role] and (c['words'][w] >> p) & 31 == regs[2][role]]
        for other, r in ((b, regs[1]), (c, regs[2])):
            rebuilt = word
            for p, role in fields:
                rebuilt = rebuilt & ~(31 << p) | r[role] << p
            if rebuilt != other['words'][w]:
                return None, 'a word is not its register fields'
        holes += [(w, p, role) for p, role in fields]
    st = {'words': list(a['words']), 'relocs': [list(r) for r in a['relocs']], 'holes': holes, 'consts': [], 'n': n}
    for h, cls in enumerate(s['classes']):
        # A value the compiler treats apart is other code of the stencil's own, and the constant is no field there. A
        # call left in a value's code is not that: a function the compiler only may inline, left a call in that value's
        # unit (the unit's growth): the text is to call what is always within it.
        for v, f in variants[h]:
            for _, typ, sym in f['relocs']:
                if typ not in (JUMP26, CONDBR19, TSTBR14) or not exit_of(sym):
                    return None, f'a call is left (relocation {typ} to {sym or "a function of its unit"}) where a constant of class {cls} is {v}'
        breaks = [v for v, f in variants[h] if not same(a, f)]
        good = [(v, f) for v, f in variants[h] if same(a, f)]
        fields, bad = None, set()
        for attempt in range(6):  # the bits that move over a few values are looked at; a value the compiler treats apart may be among them: again
            look = random.Random(f'{h} {attempt}').sample(good, min(24, len(good)))
            mask = [0] * len(a['words'])
            for v, f in look:
                for w, word in enumerate(f['words']):
                    mask[w] |= word ^ look[0][1]['words'][w]
            signs = signatures(tuple(v for v, _ in look))
            fields, bad = [], set()
            for w, m in enumerate(mask):  # a word's bits follow one form of the value (v, v - 1, 64 - v, ...): the form with the fewest values it fails on
                bits = [i for i in range(32) if m >> i & 1]
                if not bits:
                    continue
                sig = {i: tuple(f['words'][w] >> i & 1 for _, f in look) for i in bits}
                best = None
                for form, by in signs:
                    if not all(sig[i] in by for i in bits):
                        continue
                    mine = [(w, i, by[sig[i]], *form) for i in bits]
                    probe = {'words': a['words'], 'consts': [{'fields': mine}], 'holes': []}
                    wrong = {v for v, f in good if instance(probe, [], [v])[w] != f['words'][w]}
                    if best is None or len(wrong) < len(best[1]):
                        best = (mine, wrong)
                    if not wrong:
                        break
                if best is None:
                    fields = None
                    break
                fields += best[0]
                bad |= best[1]
            if fields is not None:  # and the words that did not move among those looked at
                probe = {'words': a['words'], 'consts': [{'fields': fields}], 'holes': []}
                bad |= {v for v, f in good if instance(probe, [], [v]) != f['words']}
                if len(bad) <= len(good) // 4:
                    break
        if cls == 'S' and (fields is None or bad):  # a small class: the compiler's words for every value, as differences
            table = {v: [(w, f['words'][w] ^ a['words'][w]) for w in range(len(a['words'])) if f['words'][w] != a['words'][w]] for v, f in good}
            st['consts'].append({'cls': cls, 'table': table, 'except': breaks})
            continue
        if fields is None:
            return None, f'a constant of class {cls} is not a field'
        k = {'cls': cls, 'fields': fields, 'except': sorted(set(breaks) | bad)}
        if len(k['except']) > len(variants[h]) // 4:
            return None, f'a constant of class {cls} is a field for too few values'
        st['consts'].append(k)
    for values, f in cross:
        if any(v in k['except'] for v, k in zip(values, st['consts'])):
            continue
        if not same(a, f) or instance(st, regs[2], values) != f['words']:
            return None, 'the holes are not independent'
    if kind not in ('ret', 'jump'):
        if st['relocs'] and st['relocs'][-1] == [len(st['words']) - 1, JUMP26, 'next']:
            st['words'].pop()
            st['relocs'].pop()
        elif not any(sym == 'next' for _, _, sym in st['relocs']):
            return None, 'no tail call of next'
    if kind == 'set' and alias is None:  # may the result be an operand's register (one of its kind): no hole of the result before the operand's last
        first = min((w for w, _, role in holes if role == n), default=0)
        st['safe'] = [kinds[j] == kinds[n] and first >= max((w for w, _, role in holes if role == j), default=0) for j in range(n)]
        st['alike'] = [kinds[j] == kinds[n] for j in range(n)]
    return st, None


def treat(cc, specs, exhaustive, extra):
    """Every spec's stencil ((spec, alias) -> stencil or the reason there is none)."""
    jobs, plan = [], []
    rnd = random.Random(7)
    for s, alias in specs:
        base = base_values(s)
        at = {'base': len(jobs)}
        jobs += [(s, alias, placement, base) for placement in range(3)]
        at['variants'] = []
        for h, cls in enumerate(s['classes']):
            values = samples(cls, exhaustive, extra.get(cls, ()))
            at['variants'].append((len(jobs), values))
            jobs += [(s, alias, 0, base[:h] + [v] + base[h + 1:]) for v in values]
        at['cross'] = []
        both = []
        if len(s['classes']) == 2:  # two constants: also where they are equal, where they sum to a word's width, each at its ends
            (lo0, hi0), (lo1, hi1) = (CLASSES[c] for c in s['classes'])
            both = [[v, v] for v in (1, 8, 16, 31, 32, 63)] + [[v, t - v] for t in (32, 64) for v in (1, 7, 13, 16, 24, 31)]
            both += [[lo0, lo1], [lo0, hi1], [hi0, lo1], [hi0, hi1]]
            both = [v for v in both if lo0 <= v[0] <= hi0 and lo1 <= v[1] <= hi1]
        for values in both + [[rnd.randint(*CLASSES[cls]) for cls in s['classes']] for _ in range(1 if len(s['classes']) < 2 else 24)]:
            at['cross'].append((len(jobs), values))
            jobs.append((s, alias, 2, values))
        plan.append(at)
    done = cc.run(jobs)
    out = []
    for (s, alias), at in zip(specs, plan):
        out.append(derive(s, alias, done[at['base']:at['base'] + 3],
                          [[(v, done[i + k]) for k, v in enumerate(values)] for i, values in at['variants']],
                          [(values, done[i]) for i, values in at['cross']]))
    return out


# ---- The shapes: from rules, none picked for a module

BUFFER_READ = ('const PureList *list = (const PureList *)p0; const int64_t *cells = pure_buffer_cells(list); '
               f'if (__builtin_expect(!cells, 0)) {{ lose2_{OTHER}(); return; }} uint64_t at = (uint64_t)p1; '
               f'if (__builtin_expect(at >= list->count, 0)) {{ lose2_{FAULT["NOT_FOUND"]}(); return; }}')

# MOD's and FLOORDIV's operands: the fault by 0; a pair that is not two wholes below 2^53 is left to the executor's step
WHOLE_PAIR = (f'if (__builtin_expect(p1 == 0, 0)) {{ lose2_{FAULT["DIVIDE"]}(); return; }} '
              f'if (__builtin_expect(!whole_pair(p0, p1), 0)) {{ lose2_{OTHER}(); return; }}')

# BYTE_AT of held bytes as BYTES_LOAD gives them (p0: the app; p1: where it has the held value; p2: the position): the
# position held to the value's length, as the executor's step holds it ({outside}: a number's, an i64's), then where the
# bytes lie (HELD_WHERE: the held value, then its bytes): where a value of the payload, the arguments or the constants
# is held as it is (by_ref: the executor's hold), there, the payload's first; else the held value's own
HELD_WHERE = ('const PureApp *app = (const PureApp *)p0; const __typeof__(app->held[0]) *held = (const void *)p1; ',
              'const unsigned char *bytes = held->data; '
              'if (held->by_ref) { bytes = app->payload.data; '
              'if (held->ref.source != FROM_PAYLOAD) bytes = held->ref.source == FROM_ARGUMENTS ? app->arguments.data : app->module->constant_data; '
              'bytes += held->ref.offset; }')


def held_bytes(outside):
    return HELD_WHERE[0] + f'if (__builtin_expect({outside}, 0)) {{ lose2_{FAULT["LIMIT"]}(); return; }} ' + HELD_WHERE[1]


def leaves_of(op):
    return [R] + [('c', cls) for cls in RIGHT.get(op, ())] + [('n', v) for v in NAMED.get(op, ())]


def shapes():
    singles = [('op', op, R, y) for op in OPS for y in leaves_of(op)]
    named = {  # the stencils the emitter asks for by name (ST_ in the file)
        'MOVE': spec('set', R), 'SET': spec('set', ('c', 'U')),
        'LOAD': spec('set', ('load', R, R)), 'LOAD_AT': spec('set', ('load', R, ('c', 'O'))),
        'BYTE': spec('set', ('byte', R, R)), 'BYTE_AT': spec('set', ('byte', R, ('c', 'O'))),
        'STORE': spec('store', ('store', R, R, R)), 'STORE_AT': spec('store', ('store', R, ('c', 'O'), R)),
        'PAST': spec('check', ('ge', R, R), fault=FAULT['NOT_FOUND']), 'PAST_SMALL': spec('check', ('ge', R, ('c', 'I')), fault=FAULT['NOT_FOUND']),
        'BELOW': spec('branch', ('lt', R, R)), 'BELOW_SMALL': spec('branch', ('lt', R, ('c', 'I'))),
        'CHARGE': spec('charge', 'kI0'), 'CHARGE_BY': spec('charge', 'p1', n=2, classes=[]),
        'RETURN': spec('ret', ''), 'JUMP': spec('jump', ''), 'CALL': spec('call', ''),
        'NEG': spec('set', ('alone', 'neg', R)), 'DIV': spec('set', ('alone', 'div', R, R)), 'MOD': spec('set', ('alone', 'mod', R, R)),
        'MIN': spec('set', ('alone', 'min', R, R)), 'MAX': spec('set', ('alone', 'max', R, R)),
        # numbers: a move, its bits to and from an i64's register, loads and stores, a constant from beside the code
        'MOVE_NUM': spec('set', D, out='d'), 'BITS_NUM': spec('set', ('bits', R), out='d'), 'NUM_BITS': spec('set', ('bits_of', D)),
        'LOAD_NUM': spec('set', ('loadd', R, R), out='d'), 'LOAD_NUM_AT': spec('set', ('loadd', R, ('c', 'O')), out='d'),
        'STORE_NUM': spec('store', ('stored', R, R, D)), 'STORE_NUM_AT': spec('store', ('stored', R, ('c', 'O'), D)),
        # a constant of 64 bits, 16 at a time: the first set (SET, or at a place above), the others kept in beside it
        'SET_16': spec('set', ('place', 16, ('c', 'U'))), 'SET_32': spec('set', ('place', 32, ('c', 'U'))), 'SET_48': spec('set', ('place', 48, ('c', 'U'))),
        'KEEP_0': spec('set', ('keep', 0, R, ('c', 'U'))), 'KEEP_16': spec('set', ('keep', 16, R, ('c', 'U'))),
        'KEEP_32': spec('set', ('keep', 32, R, ('c', 'U'))), 'KEEP_48': spec('set', ('keep', 48, R, ('c', 'U'))),
        'NUM_NEG': spec('set', ('un', 'neg', D), out='d'), 'NUM_NOT': spec('set', ('un', 'not', D), out='d'),
        'NUM_FLOOR': spec('set', ('un', 'floor', D), out='d'),
        'I64_FROM': spec('set', ('from', 'i64', D)), 'NUM_FROM': spec('set', ('from', 'num', R), out='d'),
        # MOD and FLOORDIV of two numbers that are wholes below 2^53, as the runtime takes such a pair (core/module-ops.h:
        # divided as integers, a zero signed as the runtime signs it); the other way out for any other pair. CLAMP
        'NUM_MOD': spec('set', ('raw', 'whole_mod(p0, p1)', ('d', 'd'), (), WHOLE_PAIR), out='d'),
        # by a constant power of two, 1 to 2^971 (p1: its inverse; for the remainder p2: itself): of any number, no way out
        'NUM_FLOORDIV_BY': spec('set', ('raw', 'power_divide(p0, p1)', ('d', 'd'), (), ''), out='d'),
        'NUM_MOD_BY': spec('set', ('raw', 'power_mod(p0, p1, p2)', ('d', 'd', 'd'), (), ''), out='d'),
        'NUM_FLOORDIV': spec('set', ('raw', 'whole_divide(p0, p1)', ('d', 'd'), (), WHOLE_PAIR), out='d'),
        'NUM_CLAMP': spec('set', ('raw', 'held', ('d', 'd', 'd'), (),
                                  f'double held = p0; if (__builtin_expect(pure_op_clamp(p1, p2, &held) != PURE_FAULT_NONE, 0)) {{ lose2_{FAULT["CLAMP"]}(); return; }}'), out='d'),
        'WHOLE': spec('check', ('whole', D), fault=FAULT['LIMIT']), 'OUTSIDE': spec('check', ('outside', D, R), fault=FAULT['NOT_FOUND']),
        'IF_ZERO_NUM': spec('branch', ('zero', D)),
        # lists (the list a register's: its address): its count as a number; a position held to it (INDEX_AT's two checks);
        # an index's list written beside its number in a slot
        'COUNT_NUM': spec('set', ('raw', '(double)((const PureList *)p0)->count', ('x',)), out='d'),
        'INDEX_AT': spec('store', ('raw', '(void)0', ('x', 'd'), (),
                                   f'if (__builtin_expect(pure_op_whole(p1) != PURE_FAULT_NONE, 0)) {{ lose2_{FAULT["LIMIT"]}(); return; }} '
                                   f'if (__builtin_expect(pure_op_within(p1, (double)((const PureList *)p0)->count) != PURE_FAULT_NONE, 0)) {{ lose2_{FAULT["NOT_FOUND"]}(); return; }}')),
        'STORE16_AT': spec('store', ('raw', '((uint16_t *)p0)[kO0] = (uint16_t)p1', ('x', 'x'), ('O',))),
        # a typed buffer's item where it lies (core/module-list-shape.h): read (an i64's, a number's) at a position
        # within it, the other way out where the list is not held as a buffer; and written in three steps (in one, and
        # with an i64 to store, gcc 14 makes a frame): its cells (the other way out where it is not held as one), the
        # 8 bytes from a number's register at a position (the other way out where that is outside), the list's
        # version moved on
        'BUFFER_GET': spec('set', ('raw', 'cells[at]', ('x', 'd'), (), BUFFER_READ)),
        'BUFFER_GET_NUM': spec('set', ('raw', '((const double *)cells)[at]', ('x', 'd'), (), BUFFER_READ), out='d'),
        'BUFFER_CELLS': spec('set', ('raw', '(i64)cells', ('x',), (),
                                     f'const int64_t *cells = pure_buffer_cells((const PureList *)p0); if (__builtin_expect(!cells, 0)) {{ lose2_{OTHER}(); return; }}')),
        'CELL_SET_NUM': spec('store', ('raw', '((double *)p1)[at] = p3', ('x', 'x', 'd', 'd'), (),
                                       f'uint64_t at = (uint64_t)p2; if (__builtin_expect(at >= ((const PureList *)p0)->count, 0)) {{ lose2_{OTHER}(); return; }}')),
        'LIST_CHANGED': spec('store', ('raw', '++((PureList *)p0)->version', ('x',))),
        # an item at a typed buffer's end and its last item taken off, as the executor's buffer_step does them
        # (core/module.c) with the list's own functions, each in the parts the compiler makes without a frame. An item:
        # the list's cells where it is held as a buffer and its column has room for one more (the other way out where
        # not); the item's 8 bytes there, from an i64's register (from a number's, gcc 14 makes a frame); the bytes the list says it holds; what
        # the event holds moved by them; and that held to what the app may hold, or the fault. The last item: the list
        # held as a buffer and the position its last (the other way out where not); the item off; the bytes; what the
        # event holds; and the same check.
        'BUFFER_END': spec('set', ('raw', '(i64)cells', ('x',), (),
                                   'const PureList *list = (const PureList *)p0; int64_t *cells = pure_buffer_cells(list); '
                                   f'if (__builtin_expect(!(cells && pure_buffer_room(list)), 0)) {{ lose2_{OTHER}(); return; }}')),
        'BUFFER_ITEM': spec('store', ('raw', 'pure_buffer_item((PureList *)p0, (int64_t *)p1, p2)', ('x', 'x', 'x'))),
        'BUFFER_LONGER': spec('store', ('raw', 'pure_buffer_longer((PureList *)p0)', ('x',))),
        'HELD_MORE': spec('store', ('raw', 'HELD_MOVED(app, more, more)', ('x', 'x'), (),
                                    'PureApp *app = (PureApp *)p0; int64_t more = (int64_t)((const PureList *)p1)->layout.number_bytes;')),
        'HELD_WITHIN': spec('store', ('raw', '(void)0', ('x',), (),
                                      f'if (__builtin_expect(!HELD_WITHIN((const PureApp *)p0), 0)) {{ lose2_{FAULT["MEMORY"]}(); return; }}')),
        'BUFFER_LAST': spec('store', ('raw', '(void)0', ('x', 'd'), (),
                                      'const PureList *list = (const PureList *)p0; '
                                      f'if (__builtin_expect(!(pure_buffer_cells(list) && (size_t)p1 + 1 == list->count), 0)) {{ lose2_{OTHER}(); return; }}')),
        'BUFFER_TAKE': spec('store', ('raw', 'pure_buffer_take((PureList *)p0)', ('x',))),
        'BUFFER_SHORTER': spec('store', ('raw', 'pure_buffer_shorter((PureList *)p0)', ('x',))),
        'HELD_LESS': spec('store', ('raw', 'HELD_MOVED(app, -less, -less)', ('x', 'x'), (),
                                    'PureApp *app = (PureApp *)p0; int64_t less = (int64_t)((const PureList *)p1)->layout.number_bytes;')),
        # a count's loop in the code, its place among the frame's loops (core/module-run.h's Loop) holding the four things
        # the code reads of it again: where the arena was, how many rounds, which round, the low bound. What else the
        # executor keeps there, and in the frame for it (where its block begins and ends, what kind it is, where its
        # local lies, the block's end around it), is what its own loop reads to find its way: the code's way is the code.
        # In pieces no bigger than the compiler keeps in its own registers: the address a constant past another; the
        # work an event may count (the app's budget, or the default); how many rounds the bounds give, as the
        # executor's enter_loop counts them (an i64's pair; a number's pair, each a whole number within 2^53 or the
        # fault), the other way out where none; the loop opened (p0: the frame, p1: its place, p2: the rounds, p3: the
        # low bound); a round, as the executor's iterate makes it: the arena as the loop began, the round counted (the
        # other way out where the rounds are done), the round's work counted or the fault; and the loop closed
        'OFFSET': spec('set', ('raw', '(i64)((uint64_t)p0 + (uint64_t)kI0)', ('x',), ('I',))),
        'BUDGET': spec('set', ('raw', '(i64)(app->work_budget ? app->work_budget : PURE_WORK_DEFAULT)', ('x',), (), 'const PureApp *app = (const PureApp *)p0;')),
        'LOOP_COUNT': spec('set', ('raw', '(i64)count', ('x', 'x'), (),
                                   f'uint64_t count = PURE_LOOP_COUNT(p0, p1); if (__builtin_expect(!count, 0)) {{ lose2_{OTHER}(); return; }}')),
        'LOOP_COUNT_NUM': spec('set', ('raw', '(i64)count', ('d', 'd'), (),
                                       f'if (__builtin_expect(!PURE_LOOP_WHOLE(p0, p1), 0)) {{ lose2_{FAULT["LIMIT"]}(); return; }} '
                                       f'uint64_t count = PURE_LOOP_COUNT_NUM(p0, p1); if (__builtin_expect(!count, 0)) {{ lose2_{OTHER}(); return; }}')),
        'LOOP_ENTER': spec('store', ('raw', '++((Frame *)p0)->depth', ('x',))),
        'ROUND_ARENA': spec('store', ('raw', '((Frame *)p0)->arena->used = ((const Loop *)p1)->mark', ('x', 'x'))),
        'ROUND_WORK': spec('store', ('raw', 'app->work += kI0', ('x', 'x'), ('I',),
                                     f'PureApp *app = (PureApp *)p0; if (__builtin_expect((uint64_t)kI0 > (uint64_t)p1 - app->work, 0)) {{ lose2_{FAULT["WORK"]}(); return; }}')),
        'LOOP_CLOSE': spec('store', ('raw', '--((Frame *)p0)->depth', ('x',))),
        # a loop's rounds counted in a register a call keeps (the rounds left: the other way out where none is left), the
        # place's mark alone (for a block that may leave the arena higher), and the loop's value moved on by one
        'ROUND_LEFT': spec('set', ('raw', 'left', ('x',), (), f'i64 left = (i64)((uint64_t)p0 - 1); if (__builtin_expect(!left, 0)) {{ lose2_{OTHER}(); return; }}')),
        'LOOP_MARK': spec('store', ('raw', '((Loop *)p1)->mark = ((const Frame *)p0)->arena->used', ('x', 'x'))),
        'NUM_NEXT': spec('set', ('raw', 'p0 + 1.0', ('d',)), out='d'),
        'I64_NEXT': spec('set', ('raw', '(i64)((uint64_t)p0 + 1)', ('x',))),
        # the work the event may still count (its budget less the app's count), and the app's count made what the code
        # has counted (p0: the app, p1: the budget, p2: the work left)
        'WORK_LEFT': spec('set', ('raw', '(i64)((uint64_t)p1 - ((const PureApp *)p0)->work)', ('x', 'x'))),
        'WORK_SYNC': spec('store', ('raw', '((PureApp *)p0)->work = (uint64_t)p1 - (uint64_t)p2', ('x', 'x', 'x'))),
        # the checking builds' own (PURE_STACK_TEST), each a check the code no longer makes, its exit the process's stop:
        # what the app has counted is what the code holds; the arena is where the loop began; and one more of them ran
        'WORK_SAME': spec('check', ('raw', '((const PureApp *)p0)->work != (uint64_t)p1 - (uint64_t)p2', ('x', 'x', 'x')), fault=STOP),
        'ARENA_SAME': spec('check', ('raw', '((const Frame *)p0)->arena->used != ((const Loop *)p1)->mark', ('x', 'x')), fault=STOP),
        'COUNT_ONE': spec('store', ('raw', '++*(uint64_t *)p0', ('x',))),
        # a number the verifier noted whole, held as its integer in an i64's register: the number of it and the integer
        # of a number; read from a number's 8 bytes and written as them; the sum, the difference and the product with no
        # check (their bounds are the verifier's; a small amount added is OFFSET); a list's count; a position held to its list's count, a typed buffer's item read and
        # written at one; and the checking builds' own: the integer is the number, which is no -0
        'WHOLE_NUM': spec('set', ('raw', '(double)p0', ('x',)), out='d'),
        'NUM_WHOLE': spec('set', ('raw', '(i64)p0', ('d',))),
        'LOAD_WHOLE_AT': spec('set', ('raw', '(i64)((const double *)p0)[kO0]', ('x',), ('O',))),
        'STORE_WHOLE_AT': spec('store', ('raw', '((double *)p0)[kO0] = (double)p1', ('x', 'x'), ('O',))),
        'WHOLE_ADD': spec('set', ('raw', '(i64)((uint64_t)p0 + (uint64_t)p1)', ('x', 'x'))),
        'WHOLE_SUB': spec('set', ('raw', '(i64)((uint64_t)p0 - (uint64_t)p1)', ('x', 'x'))),
        'WHOLE_SUB_BY': spec('set', ('raw', '(i64)((uint64_t)p0 - (uint64_t)kI0)', ('x',), ('I',))),
        'WHOLE_MUL': spec('set', ('raw', '(i64)((uint64_t)p0 * (uint64_t)p1)', ('x', 'x'))),
        'COUNT_WHOLE': spec('set', ('raw', '(i64)((const PureList *)p0)->count', ('x',))),
        'INDEX_WHOLE': spec('check', ('raw', '(uint64_t)p1 >= ((const PureList *)p0)->count', ('x', 'x')), fault=FAULT['NOT_FOUND']),
        'BUFFER_GET_AT': spec('set', ('raw', 'cells[at]', ('x', 'x'), (), BUFFER_READ)),
        'BUFFER_GET_NUM_AT': spec('set', ('raw', '((const double *)cells)[at]', ('x', 'x'), (), BUFFER_READ), out='d'),
        'CELL_SET_AT': spec('store', ('raw', '((double *)p1)[at] = p3', ('x', 'x', 'x', 'd'), (),
                                      f'uint64_t at = (uint64_t)p2; if (__builtin_expect(at >= ((const PureList *)p0)->count, 0)) {{ lose2_{OTHER}(); return; }}')),
        # a typed buffer held through a loop's block: its cells' address where the list is held as one (else 0), with bit
        # 63 set where the list has kI0 items at least and clear where not (a user address's top byte is no part of
        # where it points: the hardware leaves it out, as Linux sets the translation up for every process); the branch
        # where that bit is set; and the checking builds' own: what is held is the list's cells still and the position
        # is within its count, and one more use of cells held
        'HOLD': spec('set', ('raw', '(i64)(cells ? ((uint64_t)cells & (UINT64_MAX >> 1)) | (uint64_t)(list->count >= (uint64_t)kI0) << 63 : 0)', ('x',), ('I',),
                             'const PureList *list = (const PureList *)p0; const int64_t *cells = pure_buffer_cells(list);')),
        'IF_COUNTED': spec('branch', ('raw', 'p0 < 0', ('x',))),
        'HELD_SAME': spec('check', ('raw', 'p1 && (pure_buffer_cells((const PureList *)p0) != (const int64_t *)((uint64_t)p1 & (UINT64_MAX >> 1)) || (uint64_t)p2 >= ((const PureList *)p0)->count)',
                                    ('x', 'x', 'x')), fault=STOP),
        'COUNT_HELD': spec('store', ('raw', '*(uint64_t *)p0 += p1 != 0', ('x', 'x'))),
        'COUNT_COUNTED': spec('store', ('raw', '*(uint64_t *)p0 += p1 < 0', ('x', 'x'))),
        'WHOLE_SAME': spec('check', ('raw', '(double)p0 != p1 || (!p0 && __builtin_signbit(p1))', ('x', 'd')), fault=STOP),
        'WHOLE_SAME_AT': spec('check', ('raw', '(double)p1 != ((const double *)p0)[kO0] || (!p1 && __builtin_signbit(((const double *)p0)[kO0]))', ('x', 'x'), ('O',)), fault=STOP),
        # a call written in where it is opens no frame: what the executor's call counts for one (enter_call's grows) is
        # held here against the event's room, and not added (the body has no step that reads the count). grows holds the
        # event's growth against the budget too: that is as the last step that grew a state left it, which faulted if it
        # was over, so at a call it is never over
        'CALL_ROOM': spec('store', ('raw', '(void)0', ('x',), ('I',),
                                    f'const PureApp *app = (const PureApp *)p0; if (__builtin_expect(app->spent + (int64_t)kI0 > (int64_t)app->room, 0)) {{ lose2_{FAULT["MEMORY"]}(); return; }}')),
        'CALL_SPENT': spec('store', ('raw', 'app->spent += (int64_t)kI0', ('x',), ('I',), 'PureApp *app = (PureApp *)p0;')),
        # a slot whole to another slot (the two slots' addresses), as the executor copies a value of any kind
        'SLOT_COPY': spec('store', ('raw', '*(Slot *)p1 = *(const Slot *)p0', ('x', 'x'))),
        # LIST_BIND as the executor's step does it (core/module.c), in pieces no bigger than the compiler keeps in its
        # own registers (in one, and in three, gcc 14 makes a frame): the other way out where the list is none (the
        # name has its own list again: the step's to do); the branch past the next two where the name is bound in this
        # event already; the name's own list kept for the event's end (p1: the app's lists); the name noted as bound
        # (p1: its number); the name's list from here (p1: the list's number among the event's, p2: the app's lists);
        # and the list shared once more
        'LIST_NONE': spec('store', ('raw', '(void)0', ('x',), (), f'if (__builtin_expect(!p0, 0)) {{ lose2_{OTHER}(); return; }}')),
        'BIND_BOUND': spec('branch', ('raw', 'app->unbound[kO0] != NULL', ('x',), ('O',), 'const PureApp *app = (const PureApp *)p0;')),
        'BIND_KEEP': spec('store', ('raw', 'app->unbound[kO0] = ((PureList **)p1)[kO0]', ('x', 'x'), ('O',), 'PureApp *app = (PureApp *)p0;')),
        'BIND_NOTE': spec('store', ('raw', '++app->bound_count', ('x', 'x'), (),
                                    'PureApp *app = (PureApp *)p0; uint32_t *slot = app->bound + app->bound_count; *slot = (uint32_t)p1;')),
        'BIND_SET': spec('store', ('raw', '((PureList **)p2)[kO0] = app->nested.list[(uint64_t)p1 - 1]', ('x', 'x', 'x'), ('O',),
                                   'const PureApp *app = (const PureApp *)p0;')),
        'BIND_SHARE': spec('store', ('raw', '++app->nested.shared[(uint64_t)p1 - 1]', ('x', 'x'), (), 'PureApp *app = (PureApp *)p0;')),
        # a field the message or the arguments give at a fixed place (p0: the bytes given; the place in the field's
        # size), as the executor's step reads it, the bytes in a message's order whatever the machine's: a number's 8,
        # an i64's 8, a u32 as a number, a bool's byte as a number
        'FIELD_NUM': spec('set', ('raw', 'number_at((const unsigned char *)p0 + 8 * kO0)', ('x',), ('O',)), out='d'),
        'FIELD_I64': spec('set', ('raw', '(int64_t)(read32(at) | (uint64_t)read32(at + 4) << 32)', ('x',), ('O',),
                                  'const unsigned char *at = (const unsigned char *)p0 + 8 * kO0;')),
        'FIELD_U32': spec('set', ('raw', '(double)read32((const unsigned char *)p0 + 4 * kO0)', ('x',), ('O',)), out='d'),
        'FIELD_BOOL': spec('set', ('raw', '(double)((const unsigned char *)p0)[kO0]', ('x',), ('O',)), out='d'),
        # held bytes not yet made in a slot (BYTES_LOAD's value while it waits): the byte at a position, a number's or
        # an i64's (above); the value made in a slot as the executor's BYTES_LOAD makes it (p0: the app; p1: the
        # stack, and the bytes past it the value lies at; p2: which held value); and a count of bytes as a number (LEN's)
        'HELD_BYTE': spec('set', ('raw', '(i64)bytes[(uint64_t)p2]', ('x', 'x', 'd'), (), held_bytes('!(p2 >= 0 && p2 < (double)held->size) || p2 != floor(p2)'))),
        'HELD_BYTE_I64': spec('set', ('raw', '(i64)bytes[(uint64_t)p2]', ('x', 'x', 'x'), (), held_bytes('(uint64_t)p2 >= held->size'))),
        'HELD_MAKE': spec('store', ('raw', '*to = held->by_ref ? held->ref : (PureBytes){FROM_HELD, (uint16_t)p2, {0, 0}, 0, held->size}', ('x', 'x', 'x'), ('I',),
                                    'const __typeof__(((const PureApp *)0)->held[0]) *held = &((const PureApp *)p0)->held[(uint64_t)p2]; '
                                    # (the value's address in a register before its 40 bytes are written: one addition, whatever the place)
                                    'PureBytes *to = (PureBytes *)((uint64_t)p1 + (uint64_t)kI0); __asm__("" : "+r"(to));')),
        'SIZE_NUM': spec('set', ('raw', '(double)(uint64_t)p0', ('x',)), out='d'),
        # held bytes kept through a loop's block: where they lie (p0: the app; p1: where it has the held value), read
        # with the block's locals; the byte at a position of them (p0: where they lie; p1: how many they are; p2: the
        # position, an i64's or a number's), the position held to that count as the executor's step holds it; and the
        # checking builds' own: what is kept is where the name's bytes lie and how many they are still
        'BYTES_KEEP': spec('set', ('raw', '(i64)bytes', ('x', 'x'), (), HELD_WHERE[0] + HELD_WHERE[1])),
        'BYTE_KEPT_I64': spec('set', ('raw', '(i64)((const unsigned char *)p0)[(uint64_t)p2]', ('x', 'x', 'x'), (),
                                      f'if (__builtin_expect((uint64_t)p2 >= (uint64_t)p1, 0)) {{ lose2_{FAULT["LIMIT"]}(); return; }}')),
        'BYTE_KEPT': spec('set', ('raw', '(i64)((const unsigned char *)p0)[(uint64_t)p2]', ('x', 'x', 'd'), (),
                                  f'if (__builtin_expect(!(p2 >= 0 && p2 < (double)(uint64_t)p1) || p2 != floor(p2), 0)) {{ lose2_{FAULT["LIMIT"]}(); return; }}')),
        'BYTES_SAME': spec('check', ('raw', 'bytes != (const unsigned char *)p2 || held->size != (uint64_t)p3', ('x', 'x', 'x', 'x'), (),
                                     HELD_WHERE[0] + HELD_WHERE[1]), fault=STOP),
    }
    for name, sym in (('ADD', '+'), ('SUB', '-'), ('MUL', '*'), ('DIV', '/'), ('MIN', 'min'), ('MAX', 'max'), ('LT', '<'), ('LE', '<='),
                      ('GT', '>'), ('GE', '>='), ('EQ', '=='), ('NE', '!='), ('AND', 'and'), ('OR', 'or')):
        named[f'NUM_{name}'] = spec('set', ('num', sym, D, D), out='d')  # a number's instruction; a relation's value is 0 or 1
    relations = (('LT', '<'), ('LE', '<='), ('GT', '>'), ('GE', '>='), ('EQ', '=='), ('NE', '!='))
    # A JZ that takes its value straight from the instruction that makes it is one stencil with it: the branch when that
    # value is 0 (UNLESS_), or, with a NOT between the two, when its NOT is 0 (IF_). Each is the C of the instruction's
    # own meaning and of JZ's; no relation is turned round here (of two numbers, one a NaN, neither < nor >= holds).
    taken = lambda tree, nots: spec('branch', ('zero', ('un', 'not', tree) if nots else tree))
    for name, sym in relations + (('AND', 'and'), ('OR', 'or')):  # of two numbers: a relation, an AND, an OR
        named[f'UNLESS_NUM_{name}'], named[f'IF_NUM_{name}'] = taken(('num', sym, D, D), 0), taken(('num', sym, D, D), 1)
    named['IF_NUM'] = taken(D, 1)  # of a number, a NOT and the JZ (IF_ZERO_NUM is the JZ alone)
    for name, sym in relations:
        named[f'REL_{name}'] = spec('set', ('rel', sym, R, R), out='d')      # I64_COMPARE's value
    column = ('load', R, ('c', 'O'))  # a list's column: its array's address in a slot of a block
    named.update({'COLUMN_LOAD': spec('set', ('load', column, R)), 'COLUMN_STORE': spec('store', ('store', column, R, R))})
    for name, sym in relations:  # and of I64_COMPARE's value: of two registers, of one and a small constant; equal to 0 or not
        # (an order against 0 is the compiler's test of the sign's bit, which reaches 32 KB where a JZ reaches 1 MB: not made)
        for form, right in (('', R), ('_SMALL', ('c', 'I'))) + ((('_ZERO', ('n', 0)),) if name in ('EQ', 'NE') else ()):
            named[f'UNLESS_{name}{form}'], named[f'IF_{name}{form}'] = taken(('rel', sym, R, right), 0), taken(('rel', sym, R, right), 1)
    pairs = []
    for op in OPS:
        for x, y in [(x, y) for x in singles for y in leaves_of(op) + singles] + [(R, y) for y in singles]:
            parts = [t for t in (x, y) if t[0] == 'op'] + [('op', op, R, y if y[0] in ('c', 'n') else R)]
            pairs.append(spec('set', ('op', op, x, y), parts=parts))
    stores = []
    for index in (R, ('c', 'O')):
        stores += [spec('store', ('store', R, index, t), parts=[t, ('store', R, index, R)]) for t in singles]
    return [spec('set', t) for t in singles], named, pairs, stores


def build(work):
    cc, clock, t0 = Compiler(work), {}, time.time()
    singles, named, pairs, stores = shapes()
    by_tree = {}
    # 1: the stencils of one operation and the named ones, each constant hole checked on every value of its class
    whole = singles + list(named.values())
    lib = {}
    lost = []
    for s, (st, why) in zip(whole, treat(cc, [(s, None) for s in whole], True, {})):
        if st is None:
            lost.append(f'{s["kind"]} {" ".join(s["body"])[:80]} {s["text"]}: {why}')
        else:
            lib[key_of(s)] = st
    if lost:
        raise SystemExit('\n'.join(lost))
    # a value a hole fails on (the compiler treats it apart): a stencil of its own, the constant written in
    apart = []
    for s in whole:
        if len(s['classes']) != 1:
            continue
        k = lib[key_of(s)]['consts'][0]
        if 'table' in k or len(k['except']) > 16:
            continue
        for v in k['except']:
            tree = fill(s['tree'], [v]) if not isinstance(s['tree'], str) else s['tree'].replace(f'k{k["cls"]}0', lit(v))
            more = {key: s[key] for key in ('fault', 'out') if key in s}
            apart.append((s, v, dict(spec(s['kind'], tree, **more) if not isinstance(tree, str) else dict(s, text=tree, classes=[], tree=tree), apart=True)))
    for (s, v, t), (st, why) in zip(apart, treat(cc, [(t, None) for _, _, t in apart], True, {})):
        if st is None:
            raise SystemExit(f'{t["kind"]} {t["text"]}: {why}')
        lib[key_of(t)] = st
        lib[key_of(s)].setdefault('apart', {})[v] = key_of(t)
    clock['whole'], functions_whole = time.time() - t0, cc.count
    extra = {}
    for st in lib.values():
        for k in st['consts']:
            extra.setdefault(k['cls'], set()).update(k['except'][:8])
    # 2: the pairs and the stores of a result: one compilation each, kept where shorter than the parts
    t1 = time.time()
    cands = pairs + stores
    once = cc.run([(s, None, 0, base_values(s)) for s in cands])
    part = lambda t: key_of(spec('set' if t[0] == 'op' else 'store', t))
    kept = []
    for s, f in zip(cands, once):
        words = len(f['words']) - (1 if f['relocs'] and f['relocs'][-1] == (len(f['words']) - 1, JUMP26, 'next') else 0)
        if words < sum(len(lib[part(t)]['words']) for t in s['parts']):
            kept.append(s)
    clock['choose'] = time.time() - t1
    t2 = time.time()
    failed = {}
    for s, (st, why) in zip(kept, treat(cc, [(s, None) for s in kept], False, extra)):
        if st is None:
            failed[why] = failed.get(why, 0) + 1
        else:
            lib[key_of(s)] = st
    clock['pairs'] = time.time() - t2
    # 3: a second body where the result may not be an operand's register
    t3 = time.time()
    by_key = {key_of(s): s for s in whole + [t for _, _, t in apart] + kept}
    again = [(by_key[k], j) for k, st in lib.items() if 'safe' in st for j, ok in enumerate(st['safe']) if not ok and st['alike'][j]]
    aliases = 0
    for (s, j), (st, why) in zip(again, treat(cc, again, False, extra)):
        if st is None:
            failed['alias: ' + why] = failed.get('alias: ' + why, 0) + 1
        else:
            lib[key_of(s, j)] = st
            lib[key_of(s)].setdefault('alias', {})[j] = key_of(s, j)
            aliases += 1
    clock['aliases'] = time.time() - t3
    for s in whole + [t for _, _, t in apart] + kept:
        if key_of(s) in lib:
            lib[key_of(s)]['spec'] = s
    report = {'cc': f'{CC} {cc.version}', 'singles': len(singles), 'named': len(named), 'apart': len(apart), 'pair_candidates': len(pairs),
              'store_candidates': len(stores), 'kept': sum(1 for s in kept if key_of(s) in lib), 'failed': failed, 'alias_bodies': aliases,
              'stencils': len(lib), 'words': sum(len(st['words']) for st in lib.values()), 'functions_compiled': cc.count,
              'functions_whole': functions_whole, 'seconds': {k: round(v, 1) for k, v in clock.items()}, 'seconds_total': round(time.time() - t0, 1),
              'longest': max(len(st['words']) for st in lib.values())}
    return lib, singles, named, report


def fill(tree, values, at=None):
    """A tree with its constant holes written in."""
    at = at if at is not None else [0]
    if tree[0] == 'c':
        at[0] += 1
        return ('n', values[at[0] - 1])
    if tree[0] == 'raw':  # C as it is: its constants' names written as their values
        consts = tree[3] if len(tree) > 3 else ()
        mine = values[at[0]:at[0] + len(consts)]
        at[0] += len(consts)
        write = lambda text: re.sub(r'\bk[SIOU](\d+)\b', lambda m: lit(mine[int(m.group(1))]), text)
        return ('raw', write(tree[1]), tree[2], (), *([write(tree[4])] if len(tree) > 4 else []))
    return tree if tree[0] in ('r', 'd', 'n') else tuple(fill(x, values, at) if isinstance(x, tuple) else x for x in tree)


# ---- The file

def operand_code(tree, singles):
    """An operand's number in the table of operations: a leaf's, or past the leaves a stencil of one operation's."""
    if tree in LEAVES:
        return LEAVES.index(tree)
    return len(LEAVES) + singles.index(tree)


def write(lib, singles, named, report, out):
    single_trees = [s['tree'] for s in singles]
    order = list(lib)  # the stencils' numbers: as they were made (the named ones among the first)
    number = {k: i for i, k in enumerate(order)}
    words, tables, table_rows, excepts, relocs, consts, rows, fillers = [], [], [], [], [], [], [], {}
    for key in order:
        st = lib[key]
        first_reloc, first_const = len(relocs), len(consts)
        # A word as the file keeps it has 0 where a register's number or a constant's bits go; what fills them is the
        # stencil's filler, a function made here of the holes: stencils whose holes are the same share one.
        mine = list(st['words'])
        puts = [[] for _ in mine]  # each word's: what is put into it, as C
        amounts, plain = [], 0
        for w, p, role in st['holes']:
            mine[w] &= ~(31 << p)
            puts[w].append(f'r[{role}]' if not p else f'(uint32_t)r[{role}] << {p}')
        held = [sum(31 << p for hw, p, _ in st['holes'] if hw == w) for w in range(len(mine))]
        for w, typ, sym in st['relocs']:
            if sym == 'next':  # to what follows the stencil, which follows its last word: the field is filled here
                mine[w] |= next_field(typ, len(mine) - w)
                continue
            target = {'head': 1, 'fail': 2, 'callee': 3}.get(sym)
            if target is None:
                site, kind = re.fullmatch(r'lose(\d)_(\d+)', sym).groups()
                target = 16 + int(site) * 16 + int(kind)
            relocs.append((w, RELOCS[typ], target))
        all_runs = []  # each constant's runs of bits (none: its amounts are a table)
        for k in st['consts']:
            runs = []
            for w, i, j, sign, c in sorted(k.get('fields', ())):  # a word's bits i.. are the bits j.. of sign * v + c
                if runs and runs[-1][0] == w and runs[-1][1] + runs[-1][3] == i and runs[-1][2] + runs[-1][3] == j and runs[-1][4:] == (sign, c):
                    runs[-1] = (w, runs[-1][1], runs[-1][2], runs[-1][3] + 1, sign, c)
                else:
                    runs.append((w, i, j, 1, sign, c))
            if any(j for _, _, j, _, _, _ in runs):  # (none does today, and a filler has no place for where a run begins in the value)
                raise SystemExit(f'{key}: a run of a constant\'s bits does not begin at the value\'s lowest bit')
            all_runs.append(runs)
        for n, k in enumerate(st['consts']):
            first_except = len(excepts)
            excepts += sorted(k['except'])
            if 'table' in k:  # a shift's amount with no field: each value's words as differences
                # (the reader refuses an amount by the hole's exceptions alone: the amounts with no words are those)
                if set(range(1, 64)) - set(k['table']) != set(k['except']):
                    raise SystemExit(f'{key}: a table\'s amounts with no words are not its hole\'s exceptions')
                first = len(tables)
                # (bits a register's number fills, or a later constant's field, are theirs: whatever an amount changes
                # there is written over)
                over = list(held)
                for runs in all_runs[n + 1:]:
                    for w, i, j, bits, sign, c in runs:
                        over[w] |= ((1 << bits) - 1) << i
                for v in range(1, 64):
                    row = k['table'].get(v)
                    if row is not None:
                        row = [(w, x & ~over[w]) for w, x in row if x & ~over[w]]
                    tables.append((len(table_rows), len(row) if row is not None else 255))
                    table_rows += row or []
                consts.append((CLASS_NUMBER[k['cls']], 1, first, 63, first_except, len(k['except'])))
                amounts.append(n)
            else:
                for w, i, j, bits, sign, c in all_runs[n]:
                    mine[w] &= ~(((1 << bits) - 1) << i)
                    value = f'k[{n}]' if (sign, c) == (1, 0) else f'({sign} * k[{n}] + {c})'
                    mask = '' if bits == 32 else f' & 0x{(1 << bits) - 1:x}u'
                    puts[w].append(f'((uint32_t)(uint64_t){value}{mask}) << {i}' if i else f'((uint32_t)(uint64_t){value}{mask})')
                consts.append((CLASS_NUMBER[k['cls']], 0, 0, 0, first_except, len(k['except'])))
            if not n and 'table' not in k and not k['except']:
                plain = CLASS_NUMBER[k['cls']]  # (its first constant: any value of its class)
        body = tuple(' | '.join([f'w[{w}]'] + p) for w, p in enumerate(puts)) + tuple(f'stencil_amount(o, s, {n}, k[{n}])' for n in amounts)
        filler = fillers.setdefault(body, len(fillers))
        alias = [0xFFFF] * 4  # the body to use with the result in operand j's register: this one (0xFFFE), another, or none
        for j, ok in enumerate(st.get('safe', [])):
            alias[j] = 0xFFFE if ok else number.get(st.get('alias', {}).get(j), 0xFFFF)
        rows.append((len(words), len(st['words']), filler, first_reloc, len(relocs) - first_reloc,
                     first_const, len(consts) - first_const, st['n'], plain, alias))
        words += mine
    nx = len(LEAVES) + len(single_trees)
    tree_table = [0] * (len(OPS) * nx * nx)
    store_table = [0] * (2 * len(single_trees))
    apart_rows = []
    for key in order:
        s = lib[key].get('spec')
        if s is None or isinstance(s['tree'], str) or s.get('apart'):  # (a constant's own stencil is found by stencil_aparts)
            continue
        t = s['tree']
        if s['kind'] == 'set' and t[0] == 'op':
            tree_table[(OPS.index(t[1]) * nx + operand_code(t[2], single_trees)) * nx + operand_code(t[3], single_trees)] = number[key] + 1
        elif s['kind'] == 'store' and t[0] == 'store' and t[3][0] == 'op' and t[1] == R:
            store_table[(0 if t[2] == R else 1) * len(single_trees) + single_trees.index(t[3])] = number[key] + 1
    for key in order:
        for v, other in sorted(lib[key].get('apart', {}).items()):
            apart_rows.append((number[key], v, number[other]))
    L = []
    L.append(f'/* Made by tools/stencils.py with {report["cc"]} ({" ".join(FLAGS)}): the emitter\'s stencils (core/module-stencil.h says')
    L.append(f' * how they are read). Not written by hand: `make stencils` makes it again, `make stencils-verify` holds it to the compiler.')
    L.append(f' * {len(order)} stencils, {len(words)} words: {report["singles"]} of one operation, {report["named"]} named, {report["apart"]} for a constant')
    L.append(f' * the compiler treats apart, {report["kept"]} of two operations (of {report["pair_candidates"] + report["store_candidates"]} tried: the others no shorter than their parts), {report["alias_bodies"]} second bodies. */')
    L.append(f'enum {{ STENCIL_GCC = {report["cc"].split()[1].split(".")[0]}, STENCIL_COUNT = {len(order)}, STENCIL_LEAVES = {len(LEAVES)}, STENCIL_SINGLES = {len(single_trees)}, STENCIL_OPERANDS = {nx} }};')
    names = {key_of(s): name for name, s in named.items()}
    L.append('enum {')
    L += [f'    ST_{names[key]} = {number[key]},' for key in order if key in names]
    L.append('};')

    def table(decl, items, per=12):
        L.append(f'static const {decl} = {{')
        for i in range(0, len(items), per):
            L.append('    ' + ' '.join(f'{x},' for x in items[i:i + per]))
        L.append('};')
    table('uint32_t stencil_words[]', [f'0x{w:08x}' for w in words], 8)
    table('StencilShift stencil_shifts[]', [f'{{{at}, {n}}}' for at, n in tables] or ['{0, 0}'])
    table('StencilDelta stencil_deltas[]', [f'{{{w}, 0x{x:08x}}}' for w, x in table_rows] or ['{0, 0}'], 8)
    table('uint16_t stencil_excepts[]', excepts or [0], 16)
    table('StencilReloc stencil_relocs[]', [f'{{{w}, {typ}, {target}}}' for w, typ, target in relocs] or ['{0, 0, 0}'])
    table('StencilConst stencil_consts[]', [f'{{{cls}, {how}, {first}, {n}, {fe}, {ne}}}' for cls, how, first, n, fe, ne in consts] or ['{0, 0, 0, 0, 0, 0}'], 6)
    table('Stencil stencils[]', [f'{{{at}, {n}, {filler}, {fr}, {nr}, {fc}, {nc}, {operands}, {plain}, {{{", ".join(str(a) for a in alias)}}}}}'
                                 for at, n, filler, fr, nr, fc, nc, operands, plain, alias in rows], 2)
    table('uint16_t stencil_trees[]', tree_table, 24)
    table('uint16_t stencil_stores[]', store_table, 24)
    table('StencilApart stencil_aparts[]', [f'{{{a}, {v}, {b}}}' for a, v, b in apart_rows] or ['{0, 0, 0}'], 8)
    L.append(f'enum {{ STENCIL_APARTS = {len(apart_rows)} }};')
    # The fillers: a stencil's words at o, each with its registers' numbers (r: a role's each) and its constants' bits (k).
    L.append('__attribute__((noinline)) static void stencil_amount(uint32_t *o, const Stencil *s, unsigned k, int64_t amount) { /* (one copy: few stencils have one) */')
    L.append('    const StencilShift *rows = &stencil_shifts[stencil_consts[s->first_const + k].first + (unsigned)amount - 1];')
    L.append('    for (unsigned d = 0; d < rows->count; ++d) o[stencil_deltas[rows->first + d].word] ^= stencil_deltas[rows->first + d].flip;')
    L.append('}')
    for body, n in fillers.items():
        L.append(f'static void stencil_fill_{n}(uint32_t *o, const Stencil *s, const uint8_t *r, const int64_t *k) {{')
        L.append('    const uint32_t *w = &stencil_words[s->at];')
        L.append('    (void)r, (void)k;')
        L += [f'    o[{i}] = {line};' if line.startswith('w[') else f'    {line};' for i, line in enumerate(body)]
        L.append('}')
    table('StencilFiller stencil_fillers[]', [f'stencil_fill_{n}' for n in fillers.values()], 8)
    Path(out).write_text('\n'.join(L) + '\n')


def make(out):
    with tempfile.TemporaryDirectory() as work:
        lib, singles, named, report = build(work)
        write(lib, singles, named, report, out)
    return lib, singles, named, report


def probe(binary):
    """Each stencil filled by stencil_put (the probe prints its words) against the compiler's code for the same
    function with the constants written in, its registers placed by the holes that code has."""
    with tempfile.TemporaryDirectory() as work:
        lib, singles, named, report = build(work)
        check = Path(work) / 'kept.inc'
        write(lib, singles, named, report, check)
        if check.read_bytes() != KEPT.read_bytes():
            raise SystemExit('stencils: the file kept is not what this compiler makes (make stencils, and look at what moved)')
        # The two refusals hold: a stencil written so that the compiler runs out of its own registers has a frame, and
        # one whose way to the executor's step computes on the way there writes an argument's register. Neither may
        # come out as a stencil.
        framed = spec('store', ('raw', '(void)0', ('x', 'x'), (), 'Frame *frame = (Frame *)p0; Loop *loop = (Loop *)p1; PureApp *app = frame->app; '
                                'frame->arena->used = loop->mark; if (++loop->k < loop->count) { uint64_t budget = app->work_budget ? app->work_budget : PURE_WORK_DEFAULT; '
                                f'if (__builtin_expect(INT64_C(21) > budget - app->work, 0)) {{ lose2_{FAULT["WORK"]}(); return; }} app->work += INT64_C(21); '
                                f'loop->slot->num = loop->low.num + (double)loop->k; lose2_{OTHER}(); return; }} frame->end = loop->outer; --frame->depth;'))
        careless = spec('store', ('raw', '(void)0', ('x', 'x'), (), f'i64 *q = (i64 *)p0; if (q[0]) {{ q[1] = q[2] + q[3] * q[4] + q[5] * q[6] + q[7] * q[8]; lose2_{OTHER}(); return; }}'))
        refused = [why for _, why in treat(Compiler(work), [(framed, None), (careless, None)], False, {})]
        if refused != ['the compiler gave it a frame', 'its other way does not keep a register']:
            raise SystemExit(f'stencils: what should be refused is not: {refused}')
        rnd, order = random.Random(23), list(lib)
        asks, direct = [], []
        pool = {'x': [0, 1, 2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28],
                'd': list(range(16))}
        for n, key in enumerate(order):
            st = lib[key]
            s, alias = st.get('spec'), None
            if s is None:  # a second body: its spec is the first's, the result in an operand's register
                first = next(k for k in order if key in lib[k].get('alias', {}).values())
                s, alias = lib[first]['spec'], next(j for j, k in lib[first]['alias'].items() if k == key)
            kinds = [] if s['kind'] in ('ret', 'call', 'jump') else kinds_of(s, alias)
            for _ in range(4):
                values = []
                for k in st['consts']:
                    lo, hi = CLASSES[k['cls']]
                    ok = [v for v in (rnd.randint(lo, hi) for _ in range(64)) if v not in k['except'] and ('table' not in k or v in k['table'])]
                    values.append(ok[0])
                drawn = {k: sorted(rnd.sample(pool[k], kinds.count(k))) for k in 'xd'}  # each kind's in their order
                regs = [drawn[k].pop(0) for k in kinds]
                asks.append((n, regs, values))
                tree = s['tree'] if isinstance(s['tree'], str) else fill(s['tree'], values)
                more = {k: s[k] for k in ('fault', 'out') if k in s}
                direct.append((spec(s['kind'], tree, **more) if not isinstance(tree, str)
                               else dict(s, text=re.sub(r'\bk[SIOU](\d+)\b', lambda m: lit(values[int(m.group(1))]), s['text']), classes=[]), alias))
        made = treat(Compiler(work), direct, False, {})
        told = subprocess.run([binary], input='\n'.join(f'{n} {len(regs)} {" ".join(map(str, regs))} {len(values)} {" ".join(map(str, values))}'
                                                         for n, regs, values in asks) + '\n', capture_output=True, text=True, check=True).stdout.split('\n')
        wrong = 0
        for (n, regs, values), (d, why), line in zip(asks, made, told):
            if d is None:
                raise SystemExit(f'stencil {n} with {values}: no code of its own to compare with ({why})')
            want, got = kept_words(d, instance(d, regs, [])), [int(w, 16) for w in line.split()]
            if want != got:
                wrong += 1
                print(f'stencil {n} ({order[n]}) regs {regs} consts {values}: the compiler {[f"{w:08x}" for w in want]}, the file {[f"{w:08x}" for w in got]}', file=sys.stderr)
        # Every stencil of two constants on pairs of them: two shift amounts on all 63 x 63, the others on 2,000 drawn.
        jobs, plan = [], []
        for key in order:
            st = lib[key]
            if len(st['consts']) != 2 or 'spec' not in st:
                continue
            ok = lambda k, v: v in k['table'] if 'table' in k else v not in k['except']
            classes = [k['cls'] for k in st['consts']]
            (lo0, hi0), (lo1, hi1) = (CLASSES[c] for c in classes)
            pairs = ([[a, b] for a in range(lo0, hi0 + 1) for b in range(lo1, hi1 + 1)] if classes == ['S', 'S']
                     else [[rnd.randint(lo0, hi0), rnd.randint(lo1, hi1)] for _ in range(2000)])
            pairs = [v for v in pairs if all(ok(k, x) for k, x in zip(st['consts'], v))]
            plan.append((key, st, len(jobs), pairs))
            jobs += [(st['spec'], None, 0, v) for v in pairs]
        done = Compiler(work).run(jobs)
        two, apart = 0, 0
        for key, st, at, pairs in plan:
            regs = [number for _, number in places(kinds_of(st['spec'], None), 0)]
            differ = [v for k, v in enumerate(pairs)
                      if done[at + k]['words'][:len(st['words'])] != instance(st, regs, v) or len(done[at + k]['words']) - len(st['words']) > 1]
            two += len(pairs)
            apart += len(differ)
            if differ:
                print(f'stencil {order.index(key)} ({key}): {len(differ)} of {len(pairs)} pairs of constants differ from the compiler, the first {differ[:4]}', file=sys.stderr)
        # The fillers are code the generator writes (write): each is held to what it was written from. Every stencil with
        # constants, filled by stencil_put: one constant on every value its hole takes, two on the pairs above.
        held, lines = [], []
        for n, key in enumerate(order):
            st = lib[key]
            if not st['consts']:
                continue
            kinds = [] if 'spec' not in st else kinds_of(st['spec'], None)
            regs = [5 + 3 * j for j in range(max([role for _, _, role in st['holes']], default=-1) + 1)]
            ok = lambda k, v: v in k['table'] if 'table' in k else v not in k['except']
            if len(st['consts']) == 1:
                lo, hi = CLASSES[st['consts'][0]['cls']]
                sets = [[v] for v in range(lo, hi + 1) if ok(st['consts'][0], v)]
            else:
                sets = next((pairs for k, _, _, pairs in plan if k == key), [])
            held += [(n, st, regs, v) for v in sets]
            lines += [f'{n} {len(regs)} {" ".join(map(str, regs))} {len(v)} {" ".join(map(str, v))}' for v in sets]
        told = subprocess.run([binary], input='\n'.join(lines) + '\n', capture_output=True, text=True, check=True).stdout.split('\n')
        unlike = 0
        for (n, st, regs, v), line in zip(held, told):
            if kept_words(st, instance(st, regs, v)) != [int(w, 16) for w in line.split()]:
                unlike += 1
                if unlike <= 8:
                    print(f'stencil {n} ({order[n]}) regs {regs} consts {v}: its filler {line}, its holes {[f"{w:08x}" for w in kept_words(st, instance(st, regs, v))]}', file=sys.stderr)
        # What a hole takes is the reader's to say (stencil_takes), and the emitter asks it before it fills: held to what
        # the generator knows of each hole, on the ends of its class and one past them, on every value of the class the
        # hole does not take, and, where the hole is a table of amounts, on every amount.
        asked = []
        for n, key in enumerate(order):
            for h, k in enumerate(lib[key]['consts']):
                lo, hi = CLASSES[k['cls']]
                values = {lo - 1, lo, lo + 1, hi - 1, hi, hi + 1, *k['except']} | (set(range(lo, hi + 1)) if 'table' in k else set())
                asked += [(n, h, v, lo <= v <= hi and (v in k['table'] if 'table' in k else v not in k['except'])) for v in sorted(values)]
        said = subprocess.run([binary, 'takes'], input=''.join(f'{n} {h} {v}\n' for n, h, v, _ in asked), capture_output=True, text=True).stdout.split()
        refused = abs(len(asked) - len(said))
        for (n, h, v, want), got in zip(asked, said):
            if (got == '1') != want:
                refused += 1
                if refused <= 8:
                    print(f'stencil {n} ({order[n]}): its hole {h} {"takes" if got == "1" else "does not take"} {v}', file=sys.stderr)
        print(json.dumps({'stencils': len(order), 'filled': len(asks), 'differ': wrong, 'of_two_constants': len(plan), 'pairs': two, 'pairs_differ': apart,
                          'fillers_held': len(held), 'fillers_differ': unlike, 'takes_held': len(asked), 'takes_differ': refused}))
        return wrong + apart + unlike + refused


if __name__ == '__main__':
    how = sys.argv[1] if len(sys.argv) > 1 else ''
    if how == 'build':
        _, _, _, report = make(sys.argv[2] if len(sys.argv) > 2 else KEPT)
        print(json.dumps(report))
    elif how == 'same':
        with tempfile.TemporaryDirectory() as d:
            _, _, _, report = make(Path(d) / 'again.inc')
            again = (Path(d) / 'again.inc').read_bytes()
        if again != KEPT.read_bytes():
            raise SystemExit(f'stencils: {KEPT.name} is not what {report["cc"]} makes now (make stencils, and look at what moved)')
        print(json.dumps(report))
    elif how == 'probe':
        sys.exit(1 if probe(sys.argv[2]) else 0)
    else:
        raise SystemExit(__doc__)
