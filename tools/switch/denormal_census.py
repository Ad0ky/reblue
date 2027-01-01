#!/usr/bin/env python3
"""Counts the scalar float values the one-float-mode build would change (docs/SWITCH.md, "One float mode").

REX_FPCR_ONE_MODE runs all game code with denormals flushed to zero. The Xenon's vector unit does that anyway; its
scalar FPU does not, so a scalar single that is denormal (0 < |x| < 2^-126) becomes zero. That is harmless for a
fading weight and wrong for a small integer the game copies through a float register. This puts a counter behind every
scalar statement of the generated code that loads, stores or rounds to a single:

  lfs, lfsx            ctx.fN.f64 = double(temp.f32);
  stfs, stfsx          temp.f32 = float(ctx.fN.f64);
  fadds, frsp, ...     ctx.fN.f64 = double(float(...));

in generated/reblue_recomp.*.cpp and in the localized copies, and writes the table of places to
out/switch-host/denormal_sites.txt. The game (src/platform/switch/denormal_census.cpp) writes the counts to
<install>/denormals.txt; --report joins the two.

Runs in host-stage.sh after the localized copies when CENSUS=1 (build-switch.ps1 -DenormalCensus). --undo takes the
counters out again and is run first on every build; a tree without counters is not touched.

  denormal_census.py <repo root> [--undo]
  denormal_census.py <repo root> --report denormals.txt
"""
import collections
import os
import re
import struct
import sys

LOAD = re.compile(r'^\t(\S+\.f64) = (?:double|rex::ppc::LoadSingle)\(temp\.f32\);$')
ROUND = re.compile(r'^\t(\S+\.f64) = (?:double\(float|rex::ppc::RoundSingle)\(.*\);$')
STORE = re.compile(r'^\ttemp\.f32 = (?:float|rex::ppc::StoreSingle)\((\S+\.f64)\);$')
MARK = re.compile(r' REBLUE_DN\(\d+, [^;]*\);$')
FUNC = re.compile(r'^(?:DEFINE_REX_FUNC\((\w+)\)|static void n_(\w+)\()')
PCH_MARK = '// re:Blue denormal census (tools/switch/denormal_census.py)'
PCH_END = '// end of the denormal census block\n'
PCH_BLOCK = PCH_MARK + '''
#define REBLUE_DN_SITES %d
extern "C" u32 g_reblue_dn_count[];
extern "C" u32 g_reblue_dn_first[];
extern "C" u32 g_reblue_dn_last[];
static inline void ReblueDn(u32 site, double v) {
  u64 b;
  __builtin_memcpy(&b, &v, 8);
  // 0 < |v| < 2^-126, on the double's bits (no float operation of its own).
  if ((b << 1) - 1 < (u64(0x3810000000000000ull) << 1) - 1) [[unlikely]] {
    const float f = float(v);
    u32 w;
    __builtin_memcpy(&w, &f, 4);
    if (!g_reblue_dn_count[site]++)
      g_reblue_dn_first[site] = w;
    g_reblue_dn_last[site] = w;
  }
}
#define REBLUE_DN(site, v) ReblueDn(site, v)
''' + PCH_END


def files(root):
    gen = os.path.join(root, 'generated')
    out = [os.path.join(gen, f) for f in os.listdir(gen) if re.match(r'reblue_recomp\.\d+\.cpp$', f)]
    hot = os.path.join(gen, 'hot', 'localized.inc')
    return sorted(out) + ([hot] if os.path.isfile(hot) else [])


def write(path, text):
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write(text)


def undo(root):
    pch = os.path.join(root, 'generated', 'reblue_pch.h')
    text = open(pch, encoding='utf-8').read()
    if PCH_MARK not in text:
        return 0  # put in last, taken out last: no mark, no counters
    n = 0
    for path in files(root):
        old = open(path, encoding='utf-8').read()
        if ' REBLUE_DN(' in old:
            write(path, '\n'.join(MARK.sub('', l) for l in old.split('\n')))
            n += 1
    a, b = text.index(PCH_MARK), text.index(PCH_END) + len(PCH_END)
    write(pch, text[:a] + text[b:])
    return n


def apply(root):
    pch = os.path.join(root, 'generated', 'reblue_pch.h')
    text = open(pch, encoding='utf-8').read()
    # The mark goes in first, so a run that is cut short is undone by the next.
    anchor = '#include <unordered_map>\n'
    if anchor not in text:
        sys.exit(f'denormal_census: no {anchor.strip()} in {pch}: the generated pch changed')
    at = text.index(anchor) + len(anchor)
    write(pch, text[:at] + PCH_BLOCK % 0 + text[at:])
    sites = []
    for path in files(root):
        name, func, comment, out = os.path.basename(path), '?', '', []
        for i, line in enumerate(open(path, encoding='utf-8').read().split('\n')):
            m = FUNC.match(line)
            if m:
                func, comment = m.group(1) or m.group(2), ''
            if line.lstrip().startswith('//'):
                comment = line.strip()[2:].strip()
            kind = val = None
            m = LOAD.match(line)
            if m:
                kind, val = 'load', m.group(1)
            elif ROUND.match(line):
                kind, val = 'round', ROUND.match(line).group(1)
            elif STORE.match(line):
                kind, val = 'store', STORE.match(line).group(1)
            if kind:
                if 'rex::ppc::' in line:
                    kind += '-exact'  # kept by tools/switch/single_moves.py
                line += f' REBLUE_DN({len(sites)}, {val});'
                sites.append(f'{len(sites)}\t{kind}\t{name}\t{i + 1}\t{func}\t{comment}')
            out.append(line)
        write(path, '\n'.join(out))
    write(pch, text[:at] + PCH_BLOCK % len(sites) + text[at:])
    host = os.path.join(root, 'out', 'switch-host')
    os.makedirs(host, exist_ok=True)
    write(os.path.join(host, 'denormal_sites.txt'), '\n'.join(sites) + '\n')
    return len(sites)


def report(root, path):
    table = {}
    for l in open(os.path.join(root, 'out', 'switch-host', 'denormal_sites.txt'), encoding='utf-8'):
        p = l.rstrip('\n').split('\t')
        table[int(p[0])] = p[1:]
    rows, head = [], ''
    for l in open(path, encoding='utf-8'):
        if l.startswith('#'):
            head = l.strip()
            continue
        site, count, first, last = l.split()
        rows.append((int(count), int(site), int(first, 16), int(last, 16)))
    m = re.search(r'sites=(\d+)', head)
    if not m or int(m.group(1)) != len(table):
        sys.exit(f'denormal_census: {path} is from another build than out/switch-host/denormal_sites.txt')
    print(head)
    by_func = collections.Counter()
    for count, site, *_ in rows:
        by_func[table[site][3]] += count
    print(f'{len(rows)} places in {len(by_func)} functions met a denormal')
    for count, site, first, last in sorted(rows, reverse=True):
        kind, name, line, func, asm = table[site]
        f = struct.unpack('<f', struct.pack('<I', first))[0]
        # A small integer has few bits set at the bottom; a value that faded out has a full mantissa.
        hint = ' integer?' if (first & 0x7FFFFFFF) < 0x10000 else ''
        print(f'{count:>10} {kind:11} {func} {name}:{line} "{asm}" first {first:08x} ({f:.3g}) last {last:08x}{hint}')


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if '--report' in sys.argv and len(args) == 2:
        return report(args[0], args[1])
    if len(args) != 1:
        sys.exit(__doc__)
    n = undo(args[0])
    if '--undo' in sys.argv:
        if n:
            print(f'denormal_census: counters taken out of {n} files')
        return
    print(f'denormal_census: {apply(args[0])} places counted')


if __name__ == '__main__':
    main()
