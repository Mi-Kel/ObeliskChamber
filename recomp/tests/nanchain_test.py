# SPDX-License-Identifier: GPL-3.0-or-later
"""nxrecomp/nanchain.py ('nanchain' opt mode) end to end: random runs of lifted vector statements, rewritten by the pass, against the
same statements unchanged, on random registers full of NaNs (quiet and signalling, both signs, different payloads), infinities, zeros
and ordinary values. Every V register must come out bit for bit the same.

Run: python recomp/tests/nanchain_test.py [clang++ or "zig c++"]   (builds with the lifted code's flags, prints '... 0 failures')
Without -mfma (and NX_FAST_FMA) the fused forms take the exact path in both versions; the test then covers less of the packed path."""
import os
import random
import shlex
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..'))
from nxrecomp import nanchain  # noqa: E402

OPS = ['F_ADD', 'F_SUB', 'F_MUL', 'F_DIV', 'F_MLA', 'F_MLS']
OTHER = ['F_MAX', 'F_MINNM', 'F_CMGE']          # not chain members: they end or bypass chains
REGS = 6                                         # few registers, so statements share them often


def stmt(rng, lanes):
    r = rng.random()
    d, n, m = rng.randrange(REGS), rng.randrange(REGS), rng.randrange(REGS)
    if r < 0.08:
        return 'c->v[%d] = c->v[%d];' % (d, n)                                  # a non-member that touches registers
    if r < 0.12:
        return 'c->x[%d] = c->x[%d] + 1ULL;' % (rng.randrange(4), rng.randrange(4))   # touches none
    if r < 0.16:
        return 'v_f3v(&c->v[%d], &c->v[%d], &c->v[%d], %s, 0, %d);' % (d, n, m, rng.choice(OTHER), lanes)
    if r < 0.18:
        return 'v_f3v(&c->v[%d], &c->v[%d], &c->v[%d], %s, 0, %d);' % (d, n, m, rng.choice(OPS), rng.choice((1, 2, 4)))
    op = rng.choice(OPS)
    if rng.random() < 0.3:
        return 'v_f3e(&c->v[%d], &c->v[%d], &c->v[%d], %d, %s, 0, %d);' % (d, n, m, rng.randrange(lanes), op, lanes)
    return 'v_f3v(&c->v[%d], &c->v[%d], &c->v[%d], %s, 0, %d);' % (d, n, m, op, lanes)


def make_cases(rng, count):
    cases, removed = [], 0
    for _ in range(count):
        lanes = rng.choice((1, 2, 4))
        stmts = [stmt(rng, lanes) for _ in range(rng.randrange(2, 12))]
        labels = {k for k in range(1, len(stmts)) if rng.random() < 0.05}
        new, r = nanchain.rewrite(stmts, labels)
        removed += r
        cases.append((stmts, new))
    return cases, removed


def cpp(cases):
    out = ['#include <nxrecomp/cxx.h>', '#include <cstdio>', '#include <cstring>', '#include <random>']
    for i, (a, b) in enumerate(cases):
        out.append('__attribute__((noinline)) void a_%d(Ctx *__restrict c) { %s }' % (i, ' '.join(a)))
        out.append('__attribute__((noinline)) void b_%d(Ctx *__restrict c) { %s }' % (i, ' '.join(b)))
    out.append('typedef void (*Fn)(Ctx *__restrict);')
    out.append('static Fn fa[] = {%s};' % ', '.join('a_%d' % i for i in range(len(cases))))
    out.append('static Fn fb[] = {%s};' % ', '.join('b_%d' % i for i in range(len(cases))))
    out.append(r'''
static const uint32_t specials[] = {0x7fc00000u, 0xffc00000u, 0x7fc00001u, 0xffc12345u, 0x7f800001u, 0xff800123u, 0x7fa00000u,
                                    0x7f800000u, 0xff800000u, 0x00000000u, 0x80000000u, 0x3f800000u, 0xbf800000u, 0x00000001u,
                                    0x7f7fffffu, 0x00800000u, 0x40000000u};
int main() {
    std::mt19937_64 rng(12345);
    long fails = 0, runs = 0;
    const int n = (int)(sizeof(fa) / sizeof(fa[0]));
    for (int rep = 0; rep < 400; rep++) {
        for (int i = 0; i < n; i++) {
            Ctx ca{}, cb{};
            int nanish = (int)(rng() % 4);                 // 0: no specials ... 3: many
            for (int r = 0; r < 32; r++)
                for (int l = 0; l < 4; l++) {
                    uint32_t w;
                    if (nanish && rng() % (5 - nanish) == 0) w = specials[rng() % (sizeof(specials) / 4)];
                    else { float f = (float)((double)(int64_t)(rng() % 2001 - 1000) / 8.0); memcpy(&w, &f, 4); }
                    ca.v[r].w[l] = w;
                }
            for (int r = 0; r < 31; r++) ca.x[r] = rng();
            cb = ca;
            fa[i](&ca); fb[i](&cb);
            runs++;
            if (memcmp(ca.v, cb.v, sizeof(ca.v)) || memcmp(ca.x, cb.x, sizeof(ca.x))) { if (fails++ < 10) printf("FAIL case %d rep %d\n", i, rep); }
        }
    }
    printf("nanchain_test: %ld runs, %ld failures\n", runs, fails);
    return fails != 0;
}''')
    return '\n'.join(out)


def main():
    cxx = shlex.split(sys.argv[1]) if len(sys.argv) > 1 else ['clang++']
    rng = random.Random(7)
    cases, removed = make_cases(rng, 400)
    assert removed > 100, removed               # the pass must find chains in these runs, or the test proves nothing
    inc = os.path.join(HERE, '..', 'include')
    with tempfile.TemporaryDirectory() as tmp:
        src, exe = os.path.join(tmp, 't.cpp'), os.path.join(tmp, 't.exe')
        with open(src, 'w') as f:
            f.write(cpp(cases))
        subprocess.check_call(cxx + ['-std=c++20', '-O1', '-mcx16', '-mfma', '-fno-strict-aliasing', '-ffp-contract=off',
                                     '-fno-math-errno', '-I', inc, src, '-o', exe])
        print('nanchain_test: %d cases, %d NaN tests removed by the pass' % (len(cases), removed))
        sys.exit(subprocess.call([exe]))


if __name__ == '__main__':
    main()
