#!/usr/bin/env python3
"""Localized copies of hot recompiled functions (Switch build).

A recompiled function keeps the guest registers it uses in the PPCContext
(ctx.r3, ctx.f1, ctx.v13 ...) and reaches guest memory through volatile
pointers. GCC therefore stores every register it computes back to ctx and,
around each guest store, often reloads it again: the hottest instructions of
bdSceneNodeDrawSingle on the console were a 23-word fill loop that reloaded
ctx.r11 from memory on every iteration. This writes, for each function listed
in src/platform/switch/hot/localized.txt, a copy that runs exactly the same
statements with two differences:

  - the context registers it mentions are C++ locals (l_r3, l_f1, l_v13 ...):
    read from ctx at entry, written back before every call and every return,
    and read again after every call, so callers and callees see exactly the
    context the recompiled function would leave. ctx.fpscr, ctx.lr and the
    rest stay in the context;
  - guest memory is accessed without `volatile` (hot_natives.cpp redefines the
    REX_LOAD/STORE macros), with a compiler barrier at the head of every loop
    (every label a later goto jumps back to), so a load of memory another
    thread writes is never hoisted out of a loop.

Calls are every `NAME(ctx, base);`, REX_CALL_INDIRECT_FUNC(...) and
ppc_trap(...). A function that mentions ctx in any other way is refused
(reported, left to the recompiled code), as is one with a reservation
(lwarx/stwcx.) or setjmp.

The idea is the one bejeweled3-nx and sa2-nx use (their localize_native.py);
this is a separate, smaller implementation for re:Blue's generated code.

The list file: one function per line, `NAME` for a function no host hook
replaces (the copy gets its own hook), `NAME hooked` for one a hook in the
sources already replaces (that hook calls bd::hot::Call_NAME instead of
__imp__NAME; the copy only provides the function). `#` starts a comment.

Runs after tools/switch/direct_calls.py (host-stage.sh), so the copy calls its
callees exactly as the recompiled function does.

Usage: localize.py <repo root> [--check]
"""
import os
import re
import sys

DEF = re.compile(r'^DEFINE_REX_FUNC\((\w+)\) \{$')
REG = re.compile(r'\bctx\.(r\d+|f\d+|v\d+)\b')
CALL = re.compile(r'(?<![\w:])((?:__imp__)?[A-Za-z_]\w*)\(ctx, base\);')
INDIRECT = re.compile(r'REX_CALL_INDIRECT_FUNC\([^;]*\);')
TRAP = re.compile(r'\bppc_trap\(ctx, base, \d+\);')
LABEL = re.compile(r'^(loc_[0-9A-Fa-f]+):\s*$')
GOTO = re.compile(r'\bgoto (loc_[0-9A-Fa-f]+);')
RETURN = re.compile(r'(?<![\w.])return;')
BY_REF_ARG = re.compile(r'([(,]\s*)l_(\w+)(?=\s*[,)])')


EXTERN_DECL = re.compile(r'^extern (?:void|bool|u32|uint32_t|int) (\w+)\(.*\);$')


def find_externs(gen):
    """The file-scope declarations of the host functions (mid-asm hooks) the
    generated code calls with registers as arguments."""
    decls = {}
    for f in sorted(os.listdir(gen)):
        if f.startswith('reblue_recomp.') and f.endswith('.cpp'):
            for line in open(os.path.join(gen, f), encoding='utf-8'):
                m = EXTERN_DECL.match(line.rstrip('\n'))
                if m:
                    decls.setdefault(m.group(1), line.rstrip('\n'))
    return decls


def find_bodies(gen, names):
    bodies = {}
    for f in sorted(os.listdir(gen)):
        if not (f.startswith('reblue_recomp.') and f.endswith('.cpp')):
            continue
        lines = open(os.path.join(gen, f), encoding='utf-8').read().split('\n')
        i = 0
        while i < len(lines):
            m = DEF.match(lines[i])
            if m and m.group(1) in names:
                j = i + 1
                while lines[j] != '}':
                    j += 1
                bodies[m.group(1)] = lines[i + 1:j]
                i = j
            i += 1
    return bodies


def reg_type(r):
    return 'PPCVRegister' if r[0] == 'v' else 'PPCRegister'


def reg_key(r):
    return ({'r': 0, 'f': 1, 'v': 2}[r[0]], int(r[1:]))


STVLX_FOR = re.compile(r'^(\s*)for \(size_t i = 0; i < \(16 - \(ea & 0xF\)\); i\+\+\)\s*$')
STVLX_BODY = re.compile(r'^\s*REX_STORE_U8\(ea \+ i, (\S+)\.u8\[15 - i\]\);\s*$')
STVRX_FOR = re.compile(r'^(\s*)for \(size_t i = 0; i < \(ea & 0xF\); i\+\+\)\s*$')
STVRX_BODY = re.compile(r'^\s*REX_STORE_U8\(ea - i - 1, (\S+)\.u8\[i\]\);\s*$')


def merge_partial_stores(body):
    """stvlx / stvrx are a byte loop in the recompiled code (a store and a
    bound check per byte, ~20% of bdSceneNodeDrawSingle on the console): one
    call each, which stores the same bytes at the same addresses
    (REBLUE_STVLX / REBLUE_STVRX in hot_natives.cpp)."""
    out, i = [], 0
    while i < len(body):
        line = body[i]
        nxt = body[i + 1] if i + 1 < len(body) else ''
        m, b = STVLX_FOR.match(line), STVLX_BODY.match(nxt)
        if m and b:
            out.append(f'{m.group(1)}REBLUE_STVLX(ea, {b.group(1)}.u8);')
            i += 2
            continue
        m, b = STVRX_FOR.match(line), STVRX_BODY.match(nxt)
        if m and b:
            out.append(f'{m.group(1)}REBLUE_STVRX(ea, {b.group(1)}.u8);')
            i += 2
            continue
        out.append(line)
        i += 1
    return out


VOLATILE_ACCESS = re.compile(r'\bREX_(LOAD|STORE)_(U8|U16|U32|U64)\(')


# "abi" in localized.txt (2026-11-16): the copy relies on the PowerPC calling
# convention at its direct calls. Before a call it writes back only the
# argument registers it changed since the last call (r1, r3-r10, f1-f13: a
# value the callee could take as an argument has to be set after the previous
# call, which clobbered all of these), after it reloads only the return
# registers (and the argument registers a later write-back may move); scratch
# registers (r0, r11, r12, f0, v0-v13) stay in their locals, which the caller
# only reads after writing them again. For functions
# whose callees take no vector arguments. bdAnimKeyframeSample: ~40 % of its
# time went to moving registers around its three sincos calls and its
# samplers (Main Thread, castle town, 2026-11-16).
ABI_ARGS = {'r1'} | {f'r{i}' for i in range(3, 11)} | {f'f{i}' for i in range(1, 14)}
ABI_RETS = {'r3', 'f1'}
ABI_KEEP = {f'r{i}' for i in range(14, 32)} | {f'f{i}' for i in range(14, 32)}
# What a return hands back: the stack pointer, the results, what the caller keeps.
ABI_END = {'r1'} | ABI_RETS | ABI_KEEP


# Lines a copy gets that the game's code does not have: (label, the line in its block to follow, the line). They must
# leave the registers and guest memory as the game's code would have them.
INSERTS = {
    # The nodes a few steps ahead in last frame's walk (engine/draw_prefetch.h).
    'bdSceneNodeCullTraverse': [('loc_822824F0:', '\tcr6.compare<uint32_t>(r30.u32, 0, xer);',
                                 '\tREBLUE_PREFETCH_NODES(r31.u32, r30.u32, r28.u32);')],
    # The bones a draw's command list names (r16 words at r1+832), before their matrices are copied one by one: a
    # function call and a few tests later (engine/draw_prefetch.h).
    'bdSceneNodeDrawSingle': [('loc_82280DE0:', '\tif (cr6.eq) goto loc_8228068C;',
                               '\tREBLUE_PREFETCH_BONES(l_r1.u32 + 832, r16.u32, l_r1.u32 + 268);'),
                              # Then all but the last of those copies at once (64 bytes each, ~150 instructions
                              # and four calls in the recompiled loop); the loop does the last one, so every
                              # register it leaves is its own.
                              ('loc_82280DE0:', '\tl_r9.u64 = r16.u64;',
                               '\tREBLUE_COPY_BONES(l_r8, l_r11, l_r9, l_r1.u32 + 268);')],
}


def localize(name, body, volatile=False, abi=False):
    # volatile: guest memory keeps the recompiled code's volatile accesses
    # (REBLUE_VLOAD/VSTORE in hot_natives.cpp); only the registers become
    # locals. The stvlx/stvrx byte loops stay as they are.
    if volatile:
        body = [VOLATILE_ACCESS.sub(lambda m: f'REBLUE_V{m.group(1)}_{m.group(2)}(', l) for l in body]
    else:
        body = merge_partial_stores(body)
    text = '\n'.join(body)
    for bad, why in (('reserved', 'a reservation (lwarx/stwcx.)'), ('setjmp', 'setjmp'),
                     ('longjmp', 'longjmp'), ('ctx.lr', 'the link register')):
        if bad in text:
            return None, why
    # Everything else that hands ctx over must be a call form this script syncs around.
    rest = REG.sub('', text)
    rest = CALL.sub('', rest)
    rest = INDIRECT.sub('', rest)
    rest = TRAP.sub('', rest)
    rest = re.sub(r'\bctx\.fpscr\b', '', rest)
    for line in rest.split('\n'):
        if re.search(r'\bctx\b', line):
            return None, 'ctx used as ' + line.strip()[:80]

    regs = sorted(set(REG.findall(text)), key=reg_key)
    callees = sorted({m for m in CALL.findall(text)})

    # Loop heads: labels some later goto jumps back to.
    label_line = {}
    for i, line in enumerate(body):
        m = LABEL.match(line)
        if m:
            label_line[m.group(1)] = i
    loop_heads = set()
    for i, line in enumerate(body):
        for target in GOTO.findall(line):
            if target in label_line and label_line[target] <= i:
                loop_heads.add(target)

    out = []
    for line in body:
        m = LABEL.match(line)
        if m:
            out.append(line)
            if m.group(1) in loop_heads:
                out.append('\tREBLUE_LOOP_BARRIER();')
            continue
        if line.lstrip().startswith('//'):
            continue  # the guest disassembly comments
        s = REG.sub(lambda mm: 'l_' + mm.group(1), line)
        s = CALL.sub(lambda mm: '{ @WB@ ' + mm.group(0) + (' @RL@ @ABI@ }' if abi else ' @RL@ }'), s)
        s = INDIRECT.sub(lambda mm: '{ @WB@ ' + mm.group(0) + ' @RL@ }', s)
        s = TRAP.sub(lambda mm: '{ @WB@ ' + mm.group(0) + ' @RL@ }', s)
        s = RETURN.sub('{ @WB@ return; }', s)
        # A register handed whole to a host function (a mid-asm hook takes
        # PPCRegister&) goes through a temporary copied back after the call:
        # taking the local's own address would keep it in memory everywhere.
        if 'ctx.fpscr.' in s:
            # The recompiled code reads guest memory with volatile loads, which
            # stay on their side of the volatile asm that writes FPCR: a float
            # loaded after a flush-mode change is converted in the new mode.
            # The copy's plain loads get the same fence.
            s = s.replace('ctx.fpscr.', 'REBLUE_FP_FENCE(); ctx.fpscr.', 1).rstrip() + ' REBLUE_FP_FENCE();'
        if BY_REF_ARG.search(s):
            m = re.match(r'^(\s*)(\w+)\((.*)\);\s*$', s)
            if not m:
                return None, 'a register passed by reference in ' + s.strip()[:80]
            args = [a.strip() for a in m.group(3).split(',')]
            temps, back = [], []
            for k, a in enumerate(args):
                am = re.fullmatch(r'l_(\w+)', a)
                if am:
                    t = f'hot_t{k}'
                    temps.append(f'{reg_type(am.group(1))} {t} = {a};')
                    back.append(f'{a} = {t};')
                    args[k] = t
            s = (f'{m.group(1)}{{ ' + ' '.join(temps) + f' {m.group(2)}(' + ', '.join(args) + '); '
                 + ' '.join(back) + ' }')
        out.append(s)
    out.append('\t{ @WB@ }')  # falling off the end

    plan = sync_plan(out, regs, abi)
    exact = plan is not None
    if plan is None:  # forms the analysis does not follow: everything at every sync
        plan = ([set(regs)] * len(out), [set(regs)] * len(out), set(regs))
    wbs, rls, live_in = plan

    def wb(rs):
        return ' '.join(f'ctx.{r} = l_{r};' for r in sorted(rs, key=reg_key))

    def rl(rs):
        return ' '.join(f'l_{r} = ctx.{r};' for r in sorted(rs, key=reg_key))

    final = []
    for i, line in enumerate(out):
        final.append(line.replace(' @ABI@', '').replace('@WB@', wb(wbs[i])).replace('@RL@', rl(rls[i])))
    final, owed = speculate_flush(final)
    for label, after, line in INSERTS.get(name, ()):
        at = [i for i, l in enumerate(final) if l == label]
        block = final[at[0] + 1:] if len(at) == 1 else []
        block = block[:next((i for i, l in enumerate(block) if LABEL.match(l)), len(block))]
        if block.count(after) != 1:
            print(f'localize: {name}: no place for {line.strip()} (the generated code changed)', file=sys.stderr)
            continue
        final.insert(final.index(after, at[0]) + 1, line)

    head = [f'// {name}: {len(regs)} registers localized, {len(callees)} callees, '
            f'{len(loop_heads)} loop heads, ' + ('changed-only syncs' if exact else 'full syncs'),
            f'static void n_{name}(PPCContext& __restrict ctx, uint8_t* base) {{']
    for r in regs:
        if r in live_in:
            head.append(f'\t{reg_type(r)} l_{r} = ctx.{r};')
        else:
            head.append(f'\t{reg_type(r)} l_{r}{{}};')
    if owed:
        head.append('\tbool nz_owed = false;')
    return (callees, head + final + ['}']), None


# ------------------------------------------------------- flush-mode skip
#
# A vector sequence between scalar code is written as
#   enableFlushMode[Unconditional]();  <vector statements>  disableFlushMode...();
# with straight-line code in between: two FPCR writes. Its float operations
# are rewritten to the checked forms of reblue_nz (hot_natives.cpp), which run
# with flush-to-zero off and note any value a denormal could have changed;
# such a statement recomputes in flush mode. bd_cpu_flush_skip = false runs
# the switches as before. Only sequences of at most FLUSH_SKIP_MAX operations,
# each of a form below, are taken: past that the checks cost more than the two
# writes they save.
#
# 2026-11-15, owed switches: a sequence that leaves straight-line code may
# also be taken when some path from there meets something the mode affects (a
# float operation, a call, the return) before any flush-mode call. The copy
# then keeps a flag, nz_owed: set after such a sequence, cleared at every
# flush-mode call, and tested just before each statement such a path can
# reach first, which turns flush mode on there if it is still owed (the mode
# the original was in). bdAnimKeyframeSample's three vector sequences, one
# and five operations each, are of this kind (their paths reach the return):
# their switches were ~15% of that copy's samples, six FPCR writes a call
# (Main Thread, castle town, 2026-11-15). The limit went from 4 to 5 for them.

FLUSH_SKIP_MAX = 5
FLUSH_OWED = ('\t{ if (nz_owed) { REBLUE_FP_FENCE(); ctx.fpscr.enableFlushMode(); REBLUE_FP_FENCE(); '
              'nz_owed = false; } }')
FLUSH_ON = re.compile(r'^\tREBLUE_FP_FENCE\(\); ctx\.fpscr\.(enableFlushMode(?:Unconditional)?)\(\); REBLUE_FP_FENCE\(\);$')
FLUSH_OFF = re.compile(r'^\tREBLUE_FP_FENCE\(\); ctx\.fpscr\.disableFlushMode(?:Unconditional)?\(\); REBLUE_FP_FENCE\(\);$')
FZ_OPS = {'mul', 'add', 'sub', 'div', 'max', 'min', 'cmpeq', 'cmpgt', 'cmpge',
          'cmplt', 'cmple', 'sqrt', 'dp'}
# Vector work flush-to-zero does not touch: loads, stores, permutes, bit
# operations, integer math, int -> float conversion (never denormal).
FZ_NEUTRAL = {'load_ps', 'store_ps', 'load_si128', 'store_si128', 'castsi128_ps',
              'castps_si128', 'set1_epi32', 'set1_ps', 'setzero_si128', 'setzero_ps',
              'shuffle_epi8', 'shuffle_epi32', 'unpackhi_epi32', 'unpacklo_epi32',
              'blend_ps', 'permute_ps', 'xor_ps', 'and_ps', 'or_ps', 'andnot_ps',
              'or_si128', 'and_si128', 'andnot_si128', 'xor_si128', 'add_epi32',
              'sub_epi32', 'alignr_epi8', 'cvtepi32_ps', 'slli_epi32', 'srli_epi32',
              'srai_epi32', 'sllv_epi32', 'srlv_epi32', 'srav_epi32', 'perm_epi8_'}
SIMDE_CALL = re.compile(r'simde_mm_(\w+)\(')
FZ_STORE = re.compile(r'^\tsimde_mm_store_ps\((l_v\d+|v\d+|vTemp)\.f32, (.*)\);$')


def _split_call(expr, start):
    """expr[start] is '('; return (args, index after the matching ')')."""
    depth, args, cur = 0, [], start + 1
    for i in range(start, len(expr)):
        c = expr[i]
        if c == '(':
            depth += 1
        elif c == ')':
            depth -= 1
            if depth == 0:
                args.append(expr[cur:i].strip())
                return args, i + 1
        elif c == ',' and depth == 1:
            args.append(expr[cur:i].strip())
            cur = i + 1
    raise ValueError('unbalanced')


def _rewrite_fz(expr, checked):
    """The float operations of expr as reblue_nz::op(nz_acc, ...) (checked)
    or reblue_nz::fz_op(...) (flush mode); None for anything unknown."""
    out, i = [], 0
    while i < len(expr):
        m = SIMDE_CALL.search(expr, i)
        if not m:
            out.append(expr[i:])
            break
        out.append(expr[i:m.start()])
        fn = m.group(1)
        args, end = _split_call(expr, m.end() - 1)
        op = fn[:-3] if fn.endswith('_ps') else None
        if op in FZ_OPS:
            new_args = []
            for a in args:
                r = _rewrite_fz(a, checked)
                if r is None:
                    return None
                new_args.append(r)
            if op == 'dp':
                if len(new_args) != 3 or not re.fullmatch(r'0x[0-9A-Fa-f]+|\d+', new_args[2]):
                    return None
                tmpl, new_args = f'<{new_args[2]}>', new_args[:2]
            else:
                tmpl = ''
            if checked:
                out.append(f'reblue_nz::{op}{tmpl}(nz_acc, ' + ', '.join(new_args) + ')')
            else:
                out.append(f'reblue_nz::fz_{op}{tmpl}(' + ', '.join(new_args) + ')')
        elif fn in FZ_NEUTRAL:
            new_args = []
            for a in args:
                r = _rewrite_fz(a, checked)
                if r is None:
                    return None
                new_args.append(r)
            out.append(f'simde_mm_{fn}(' + ', '.join(new_args) + ')')
        else:
            return None
        i = end
    return ''.join(out)


def _fz_statement(line):
    """A checked statement for a vector store of float math; None if the
    line has no float math; False if it cannot be taken."""
    if not re.search(r'simde_mm_(?:' + '|'.join(sorted(FZ_OPS)) + r')_ps\(', line):
        for fn in re.findall(r'simde_mm_(\w+)\(', line):
            if fn not in FZ_NEUTRAL:
                return False
        return None
    m = FZ_STORE.match(line)
    if not m or 'REX_' in line or 'REBLUE_' in line or 'base' in line:
        return False  # only register operands: the statement is recomputed
    dst, expr = m.groups()
    checked, plain = _rewrite_fz(expr, True), _rewrite_fz(expr, False)
    if checked is None or plain is None:
        return False
    return ('\t{ simde__m128 nz_r; bool nz_ok = false; if (g_flush_skip) { '
            'reblue_nz::Acc nz_acc = reblue_nz::Start(); '
            f'nz_r = {checked}; nz_ok = reblue_nz::Ok(nz_acc); '
            'if (!nz_ok) { REBLUE_FP_FENCE(); ctx.fpscr.enableFlushMode(); REBLUE_FP_FENCE(); } } '
            f'if (!nz_ok) nz_r = {plain}; simde_mm_store_ps({dst}.f32, nz_r); }}',
            checked.count('reblue_nz::'))


FLOW_GOTO = re.compile(r'^\tgoto (loc_[0-9A-Fa-f]+);$')
FLOW_IF_GOTO = re.compile(r'^\tif \([^{};]*\) goto (loc_[0-9A-Fa-f]+);$')


def _fz_free(s):
    """True for a line flush-to-zero cannot affect and that leaves the copy's
    straight-line flow alone (labels and gotos are followed by the caller)."""
    if ('ctx' in s or 'return' in s or 'FlushMode' in s
            or re.match(r'\s*(?:(?:if|else|for|while|switch|do)\b|[{}])', s)
            or re.search(r'\b(?:double|float)\(|\.f64\b|(?<![.\w])(?:l_)?f\d+\.', s)):
        return False
    return all(fn in FZ_NEUTRAL for fn in SIMDE_CALL.findall(s))


def _switch_comes_first(lines, start, labels, frontier=None):
    """Every path from lines[start] reaches a flush-mode call before anything
    flush-to-zero affects (and before a call or a return). With 'frontier' (a
    set), the first statement of each path that does not is added to it
    instead, and False is only for a flow that cannot be followed or a
    statement nothing can be put in front of."""
    stack, seen = [start], set()
    while stack:
        k = stack.pop()
        while k not in seen:
            seen.add(k)
            if k >= len(lines):
                return False
            s = lines[k]
            if FLUSH_ON.match(s) or FLUSH_OFF.match(s):
                break
            g = FLOW_GOTO.match(s)
            if g:
                if g.group(1) not in labels:
                    return False
                k = labels[g.group(1)]
                continue
            g = FLOW_IF_GOTO.match(s)
            if g and not re.search(r'\.f64\b|\bf\d+\.', s):
                if g.group(1) not in labels:
                    return False
                stack.append(labels[g.group(1)])
                k += 1
                continue
            if LABEL.match(s) or s.strip() == 'REBLUE_LOOP_BARRIER();' or _fz_free(s):
                k += 1
                continue
            if frontier is None or re.match(r'\s*(?:(?:else|case|default|while)\b|\})', s):
                return False
            frontier.add(k)
            break
    return True


def _fusion_sets(lines):
    """Registers a vector multiply writes, and registers a vector add or
    subtract reads, anywhere in the copy. The game code was compiled with
    GCC's default contraction until 2026-12-30 (now -ffp-contract=off, so this
    is only cautious), which fuses a multiply into the add or
    subtract it feeds (one rounding instead of two); a checked operation
    keeps its values apart and could not fuse, so a multiply whose result
    may reach an add or subtract, or an add or subtract that may read a
    multiply's result, is left as it is."""
    mul_dst, addsub_src = set(), set()
    for s in lines:
        m = re.match(r'^\tsimde_mm_store_ps\(([\w.]+?)\.f32, (.*)\);$', s)
        if not m:
            continue
        if 'simde_mm_mul_ps(' in m.group(2):
            mul_dst.add(m.group(1))
        if re.search(r'simde_mm_(?:add|sub)_ps\(', m.group(2)):
            addsub_src.update(re.findall(r'simde_mm_load_ps\(([\w.]+?)\.f32\)', m.group(2)))
    return mul_dst, addsub_src


def _may_fuse(line, mul_dst, addsub_src):
    m = FZ_STORE.match(line)
    if not m:
        return False
    dst, expr = m.groups()
    has_mul = 'simde_mm_mul_ps(' in expr
    has_addsub = re.search(r'simde_mm_(?:add|sub)_ps\(', expr) is not None
    if has_mul and has_addsub:
        return True  # a multiply-add in one statement
    if has_mul and dst in addsub_src:
        return True
    if has_addsub and set(re.findall(r'simde_mm_load_ps\(([\w.]+?)\.f32\)', expr)) & mul_dst:
        return True
    return False


def speculate_flush(lines):
    """The lines with the sequences taken, and whether the copy needs the
    nz_owed flag."""
    mul_dst, addsub_src = _fusion_sets(lines)
    owed_at = set()  # statements that get FLUSH_OWED in front
    labels = {}
    for k, s in enumerate(lines):
        m = LABEL.match(s)
        if m:
            labels[m.group(1)] = k
    out, i = [], 0
    while i < len(lines):
        m = FLUSH_ON.match(lines[i])
        if not m:
            if i in owed_at:
                out.append(FLUSH_OWED)
            out.append(lines[i])
            i += 1
            continue
        # The sequence ends at the switch back to scalar, or where the flow
        # leaves straight-line code: then every path from there must meet a
        # flush-mode call (they test the mode they find) before anything the
        # mode affects, and the sequence just stops without a switch.
        j, body, ops, end = i + 1, [], 0, None
        while j < len(lines):
            s = lines[j]
            if FLUSH_OFF.match(s):
                end = 'switch'
                break
            if LABEL.match(s) or FLOW_GOTO.match(s) or FLOW_IF_GOTO.match(s):
                if _switch_comes_first(lines, j, labels):
                    end = 'flow'
                else:
                    front = set()
                    if _switch_comes_first(lines, j, labels, front):
                        end = 'owed'
                break
            if ('ctx.' in s or 'FlushMode' in s
                    or re.match(r'\s*(?:(?:if|else|for|while|switch|do|return)\b|[{}])', s)
                    or re.search(r'\b(?:double|float)\(|\.f64\b|(?<![.\w])(?:l_)?f\d+\.', s)):
                break
            st = _fz_statement(s)
            if st is False or (st is not None and _may_fuse(s, mul_dst, addsub_src)):
                break
            if st is None:
                body.append(s)
            else:
                body.append(st[0])
                ops += st[1]
            j += 1
        if end is None or ops == 0 or ops > FLUSH_SKIP_MAX:
            out.append(lines[i])
            i += 1
            continue
        out.append(f'\tREBLUE_FP_FENCE(); if (!g_flush_skip) ctx.fpscr.{m.group(1)}(); REBLUE_FP_FENCE();')
        out += body
        if end == 'switch':
            out.append('\tREBLUE_FP_FENCE(); ctx.fpscr.disableFlushMode(); REBLUE_FP_FENCE();')
            i = j + 1
        else:
            if end == 'owed':
                # A statement that fell back has turned the mode on itself;
                # the flag then only costs the test.
                out.append('\tnz_owed = true;')
                owed_at |= front
            i = j
    if not owed_at:
        return out, False
    # Statements a later sequence owes to may lie behind it (a jump back), and
    # every flush-mode call left in the copy settles the debt: emit again with
    # the whole set known.
    return _emit_with_owed(lines, labels, mul_dst, addsub_src, owed_at), True


def _emit_with_owed(lines, labels, mul_dst, addsub_src, owed_at):
    out, i = [], 0
    while i < len(lines):
        m = FLUSH_ON.match(lines[i])
        if not m:
            if i in owed_at:
                out.append(FLUSH_OWED)
            s = lines[i]
            if FLUSH_OFF.match(s):
                s += ' nz_owed = false;'
            out.append(s)
            i += 1
            continue
        j, body, ops, end, front = i + 1, [], 0, None, set()
        while j < len(lines):
            s = lines[j]
            if FLUSH_OFF.match(s):
                end = 'switch'
                break
            if LABEL.match(s) or FLOW_GOTO.match(s) or FLOW_IF_GOTO.match(s):
                if _switch_comes_first(lines, j, labels):
                    end = 'flow'
                elif _switch_comes_first(lines, j, labels, front):
                    end = 'owed'
                break
            if ('ctx.' in s or 'FlushMode' in s
                    or re.match(r'\s*(?:(?:if|else|for|while|switch|do|return)\b|[{}])', s)
                    or re.search(r'\b(?:double|float)\(|\.f64\b|(?<![.\w])(?:l_)?f\d+\.', s)):
                break
            st = _fz_statement(s)
            if st is False or (st is not None and _may_fuse(s, mul_dst, addsub_src)):
                break
            if st is None:
                body.append(s)
            else:
                body.append(st[0])
                ops += st[1]
            j += 1
        if end is None or ops == 0 or ops > FLUSH_SKIP_MAX:
            # Left as it is: the mode is on from here, nothing is owed.
            out.append(lines[i] + ' nz_owed = false;')
            i += 1
            continue
        assert front <= owed_at
        out.append(f'\tREBLUE_FP_FENCE(); if (!g_flush_skip) ctx.fpscr.{m.group(1)}(); REBLUE_FP_FENCE();')
        out += body
        if end == 'switch':
            out.append('\tREBLUE_FP_FENCE(); ctx.fpscr.disableFlushMode(); REBLUE_FP_FENCE(); nz_owed = false;')
            i = j + 1
        else:
            if end == 'owed':
                out.append('\tnz_owed = true;')
            i = j
    return out


# Copies whose calls are counted and timed in the log every 10 s ([hot-time]):
# the audio effect (2026-11-10), to tell one slow call per audio block from
# several instances before rewriting it.
TIMED = {'sub_8267F4D8'}


# ---------------------------------------------------------------- sync plan
#
# Which registers each sync must move, from two dataflows over the copy's
# statements (a statement is a line; labels and gotos give the jumps):
#   - dirty (forward, may): the locals that may differ from the context. A
#     write makes a register dirty; a call (unconditional) makes all clean.
#     A write-back before a call or a return moves exactly these.
#   - live (backward, may): a register whose local value may still be read,
#     by the code or by a later write-back (which reads the dirty ones). The
#     reload after a call takes exactly these: one that is not live is never
#     read again before being overwritten, so its stale local is never seen.
# Anything else (a switch, a block over several lines with jumps in it) and
# the caller falls back to moving every register at every sync.

FULL_WRITE = re.compile(
    r'^\s*l_(\w+)\.(?:u64|s64|f64) = (.*);\s*$')
FULL_VSTORE = re.compile(
    r'^\s*simde_mm_store_(?:si128|ps)\(\s*(?:\([^()]*\))?\s*l_(v\d+)\.\w+\s*,(.*)\);\s*$')
WRITE_ANY = re.compile(
    r'\bl_(\w+)(?:\.\w+)?(?:\[[^\]]*\])?\s*(?:=(?!=)|\+=|-=|\*=|/=|\|=|&=|\^=|<<=|>>=)')
STORE_INTO = re.compile(r'simde_mm_store\w*\(\s*(?:\([^()]*\))?\s*l_(\w+)\b')
# A register passed whole to a function (a mid-asm hook takes PPCRegister&).
BY_REF = re.compile(r'\bl_(\w+) = hot_t\d+;')
MENTION = re.compile(r'\bl_([rfv]\d+)\b')


def sync_plan(out, regs, abi=False):
    regs = set(regs)
    # Group lines into statements: a `for (...)` header with its one-line
    # body; a braced block over several lines (only when nothing in it jumps,
    # returns or calls).
    stmts, idx = [], []
    i = 0
    while i < len(out):
        line = out[i]
        st = line.strip()
        if re.match(r'(switch|case\b|default\s*:|while\b|do\b)', st):
            return None
        if st.startswith('for ('):
            stmts.append(line + '\n' + out[i + 1])
            idx.append([i, i + 1])
            i += 2
            continue
        if st == '{':
            j = i + 1
            depth = 1
            while depth:
                t = out[j].strip()
                depth += t.count('{') - t.count('}') if t in ('{', '}') else 0
                j += 1
            block = out[i:j]
            joined = '\n'.join(block)
            if 'goto' in joined or '@' in joined or LABEL.search(joined) or re.search(r'^\s*loc_', joined, re.M):
                return None
            stmts.append(joined)
            idx.append(list(range(i, j)))
            i = j
            continue
        if st.endswith('{') or st == '}':
            return None
        stmts.append(line)
        idx.append([i])
        i += 1

    n = len(stmts)
    labels = {}
    for k, st in enumerate(stmts):
        m = LABEL.match(st)
        if m:
            labels[m.group(1)] = k

    info = []
    for st in stmts:
        s = st.strip()
        is_call = '@RL@' in s
        is_abi = '@ABI@' in s
        is_ret = 'return;' in s
        cond = s.startswith('if')
        targets = GOTO.findall(s)
        for t in targets:
            if t not in labels:
                return None
        uncond_goto = bool(targets) and not cond
        falls = not (uncond_goto or (is_ret and not cond))
        # reads / writes outside the sync placeholders
        body = s.replace('@WB@', '').replace('@RL@', '')
        mentioned = set(MENTION.findall(body))
        writes = set(WRITE_ANY.findall(body)) | set(STORE_INTO.findall(body)) | set(BY_REF.findall(body))
        writes &= regs
        kill = set()
        m = FULL_WRITE.match(body) or FULL_VSTORE.match(body)
        if m and not cond and m.group(1) in regs and ('l_' + m.group(1)) not in m.group(2):
            if not re.search(r'\bl_' + m.group(1) + r'\b', m.group(2)):
                kill = {m.group(1)}
        reads = (mentioned - kill)
        succ = []
        if falls:
            succ.append(None)  # next statement
        succ += [labels[t] for t in targets]
        info.append(dict(call=is_call, abi=is_abi, ret=is_ret, cond=cond, succ=succ,
                         reads=reads, writes=writes | kill, kill=kill, sync='@WB@' in s))

    def successors(k):
        res = []
        for t in info[k]['succ']:
            if t is None:
                if k + 1 < n:
                    res.append(k + 1)
            else:
                res.append(t)
        return res

    preds = [[] for _ in range(n)]
    for k in range(n):
        for t in successors(k):
            preds[t].append(k)

    # dirty: forward may
    din = [set() for _ in range(n)]
    dout = [set() for _ in range(n)]
    changed = True
    while changed:
        changed = False
        for k in range(n):
            new_in = set()
            for p in preds[k]:
                new_in |= dout[p]
            it = info[k]
            if it['call'] and not it['cond']:
                new_out = set(it['writes'])  # nothing else stays dirty past the call
            else:
                new_out = new_in | it['writes']
            if new_in != din[k] or new_out != dout[k]:
                din[k], dout[k] = new_in, new_out
                changed = True

    # live: backward may
    lin = [set() for _ in range(n)]
    lout = [set() for _ in range(n)]
    changed = True
    while changed:
        changed = False
        for k in reversed(range(n)):
            new_out = set()
            for t in successors(k):
                new_out |= lin[t]
            it = info[k]
            uses = set(it['reads'])
            if it['sync']:
                # the write-back reads the dirty locals it moves
                if it['abi']:
                    uses |= din[k] & ABI_ARGS
                elif abi and not it['call']:
                    uses |= din[k] & ABI_END
                else:
                    uses |= din[k]
            if it['call'] and it['abi']:
                # the return and argument registers live after it are
                # reloaded: the other locals carry their values through
                new_in = uses | (new_out - ABI_RETS - ABI_ARGS)
            elif it['call']:
                if it['cond']:
                    new_in = uses | new_out
                else:
                    new_in = uses  # the reload provides everything live after it
            elif it['ret'] and not it['cond']:
                new_in = uses
            else:
                new_in = uses | (new_out - it['kill'])
            if new_in != lin[k] or new_out != lout[k]:
                lin[k], lout[k] = new_in, new_out
                changed = True

    wbs = [set(regs) for _ in out]
    rls = [set(regs) for _ in out]
    for k in range(n):
        it = info[k]
        for line_no in idx[k]:
            wbs[line_no] = din[k] & regs
            rls[line_no] = lout[k] & regs
            if it['abi']:
                wbs[line_no] &= ABI_ARGS
                # An argument register a later write-back may move gets the
                # callee's value, as in the original (a stale local would hand
                # the next callee a different value in a register it does not
                # read); scratch registers are not reloaded.
                rls[line_no] &= ABI_RETS | ABI_ARGS
            elif abi and it['sync'] and not it['call']:
                # a return, or the end of the function
                wbs[line_no] &= ABI_END
    return wbs, rls, lin[0] if n else set()


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    root = os.path.abspath(sys.argv[1])
    gen = os.path.join(root, 'generated')
    listing = os.path.join(root, 'src', 'platform', 'switch', 'hot', 'localized.txt')
    wanted = []
    # A comment like "# Fifth batch ..." starts a batch: its functions can be
    # turned off together at run time (bd_cpu_natives_off = fifth, or
    # fifth:0-99 by position), to find a copy that misbehaves without a build.
    # "volatile" on the batch's first line keeps its guest accesses volatile.
    batch, batch_of, volatile_batches = 'first', {}, set()
    abi_names = set()
    for raw in open(listing, encoding='utf-8'):
        m = re.match(r'^#\s*(\w+) batch\b', raw, re.I)
        if m:
            batch = m.group(1).lower()
            if re.search(r'\bvolatile\b', raw, re.I):
                volatile_batches.add(batch)
        line = raw.split('#', 1)[0].split()
        if line:
            wanted.append((line[0], 'hooked' in line[1:]))
            if 'abi' in line[1:]:
                abi_names.add(line[0])
            batch_of[line[0]] = batch
    bodies = find_bodies(gen, {n for n, _ in wanted})

    decls, defs, hooks, report = set(), [], [], []
    batch_index = {}
    for name, hooked in wanted:
        if name not in bodies:
            report.append(f'{name}: not found in generated/')
            if hooked:
                decls.add('__imp__' + name)
                hooks.append(f'REBLUE_HOT_CALLER_ORIGINAL({name})')
            continue
        result, why = localize(name, bodies[name],
                               batch_of.get(name, 'first') in volatile_batches,
                               name in abi_names)
        if result is None:
            report.append(f'{name}: left to the recompiled code ({why})')
            if hooked:  # its hook still calls bd::hot::Call_NAME
                decls.add('__imp__' + name)
                hooks.append(f'REBLUE_HOT_CALLER_ORIGINAL({name})')
            continue
        callees, lines = result
        decls.update(callees)
        decls.add('__imp__' + name)
        defs.append('\n'.join(lines))
        if hooked:
            hooks.append(f'REBLUE_HOT_CALLER({name})')
        else:
            tag = batch_of.get(name, 'first')
            index = batch_index.setdefault(tag, 0)
            batch_index[tag] = index + 1
            macro = 'REBLUE_HOT_HOOK_TIMED' if name in TIMED else 'REBLUE_HOT_HOOK'
            hooks.append(f'{macro}({name}, "{tag}", {index})')
        report.append(f'{name}: localized' + (' (called by its hook)' if hooked else ''))

    text = ['// Generated by tools/switch/localize.py from generated/reblue_recomp.*.cpp. Do not edit.',
            '// clang-format off']
    text += [f'REX_EXTERN({d});' for d in sorted(decls)]
    externs = find_externs(gen)
    body_text = '\n'.join(defs)
    text += [line for name, line in sorted(externs.items()) if re.search(r'\b' + name + r'\(', body_text)]
    text += defs
    text.append('#define REBLUE_HOT_LIST(X) \\')
    text += [f'  X({h.split("(")[1].split(",")[0].rstrip(")")}) \\' for h in hooks if 'ORIGINAL' not in h]
    text.append('')
    text += hooks
    text.append('')
    content = '\n'.join(text)

    out_dir = os.path.join(gen, 'hot')
    out = os.path.join(out_dir, 'localized.inc')
    old = open(out, encoding='utf-8').read() if os.path.exists(out) else None
    if '--check' not in sys.argv and old != content:
        os.makedirs(out_dir, exist_ok=True)
        with open(out, 'w', encoding='utf-8', newline='\n') as f:
            f.write(content)
    for line in report:
        print('localize:', line)
    print(f'localize: {len(defs)} of {len(wanted)} functions localized'
          + ('' if old != content else ' (unchanged)'))
    return 0


if __name__ == '__main__':
    sys.exit(main())
