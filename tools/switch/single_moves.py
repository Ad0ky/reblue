#!/usr/bin/env python3
"""Exact single-precision moves for the one-float-mode build (docs/SWITCH.md, "One float mode").

The game copies integers, packed coordinates and text through float registers (lfs, then stfs). With denormals always
flushed (REX_FPCR_ONE_MODE) the conversion to double and back turns such a value into zero when it is small. A double
holds every denormal single as a normal number, so only the two conversions have to be exact. This follows each float
register through each function and writes

  lfs   ctx.fN.f64 = double(temp.f32);   as   ctx.fN.f64 = rex::ppc::LoadSingle(temp.f32);
        where the value may reach a store, a call that reads it or the return without arithmetic
  stfs  temp.f32 = float(ctx.fN.f64);    as   temp.f32 = rex::ppc::StoreSingle(ctx.fN.f64);
        where the value may come from a load, the caller or a call without arithmetic

Which float registers a function reads from its caller is worked out over the whole program; an indirect call or a
host function may read f1 to f8. After a call only f1 holds a value (the other scratch registers are undefined by the
calling convention).

Everything else stays a plain conversion: a denormal there is the result of arithmetic and is flushed. Without
REX_FPCR_ONE_MODE both functions are the plain conversions, so the text is the same for every build.

ROUND names functions whose arithmetic also has to keep such values (found with the denormal census).

Runs in host-stage.sh after the code generator, before the direct calls. Idempotent.

  single_moves.py <repo root> [--check]
"""
import os
import re
import sys

# sub_82167AD0: scales and moves a quad's fields, some of which hold integers, by 1 and 0.
ROUND = {'sub_82167AD0'}

FUNC = re.compile(r'^DEFINE_REX_FUNC\((\w+)\) \{')
R = r'(?:ctx\.)?f\d+'
LOAD = re.compile(r'^\t(%s)\.f64 = (?:double|rex::ppc::LoadSingle)\(temp\.f32\);$' % R)
STORE = re.compile(r'^\ttemp\.f32 = (?:float|rex::ppc::StoreSingle)\((%s)\.f64\);$' % R)
ARITH = re.compile(r'^\t(%s)\.f64 = (?:double\(float\((.*)\)\)|rex::ppc::RoundSingle\((.*)\));$' % R)
MOVE = re.compile(r'^\t(%s)\.f64 = (%s)\.f64;$' % (R, R))
SELECT = re.compile(r'^\t(%s)\.f64 = (%s)\.f64 >= 0\.0 \? (%s)\.f64 : (%s)\.f64;$' % (R, R, R, R))
ASSIGN = re.compile(r'^\t(%s)\.(f64|u64|s64|u32|s32) = (.*);$' % R)
REG = re.compile(r'(?<![\w.])(%s)(?=\.|\b(?!\w))' % R)
LABEL = re.compile(r'^(loc_[0-9A-Fa-f]+):')
GOTO = re.compile(r'\bgoto (loc_[0-9A-Fa-f]+);')
VOLATILE = frozenset(f'ctx.f{i}' for i in range(14))
CALL = re.compile(r'(?<![\w:])(?:__imp__)?([A-Za-z_]\w*)\(ctx, base\)')
ANY_ARGS = frozenset(f'ctx.f{i}' for i in range(1, 9))
RESULT = ('ctx.f1',)


class Function:
    """One function's lines as operations, for the analyses."""

    def __init__(self, body):
        n = self.n = len(body)
        labels = {}
        for i, l in enumerate(body):
            m = LABEL.match(l)
            if m:
                labels[m.group(1)] = i
        regs = set(VOLATILE)
        # One entry a line: (kind, defined registers, registers the value comes from, registers read as they are)
        self.ops, self.succ, self.calls = [None] * n, [None] * n, {}
        self.reads = [()] * n  # every float register a line reads, for the live-in sets
        for i, l in enumerate(body):
            nxt = [i + 1] if i + 1 < n else []
            s = l.strip()
            targets = [labels[t] for t in GOTO.findall(l) if t in labels]
            if targets:
                nxt = targets + ([] if s.startswith('goto ') else nxt)
            if s.startswith('return'):
                nxt = []
            self.succ[i] = nxt
            if not s or s.startswith('//'):
                continue
            used = REG.findall(l) if 'f' in l else []
            regs.update(used)
            op = self._op(l, s, used, i)
            self.ops[i] = op
            self.reads[i] = tuple(used)
            if op and op[1]:
                m = ASSIGN.match(l)
                if m:
                    self.reads[i] = tuple(REG.findall(m.group(3)))
        self.bit = {r: 1 << k for k, r in enumerate(sorted(regs))}
        self.preds = [[] for _ in range(n)]
        for i, ss in enumerate(self.succ):
            for t in ss:
                self.preds[t].append(i)
        self.live_in = frozenset()

    def _op(self, l, s, used, i):
        m = LOAD.match(l)
        if m:
            return ('load', (m.group(1),), (), ())
        m = STORE.match(l)
        if m:
            return ('store', (), (), (m.group(1),))
        m = ARITH.match(l)
        if m:
            return ('arith', (m.group(1),), (), ())
        m = MOVE.match(l)
        if m:
            return ('move', (m.group(1),), (m.group(2),), ())
        m = SELECT.match(l)
        if m:
            return ('move', (m.group(1),), (m.group(3), m.group(4)), ())
        if s.startswith('return'):
            return ('return', (), (), RESULT)
        if '(ctx, base' in l or 'REX_CALL_INDIRECT' in l:
            self.calls[i] = CALL.findall(l)
            return ('call', (), (), ())
        if not used:
            return None
        m = ASSIGN.match(l)
        if m:
            src = tuple(REG.findall(m.group(3)))
            if m.group(2) == 'f64':  # double arithmetic
                return ('arith', (m.group(1),), (), ())
            return ('raw', (m.group(1),), src, src)  # raw bits: lfd, fneg, fabs, fctiw, mffs
        if '.compare(' in l:
            return None  # reads, and moves nothing
        # stfd and the like, and hooks that take registers by reference
        by_ref = tuple(r for r in used if re.search(r'[(,]\s*%s\s*[,)]' % re.escape(r), l))
        return ('other', by_ref, by_ref, tuple(used))

    def mask(self, rs):
        v = 0
        for r in rs:
            v |= self.bit.get(r, 0)
        return v

    def args(self, i, functions):
        """The float registers the call on line i may read."""
        out = set()
        names = self.calls[i]
        if not names:
            return ANY_ARGS
        for name in names:
            f = functions.get(name)
            out |= f.live_in if f else ANY_ARGS
        return out

    def backward(self, start):
        """Per line, what start(i) asks for on entry, carried against the flow; start gives (kill, gen(v))."""
        vin, vout = [0] * self.n, [0] * self.n
        work, queued = list(range(self.n)), [True] * self.n
        while work:
            i = work.pop()
            queued[i] = False
            v = 0
            for t in self.succ[i]:
                v |= vin[t]
            vout[i] = v
            v = start(i, v)
            if v != vin[i]:
                vin[i] = v
                for p in self.preds[i]:
                    if not queued[p]:
                        queued[p] = True
                        work.append(p)
        return vin, vout

    def update_live_in(self, functions):
        scratch = self.mask(VOLATILE)
        kill, gen = [0] * self.n, [0] * self.n
        for i, op in enumerate(self.ops):
            if i in self.calls:
                kill[i], gen[i] = scratch, self.mask(self.args(i, functions))
            elif op:
                kill[i] = self.mask(op[1]) if op[0] != 'other' else 0
                gen[i] = self.mask(self.reads[i]) if op[0] != 'return' else 0
            else:
                gen[i] = self.mask(self.reads[i])
        if not self.n:
            return False
        vin, _ = self.backward(lambda i, v: (v & ~kill[i]) | gen[i])
        new = frozenset(r for r in VOLATILE if r != 'ctx.f0' and vin[0] & self.bit[r])
        changed = new != self.live_in
        self.live_in = new
        return changed

    def exact(self, functions):
        """The sets of line numbers whose load and whose store has to be exact."""
        n, ops, mask = self.n, self.ops, self.mask
        if not n:
            return set(), set()
        scratch, result = mask(VOLATILE), mask(RESULT)

        # Forward: registers that may hold a value no arithmetic made.
        inn, out = [0] * n, [None] * n
        entry = mask(VOLATILE - {'ctx.f0'})
        work, queued = list(range(n - 1, -1, -1)), [True] * n
        while work:
            i = work.pop()
            queued[i] = False
            v = entry if i == 0 else 0
            for p in self.preds[i]:
                if out[p] is not None:
                    v |= out[p]
            inn[i] = v
            op = ops[i]
            if op:
                kind, d, src, _ = op
                dm = mask(d)
                if kind == 'arith':
                    v &= ~dm
                elif kind == 'move':
                    v = (v & ~dm) | (dm if v & mask(src) else 0)
                elif kind == 'call':
                    v = (v & ~scratch) | result
                else:
                    v |= dm
            if v != out[i]:
                out[i] = v
                for t in self.succ[i]:
                    if not queued[t]:
                        queued[t] = True
                        work.append(t)

        # Backward: registers whose value may be stored, passed on or returned as it is.
        def step(i, v):
            op = ops[i]
            if not op:
                return v
            kind, d, src, exact = op
            if kind == 'call':
                return (v & ~scratch) | mask(self.args(i, functions))
            dm = mask(d)
            hit = v & dm
            v &= ~dm
            if kind == 'other' or (hit and kind in ('move', 'raw')):
                v |= mask(src)
            return v | (mask(exact) if kind != 'raw' or hit else 0)

        _, need = self.backward(step)
        loads = {i for i, op in enumerate(ops) if op and op[0] == 'load' and need[i] & mask(op[1])}
        stores = {i for i, op in enumerate(ops) if op and op[0] == 'store' and inn[i] & mask(op[3])}
        return loads, stores


def split(text):
    """The file's lines and its functions as (name, first body line, line after the last)."""
    lines, funcs, i = text.split('\n'), [], 0
    while i < len(lines):
        m = FUNC.match(lines[i])
        if not m:
            i += 1
            continue
        j = i + 1
        while j < len(lines) and not lines[j].startswith('}'):
            j += 1
        funcs.append((m.group(1), i + 1, j))
        i = j + 1
    return lines, funcs


def solve(functions):
    """Which float registers each function reads from its caller, over the whole program."""
    callers = {}
    for name, f in functions.items():
        for names in f.calls.values():
            for callee in names:
                callers.setdefault(callee, set()).add(name)
    work = set(functions)
    while work:
        again = set()
        for name in sorted(work):
            if functions[name].update_live_in(functions):
                again |= callers.get(name, set())
        work = again


def rewrite(lines, funcs, functions):
    stats = [0, 0, 0, 0]
    for name, i, j in funcs:
        every = name in ROUND
        loads, stores = functions[name].exact(functions)
        for k, l in enumerate(lines[i:j]):
            lm, sm, am = LOAD.match(l), STORE.match(l), ARITH.match(l) if every else None
            if lm:
                exact = every or k in loads
                stats[0] += 1
                stats[1] += exact
                lines[i + k] = '\t%s.f64 = %s(temp.f32);' % (lm.group(1), 'rex::ppc::LoadSingle' if exact else 'double')
            elif sm:
                exact = every or k in stores
                stats[2] += 1
                stats[3] += exact
                lines[i + k] = '\ttemp.f32 = %s(%s.f64);' % ('rex::ppc::StoreSingle' if exact else 'float', sm.group(1))
            elif am:
                lines[i + k] = '\t%s.f64 = rex::ppc::RoundSingle(%s);' % (am.group(1), am.group(2) or am.group(3))
    return '\n'.join(lines), stats


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if len(args) != 1:
        sys.exit(__doc__)
    gen = os.path.join(args[0], 'generated')
    texts, functions = {}, {}
    for f in sorted(os.listdir(gen)):
        if re.match(r'reblue_recomp\.\d+\.cpp$', f):
            text = open(os.path.join(gen, f), encoding='utf-8').read()
            lines, funcs = split(text)
            texts[f] = (text, lines, funcs)
            for name, i, j in funcs:
                functions[name] = Function(lines[i:j])
    solve(functions)
    total, changed = [0, 0, 0, 0], 0
    for f, (old, lines, funcs) in texts.items():
        new, stats = rewrite(lines, funcs, functions)
        total = [a + b for a, b in zip(total, stats)]
        if new != old:
            changed += 1
            if '--check' not in sys.argv:
                with open(os.path.join(gen, f), 'w', encoding='utf-8', newline='\n') as out:
                    out.write(new)
    if not total[0] or not total[2]:
        sys.exit('single_moves: no lfs or stfs found: the generated code changed')
    print(f'single_moves: {total[1]} of {total[0]} loads and {total[3]} of {total[2]} stores of singles exact, '
          f'{changed} files {"to change" if "--check" in sys.argv else "changed"}')


if __name__ == '__main__':
    main()
