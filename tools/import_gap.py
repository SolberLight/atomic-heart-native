#!/usr/bin/env python3
"""import_gap.py - which Windows imports of a PC game the clean-room runtime already implements.

Usage: python3 -I tools/import_gap.py <game-root> <exe-relpath> [--dlls <relpath> ...] [--json out.json]

Reads the PE import and delay-load tables of the executable and of every PE file below <game-root>
(or only the --dlls given), resolves imports between those modules, and compares the rest with the
host functions registered by runtime/src/*.c and gfx/*.cpp ({ "DLL", "Name", fn } table entries).
Only names and counts are printed: nothing derived from the game's code is written to the repo.
"""
import collections, json, os, re, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)


def parse_pe(path):
    d = open(path, 'rb').read()
    if d[:2] != b'MZ':
        return None
    pe = struct.unpack_from('<I', d, 0x3c)[0]
    if d[pe:pe + 4] != b'PE\0\0':
        return None
    nsec = struct.unpack_from('<H', d, pe + 6)[0]
    optsz = struct.unpack_from('<H', d, pe + 20)[0]
    opt = pe + 24
    magic = struct.unpack_from('<H', d, opt)[0]
    if magic != 0x20b:
        return {'path': path, 'pe32': True}
    ddir = opt + 112
    dirs = [struct.unpack_from('<II', d, ddir + 8 * i) for i in range(16)]
    secs = []
    so = opt + optsz
    for i in range(nsec):
        name = d[so + 40 * i:so + 40 * i + 8].rstrip(b'\0').decode('latin1')
        vsize, va, rsize, rptr = struct.unpack_from('<IIII', d, so + 40 * i + 8)
        chars = struct.unpack_from('<I', d, so + 40 * i + 36)[0]
        secs.append((name, va, vsize, rptr, rsize, chars))

    def off(rva):
        for n, va, vs, rp, rs, ch in secs:
            if va <= rva < va + max(vs, rs):
                return rp + rva - va
        raise ValueError(hex(rva))

    def cstr(o):
        return d[o:d.index(b'\0', o)].decode('latin1')

    def thunks(t):
        out = []
        while True:
            e = struct.unpack_from('<Q', d, t)[0]
            if e == 0:
                return out
            out.append(f"#{e & 0xffff}" if e >> 63 else cstr(off(e & 0x7fffffff) + 2))
            t += 8

    imports = collections.OrderedDict()
    rva, _ = dirs[1]
    if rva:
        o = off(rva)
        while True:
            ilt, ts, fc, name_rva, iat = struct.unpack_from('<IIIII', d, o)
            if name_rva == 0:
                break
            imports.setdefault(cstr(off(name_rva)), []).extend(thunks(off(ilt or iat)))
            o += 20
    delay = collections.OrderedDict()
    rva, _ = dirs[13]
    if rva:
        o = off(rva)
        while True:
            attrs, name_rva, hmod, iat, int_rva = struct.unpack_from('<IIIII', d, o)
            if name_rva == 0:
                break
            delay.setdefault(cstr(off(name_rva)), []).extend(thunks(off(int_rva)))
            o += 32
    exports = set()
    rva, size = dirs[0]
    if rva:
        o = off(rva)
        nnames, faddr, naddr = struct.unpack_from('<I', d, o + 24)[0], 0, struct.unpack_from('<I', d, o + 32)[0]
        for i in range(nnames):
            exports.add(cstr(off(struct.unpack_from('<I', d, off(naddr) + 4 * i)[0])))
    return {
        'path': path, 'size': len(d), 'sections': [(n, rs, ch) for n, va, vs, rp, rs, ch in secs],
        'imports': imports, 'delay': delay, 'exports': exports, 'pdata': dirs[3][1] // 12,
        'raw': d,
    }


def runtime_exports():
    impl = collections.defaultdict(set)
    pat = re.compile(r'\{\s*"([A-Za-z0-9_.\-]+)"\s*,\s*"([A-Za-z0-9_?@$#]+)"\s*,')
    for sub in ('runtime/src', 'gfx', 'android/native'):
        for root, _, files in os.walk(os.path.join(REPO, sub)):
            for f in files:
                if f.endswith(('.c', '.cpp', '.h')):
                    for dll, name in pat.findall(open(os.path.join(root, f), encoding='latin1').read()):
                        impl[dll.lower()].add(name)
    return impl


def main():
    a = sys.argv[1:]
    if len(a) < 2:
        print(__doc__)
        sys.exit(2)
    root, exe = a[0], a[1]
    dlls, out_json = [], None
    i = 2
    while i < len(a):
        if a[i] == '--dlls':
            i += 1
            while i < len(a) and not a[i].startswith('--'):
                dlls.append(a[i]); i += 1
        elif a[i] == '--json':
            out_json = a[i + 1]; i += 2
        else:
            sys.exit(f"unknown arg {a[i]}")
    if not dlls:
        for r, _, files in os.walk(root):
            for f in files:
                if f.lower().endswith('.dll'):
                    dlls.append(os.path.relpath(os.path.join(r, f), root))
    mods = {}
    for rel in [exe] + sorted(dlls):
        p = parse_pe(os.path.join(root, rel))
        if p and not p.get('pe32'):
            mods[os.path.basename(rel).lower()] = (rel, p)
    impl = runtime_exports()
    print(f"runtime implements {sum(len(v) for v in impl.values())} functions in {len(impl)} DLLs\n")

    # which game modules are reachable from the exe through static imports
    exe_name = os.path.basename(exe).lower()
    reach, todo = [], [exe_name]
    while todo:
        m = todo.pop()
        if m in reach or m not in mods:
            continue
        reach.append(m)
        for dll in mods[m][1]['imports']:
            if dll.lower() in mods:
                todo.append(dll.lower())

    report = {}
    tot = collections.Counter()
    for m in reach + [x for x in mods if x not in reach]:
        rel, p = mods[m]
        static = m in reach
        gap = collections.OrderedDict()
        n_all = n_ok = n_mod = 0
        for kind, table in (('import', p['imports']), ('delay', p['delay'])):
            for dll, fns in table.items():
                dl = dll.lower()
                for fn in fns:
                    n_all += 1
                    if dl in mods and (fn in mods[dl][1]['exports'] or fn.startswith('#')):
                        n_mod += 1
                    elif fn in impl.get(dl, ()):
                        n_ok += 1
                    else:
                        gap.setdefault(f"{dll}{' (delay)' if kind == 'delay' else ''}", []).append(fn)
        miss = sum(len(v) for v in gap.values())
        tot['all'] += n_all; tot['ok'] += n_ok; tot['mod'] += n_mod; tot['miss'] += miss
        secs = ', '.join(f"{n}" for n, rs, ch in p['sections'])
        print(f"== {rel}  ({p['size'] / 1e6:.1f} MB, {'static import' if static else 'loaded at runtime or unused'}; "
              f"sections: {secs}; .pdata functions: {p['pdata']})")
        print(f"   imports {n_all}: {n_ok} in runtime, {n_mod} from game modules, {miss} missing")
        for k, v in sorted(gap.items(), key=lambda kv: -len(kv[1])):
            print(f"     {len(v):4d}  {k}: {', '.join(v[:12])}{' ...' if len(v) > 12 else ''}")
        report[rel] = {'static': static, 'imports': n_all, 'runtime': n_ok, 'modules': n_mod, 'missing': gap}
    print(f"\nTOTAL imports {tot['all']}: {tot['ok']} runtime, {tot['mod']} between game modules, {tot['miss']} missing")
    exe_p = mods[exe_name][1]
    raw = exe_p['raw']
    for pat in (rb'\+\+UE4\+Release-4\.[0-9]+[A-Za-z0-9 +._-]{0,20}', rb'4\.2[0-9]\.[0-9]-[0-9]+\+\+\+UE4\+Release-4\.2[0-9]'):
        m = sorted(set(re.findall(pat, raw)))[:3]
        if m:
            print("engine:", [x.decode('latin1') for x in m])
    u16 = sorted(set(re.findall(rb'(?:\+\0){2}U\0E\0004\0\+\0R\0e\0l\0e\0a\0s\0e\0-\x004\0\.\0[0-9]\0[0-9]?\0?', raw)))[:3]
    if u16:
        print("engine (utf16):", [x.decode('utf-16le', 'replace') for x in u16])
    if out_json:
        json.dump(report, open(out_json, 'w'), indent=1)


if __name__ == '__main__':
    main()
