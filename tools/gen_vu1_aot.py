"""Generate ahead-of-time compiled C++ for dumped VU1 microcode images.

usage: python tools/gen_vu1_aot.py <dump-dir> <out-dir>

Each <hash>.bin in <dump-dir> (written by the runtime with PS2X_VU1_DUMP=1) is
the full 16 KiB VU1 code memory. For every image this writes
<out-dir>/vu1_<hash>.cpp: one function with a labelled block per instruction
pair that reproduces ps2x::vu1fast::run() semantics using the helpers in
runtime/ps2_vu1_aot.h. Pairs the fast engine does not support return
Result::Unsupported so the runtime falls back to the exact interpreter.
"""
import os
import re
import struct
import sys

CODE_SIZE = 0x4000
PC_MASK = 0x3FFF


def lane_bit(c):
    return 1 << (3 - c)


def lanes(mask):
    return [c for c in range(4) if mask & lane_bit(c)]


def s11(v):
    v &= 0x7FF
    return v - 0x800 if v & 0x400 else v


class Pair:
    def __init__(self):
        self.supported = True
        self.ibit = self.ebit = self.dbit = self.tbit = False
        self.ivalue = 0
        # upper
        self.uk = 'NOP'
        self.src = 0
        self.bc = 0
        self.to_acc = False
        self.dest = self.fs = self.ft = self.fd = 0
        self.scale = 0
        self.utarget = 0           # vf written by upper (0 = none)
        self.reads = []            # (reg, lanemask) — upper first
        self.n_upper_reads = 0
        # lower
        self.lk = 'NOP'
        self.lower = 0
        self.ldest = self.lfs = self.lft = self.vis = self.vit = self.vid = 0
        self.fsf = self.ftf = 0
        self.imm = 0
        self.imm24 = 0
        self.vi_reads = set()
        self.vi_write = 0
        self.vi_lat = 0
        self.ialu_delay = False
        self.lvf_write = 0
        self.lvf_lanes = 0
        self.fdiv = False
        self.waitq = False
        self.shadow = False

    def add_read(self, reg, mask):
        if reg and mask and len(self.reads) < 4:
            self.reads.append((reg, mask))


def decode_upper(p, u):
    p.dest = (u >> 21) & 0xF
    p.ft = (u >> 16) & 0x1F
    p.fs = (u >> 11) & 0x1F
    p.fd = (u >> 6) & 0x1F
    op = u & 0x3F
    p.ibit = bool((u >> 31) & 1)
    p.ebit = bool((u >> 30) & 1)
    p.dbit = bool((u >> 28) & 1)
    p.tbit = bool((u >> 27) & 1)

    def arith(kind, src, bc, acc):
        p.uk = kind
        p.src = src
        p.bc = bc
        p.to_acc = acc
        cross = kind in ('OPMSUB', 'OPMULA')
        p.add_read(p.fs, 0xE if cross else p.dest)
        if src == 0:
            p.add_read(p.ft, 0xE if cross else p.dest)
        elif src == 1:
            p.add_read(p.ft, lane_bit(bc))
        if not acc:
            p.utarget = p.fd

    def to_ft(kind, scale):
        p.uk = kind
        p.scale = scale
        p.add_read(p.fs, p.dest)
        p.utarget = p.ft

    if op < 0x3C:
        bc = op & 3
        table = [(0x03, 'ADD'), (0x07, 'SUB'), (0x0B, 'MADD'), (0x0F, 'MSUB'), (0x13, 'MAX'), (0x17, 'MINI'), (0x1B, 'MUL')]
        for hi, k in table:
            if op <= hi:
                return arith(k, 1, bc, False)
        m = {0x1C: ('MUL', 2), 0x1D: ('MAX', 3), 0x1E: ('MUL', 3), 0x1F: ('MINI', 3), 0x20: ('ADD', 2), 0x21: ('MADD', 2),
             0x22: ('ADD', 3), 0x23: ('MADD', 3), 0x24: ('SUB', 2), 0x25: ('MSUB', 2), 0x26: ('SUB', 3), 0x27: ('MSUB', 3),
             0x28: ('ADD', 0), 0x29: ('MADD', 0), 0x2A: ('MUL', 0), 0x2B: ('MAX', 0), 0x2C: ('SUB', 0), 0x2D: ('MSUB', 0),
             0x2E: ('OPMSUB', 0), 0x2F: ('MINI', 0)}
        if op in m:
            return arith(m[op][0], m[op][1], 0, False)
        p.uk = 'BAD'
        return

    sp = (u & 3) | ((u >> 4) & 0x7C)
    bc = sp & 3
    if sp <= 0x03: return arith('ADD', 1, bc, True)
    if sp <= 0x07: return arith('SUB', 1, bc, True)
    if sp <= 0x0B: return arith('MADD', 1, bc, True)
    if sp <= 0x0F: return arith('MSUB', 1, bc, True)
    if sp <= 0x13: return to_ft('ITOF', sp & 3)
    if sp <= 0x17: return to_ft('FTOI', sp & 3)
    if sp <= 0x1B: return arith('MUL', 1, bc, True)
    m = {0x1C: ('MUL', 2), 0x1E: ('MUL', 3), 0x20: ('ADD', 2), 0x21: ('MADD', 2), 0x22: ('ADD', 3), 0x23: ('MADD', 3),
         0x24: ('SUB', 2), 0x25: ('MSUB', 2), 0x26: ('SUB', 3), 0x27: ('MSUB', 3), 0x28: ('ADD', 0), 0x29: ('MADD', 0),
         0x2A: ('MUL', 0), 0x2C: ('SUB', 0), 0x2D: ('MSUB', 0), 0x2E: ('OPMULA', 0)}
    if sp in m:
        return arith(m[sp][0], m[sp][1], 0, True)
    if sp == 0x1D:
        return to_ft('ABS', 0)
    if sp == 0x1F:
        p.uk = 'CLIP'
        p.add_read(p.fs, 0xE)
        p.add_read(p.ft, 0x1)
        return
    if sp in (0x2F, 0x30):
        p.uk = 'NOP'
        return
    p.uk = 'BAD'


def decode_lower(p, l):
    p.lower = l
    p.ldest = (l >> 21) & 0xF
    p.lft = (l >> 16) & 0x1F
    p.lfs = (l >> 11) & 0x1F
    p.vit = (l >> 16) & 0xF
    p.vis = (l >> 11) & 0xF
    p.vid = (l >> 6) & 0xF
    p.fsf = (l >> 21) & 3
    p.ftf = (l >> 23) & 3
    p.imm = s11(l)
    p.imm24 = l & 0xFFFFFF
    if l in (0, 0x8000033C):
        p.lk = 'NOP'
        return

    def rd(r):
        if r:
            p.vi_reads.add(r)

    def wr(r, lat, delay):
        p.vi_write = r
        p.vi_lat = lat
        p.ialu_delay = delay

    def wvf(r, m):
        p.lvf_write = r
        p.lvf_lanes = m

    hi = (l >> 25) & 0x7F
    if hi == 0x00: p.lk = 'LQ'; rd(p.vis); wvf(p.lft, p.ldest); return
    if hi == 0x01: p.lk = 'SQ'; rd(p.vit); p.add_read(p.lfs, p.ldest); return
    if hi == 0x04: p.lk = 'ILW'; rd(p.vis); wr(p.vit, 4, False); return
    if hi == 0x05: p.lk = 'ISW'; rd(p.vis); rd(p.vit); return
    if hi in (0x08, 0x09):
        p.lk = 'IADDIU' if hi == 0x08 else 'ISUBIU'
        v = (l & 0x7FF) | ((l >> 10) & 0x7800)
        p.imm = v - 0x10000 if v & 0x8000 else v
        rd(p.vis); wr(p.vit, 1, True); return
    if hi == 0x10: p.lk = 'FCEQ'; wr(1, 1, False); return
    if hi == 0x12: p.lk = 'FCAND'; wr(1, 1, False); return
    if hi == 0x13: p.lk = 'FCOR'; wr(1, 1, False); return
    if hi in (0x14, 0x16, 0x17):
        p.lk = {0x14: 'FSEQ', 0x16: 'FSAND', 0x17: 'FSOR'}[hi]
        p.imm = (((l >> 21) & 1) << 11) | (l & 0x7FF)
        wr(p.vit, 1, False); return
    if hi in (0x18, 0x1A, 0x1B):
        p.lk = {0x18: 'FMEQ', 0x1A: 'FMAND', 0x1B: 'FMOR'}[hi]
        rd(p.vis); wr(p.vit, 1, False); return
    if hi == 0x1C: p.lk = 'FCGET'; wr(p.vit, 1, False); return
    if hi == 0x20: p.lk = 'B'; return
    if hi == 0x21: p.lk = 'BAL'; wr(p.vit, 1, False); return
    if hi == 0x24: p.lk = 'JR'; rd(p.vis); return
    if hi == 0x25: p.lk = 'JALR'; rd(p.vis); wr(p.vit, 1, False); return
    if hi == 0x28: p.lk = 'IBEQ'; rd(p.vis); rd(p.vit); return
    if hi == 0x29: p.lk = 'IBNE'; rd(p.vis); rd(p.vit); return
    if hi in (0x2C, 0x2D, 0x2E, 0x2F):
        p.lk = {0x2C: 'IBLTZ', 0x2D: 'IBGTZ', 0x2E: 'IBLEZ', 0x2F: 'IBGEZ'}[hi]
        rd(p.vis); return
    if hi != 0x40:
        p.lk = 'BAD'; return

    direct = l & 0x3F
    if direct == 0x30: p.lk = 'IADD'; rd(p.vis); rd(p.vit); wr(p.vid, 1, True); return
    if direct == 0x31: p.lk = 'ISUB'; rd(p.vis); rd(p.vit); wr(p.vid, 1, True); return
    if direct == 0x32:
        p.lk = 'IADDI'
        v = (l >> 6) & 0x1F
        p.imm = v - 32 if v & 0x10 else v
        rd(p.vis); wr(p.vit, 1, True); return
    if direct == 0x34: p.lk = 'IAND'; rd(p.vis); rd(p.vit); wr(p.vid, 1, True); return
    if direct == 0x35: p.lk = 'IOR'; rd(p.vis); rd(p.vit); wr(p.vid, 1, True); return
    if direct < 0x3C:
        p.lk = 'BAD'; return

    sp = (l & 3) | ((l >> 4) & 0x7C)
    if sp == 0x30: p.lk = 'MOVE'; p.add_read(p.lfs, p.ldest); wvf(p.lft, p.ldest); return
    if sp == 0x31: p.lk = 'MR32'; p.add_read(p.lfs, 0xF); wvf(p.lft, p.ldest); return
    if sp in (0x34, 0x36):
        p.lk = 'LQI' if sp == 0x34 else 'LQD'
        rd(p.vis); wr(p.vis, 1, True); wvf(p.lft, p.ldest); return
    if sp in (0x35, 0x37):
        p.lk = 'SQI' if sp == 0x35 else 'SQD'
        rd(p.vit); wr(p.vit, 1, True); p.add_read(p.lfs, p.ldest); return
    if sp == 0x38:
        p.lk = 'DIV'; p.fdiv = True
        p.add_read(p.lfs, lane_bit(p.fsf)); p.add_read(p.lft, lane_bit(p.ftf)); return
    if sp == 0x39:
        p.lk = 'SQRT'; p.fdiv = True; p.add_read(p.lft, lane_bit(p.ftf)); return
    if sp == 0x3A:
        p.lk = 'RSQRT'; p.fdiv = True
        p.add_read(p.lfs, lane_bit(p.fsf)); p.add_read(p.lft, lane_bit(p.ftf)); return
    if sp == 0x3B: p.lk = 'WAITQ'; p.waitq = True; return
    if sp == 0x3C: p.lk = 'MTIR'; p.add_read(p.lfs, lane_bit(p.fsf)); wr(p.vit, 1, True); return
    if sp == 0x3D: p.lk = 'MFIR'; rd(p.vis); wvf(p.lft, p.ldest); return
    if sp == 0x3E: p.lk = 'ILWR'; rd(p.vis); wr(p.vit, 4, False); return
    if sp == 0x3F: p.lk = 'ISWR'; rd(p.vis); rd(p.vit); return
    if sp == 0x68: p.lk = 'XTOP'; wr(p.vit, 1, False); return
    if sp == 0x69: p.lk = 'XITOP'; wr(p.vit, 1, False); return
    if sp == 0x6C: p.lk = 'XGKICK'; rd(p.vis); return
    p.lk = 'BAD'


def decode(code, pc):
    lower, upper = struct.unpack_from('<II', code, pc)
    p = Pair()
    decode_upper(p, upper)
    p.n_upper_reads = len(p.reads)
    if p.ibit:
        p.ivalue = lower
        p.lk = 'NOP'
    else:
        decode_lower(p, lower)
    p.supported = p.uk != 'BAD' and p.lk != 'BAD' and not p.dbit and not p.tbit
    uw = p.utarget
    if uw and not p.ibit and not p.to_acc:
        for reg, _ in p.reads[p.n_upper_reads:]:
            if reg == uw:
                p.shadow = True
    return p


BRANCHES = ('B', 'BAL', 'JR', 'JALR', 'IBEQ', 'IBNE', 'IBLTZ', 'IBGTZ', 'IBLEZ', 'IBGEZ')
KIND = {'ADD': 0, 'SUB': 1, 'MADD': 2, 'MSUB': 3, 'MUL': 4, 'MAX': 5, 'MINI': 6, 'OPMSUB': 7, 'OPMULA': 8}


def static_target(p, pc):
    return (pc + 8 + p.imm * 8) & PC_MASK


def gen_lower(p, pc, out):
    k = p.lk
    vi = 's.vi'
    I = '    '
    def emit(x):
        out.append(I + x)
    if k == 'NOP' or k == 'WAITQ':
        return
    if k == 'LQ':
        if p.lft:
            emit(f'VF{p.lft} = loadV<{p.ldest}>(data, dmask, static_cast<uint32_t>({vi}[{p.vis}] + ({p.imm})), VF{p.lft});')
    elif k == 'SQ':
        emit(f'storeV<{p.ldest}>(data + ((static_cast<uint32_t>({vi}[{p.vit}] + ({p.imm})) * 16u) & dmask), VF{p.lfs});')
    elif k in ('ILW', 'ILWR'):
        addr = f'static_cast<uint32_t>({vi}[{p.vis}] + ({p.imm}))' if k == 'ILW' else f'static_cast<uint32_t>(static_cast<uint16_t>({vi}[{p.vis}]))'
        if p.vit:
            emit(f'{{ uint32_t v; std::memcpy(&v, c.data + (({addr} * 16u) & c.dataMask) + firstLane<{p.ldest}>() * 4u, 4); {vi}[{p.vit}] = static_cast<int16_t>(v & 0xFFFFu); }}')
    elif k in ('ISW', 'ISWR'):
        addr = f'static_cast<uint32_t>({vi}[{p.vis}] + ({p.imm}))' if k == 'ISW' else f'static_cast<uint32_t>(static_cast<uint16_t>({vi}[{p.vis}]))'
        emit(f'{{ const uint32_t v = static_cast<uint16_t>({vi}[{p.vit}] & 0xFFFF); const uint32_t w[4] = {{v, v, v, v}}; storeWords<{p.ldest}>(c.data + (({addr} * 16u) & c.dataMask), w); }}')
    elif k == 'IADDIU':
        if p.vit: emit(f'{vi}[{p.vit}] = static_cast<int16_t>({vi}[{p.vis}] + ({p.imm}));')
    elif k == 'ISUBIU':
        if p.vit: emit(f'{vi}[{p.vit}] = static_cast<int16_t>({vi}[{p.vis}] - ({p.imm}));')
    elif k == 'FCEQ':
        emit(f'{vi}[1] = ((s.clip & 0xFFFFFFu) == 0x{p.imm24:x}u) ? 1 : 0;')
    elif k == 'FCAND':
        emit(f'{vi}[1] = ((s.clip & 0x{p.imm24:x}u) != 0u) ? 1 : 0;')
    elif k == 'FCOR':
        emit(f'{vi}[1] = ((s.clip | 0x{p.imm24:x}u) == 0xFFFFFFu) ? 1 : 0;')
    elif k == 'FSEQ':
        if p.vit: emit(f'{vi}[{p.vit}] = ((s.status & 0xFFFu) == {p.imm}u) ? 1 : 0;')
    elif k == 'FSAND':
        if p.vit: emit(f'{vi}[{p.vit}] = static_cast<int32_t>((s.status & 0xFFFu) & {p.imm}u);')
    elif k == 'FSOR':
        if p.vit: emit(f'{vi}[{p.vit}] = static_cast<int32_t>((s.status & 0xFFFu) | {p.imm}u);')
    elif k == 'FMEQ':
        if p.vit: emit(f'{vi}[{p.vit}] = ((s.mac & 0xFFFFu) == static_cast<uint16_t>({vi}[{p.vis}])) ? 1 : 0;')
    elif k == 'FMAND':
        if p.vit: emit(f'{vi}[{p.vit}] = static_cast<int32_t>(s.mac & static_cast<uint16_t>({vi}[{p.vis}]));')
    elif k == 'FMOR':
        if p.vit: emit(f'{vi}[{p.vit}] = static_cast<int32_t>(s.mac | static_cast<uint16_t>({vi}[{p.vis}]));')
    elif k == 'FCGET':
        if p.vit: emit(f'{vi}[{p.vit}] = static_cast<int32_t>(s.clip & 0x0FFFu);')
    elif k == 'B':
        emit(f'brTaken = true; brTarget = 0x{static_target(p, pc):x}u;')
    elif k == 'BAL':
        if p.vit: emit(f'{vi}[{p.vit}] = {(pc + 16) // 8};')
        emit(f'brTaken = true; brTarget = 0x{static_target(p, pc):x}u;')
    elif k == 'JR':
        emit(f'brTaken = true; brTarget = (static_cast<uint32_t>(static_cast<uint16_t>(branchVi(c, {p.vis}))) * 8u) & 0x{PC_MASK:x}u;')
    elif k == 'JALR':
        emit(f'brTarget = (static_cast<uint32_t>(static_cast<uint16_t>(branchVi(c, {p.vis}))) * 8u) & 0x{PC_MASK:x}u; brTaken = true;')
        if p.vit: emit(f'{vi}[{p.vit}] = {(pc + 16) // 8};')
    elif k in ('IBEQ', 'IBNE', 'IBLTZ', 'IBGTZ', 'IBLEZ', 'IBGEZ'):
        a = f'static_cast<int16_t>(branchVi(c, {p.vis}))'
        b = f'static_cast<int16_t>(branchVi(c, {p.vit}))'
        cond = {'IBEQ': f'{a} == {b}', 'IBNE': f'{a} != {b}', 'IBLTZ': f'{a} < 0', 'IBGTZ': f'{a} > 0',
                'IBLEZ': f'{a} <= 0', 'IBGEZ': f'{a} >= 0'}[k]
        emit(f'brTaken = ({cond}); brTarget = 0x{static_target(p, pc):x}u;')
    elif k == 'IADD':
        if p.vid: emit(f'{vi}[{p.vid}] = static_cast<int16_t>({vi}[{p.vis}] + {vi}[{p.vit}]);')
    elif k == 'ISUB':
        if p.vid: emit(f'{vi}[{p.vid}] = static_cast<int16_t>({vi}[{p.vis}] - {vi}[{p.vit}]);')
    elif k == 'IADDI':
        if p.vit: emit(f'{vi}[{p.vit}] = static_cast<int16_t>({vi}[{p.vis}] + ({p.imm}));')
    elif k == 'IAND':
        if p.vid: emit(f'{vi}[{p.vid}] = {vi}[{p.vis}] & {vi}[{p.vit}];')
    elif k == 'IOR':
        if p.vid: emit(f'{vi}[{p.vid}] = {vi}[{p.vis}] | {vi}[{p.vit}];')
    elif k == 'MOVE':
        if p.lft: emit(f'VF{p.lft} = blendV<{p.ldest}>(VF{p.lft}, VF{p.lfs});')
    elif k == 'MR32':
        if p.lft: emit(f'VF{p.lft} = blendV<{p.ldest}>(VF{p.lft}, _mm_shuffle_ps(VF{p.lfs}, VF{p.lfs}, _MM_SHUFFLE(0, 3, 2, 1)));')
    elif k in ('LQI', 'LQD'):
        if k == 'LQD' and p.vis:
            emit(f'{vi}[{p.vis}] = static_cast<int16_t>({vi}[{p.vis}] - 1);')
        if p.lft:
            emit(f'VF{p.lft} = loadV<{p.ldest}>(data, dmask, static_cast<uint16_t>({vi}[{p.vis}]), VF{p.lft});')
        if k == 'LQI' and p.vis:
            emit(f'{vi}[{p.vis}] = static_cast<int16_t>({vi}[{p.vis}] + 1);')
    elif k in ('SQI', 'SQD'):
        if k == 'SQD' and p.vit:
            emit(f'{vi}[{p.vit}] = static_cast<int16_t>({vi}[{p.vit}] - 1);')
        emit(f'storeV<{p.ldest}>(data + ((static_cast<uint32_t>(static_cast<uint16_t>({vi}[{p.vit}])) * 16u) & dmask), VF{p.lfs});')
        if k == 'SQI' and p.vit:
            emit(f'{vi}[{p.vit}] = static_cast<int16_t>({vi}[{p.vit}] + 1);')
    elif k == 'DIV':
        emit(f'divOp(c, 0, laneV<{p.fsf}>(VF{p.lfs}), laneV<{p.ftf}>(VF{p.lft}));')
    elif k == 'SQRT':
        emit(f'divOp(c, 1, 0.0f, laneV<{p.ftf}>(VF{p.lft}));')
    elif k == 'RSQRT':
        emit(f'divOp(c, 2, laneV<{p.fsf}>(VF{p.lfs}), laneV<{p.ftf}>(VF{p.lft}));')
    elif k == 'MTIR':
        if p.vit: emit(f'{{ const float fv = laneV<{p.fsf}>(VF{p.lfs}); uint32_t b; std::memcpy(&b, &fv, 4); {vi}[{p.vit}] = static_cast<int16_t>(b & 0xFFFFu); }}')
    elif k == 'MFIR':
        if p.lft: emit(f'VF{p.lft} = blendV<{p.ldest}>(VF{p.lft}, _mm_castsi128_ps(_mm_set1_epi32(static_cast<int16_t>({vi}[{p.vis}] & 0xFFFF))));')
    elif k == 'XTOP':
        if p.vit: emit(f'{vi}[{p.vit}] = static_cast<int32_t>(s.top & 0x3FFu);')
    elif k == 'XITOP':
        if p.vit: emit(f'{vi}[{p.vit}] = static_cast<int32_t>(s.itop & 0x3FFu);')
    elif k == 'XGKICK':
        emit(f'submitKick(c, static_cast<uint16_t>({vi}[{p.vis}]));')
    else:
        raise ValueError(k)



FM_READERS = ('FMEQ', 'FMAND', 'FMOR')
FS_READERS = ('FSEQ', 'FSAND', 'FSOR')


def writes_mac(p):
    return p.supported and p.uk in KIND and p.uk not in ('MAX', 'MINI') and p.dest != 0


def successors(pairs, j):
    """Successor pairs of pair j, honouring the branch delay slot and E-bit.
    Returns (list, escapes) where escapes=True means control leaves the image
    (program end or a dynamic jump)."""
    n = len(pairs)
    prev = pairs[j - 1] if j > 0 else pairs[n - 1]
    nxt = (j + 1) % n
    if not pairs[j].supported:
        return [], True
    if prev.supported and prev.ebit:
        return [], True
    if prev.supported and prev.lk in BRANCHES:
        if prev.lk in ('JR', 'JALR'):
            return [nxt], True
        t = static_target(prev, (j - 1) * 8 if j > 0 else (n - 1) * 8) >> 3
        if prev.lk in ('B', 'BAL'):
            return [t], False
        return [t, nxt], False
    return [nxt], False


def mac_liveness(pairs):
    """Per pair: True when its MAC/status flag write can be observed.

    A write from pair i stays visible until a later MAC write has committed,
    which is certain 4 pairs after that writer. Any FM* reader reached before
    that, a program end or a dynamic jump makes the write live. When the image
    reads the status register (FS*), sticky bits accumulate across all writes,
    so every write is kept."""
    n = len(pairs)
    if any(p.supported and p.lk in FS_READERS for p in pairs):
        return [True] * n
    if not any(p.supported and p.lk in FM_READERS for p in pairs):
        return [False] * n
    live = [False] * n
    for i, p in enumerate(pairs):
        if not writes_mac(p):
            continue
        # state: (pair, pairs since the first later MAC writer, or -1 = none yet)
        succ, esc = successors(pairs, i)
        if esc:
            live[i] = True
            continue
        stack = [(s_, -1) for s_ in succ]
        seen = set()
        found = False
        while stack and not found:
            node, since = stack.pop()
            if (node, since) in seen:
                continue
            seen.add((node, since))
            q = pairs[node]
            if q.supported and q.lk in FM_READERS:
                found = True
                break
            if since == -1 and writes_mac(q):
                since = 0
            elif since >= 0:
                since += 1
            if since >= 4:
                continue
            succ, esc = successors(pairs, node)
            if esc:
                found = True
                break
            for s_ in succ:
                stack.append((s_, since))
        live[i] = found
    return live


FLAG_READERS = ('FCEQ', 'FCAND', 'FCOR', 'FCGET', 'FSEQ', 'FSAND', 'FSOR', 'FMEQ', 'FMAND', 'FMOR')


def needs_commit(p):
    """Pairs that observe committed MAC/status/clip/Q state (or replace a pending Q)."""
    return p.lk in FLAG_READERS or (p.src == 2 and p.uk in KIND) or p.fdiv or p.waitq


def is_zero_pair(p):
    return (p.uk == 'NOP' or (p.uk in KIND and p.dest == 0 and not p.reads)) and p.lk == 'NOP' \
        and not p.ibit and not p.ebit


def lanes_clean(clean, reg, mask):
    if reg == 0:
        return True
    return all((reg, ln) in clean for ln in lanes(mask))


# Per block: stall expression -> first pair index at which it can no longer stall.
DUE = {}


def gen_pair_body(p, i, live_flag, out, local_vf, local_vi, offset, clean):
    """One pair inside a block function. local_vf/local_vi map registers written earlier in the
    block to local readiness variables. Registers written before the block were issued at least
    `offset` cycles ago, so with latency <= 4 they can only stall while offset < 4."""
    pc = i * 8
    if is_zero_pair(p):
        out.append('    c.backupValid = false; ++c.cyc;')
        return
    stall = []
    for reg, mask in p.reads:
        for ln in lanes(mask):
            if (reg, ln) in local_vf:
                stall.append(local_vf[(reg, ln)])
            elif offset < 4:
                stall.append(f'c.vfReady[{reg}][{ln}]')
    for r in sorted(p.vi_reads):
        if r in local_vi:
            stall.append(local_vi[r])
        elif offset < 4:
            stall.append(f'c.viReady[{r}]')
    # Every pair advances cyc by at least one, so a value issued `lat` pairs ago, or one already
    # waited for in this block, can no longer stall.
    for e in dict.fromkeys(stall):
        if DUE.get(e, i + 1) <= i:
            continue
        out.append(f'    if ({e} > c.cyc) c.cyc = {e};')
        DUE[e] = i
    if p.fdiv or p.waitq:
        out.append('    if (c.qPending && c.qReady > c.cyc) c.cyc = c.qReady;')
    out.append('//SYNC_IN')
    if needs_commit(p):
        out.append('    commit(c);')

    w = p.vi_write
    if w and p.ialu_delay:
        out.append(f'    const int32_t viOld{i:x} = s.vi[{w}];')
    ut = p.utarget
    has_upper_value = p.uk not in ('NOP', 'CLIP')
    if p.uk in KIND:
        cross = p.uk in ('OPMSUB', 'OPMULA')
        m = 0xE if cross else p.dest
        cl = 0
        if lanes_clean(clean, p.fs, m):
            cl |= 1
        if p.src == 0 and lanes_clean(clean, p.ft, m):
            cl |= 2
        elif p.src == 1 and lanes_clean(clean, p.ft, lane_bit(p.bc)):
            cl |= 2
        if all(('acc', ln) in clean for ln in lanes(m)):
            cl |= 4
        vt = f'VF{p.ft}' if (p.src <= 1 or cross) else '_mm_setzero_ps()'
        acc = 'VACC' if p.uk in ('MADD', 'MSUB', 'OPMSUB') else '_mm_setzero_ps()'
        out.append(f'    {{ const __m128 ur = arithV<{KIND[p.uk]}, {p.src}, {p.bc}, {p.dest}, {"true" if live_flag else "false"}, {cl}>(c, VF{p.fs}, {vt}, {acc});')
    elif p.uk == 'ITOF':
        out.append(f'    {{ const __m128 ur = itofV<{p.scale}>(VF{p.fs});')
    elif p.uk == 'FTOI':
        out.append(f'    {{ const __m128 ur = ftoiV<{p.scale}>(VF{p.fs});')
    elif p.uk == 'ABS':
        out.append(f'    {{ const __m128 ur = absV(VF{p.fs});')
    elif p.uk == 'CLIP':
        out.append(f'    clipV(c, VF{p.fs}, VF{p.ft});')
    shadow = p.shadow and ut and has_upper_value and not p.to_acc
    if has_upper_value:
        if p.to_acc:
            out.append(f'    VACC = blendV<{p.dest}>(VACC, ur);')
        elif ut:
            if shadow:
                out.append(f'    const __m128 shOld = VF{ut};')
            out.append(f'    VF{ut} = blendV<{p.dest}>(VF{ut}, ur);')
            if shadow:
                out.append(f'    const __m128 shNew = VF{ut}; VF{ut} = shOld;')
    if p.ibit:
        out.append(f'    {{ uint32_t ib = 0x{p.ivalue:08x}u; float iv; std::memcpy(&iv, &ib, 4); s.i = nop(iv); }}')
    gen_lower(p, pc, out)
    if shadow:
        out.append(f'    VF{ut} = shNew;')
    if has_upper_value:
        out.append('    }')

    # normalised-value tracking: arith/ITOF/ABS outputs are clean; FTOI and lower writes are not
    upper_clean = p.uk in KIND or p.uk in ('ITOF', 'ABS')
    if has_upper_value:
        tgt = 'acc' if p.to_acc else ut
        if tgt:
            for ln in lanes(p.dest):
                if upper_clean:
                    clean.add((tgt, ln))
                else:
                    clean.discard((tgt, ln))
    if p.lvf_write:
        for ln in lanes(p.lvf_lanes):
            clean.discard((p.lvf_write, ln))
    out.append('//SYNC_OUT')
    if has_upper_value and ut and not p.to_acc:
        for ln in lanes(p.dest):
            v = f'rv{ut}_{ln}'
            out.append(f'    {v} = c.cyc + 4u;')
            local_vf[(ut, ln)] = v
            DUE[v] = i + 4
    if p.lvf_write:
        for ln in lanes(p.lvf_lanes):
            v = f'rv{p.lvf_write}_{ln}'
            out.append(f'    {v} = c.cyc + 4u;')
            local_vf[(p.lvf_write, ln)] = v
            DUE[v] = i + 4
    if w:
        v = f'ri{w}'
        out.append(f'    {v} = c.cyc + {p.vi_lat}u;')
        local_vi[w] = v
        DUE[v] = i + p.vi_lat
    if w and p.ialu_delay:
        out.append(f'    c.backupValid = true; c.backupReg = {w}; c.backupVal = viOld{i:x};')
    else:
        out.append('    c.backupValid = false;')
    out.append('    ++c.cyc;')


SYNC_HELPERS = ('commit(', 'divOp(', 'submitKick(', 'clip<', 'pushFlag(')


def localise(lines):
    """Use block-local cyc/data/dmask; publish cyc to c only around helpers that read it."""
    need = any(any(h in l for h in SYNC_HELPERS) or ('arith<' in l and ', true>' in l) for l in lines)
    out = []
    for l in lines:
        if l == '//SYNC_IN':
            if need:
                out.append('    c.cyc = cyc;')
            continue
        if l == '//SYNC_OUT':
            if need:
                out.append('    cyc = c.cyc;')
            continue
        l = l.replace('c.cyc', 'cyc').replace('c.data +', 'data +').replace('c.dataMask', 'dmask')
        l = l.replace('>(c, static_cast', '>(data, dmask, static_cast') if 'load<' in l else l
        l = l.replace('load<', 'loadD<')
        out.append(l)
    return out


def gen_image(code, name):
    n = CODE_SIZE // 8
    pairs = [decode(code, i * 8) for i in range(n)]
    live_flags = mac_liveness(pairs)

    targets = set()
    for i, p in enumerate(pairs):
        if p.lk in ('B', 'BAL', 'IBEQ', 'IBNE', 'IBLTZ', 'IBGTZ', 'IBLEZ', 'IBGEZ'):
            targets.add(static_target(p, i * 8) >> 3)

    # A pair ends its block when control flow can follow it: it branches, it is a delay slot,
    # it carries the E-bit, or it follows the E-bit pair. Unsupported pairs stand alone.
    def ends(i):
        p = pairs[i]
        q = pairs[i - 1] if i > 0 else pairs[n - 1]
        return (not p.supported or p.lk in BRANCHES or p.ebit or
                (q.supported and (q.lk in BRANCHES or q.ebit)) or i == n - 1)
    leaders = {0} | targets
    for i in range(n):
        if ends(i) and i + 1 < n:
            leaders.add(i + 1)
        if not pairs[i].supported:
            leaders.add(i)
    # A program starts after the padding behind the one before it. Nothing in the code points there: the
    # address comes from the VIF (MSCAL).
    leaders |= {i for i in range(1, n) if not is_zero_pair(pairs[i]) and is_zero_pair(pairs[i - 1])}
    starts = sorted(leaders)
    blocks = []
    for k, st in enumerate(starts):
        en = (starts[k + 1] if k + 1 < len(starts) else n) - 1
        blocks.append((st, en))

    funcs = []
    out = []
    out.append(f'static ps2x::vu1fast::Result {name}(Ctx &c, uint32_t pc)')
    out.append('{')
    out.append('    VU1State &s = *c.st;')
    out.append('    Br b;')
    out.append('    bool brPend = false, ePend = false;')
    out.append('    goto dispatch;')

    for st, en in blocks:
        p0 = pairs[st]
        out.append(f'P_{st:x}:')
        if not p0.supported:
            out.append(f'    s.pc = 0x{st * 8:x}u; s.branchPending = false; return ps2x::vu1fast::Result::Unsupported;')
            continue
        if st in targets:
            out.append(f'    if (c.cyc >= c.budget && !brPend && !ePend) {{ s.pc = 0x{st * 8:x}u; s.branchPending = false; return ps2x::vu1fast::Result::Budget; }}')
        if all(is_zero_pair(pairs[j]) for j in range(st, en + 1)):
            out.append(f'    c.backupValid = false; c.cyc += {en - st + 1}u;')
        else:
            body = [f'static void blk_{st:x}(Ctx &c, Br &b)', '{', '    VU1State &s = *c.st;',
                    '    bool &brTaken = b.taken; uint32_t &brTarget = b.target; (void)brTaken; (void)brTarget; (void)s;']
            decl_at = len(body)
            local_vf, local_vi = {}, {}
            DUE.clear()
            clean = set()
            for j in range(st, en + 1):
                pl = []
                gen_pair_body(pairs[j], j, live_flags[j], pl, local_vf, local_vi, j - st, clean)
                body.extend(localise(pl))
            for (r, ln), v in sorted(local_vf.items()):
                body.append(f'    c.vfReady[{r}][{ln}] = {v};')
            for r, v in sorted(local_vi.items()):
                body.append(f'    c.viReady[{r}] = {v};')
            # VF registers and ACC live in __m128 locals for the whole block (MSVC has no type-based alias
            # analysis, so through memory every store forced them to be reloaded); assigned ones are
            # written back at the end.
            text = '\n'.join(body)
            used = sorted({int(m) for m in re.findall(r'\bVF(\d+)\b', text)})
            written = sorted({int(m) for m in re.findall(r'\bVF(\d+) = ', text)})
            for r in written:
                body.append(f'    _mm_storeu_ps(s.vf[{r}], VF{r});')
            if re.search(r'\bVACC = ', text):
                body.append('    _mm_storeu_ps(s.acc, VACC);')
            body.append('    c.cyc = cyc;')
            decls = ['    uint64_t cyc = c.cyc; uint8_t *const data = c.data; const uint32_t dmask = c.dataMask; (void)data; (void)dmask;']
            decls += [f'    __m128 VF{r} = _mm_loadu_ps(s.vf[{r}]);' for r in used]
            if 'VACC' in text:
                decls.append('    __m128 VACC = _mm_loadu_ps(s.acc);')
            decls += [f'    uint64_t {v};' for v in sorted(set(local_vf.values()) | set(local_vi.values()))]
            body[decl_at:decl_at] = decls
            body.append('}')
            funcs.append('\n'.join(body))
            out.append(f'    blk_{st:x}(c, b);')

        # control flow after the block's last pair (inner pairs have none by construction)
        i = en
        p = pairs[i]
        nxt = ((i + 1) * 8) & (CODE_SIZE - 1)
        prev = pairs[i - 1] if i > 0 else pairs[n - 1]
        prev_branch = prev.supported and prev.lk in BRANCHES
        out.append('    if (ePend) {')
        out.append(f'        uint32_t npc = 0x{nxt:x}u;')
        out.append('        if (brPend && b.taken) npc = b.target;')
        out.append('        s.pc = npc; s.branchPending = false; return ps2x::vu1fast::Result::Ended;')
        out.append('    }')
        if p.ebit:
            out.append('    ePend = true;')
        if prev_branch:
            out.append('    if (brPend) {')
            out.append('        brPend = false;')
            if prev.lk in ('JR', 'JALR'):
                out.append('        if (b.taken) { pc = b.target; goto dispatch; }')
            else:
                t = static_target(prev, (i - 1) * 8 if i > 0 else (n - 1) * 8)
                out.append(f'        if (b.taken) goto P_{t >> 3:x};')
            out.append('    }')
        if p.lk in BRANCHES:
            out.append('    brPend = true;')
        if en == n - 1:
            out.append('    goto P_0;')

    out.append('dispatch:')
    out.append('    switch ((pc & 0x3FFFu) >> 3)')
    out.append('    {')
    for st, _ in blocks:
        out.append(f'    case 0x{st:x}: goto P_{st:x};')
    out.append('    default: break;')
    out.append('    }')
    out.append('    s.pc = pc; return ps2x::vu1fast::Result::Unsupported;')
    out.append('}')
    pre = ['struct Br', '{', '    bool taken = false;', '    uint32_t target = 0;', '};', '']
    print(f'{name}: {len(blocks)} blocks, {len(funcs)} block functions')
    return '\n'.join(pre) + '\n' + '\n\n'.join(funcs) + '\n\n' + '\n'.join(x for x in out if x != '')


def write_image(code, name, register, path):
    body = gen_image(code, name)
    src = [
        '// Generated by tools/gen_vu1_aot.py - do not edit.',
        '#include "runtime/ps2_vu1_aot.h"',
        '',
        'namespace',
        '{',
        'using namespace ps2x::vu1aot;',
        '#if defined(_MSC_VER)',
        '#pragma warning(disable : 4102) // unreferenced labels',
        '#endif',
        body,
        '}',
        '',
        register,
        '',
    ]
    open(path, 'w', newline='\n').write('\n'.join(src))
    unsupported = sum(1 for i in range(CODE_SIZE // 8) if not decode(code, i * 8).supported)
    print(f'{path}: {unsupported} unsupported pairs')


def fnv1a(data):
    h = 1469598103934665603
    for b in data:
        h = ((h ^ b) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h


def overlays(elf_path, base_path, address, out_dir):
    """Every program the game loads at `address` (in pairs), found as VIF1 MPG uploads in its executable,
    each compiled together with the base code in front of it."""
    elf, base = open(elf_path, 'rb').read(), open(base_path, 'rb').read()
    offset, seen, at = address * 8, set(), 0
    while (at := elf.find(address.to_bytes(2, 'little'), at)) >= 0:
        here, at = at, at + 1
        if here % 4 or here + 4 > len(elf) or elf[here + 3] & 0x7F != 0x4A:
            continue
        overlay = elf[here + 4:here + 4 + (elf[here + 2] or 256) * 8]
        code = base[:offset] + overlay
        if len(code) > CODE_SIZE: # not an upload: other data that looks like one
            continue
        code += bytes(CODE_SIZE - len(code))
        if overlay in seen or not all(decode(code, offset + i).supported for i in range(0, len(overlay), 8)):
            continue
        seen.add(overlay)
        h = fnv1a(code[:offset + len(overlay)])
        name = f'vu1aot_overlay_{h:016x}'
        write_image(code, name, f'PS2X_VU1_AOT_REGISTER_OVERLAY(0x{offset:x}u, 0x{len(overlay):x}u, 0x{h:016x}ull, {name});',
                    os.path.join(out_dir, f'vu1_overlay_{h:016x}.cpp'))
    print(f'{len(seen)} overlays')


def main():
    """gen_vu1_aot.py <dump-dir> <out-dir>
    gen_vu1_aot.py --overlays <game-elf> <base-image.bin> <address-in-pairs> <out-dir>"""
    if sys.argv[1] == '--overlays':
        return overlays(sys.argv[2], sys.argv[3], int(sys.argv[4], 0), sys.argv[5])
    dump_dir, out_dir = sys.argv[1], sys.argv[2]
    os.makedirs(out_dir, exist_ok=True)
    for fn in sorted(os.listdir(dump_dir)):
        if not fn.endswith('.bin'):
            continue
        h = fn[:-4]
        code = open(os.path.join(dump_dir, fn), 'rb').read()
        if len(code) != CODE_SIZE:
            print('skip', fn, len(code))
            continue
        name = f'vu1aot_{h}'
        write_image(code, name, f'PS2X_VU1_AOT_REGISTER(0x{h}ull, {name});', os.path.join(out_dir, f'vu1_{h}.cpp'))


if __name__ == '__main__':
    main()
