# SPDX-License-Identifier: GPL-3.0-or-later
"""'nanchain' (game config / NXRECOMP_OPT opt mode, off by default): one NaN check for a chain of packed single-precision ops.

On x86 the packed forms of v_f3v / v_f3e (neon.h v_f3s_fast) run the whole register through SSE and test the result for a NaN lane;
a NaN hands the instruction to the exact element-by-element code (v_f3v_ref), because x86 and Arm give different NaNs (sign of a
generated NaN, which operand propagates). The test is most of the cost of these ops (measured Nov 29: the build without it is +1-3%
on the CPU-heavy walk scenes; about 422,000 tests a frame of which about 28 find a NaN).

NaN is contagious in these ops: add, sub, mul, div and the fused forms give a NaN in a lane whenever an input lane is a NaN, and for
non-NaN results x86 and Arm agree bit for bit. So in a chain P1 -> P2 -> ... -> Pk, where each Pi+1 reads Pi's result lane by lane,
a NaN-free result of Pk proves that P1..Pk-1 were NaN-free too, and their unchecked results exact. This pass emits P1..Pk-1 without
the test (v_f3v_nc / v_f3e_nc) and Pk with it (v_f3v_try / v_f3e_try); when Pk finds a NaN, nothing of Pk is written and the whole
chain runs again with the exact code from its start. That replay sees the same inputs because of the conditions below.

A chain is built inside a straight run of statements (no label, branch, call, return, or anything else that takes the context):
  - members are v_f3v / v_f3e statements with dbl == 0 and op in ADD SUB MUL DIV MLA MLS, all with the same lane count;
  - a new member reads the previous member's destination lane by lane (as its first operand, the second for v_f3v, or as the
    accumulator of MLA / MLS when it writes the same register);
  - no member but the last writes a register that the chain read before writing it (so the replay starts from the same values);
  - no other statement between the first and the last member mentions any register the chain reads or writes.
"""
import re

_ELIG_OPS = frozenset(('F_ADD', 'F_SUB', 'F_MUL', 'F_DIV', 'F_MLA', 'F_MLS'))
_ACC_OPS = frozenset(('F_MLA', 'F_MLS'))
_F3V = re.compile(r'^v_f3v\(&c->v\[(\d+)\], &c->v\[(\d+)\], &c->v\[(\d+)\], (F_\w+), 0, (\d)\);$')
_F3E = re.compile(r'^v_f3e\(&c->v\[(\d+)\], &c->v\[(\d+)\], &c->v\[(\d+)\], (\d+), (F_\w+), 0, (\d)\);$')
_VREG = re.compile(r'c->v\[(\d+)\]')
# anything that may read or write guest registers behind the statement's back, or leave the straight run
_BARRIER = re.compile(r'\bgoto\b|\breturn\b|\bswitch\b|\(c[,)]|\bc\)|\bc,|\bjt\b')


class Op:
    """One candidate statement: kind 'v' (v_f3v) or 'e' (v_f3e, operand m by element idx)."""

    def __init__(self, kind, d, n, m, idx, op, lanes):
        self.kind, self.d, self.n, self.m, self.idx, self.op, self.lanes = kind, d, n, m, idx, op, lanes

    def reads(self):
        r = {self.n, self.m}
        if self.op in _ACC_OPS:
            r.add(self.d)
        return r

    def lanewise(self):
        """Registers this op reads lane by lane (a NaN lane there gives a NaN in the same lane of the result)."""
        r = {self.n} if self.kind == 'e' else {self.n, self.m}
        if self.op in _ACC_OPS:
            r.add(self.d)
        return r

    def args(self):
        if self.kind == 'v':
            return '&c->v[%d], &c->v[%d], &c->v[%d], %s, 0, %d' % (self.d, self.n, self.m, self.op, self.lanes)
        return '&c->v[%d], &c->v[%d], &c->v[%d], %d, %s, 0, %d' % (self.d, self.n, self.m, self.idx, self.op, self.lanes)

    def nc(self):
        return 'v_f3%s_nc(%s);' % (self.kind, self.args())

    def ref(self):
        return 'v_f3%s_ref(%s);' % (self.kind, self.args())

    def tried(self):
        return 'v_f3%s_try(%s)' % (self.kind, self.args())


def parse(stmt):
    m = _F3V.match(stmt)
    if m:
        d, n, mm, op, lanes = m.groups()
        if op in _ELIG_OPS:
            return Op('v', int(d), int(n), int(mm), 0, op, int(lanes))
        return None
    m = _F3E.match(stmt)
    if m:
        d, n, mm, idx, op, lanes = m.groups()
        if op in _ELIG_OPS:
            return Op('e', int(d), int(n), int(mm), int(idx), op, int(lanes))
    return None


class Chain:
    def __init__(self, k, op):
        self.members = [(k, op)]
        self.ext = set(op.reads())             # registers read before the chain wrote them
        self.written = {op.d}
        self.sealed = op.d in self.ext         # the last member overwrote an input: only it may be last
        self.lanes = op.lanes

    def touched(self):
        return self.ext | self.written

    def last(self):
        return self.members[-1][1]

    def can_join(self, op):
        # an op that overwrites an input of the chain may still join, as its last member (join seals the chain)
        return not self.sealed and op.lanes == self.lanes and self.last().d in op.lanewise()

    def join(self, k, op):
        for r in op.reads():
            if r not in self.written:
                self.ext.add(r)
        self.members.append((k, op))
        self.written.add(op.d)
        if op.d in self.ext:
            self.sealed = True


def rewrite(stmts, labels):
    """stmts: list of statement strings (one guest instruction each); labels: set of indices that are jump targets.
    Returns (new statements, number of NaN tests removed)."""
    out = list(stmts)
    removed = 0
    open_chains = []

    def close(ch):
        nonlocal removed
        if len(ch.members) < 2:
            return
        for k, op in ch.members[:-1]:
            out[k] = op.nc()
        k, op = ch.members[-1]
        out[k] = 'if (!%s) { %s }' % (op.tried(), ' '.join(o.ref() for _, o in ch.members))
        removed += len(ch.members) - 1

    def close_all():
        for ch in open_chains:
            close(ch)
        open_chains.clear()

    for k, s in enumerate(stmts):
        if k in labels:
            close_all()
        st = s.strip()
        op = parse(st)
        if op is None:
            if _BARRIER.search(st):
                close_all()
                continue
            regs = {int(x) for x in _VREG.findall(st)}
            if regs:
                keep = []
                for ch in open_chains:
                    if regs & ch.touched():
                        close(ch)
                    else:
                        keep.append(ch)
                open_chains[:] = keep
            continue
        mine = (op.reads() | {op.d})
        joined = None
        for ch in open_chains:
            if joined is None and ch.can_join(op):
                # every register the op names must belong to this chain or to no other open chain
                others = [c2 for c2 in open_chains if c2 is not ch and mine & c2.touched()]
                for c2 in others:
                    close(c2)
                    open_chains.remove(c2)
                ch.join(k, op)
                joined = ch
                break
        if joined is None:
            keep = []
            for ch in open_chains:
                if mine & ch.touched():
                    close(ch)
                else:
                    keep.append(ch)
            open_chains[:] = keep
            open_chains.append(Chain(k, op))
    close_all()
    return out, removed


def rewrite_lines(lines, labels):
    """program.lift_function's [(pc, stmt)] with the set of pcs that get a label."""
    idx = {k for k, (pc, _) in enumerate(lines) if pc in labels}
    new, removed = rewrite([s for _, s in lines], idx)
    return [(pc, s) for (pc, _), s in zip(lines, new)], removed
