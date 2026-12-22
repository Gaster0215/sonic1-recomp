#!/usr/bin/env python3
"""
Static recompiler: Motorola 68000 (Sega Mega Drive) ROM -> C.

Reads the user's own ROM at build time and emits C source.  No ROM data is
bundled with this tool.  Code is discovered by recursive descent from the
vector table plus jump-table / pointer-table heuristics plus an optional
seeds file (addresses discovered by running the game).

Generated structure
  * one C function per 2 KiB region of the address space ("chunk")
  * every decoded instruction is a `case` label inside its chunk's switch
  * local branches are gotos, everything else returns the next PC to the
    dispatcher in the runtime (which also services VDP/interrupt events)
"""
import sys, struct, argparse, collections

CHUNK_SHIFT = 11

class Bad(Exception):
    pass

def s8(v):  return v - 0x100 if v & 0x80 else v
def s16(v): return v - 0x10000 if v & 0x8000 else v
def hx(v):  return "0x%06X" % (v & 0xFFFFFF)

CONDS = ['1', '0', '(!fC&&!fZ)', '(fC||fZ)', '!fC', 'fC', '!fZ', 'fZ',
         '!fV', 'fV', '!fN', 'fN', '(fN==fV)', '(fN!=fV)',
         '(!fZ&&fN==fV)', '(fZ||fN!=fV)']
CCN = ['t', 'f', 'hi', 'ls', 'cc', 'cs', 'ne', 'eq', 'vc', 'vs', 'pl', 'mi', 'ge', 'lt', 'gt', 'le']
SFX = {1: 'b', 2: 'w', 4: 'l'}


class EA:
    """decoded effective address"""
    def __init__(self, kind, reg=0, disp=0, idx=None, val=0, txt=''):
        self.kind, self.reg, self.disp, self.idx, self.val, self.txt = kind, reg, disp, idx, val, txt

    @property
    def is_mem(self):
        return self.kind not in ('dn', 'an', 'imm')


class Insn:
    def __init__(self, addr):
        self.addr = addr
        self.len = 0
        self.txt = ''
        self.code = []          # C statements
        self.targets = []       # static control-flow targets
        self.falls = True       # can fall through to next
        self.table = None       # (base) jump table hint
        self.mnem = ''
        self.writes_mem = False
        self.cyc = 8


class Decoder:
    def __init__(self, rom, chunk_of):
        self.rom = rom
        self.chunk_of = chunk_of

    def w(self, a):
        if a + 2 > len(self.rom):
            raise Bad("oob")
        return (self.rom[a] << 8) | self.rom[a + 1]

    # ---- effective address parsing ------------------------------------
    def fetch16(self):
        v = self.w(self.pc)
        self.pc += 2
        return v

    def fetch32(self):
        hi = self.fetch16()
        return (hi << 16) | self.fetch16()

    def parse_ea(self, mode, reg, sz):
        if mode == 0: return EA('dn', reg, txt='d%d' % reg)
        if mode == 1: return EA('an', reg, txt='a%d' % reg)
        if mode == 2: return EA('ind', reg, txt='(a%d)' % reg)
        if mode == 3: return EA('postinc', reg, txt='(a%d)+' % reg)
        if mode == 4: return EA('predec', reg, txt='-(a%d)' % reg)
        if mode == 5:
            d = s16(self.fetch16())
            return EA('disp', reg, disp=d, txt='%d(a%d)' % (d, reg))
        if mode == 6:
            ext = self.fetch16()
            if ext & 0x100:
                raise Bad("68020 ext")
            x = ((ext >> 15) & 1, (ext >> 12) & 7, (ext >> 11) & 1)
            d = s8(ext & 0xFF)
            return EA('idx', reg, disp=d, idx=x, txt='%d(a%d,%s%d.%s)' % (d, reg, 'a' if x[0] else 'd', x[1], 'l' if x[2] else 'w'))
        if mode == 7:
            if reg == 0:
                v = s16(self.fetch16()) & 0xFFFFFFFF
                return EA('abs', val=v, txt='(%s).w' % hx(v))
            if reg == 1:
                v = self.fetch32()
                return EA('abs', val=v, txt='(%s).l' % hx(v))
            if reg == 2:
                base = self.pc
                d = s16(self.fetch16())
                return EA('abs', val=(base + d) & 0xFFFFFFFF, txt='%d(pc)' % d)
            if reg == 3:
                base = self.pc
                ext = self.fetch16()
                if ext & 0x100:
                    raise Bad("68020 ext")
                x = ((ext >> 15) & 1, (ext >> 12) & 7, (ext >> 11) & 1)
                d = s8(ext & 0xFF)
                e = EA('pcidx', val=(base + d) & 0xFFFFFFFF, idx=x,
                       txt='%d(pc,%s%d.%s)' % (d, 'a' if x[0] else 'd', x[1], 'l' if x[2] else 'w'))
                return e
            if reg == 4:
                if sz == 4:
                    v = self.fetch32()
                else:
                    v = self.fetch16()
                    if sz == 1: v &= 0xFF
                return EA('imm', val=v, txt='#%d' % v)
        raise Bad("bad ea")

    # ---- C generation helpers -------------------------------------------
    @staticmethod
    def idx_expr(x):
        reg = ('A[%d]' if x[0] else 'D[%d]') % x[1]
        return '(uint32_t)%s' % (reg if x[2] else '(int32_t)(int16_t)%s' % reg)

    def addr_stmts(self, e, sz, var):
        """statements that compute the address of memory EA e into var"""
        k = e.kind
        n = e.reg
        if k == 'ind':     return ['%s = A[%d];' % (var, n)]
        if k == 'postinc':
            inc = 2 if (sz == 1 and n == 7) else sz
            return ['%s = A[%d]; A[%d] += %d;' % (var, n, n, inc)]
        if k == 'predec':
            dec = 2 if (sz == 1 and n == 7) else sz
            return ['A[%d] -= %d; %s = A[%d];' % (n, dec, var, n)]
        if k == 'disp':    return ['%s = A[%d] + (uint32_t)(int32_t)%d;' % (var, n, e.disp)]
        if k == 'idx':     return ['%s = A[%d] + (uint32_t)(int32_t)%d + %s;' % (var, n, e.disp, self.idx_expr(e.idx))]
        if k == 'abs':     return ['%s = %s;' % (var, hx(e.val) if e.val < 0x1000000 else '0x%08X' % e.val)]
        if k == 'pcidx':   return ['%s = %s + %s;' % (var, hx(e.val), self.idx_expr(e.idx))]
        raise Bad('addr of ' + k)

    def lea_expr(self, e):
        k = e.kind
        n = e.reg
        if k == 'ind':    return 'A[%d]' % n
        if k == 'disp':   return '(A[%d] + (uint32_t)(int32_t)%d)' % (n, e.disp)
        if k == 'idx':    return '(A[%d] + (uint32_t)(int32_t)%d + %s)' % (n, e.disp, self.idx_expr(e.idx))
        if k == 'abs':    return '0x%08X' % e.val
        if k == 'pcidx':  return '(%s + %s)' % (hx(e.val), self.idx_expr(e.idx))
        raise Bad('lea of ' + k)

    @staticmethod
    def mask(sz):
        return {1: '0xFFu', 2: '0xFFFFu', 4: '0xFFFFFFFFu'}[sz]

    def read_expr(self, e, sz, var):
        """expression reading operand (memory address already in var)"""
        if e.kind == 'dn':
            return 'D[%d]' % e.reg if sz == 4 else '(D[%d] & %s)' % (e.reg, self.mask(sz))
        if e.kind == 'an':
            return 'A[%d]' % e.reg if sz == 4 else '(A[%d] & %s)' % (e.reg, self.mask(sz))
        if e.kind == 'imm':
            return '0x%Xu' % e.val
        return 'rd%d(%s)' % (sz * 8, var)

    def write_stmt(self, e, sz, val, var):
        if e.kind == 'dn':
            n = e.reg
            if sz == 4: return 'D[%d] = %s;' % (n, val)
            m = self.mask(sz)
            return 'D[%d] = (D[%d] & ~%s) | ((%s) & %s);' % (n, n, m, val, m)
        if e.kind == 'an':
            return 'A[%d] = %s;' % (e.reg, val)
        return 'wr%d(%s, %s);' % (sz * 8, var, val)

    def src_prep(self, e, sz, var, code):
        if e.is_mem:
            code += self.addr_stmts(e, sz, var)
        return self.read_expr(e, sz, var)

    # ---- the decoder ------------------------------------------------------
    def decode(self, addr):
        self.pc = addr
        ins = Insn(addr)
        op = self.fetch16()
        self.ins = ins
        try:
            self._decode(op, ins)
        except Bad as ex:
            raise
        ins.len = self.pc - addr
        ins.next = self.pc
        return ins

    def branch(self, ins, target, cond=None, cyc_taken=10, push_ret=False):
        """append code that goes to a static target"""
        ins.targets.append(target)
        goto = 'GOTO(%s);' % hx(target)
        ins.code_goto = target

    def _decode(self, op, ins):
        g = op >> 12
        C = ins.code
        if g == 0:   return self.g0(op, ins)
        if g in (1, 2, 3): return self.gmove(op, ins)
        if g == 4:   return self.g4(op, ins)
        if g == 5:   return self.g5(op, ins)
        if g == 6:   return self.g6(op, ins)
        if g == 7:
            n = (op >> 9) & 7
            v = op & 0xFF
            C.append('D[%d] = 0x%08Xu; fN = %d; fZ = %d; fV = fC = 0;' % (n, s8(v) & 0xFFFFFFFF, 1 if v & 0x80 else 0, 1 if v == 0 else 0))
            ins.txt = 'moveq #%d,d%d' % (s8(v), n)
            ins.cyc = 4
            return
        if g == 8:   return self.g8(op, ins)
        if g == 9:   return self.gaddsub(op, ins, False)
        if g == 0xB: return self.gb(op, ins)
        if g == 0xC: return self.gc(op, ins)
        if g == 0xD: return self.gaddsub(op, ins, True)
        if g == 0xE: return self.ge(op, ins)
        raise Bad("line A/F")

    # ---- group 0: immediate / bit ops --------------------------------------
    def g0(self, op, ins):
        C = ins.code
        mode, reg = (op >> 3) & 7, op & 7
        if op & 0x100:
            if mode == 1:
                raise Bad("movep")
            t = (op >> 6) & 3
            n = (op >> 9) & 7
            e = self.parse_ea(mode, reg, 1)
            return self.bitop(ins, t, e, 'D[%d]' % n, 'btst bchg bclr bset'.split()[t] + ' d%d,%s' % (n, e.txt))
        sub = (op >> 9) & 7
        sz = (op >> 6) & 3
        if sub == 4:
            t = sz
            bit = self.fetch16() & 0xFF
            e = self.parse_ea(mode, reg, 1)
            return self.bitop(ins, t, e, '%d' % bit, 'btst bchg bclr bset'.split()[t] + ' #%d,%s' % (bit, e.txt))
        if sz == 3:
            raise Bad("g0")
        sz = 1 << sz
        if mode == 7 and reg == 4:
            imm = self.fetch16() if sz != 4 else self.fetch32()
            if sub in (0, 1, 5) and sz in (1, 2):
                nm = {0: 'ori', 1: 'andi', 5: 'eori'}[sub]
                if sz == 1:
                    sym = {0: '|', 1: '&', 5: '^'}[sub]
                    imm &= 0xFF
                    C.append('{ uint32_t c = get_ccr() %s 0x%02X; set_ccr(c); }' % (sym, imm))
                    ins.txt = nm + ' #%d,ccr' % imm
                else:
                    sym = {0: '|', 1: '&', 5: '^'}[sub]
                    C.append('{ uint32_t c = get_sr() %s 0x%04X; set_sr(c); FORCE_SERVICE; }' % (sym, imm))
                    ins.txt = nm + ' #%d,sr' % imm
                    ins.sr_change = True
                return
            raise Bad("imm to ccr")
        imm = self.fetch16() if sz != 4 else self.fetch32()
        if sz == 1: imm &= 0xFF
        e = self.parse_ea(mode, reg, sz)
        nm = {0: 'ori', 1: 'andi', 2: 'subi', 3: 'addi', 5: 'eori', 6: 'cmpi'}.get(sub)
        if nm is None or e.kind in ('an', 'imm'):
            raise Bad("g0 imm")
        ins.txt = '%s.%s #%d,%s' % (nm, SFX[sz], imm, e.txt)
        ins.cyc = 8 if e.kind == 'dn' else 12 + (4 if sz == 4 else 0)
        ins.mnem = nm
        if e.is_mem:
            C += self.addr_stmts(e, sz, 'ea')
        s = '0x%Xu' % imm
        d = self.read_expr(e, sz, 'ea')
        body = {0: 'r = %s | d; f_logic(r, %d);' % ('%s' % s, sz),
                1: 'r = %s & d; f_logic(r, %d);' % (s, sz),
                5: 'r = %s ^ d; f_logic(r, %d);' % (s, sz),
                2: 'r = f_sub(%s, d, %d);' % (s, sz),
                3: 'r = f_add(%s, d, %d);' % (s, sz),
                6: 'f_cmp(%s, d, %d);' % (s, sz)}[sub]
        C.append('{ uint32_t d = %s, r; %s' % (d, body))
        if sub != 6:
            C.append(self.write_stmt(e, sz, 'r', 'ea'))
            if e.is_mem: ins.writes_mem = True
        C.append('}')

    def bitop(self, ins, t, e, bitexpr, txt):
        C = ins.code
        ins.txt = txt
        ins.mnem = 'btst' if t == 0 else 'bit'
        if e.kind == 'dn':
            mask = '(1u << (%s & 31))' % bitexpr
            C.append('{ uint32_t m = %s; uint32_t v = D[%d]; fZ = !(v & m);' % (mask, e.reg))
            if t == 1: C.append('D[%d] = v ^ m;' % e.reg)
            if t == 2: C.append('D[%d] = v & ~m;' % e.reg)
            if t == 3: C.append('D[%d] = v | m;' % e.reg)
            C.append('}')
            ins.cyc = 6 if t == 0 else 8
        else:
            if e.kind in ('an', 'imm'):
                raise Bad("bitop ea")
            C += self.addr_stmts(e, 1, 'ea')
            C.append('{ uint32_t m = (1u << (%s & 7)); uint32_t v = rd8(ea); fZ = !(v & m);' % bitexpr)
            if t == 1: C.append('wr8(ea, v ^ m);')
            if t == 2: C.append('wr8(ea, v & ~m);')
            if t == 3: C.append('wr8(ea, v | m);')
            C.append('}')
            if t: ins.writes_mem = True
            ins.cyc = 8 if t == 0 else 12

    # ---- MOVE --------------------------------------------------------------
    def gmove(self, op, ins):
        C = ins.code
        g = op >> 12
        sz = {1: 1, 3: 2, 2: 4}[g]
        sm, sr = (op >> 3) & 7, op & 7
        dm, dr = (op >> 6) & 7, (op >> 9) & 7
        src = self.parse_ea(sm, sr, sz)
        dst = self.parse_ea(dm, dr, sz)
        ins.mnem = 'move'
        ins.cyc = 4 + (4 if src.is_mem else 0) + (4 if dst.is_mem else 0) + (4 if sz == 4 else 0)
        if dst.kind == 'an':
            if sz == 1: raise Bad("movea.b")
            ins.txt = 'movea.%s %s,%s' % (SFX[sz], src.txt, dst.txt)
            val = self.src_prep(src, sz, 'ea', C)
            if sz == 2: val = '(uint32_t)(int32_t)(int16_t)%s' % val
            C.append('A[%d] = %s;' % (dst.reg, val))
            return
        if dst.kind == 'imm':
            raise Bad("move to imm")
        ins.txt = 'move.%s %s,%s' % (SFX[sz], src.txt, dst.txt)
        val = self.src_prep(src, sz, 'ea', C)
        if src.is_mem or dst.is_mem:
            C.append('{ uint32_t s = %s;' % val)
            if dst.is_mem:
                C += self.addr_stmts(dst, sz, 'ea2')
                ins.writes_mem = True
            C.append(self.write_stmt(dst, sz, 's', 'ea2'))
            C.append('f_move(s, %d); }' % sz)
        else:
            C.append('{ uint32_t s = %s;' % val)
            C.append(self.write_stmt(dst, sz, 's', 'ea2'))
            C.append('f_move(s, %d); }' % sz)

    # ---- group 4 ---------------------------------------------------------------
    def g4(self, op, ins):
        C = ins.code
        mode, reg = (op >> 3) & 7, op & 7
        if op == 0x4E71:
            ins.txt = 'nop'; ins.cyc = 4; return
        if op == 0x4E75:
            ins.txt = 'rts'; ins.falls = False; ins.cyc = 16
            C.append('{ uint32_t t = rd32(A[7]); A[7] += 4; return t; }')
            ins.is_ret = True
            return
        if op == 0x4E73:
            ins.txt = 'rte'; ins.falls = False; ins.cyc = 20
            C.append('{ uint32_t s = rd16(A[7]); A[7] += 2; uint32_t t = rd32(A[7]); A[7] += 4; set_sr(s); FORCE_SERVICE; return t; }')
            ins.is_ret = True
            return
        if op == 0x4E77:
            ins.txt = 'rtr'; ins.falls = False
            C.append('{ uint32_t s = rd16(A[7]); A[7] += 2; uint32_t t = rd32(A[7]); A[7] += 4; set_ccr(s); return t; }')
            ins.is_ret = True
            return
        if op == 0x4E70:
            ins.txt = 'reset'; return
        if op == 0x4E72:
            imm = self.fetch16()
            ins.txt = 'stop #$%04X' % imm
            C.append('set_sr(0x%04X); cpu_stop(); FORCE_SERVICE; return 0x%06X;' % (imm, self.pc))
            ins.falls = False
            ins.targets.append(self.pc)
            ins.stop_next = True
            return
        if (op & 0xFFF0) == 0x4E40:
            ins.txt = 'trap #%d' % (op & 15)
            C.append('cpu_unsupported(0x%06X, "trap");' % ins.addr)
            return
        if (op & 0xFFF8) == 0x4E50:
            d = s16(self.fetch16())
            ins.txt = 'link a%d,#%d' % (reg, d)
            C.append('A[7] -= 4; wr32(A[7], A[%d]); A[%d] = A[7]; A[7] += (uint32_t)(int32_t)%d;' % (reg, reg, d))
            ins.cyc = 16
            return
        if (op & 0xFFF8) == 0x4E58:
            ins.txt = 'unlk a%d' % reg
            C.append('A[7] = A[%d]; A[%d] = rd32(A[7]); A[7] += 4;' % (reg, reg))
            ins.cyc = 12
            return
        if (op & 0xFFF0) == 0x4E60:
            if op & 8:
                ins.txt = 'move usp,a%d' % reg
                C.append('A[%d] = usp_reg;' % reg)
            else:
                ins.txt = 'move a%d,usp' % reg
                C.append('usp_reg = A[%d];' % reg)
            return
        if (op & 0xFFC0) in (0x4E80, 0x4EC0):
            e = self.parse_ea(mode, reg, 4)
            call = (op & 0xFFC0) == 0x4E80
            ins.txt = ('jsr ' if call else 'jmp ') + e.txt
            ins.cyc = 16 if call else 8
            if e.kind in ('dn', 'an', 'imm', 'postinc', 'predec'):
                raise Bad("jmp ea")
            if call:
                C.append('A[7] -= 4; wr32(A[7], 0x%06X);' % self.pc)
            else:
                ins.falls = False
            if e.kind == 'abs':
                ins.static_target = e.val & 0xFFFFFF
                ins.targets.append(e.val & 0xFFFFFF)
                ins.is_call = call
            else:
                C.append('return %s;' % self.lea_expr(e))
                ins.indirect = True
                if e.kind == 'pcidx':
                    ins.table = e.val
                ins.is_call = call
                if not call:
                    ins.falls = False
            return
        if (op & 0x1C0) == 0x1C0:
            n = (op >> 9) & 7
            e = self.parse_ea(mode, reg, 4)
            ins.txt = 'lea %s,a%d' % (e.txt, n)
            C.append('A[%d] = %s;' % (n, self.lea_expr(e)))
            ins.cyc = 8
            return
        if (op & 0x1C0) == 0x180:
            raise Bad("chk")
        if (op & 0xFFC0) == 0x4840:
            if mode == 0:
                ins.txt = 'swap d%d' % reg
                C.append('{ uint32_t r = (D[%d] << 16) | (D[%d] >> 16); D[%d] = r; f_logic(r, 4); }' % (reg, reg, reg))
                ins.cyc = 4
                return
            e = self.parse_ea(mode, reg, 4)
            ins.txt = 'pea ' + e.txt
            C.append('A[7] -= 4; wr32(A[7], %s);' % self.lea_expr(e))
            ins.writes_mem = True
            ins.cyc = 12
            return
        if (op & 0xFFB8) == 0x4880 and mode == 0:
            if op & 0x40:
                ins.txt = 'ext.l d%d' % reg
                C.append('{ uint32_t r = (uint32_t)(int32_t)(int16_t)D[%d]; D[%d] = r; f_logic(r, 4); }' % (reg, reg))
            else:
                ins.txt = 'ext.w d%d' % reg
                C.append('{ uint32_t r = (uint32_t)(int32_t)(int8_t)D[%d] & 0xFFFF; D[%d] = (D[%d] & 0xFFFF0000u) | r; f_logic(r, 2); }' % (reg, reg, reg))
            ins.cyc = 4
            return
        if (op & 0xFB80) == 0x4880:
            return self.movem(op, ins)
        if (op & 0xFFC0) == 0x40C0:
            e = self.parse_ea(mode, reg, 2)
            ins.txt = 'move sr,' + e.txt
            if e.is_mem: C += self.addr_stmts(e, 2, 'ea')
            C.append(self.write_stmt(e, 2, 'get_sr()', 'ea'))
            return
        if (op & 0xFFC0) == 0x44C0:
            e = self.parse_ea(mode, reg, 2)
            ins.txt = 'move %s,ccr' % e.txt
            v = self.src_prep(e, 2, 'ea', C)
            C.append('set_ccr(%s);' % v)
            return
        if (op & 0xFFC0) == 0x46C0:
            e = self.parse_ea(mode, reg, 2)
            ins.txt = 'move %s,sr' % e.txt
            v = self.src_prep(e, 2, 'ea', C)
            C.append('set_sr(%s); FORCE_SERVICE;' % v)
            ins.sr_change = True
            return
        if (op & 0xFFC0) == 0x4AC0:
            e = self.parse_ea(mode, reg, 1)
            ins.txt = 'tas ' + e.txt
            if e.is_mem: C += self.addr_stmts(e, 1, 'ea')
            C.append('{ uint32_t v = %s; f_logic(v, 1); %s }' % (self.read_expr(e, 1, 'ea'), self.write_stmt(e, 1, '(v | 0x80)', 'ea')))
            ins.writes_mem = e.is_mem
            return
        # single operand ops
        t = op & 0xFF00
        sz = (op >> 6) & 3
        if sz == 3 or t not in (0x4000, 0x4200, 0x4400, 0x4600, 0x4A00):
            raise Bad("g4 ?%04X" % op)
        sz = 1 << sz
        e = self.parse_ea(mode, reg, sz)
        if e.kind in ('imm',) or (e.kind == 'an'):
            raise Bad("g4 ea")
        nm = {0x4000: 'negx', 0x4200: 'clr', 0x4400: 'neg', 0x4600: 'not', 0x4A00: 'tst'}[t]
        ins.txt = '%s.%s %s' % (nm, SFX[sz], e.txt)
        ins.mnem = nm
        ins.cyc = 4 if e.kind == 'dn' else 12
        if e.is_mem: C += self.addr_stmts(e, sz, 'ea')
        d = self.read_expr(e, sz, 'ea')
        if nm == 'tst':
            C.append('f_logic(%s, %d);' % (d, sz))
            return
        if nm == 'clr':
            C.append(self.write_stmt(e, sz, '0', 'ea'))
            C.append('fN = 0; fZ = 1; fV = fC = 0;')
        else:
            body = {'neg': 'r = f_sub(d, 0, %d);', 'negx': 'r = f_subx(d, 0, %d);', 'not': 'r = ~d; f_logic(r, %d);'}[nm] % sz
            C.append('{ uint32_t d = %s, r; %s %s }' % (d, body, self.write_stmt(e, sz, 'r', 'ea')))
        if e.is_mem: ins.writes_mem = True

    def movem(self, op, ins):
        C = ins.code
        mode, reg = (op >> 3) & 7, op & 7
        sz = 4 if op & 0x40 else 2
        to_regs = bool(op & 0x400)
        mask = self.fetch16()
        e = self.parse_ea(mode, reg, sz)
        regs = []
        if mode == 4:
            order = [('A', 7 - i) if i < 8 else ('D', 15 - i) for i in range(16)]
            # bit i of mask: i=0 -> A7 ... i=15 -> D0
            regs = [(('A', 7 - i) if i < 8 else ('D', 15 - i)) for i in range(16) if mask & (1 << i)]
        else:
            regs = [(('D', i) if i < 8 else ('A', i - 8)) for i in range(16) if mask & (1 << i)]
        ins.cyc = 8 + len(regs) * (8 if sz == 4 else 4)
        ins.txt = 'movem.%s %s' % (SFX[sz], e.txt)
        if to_regs:
            if e.kind in ('predec', 'dn', 'an', 'imm'): raise Bad("movem ea")
            if e.kind == 'postinc':
                C.append('{ uint32_t ea = A[%d];' % e.reg)
            else:
                C += ['{ uint32_t ea;'] + self.addr_stmts(e, sz, 'ea')
            for (k, n) in regs:
                v = 'rd%d(ea)' % (sz * 8)
                if sz == 2: v = '(uint32_t)(int32_t)(int16_t)' + v
                C.append('%s[%d] = %s; ea += %d;' % (k, n, v, sz))
            if e.kind == 'postinc':
                C.append('A[%d] = ea;' % e.reg)
            C.append('}')
        else:
            if e.kind in ('postinc', 'dn', 'an', 'imm'): raise Bad("movem ea")
            ins.writes_mem = True
            if e.kind == 'predec':
                C.append('{ uint32_t ea = A[%d];' % e.reg)
                for (k, n) in regs:
                    C.append('ea -= %d; wr%d(ea, %s[%d]);' % (sz, sz * 8, k, n))
                C.append('A[%d] = ea; }' % e.reg)
            else:
                C += ['{ uint32_t ea;'] + self.addr_stmts(e, sz, 'ea')
                for (k, n) in regs:
                    C.append('wr%d(ea, %s[%d]); ea += %d;' % (sz * 8, k, n, sz))
                C.append('}')

    # ---- group 5: addq/subq/scc/dbcc -----------------------------------------
    def g5(self, op, ins):
        C = ins.code
        mode, reg = (op >> 3) & 7, op & 7
        szb = (op >> 6) & 3
        cc = (op >> 8) & 15
        if szb == 3:
            if mode == 1:
                disp = s16(self.fetch16())
                tgt = (ins.addr + 2 + disp) & 0xFFFFFF
                ins.txt = 'db%s d%d,%s' % (CCN[cc], reg, hx(tgt))
                ins.targets.append(tgt)
                ins.cond_branch = ('dbcc', cc, reg, tgt)
                ins.cyc = 10
                return
            e = self.parse_ea(mode, reg, 1)
            ins.txt = 's%s %s' % (CCN[cc], e.txt)
            if e.is_mem:
                C += self.addr_stmts(e, 1, 'ea')
                ins.writes_mem = True
            C.append(self.write_stmt(e, 1, '(%s) ? 0xFF : 0' % CONDS[cc], 'ea'))
            return
        sz = 1 << szb
        q = (op >> 9) & 7 or 8
        e = self.parse_ea(mode, reg, sz)
        sub = bool(op & 0x100)
        ins.txt = '%s.%s #%d,%s' % ('subq' if sub else 'addq', SFX[sz], q, e.txt)
        ins.mnem = 'subq' if sub else 'addq'
        ins.cyc = 4 if e.kind == 'dn' else (8 if e.kind == 'an' else 12)
        if e.kind == 'an':
            C.append('A[%d] %s= %d;' % (e.reg, '-' if sub else '+', q))
            return
        if e.is_mem:
            C += self.addr_stmts(e, sz, 'ea')
            ins.writes_mem = True
        d = self.read_expr(e, sz, 'ea')
        fn = 'f_sub(%d, d, %d)' if sub else 'f_add(%d, d, %d)'
        C.append('{ uint32_t d = %s, r = %s; %s }' % (d, fn % (q, sz), self.write_stmt(e, sz, 'r', 'ea')))

    # ---- group 6: branches -----------------------------------------------------
    def g6(self, op, ins):
        cc = (op >> 8) & 15
        disp = s8(op & 0xFF)
        base = ins.addr + 2
        if (op & 0xFF) == 0:
            disp = s16(self.fetch16())
        elif (op & 0xFF) == 0xFF:
            raise Bad("bcc.l")
        tgt = (base + disp) & 0xFFFFFF
        if tgt & 1:
            raise Bad("odd branch")
        ins.targets.append(tgt)
        if cc == 0:
            ins.txt = 'bra %s' % hx(tgt)
            ins.falls = False
            ins.cond_branch = ('bra', 0, 0, tgt)
            ins.cyc = 10
        elif cc == 1:
            ins.txt = 'bsr %s' % hx(tgt)
            ins.cond_branch = ('bsr', 0, 0, tgt)
            ins.cyc = 18
            ins.is_call = True
        else:
            ins.txt = 'b%s %s' % (CCN[cc], hx(tgt))
            ins.cond_branch = ('bcc', cc, 0, tgt)
            ins.cyc = 10

    # ---- group 8: OR / DIV -----------------------------------------------------
    def g8(self, op, ins):
        C = ins.code
        mode, reg = (op >> 3) & 7, op & 7
        n = (op >> 9) & 7
        szb = (op >> 6) & 3
        if szb == 3:
            e = self.parse_ea(mode, reg, 2)
            signed = bool(op & 0x100)
            v = self.src_prep(e, 2, 'ea', C)
            ins.txt = 'div%s %s,d%d' % ('s' if signed else 'u', e.txt, n)
            ins.cyc = 140
            C.append('D[%d] = %s(D[%d], %s);' % (n, 'f_divs' if signed else 'f_divu', n, v))
            return
        if (op & 0x1F0) == 0x100:
            raise Bad("sbcd")
        return self.logic(op, ins, 'or')

    def logic(self, op, ins, nm):
        C = ins.code
        mode, reg = (op >> 3) & 7, op & 7
        n = (op >> 9) & 7
        sz = 1 << ((op >> 6) & 3)
        todn = not (op & 0x100)
        e = self.parse_ea(mode, reg, sz)
        sym = {'or': '|', 'and': '&', 'eor': '^'}[nm]
        ins.mnem = nm
        if e.kind in ('an',):
            raise Bad("logic an")
        if todn:
            ins.txt = '%s.%s %s,d%d' % (nm, SFX[sz], e.txt, n)
            ins.cyc = 4 + (4 if e.is_mem else 0)
            v = self.src_prep(e, sz, 'ea', C)
            C.append('{ uint32_t r = D[%d] %s %s; f_logic(r, %d); %s }' % (n, sym, v, sz, self.write_stmt(EA('dn', n), sz, 'r', '')))
        else:
            if e.kind in ('imm',): raise Bad("logic imm dst")
            ins.txt = '%s.%s d%d,%s' % (nm, SFX[sz], n, e.txt)
            ins.cyc = 8 + (4 if e.is_mem else 0)
            if e.is_mem:
                C += self.addr_stmts(e, sz, 'ea')
                ins.writes_mem = True
            C.append('{ uint32_t r = %s %s D[%d]; f_logic(r, %d); %s }' % (self.read_expr(e, sz, 'ea'), sym, n, sz, self.write_stmt(e, sz, 'r', 'ea')))

    # ---- add / sub -----------------------------------------------------------
    def gaddsub(self, op, ins, add):
        C = ins.code
        mode, reg = (op >> 3) & 7, op & 7
        n = (op >> 9) & 7
        szb = (op >> 6) & 3
        nm = 'add' if add else 'sub'
        if szb == 3:  # adda/suba
            sz = 4 if op & 0x100 else 2
            e = self.parse_ea(mode, reg, sz)
            v = self.src_prep(e, sz, 'ea', C)
            if sz == 2: v = '(uint32_t)(int32_t)(int16_t)%s' % v
            ins.txt = '%sa.%s %s,a%d' % (nm, SFX[sz], e.txt, n)
            ins.cyc = 8 + (4 if e.is_mem else 0)
            C.append('A[%d] %s= %s;' % (n, '+' if add else '-', v))
            return
        sz = 1 << szb
        if (op & 0x130) == 0x100 and mode in (0, 1):  # addx/subx
            rm = mode == 1
            if rm:
                ins.txt = '%sx.%s -(a%d),-(a%d)' % (nm, SFX[sz], reg, n)
                dec = 2 if sz == 1 and reg == 7 else sz
                dec2 = 2 if sz == 1 and n == 7 else sz
                C.append('{ A[%d] -= %d; uint32_t s = rd%d(A[%d]); A[%d] -= %d; uint32_t ea = A[%d]; uint32_t d = rd%d(ea); uint32_t r = f_%sx(s, d, %d); wr%d(ea, r); }' %
                         (reg, dec, sz * 8, reg, n, dec2, n, sz * 8, nm, sz, sz * 8))
                ins.writes_mem = True
            else:
                ins.txt = '%sx.%s d%d,d%d' % (nm, SFX[sz], reg, n)
                C.append('{ uint32_t r = f_%sx(%s, %s, %d); %s }' % (nm, self.read_expr(EA('dn', reg), sz, ''), self.read_expr(EA('dn', n), sz, ''), sz, self.write_stmt(EA('dn', n), sz, 'r', '')))
            return
        e = self.parse_ea(mode, reg, sz)
        ins.mnem = nm
        if op & 0x100:
            if not e.is_mem: raise Bad("add dst")
            ins.txt = '%s.%s d%d,%s' % (nm, SFX[sz], n, e.txt)
            ins.cyc = 12 + (4 if sz == 4 else 0)
            C += self.addr_stmts(e, sz, 'ea')
            ins.writes_mem = True
            C.append('{ uint32_t r = f_%s(D[%d] & %s, rd%d(ea), %d); wr%d(ea, r); }' % (nm, n, self.mask(sz), sz * 8, sz, sz * 8))
        else:
            ins.txt = '%s.%s %s,d%d' % (nm, SFX[sz], e.txt, n)
            ins.cyc = 4 + (4 if e.is_mem else 0) + (2 if sz == 4 else 0)
            v = self.src_prep(e, sz, 'ea', C)
            C.append('{ uint32_t r = f_%s(%s, D[%d] & %s, %d); %s }' % (nm, v, n, self.mask(sz), sz, self.write_stmt(EA('dn', n), sz, 'r', '')))

    # ---- group B: cmp / eor ------------------------------------------------------
    def gb(self, op, ins):
        C = ins.code
        mode, reg = (op >> 3) & 7, op & 7
        n = (op >> 9) & 7
        szb = (op >> 6) & 3
        if szb == 3:
            sz = 4 if op & 0x100 else 2
            e = self.parse_ea(mode, reg, sz)
            v = self.src_prep(e, sz, 'ea', C)
            if sz == 2: v = '(uint32_t)(int32_t)(int16_t)%s' % v
            ins.txt = 'cmpa.%s %s,a%d' % (SFX[sz], e.txt, n)
            ins.cyc = 8 + (4 if e.is_mem else 0)
            ins.mnem = 'cmp'
            C.append('f_cmp(%s, A[%d], 4);' % (v, n))
            return
        sz = 1 << szb
        if op & 0x100:
            if mode == 1:
                e = EA('postinc', reg, txt='(a%d)+' % reg)
                ins.txt = 'cmpm.%s (a%d)+,(a%d)+' % (SFX[sz], reg, n)
                inc1 = 2 if sz == 1 and reg == 7 else sz
                inc2 = 2 if sz == 1 and n == 7 else sz
                C.append('{ uint32_t s = rd%d(A[%d]); A[%d] += %d; uint32_t d = rd%d(A[%d]); A[%d] += %d; f_cmp(s, d, %d); }' %
                         (sz * 8, reg, reg, inc1, sz * 8, n, n, inc2, sz))
                return
            return self.logic(op, ins, 'eor')
        e = self.parse_ea(mode, reg, sz)
        v = self.src_prep(e, sz, 'ea', C)
        ins.txt = 'cmp.%s %s,d%d' % (SFX[sz], e.txt, n)
        ins.mnem = 'cmp'
        ins.cyc = 4 + (4 if e.is_mem else 0)
        C.append('f_cmp(%s, D[%d] & %s, %d);' % (v, n, self.mask(sz), sz))

    # ---- group C: and / mul / exg --------------------------------------------------
    def gc(self, op, ins):
        C = ins.code
        mode, reg = (op >> 3) & 7, op & 7
        n = (op >> 9) & 7
        szb = (op >> 6) & 3
        if szb == 3:
            e = self.parse_ea(mode, reg, 2)
            signed = bool(op & 0x100)
            v = self.src_prep(e, 2, 'ea', C)
            ins.txt = 'mul%s %s,d%d' % ('s' if signed else 'u', e.txt, n)
            ins.cyc = 70
            C.append('D[%d] = %s(D[%d], %s);' % (n, 'f_muls' if signed else 'f_mulu', n, v))
            return
        if (op & 0x1F0) == 0x100:
            raise Bad("abcd")
        if (op & 0x130) == 0x100:
            m = (op >> 3) & 0x1F
            if (op & 0x1F8) == 0x140:
                ins.txt = 'exg d%d,d%d' % (n, reg)
                C.append('{ uint32_t t = D[%d]; D[%d] = D[%d]; D[%d] = t; }' % (n, n, reg, reg))
            elif (op & 0x1F8) == 0x148:
                ins.txt = 'exg a%d,a%d' % (n, reg)
                C.append('{ uint32_t t = A[%d]; A[%d] = A[%d]; A[%d] = t; }' % (n, n, reg, reg))
            elif (op & 0x1F8) == 0x188:
                ins.txt = 'exg d%d,a%d' % (n, reg)
                C.append('{ uint32_t t = D[%d]; D[%d] = A[%d]; A[%d] = t; }' % (n, n, reg, reg))
            else:
                raise Bad("exg")
            return
        return self.logic(op, ins, 'and')

    # ---- group E: shifts ------------------------------------------------------------
    def ge(self, op, ins):
        C = ins.code
        szb = (op >> 6) & 3
        left = bool(op & 0x100)
        names = ['as', 'ls', 'rox', 'ro']
        if szb == 3:
            t = (op >> 9) & 3
            mode, reg = (op >> 3) & 7, op & 7
            e = self.parse_ea(mode, reg, 2)
            if not e.is_mem: raise Bad("memshift")
            ins.txt = '%s%s.w %s' % (names[t], 'l' if left else 'r', e.txt)
            C += self.addr_stmts(e, 2, 'ea')
            C.append('{ uint32_t r = f_shift(%d, %d, 2, rd16(ea), 1); wr16(ea, r); }' % (t, 1 if left else 0))
            ins.writes_mem = True
            ins.cyc = 12
            return
        sz = 1 << szb
        t = (op >> 3) & 3
        n = op & 7
        cnt = (op >> 9) & 7
        if op & 0x20:
            cexpr = '(D[%d] & 63)' % cnt
            ctxt = 'd%d' % cnt
        else:
            cexpr = '%d' % (cnt or 8)
            ctxt = '#%d' % (cnt or 8)
        ins.txt = '%s%s.%s %s,d%d' % (names[t], 'l' if left else 'r', SFX[sz], ctxt, n)
        ins.cyc = 6 + (2 if sz == 4 else 0) + (6 if (op & 0x20) else 2 * (cnt or 8))
        C.append('{ uint32_t r = f_shift(%d, %d, %d, D[%d] & %s, %s); %s }' %
                 (t, 1 if left else 0, sz, n, self.mask(sz), cexpr, self.write_stmt(EA('dn', n), sz, 'r', '')))


def build_branch_code(ins, chunk_of, label_set):
    """finish control-flow statements for instructions that have static targets"""
    out = []
    cb = getattr(ins, 'cond_branch', None)

    def goto(t, backward_check):
        if t in label_set and chunk_of(t) == chunk_of(ins.addr):
            if backward_check and t <= ins.addr:
                return 'if (cyc >= next_ev) return %s; goto L_%06X;' % (hx(t), t)
            return 'goto L_%06X;' % t
        return 'return %s;' % hx(t)

    if cb:
        kind, cc, reg, tgt = cb
        spin = getattr(ins, 'spin', False)
        if kind == 'bra':
            if spin:
                out.append('if (cyc < next_ev) cyc = next_ev;')
                out.append('return %s;' % hx(tgt))
            else:
                out.append(goto(tgt, True))
        elif kind == 'bsr':
            out.append('A[7] -= 4; wr32(A[7], %s);' % hx(ins.next))
            out.append('return %s;' % hx(tgt))   # calls always go through the dispatcher
        elif kind == 'bcc':
            if spin:
                out.append('if (%s) { if (cyc < next_ev) cyc = next_ev; return %s; }' % (CONDS[cc], hx(tgt)))
            else:
                out.append('if (%s) { %s }' % (CONDS[cc], goto(tgt, True)))
        elif kind == 'dbcc':
            c = CONDS[cc]
            out.append('if (!(%s)) { uint32_t w = (D[%d] - 1) & 0xFFFF; D[%d] = (D[%d] & 0xFFFF0000u) | w; if (w != 0xFFFF) { %s } }' %
                       (c, reg, reg, reg, goto(tgt, True)))
    elif hasattr(ins, 'static_target'):
        t = ins.static_target
        if ins.is_call:
            out.append('return %s;' % hx(t))
        else:
            out.append(goto(t, True))
    return out


def compute_cycles(ins):
    return ins.cyc


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('rom')
    ap.add_argument('-o', '--out', required=True, help='output C file')
    ap.add_argument('--seeds', default=None, help='file with extra code entry points (hex, one per line)')
    ap.add_argument('--listing', default=None)
    ap.add_argument('--patches', default=None, help='address|C hook file (ROM specific)')
    ap.add_argument('--code-end', type=lambda x: int(x, 0), default=0x40000)
    a = ap.parse_args()

    rom = open(a.rom, 'rb').read()
    if len(rom) < 0x200 or rom[0x100:0x104] != b'SEGA':
        sys.exit('not a Mega Drive ROM')
    # normalise to even size
    chunk_of = lambda x: (x & 0xFFFFFF) >> CHUNK_SHIFT
    dec = Decoder(rom, chunk_of)

    insns = {}
    queue = collections.deque()
    seeded = set()

    def seed(x):
        x &= 0xFFFFFF
        if x & 1 or x >= len(rom) or x < 0x100:
            return
        if x not in seeded:
            seeded.add(x)
            queue.append(x)

    for i in range(0, 0x100, 4):
        seed(struct.unpack('>I', rom[i:i + 4])[0])
    if a.seeds:
        for line in open(a.seeds):
            line = line.split('#')[0].strip()
            if line: seed(int(line, 16))

    def run_queue():
        while queue:
            x = queue.popleft()
            while True:
                if x in insns:
                    break
                try:
                    ins = dec.decode(x)
                except Bad as ex:
                    break
                except IndexError:
                    break
                insns[x] = ins
                for t in ins.targets:
                    seed(t)
                if ins.table is not None:
                    base = ins.table
                    try:
                        first = dec.w(base)
                        if first == 0x6000:          # table of bra.w instructions
                            k = 0
                            while dec.w(base + 4 * k) == 0x6000 and k < 64:
                                seed(base + 4 * k); k += 1
                        elif 2 <= first <= 0x100 and first % 2 == 0:
                            for k in range(first // 2):
                                off = s16(dec.w(base + 2 * k))
                                seed(base + off)
                    except Bad:
                        pass
                if not ins.falls:
                    break
                x = ins.next

    run_queue()

    # pointer-table heuristic: runs of >=4 long words that all point at plausible code
    def plausible_code(t):
        if t & 1 or t < 0x200 or t >= a.code_end:
            return False
        d = Decoder(rom, chunk_of)
        p = t
        for _ in range(6):
            try:
                i = d.decode(p)
            except (Bad, IndexError):
                return False
            if not i.falls:
                return True
            p = i.next
        return True

    code_hi = max(insns) if insns else 0
    scan_end = min(len(rom) - 4, a.code_end)
    i = 0x200
    while i < scan_end:
        run = []
        j = i
        while j < scan_end:
            v = struct.unpack('>I', rom[j:j + 4])[0]
            if v & 1 or not (0x200 <= v < a.code_end):
                break
            run.append(v)
            j += 4
        if len(run) >= 4 and all(plausible_code(v) for v in run):
            for v in run: seed(v)
            i = j
        else:
            i += 2
    run_queue()

    # gap scan: code reached only through computed jumps (e.g. into unrolled loops).
    # Any gap position inside the code regions that decodes cleanly to a terminator is seeded.
    regions = [(0x200, 0x1D200), (0x71A00, 0x73000)] if (rom[0x18E] << 8 | rom[0x18F]) == 0x264A else []
    for lo, hi in regions:
        changed = True
        while changed:
            changed = False
            covered = bytearray(len(rom) + 8)
            for ad, i in insns.items():
                for k in range(i.len): covered[ad + k] = 1
            x = lo
            while x < hi:
                if covered[x] or covered[x + 1] or x in insns:
                    x += 2
                    continue
                w0 = dec.w(x)
                if w0 in (0x0000, 0xFFFF):
                    x += 2
                    continue
                d = Decoder(rom, chunk_of)
                p2 = x
                ok = False
                for _ in range(48):
                    if p2 in insns:
                        ok = True
                        break
                    try:
                        i = d.decode(p2)
                    except (Bad, IndexError):
                        break
                    if any(covered[p2 + k] for k in range(i.len)):
                        break
                    if not i.falls:
                        ok = True
                        break
                    p2 = i.next
                if ok:
                    seed(x)
                    run_queue()
                    for ad, i in list(insns.items()):
                        if not covered[ad]:
                            for k in range(i.len): covered[ad + k] = 1
                    changed = True
                x += 2

    # mark spin loops (tight poll loops: skip emulated time ahead to next event)
    pure = ('tst', 'cmp', 'btst')
    for addr, ins in insns.items():
        cb = getattr(ins, 'cond_branch', None)
        if not cb or cb[3] > addr or cb[0] == 'dbcc' or cb[0] == 'bsr':
            continue
        # walk from target to the branch; all must be simple reads
        p = cb[3]
        ok = (addr - p) <= 12
        while ok and p < addr:
            q = insns.get(p)
            if q is None or q.writes_mem or q.mnem not in pure or getattr(q, 'cond_branch', None):
                ok = False
                break
            p = q.next
        if ok and p == addr:
            ins.spin = True

    hooks = {}
    rewrites = {}
    nrange = 0
    if a.patches:
        csum = (rom[0x18E] << 8) | rom[0x18F]
        if csum != 0x264A:
            print('warning: ROM checksum %04X is not REV00 (264A); widescreen hooks disabled' % csum)
        else:
            for line in open(a.patches):
                line = line.strip()
                if not line or line.startswith('#'): continue
                if '~' in line.split('|')[0]:
                    # ADDR ~ old => new : rewrite text inside the generated code of one instruction
                    ad, rest = line.split('~', 1)
                    old_t, new_t = rest.split('=>', 1)
                    rewrites.setdefault(int(ad.strip(), 16), []).append((old_t.strip(), new_t.strip()))
                    continue
                ad, code = line.split('|', 1)
                hooks[int(ad.strip(), 16)] = code.strip()
            for ad in list(hooks) + list(rewrites):
                if ad not in insns:
                    sys.exit('patch address %06X is not an instruction start' % ad)
            # every object's out_of_range test (62 copies of the same 7 instructions) must use the
            # wider spawn window as well; find them by their instruction pattern
            pat = ['subi.w #128,d1', 'andi.w #65408,d1', 'sub.w d1,d0', 'cmpi.w #640,d0']
            order = sorted(insns)
            for i in range(len(order) - 4):
                t = [(insns[order[i + k]].txt or '') for k in range(5)]
                if t[:4] == pat: n_cmp = 3                         # ... sub d1,d0 / cmpi
                elif t[:3] == pat[:3] and t[3].startswith('bmi') and t[4] == pat[3]: n_cmp = 4   # ... sub d1,d0 / bmi / cmpi
                else: continue
                rewrites.setdefault(order[i], []).append(('f_sub(0x80u,', 'f_sub(0x80u + opl_ext,'))
                rewrites.setdefault(order[i + n_cmp], []).append(('f_cmp(0x280u,', 'f_cmp(0x280u + 2 * opl_ext,'))
                nrange += 1
            print('widened %d out_of_range tests' % nrange)

    # ---- emit ---------------------------------------------------------------------
    chunks = collections.defaultdict(list)
    for addr in sorted(insns):
        chunks[chunk_of(addr)].append(insns[addr])
    label_set = set(insns)

    out = ['/* generated by recomp.py from the user-supplied ROM - do not redistribute */',
           '#include "m68k.h"', '']
    for ck in sorted(chunks):
        out.append('uint32_t chunk_%03X(uint32_t pc);' % ck)
    out.append('')
    lst = open(a.listing, 'w') if a.listing else None
    for ck in sorted(chunks):
        out.append('uint32_t chunk_%03X(uint32_t pc) {' % ck)
        out.append('  uint32_t ea, ea2;')
        out.append('  switch (pc) {')
        for ci, ins in enumerate(chunks[ck]):
            following = chunks[ck][ci + 1].addr if ci + 1 < len(chunks[ck]) else None
            out.append('  case %s: L_%06X:' % (hx(ins.addr), ins.addr))
            if lst: lst.write('%06X  %s\n' % (ins.addr, ins.txt or ins.mnem or '?'))
            out.append('    /* %s */ cyc += %d;' % (ins.txt, ins.cyc))
            code_lines = list(ins.code)
            for (o_t, n_t) in rewrites.get(ins.addr, []):
                if not any(o_t in c for c in code_lines):
                    sys.exit('rewrite pattern %r not found at %06X' % (o_t, ins.addr))
                code_lines = [c.replace(o_t, n_t) for c in code_lines]
            body = ([hooks[ins.addr]] if ins.addr in hooks else []) + code_lines
            body += build_branch_code(ins, chunk_of, label_set)
            for s in body:
                out.append('    ' + s)
            if getattr(ins, 'sr_change', False) and ins.falls:
                out.append('    return %s;' % hx(ins.next))
            # fall into a different chunk or into undecoded bytes
            elif ins.falls and not getattr(ins, 'stop_next', False):
                nxt = ins.next
                if chunk_of(nxt) != ck or nxt not in insns:
                    out.append('    return %s;' % hx(nxt))
                elif following != nxt:
                    out.append('    goto L_%06X;' % nxt)
            elif getattr(ins, 'cond_branch', None) and ins.cond_branch[0] in ('bsr',):
                pass
        out.append('  default: return cpu_miss(pc);')
        out.append('  }')
        out.append('}')
        out.append('')
    out.append('uint32_t (*const chunk_table[%d])(uint32_t) = {' % (0x1000000 >> CHUNK_SHIFT))
    ent = []
    for i in range(0x1000000 >> CHUNK_SHIFT):
        ent.append('chunk_%03X' % i if i in chunks else '0')
    for i in range(0, len(ent), 8):
        out.append('  ' + ', '.join(ent[i:i + 8]) + ',')
    out.append('};')
    open(a.out, 'w').write('\n'.join(out) + '\n')
    print('decoded %d instructions in %d chunks, code up to %06X' % (len(insns), len(chunks), max(insns)))


if __name__ == '__main__':
    main()
