/* Sound hardware: Z80 core (runs the game's own DAC driver), YM2612, SN76489 PSG.
   Everything is generated at the YM2612's native 53267 Hz, one logic tick at a time. */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include "m68k.h"
#include "audio.h"

extern uint8_t z80ram[0x2000];
void (*audio_sink)(const int16_t *lr, int frames);

/* =================================================================== YM2612 */
typedef struct {
    uint32_t phase;
    int dt, mul, tl, ks, ar, d1r, d2r, rr, sl;
    int state;           /* 0 attack 1 decay 2 sustain 3 release 4 off */
    int env;             /* attenuation 0..1023 */
    int key;
} Op;
typedef struct {
    Op op[4];
    int fnum, blk, algo, fb, pan_l, pan_r;
    int prev1, prev2;
    int latch;
} Ch;

static Ch ch[6];
static int ym_addr[2], dac_en, dac_val = 128, eg_div, eg_cnt = 1;
static int16_t logsin[256];
static int16_t exptab[256];
static const uint8_t dt_tab[4][32] = {
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,2,3,3,3,4,4,4,5,5,6,6,7,8,8,8,8},
    {1,1,1,1,2,2,2,2,2,3,3,3,4,4,4,5,5,6,6,7,8,8,9,10,11,12,13,14,16,16,16,16},
    {2,2,2,2,2,3,3,3,4,4,4,5,5,6,6,7,8,8,9,10,11,12,13,14,16,17,19,20,22,22,22,22}
};
static const uint8_t eg_pat[4][8] = {
    {0,1,0,1,0,1,0,1}, {0,1,0,1,1,1,0,1}, {0,1,1,1,0,1,1,1}, {0,1,1,1,1,1,1,1}
};
static const uint8_t eg_pat_hi[4][8] = {
    {1,1,1,1,1,1,1,1}, {1,1,1,2,1,1,1,2}, {1,2,1,2,1,2,1,2}, {1,2,2,2,1,2,2,2}
};
static const int op_map[4] = {0, 2, 1, 3};

static void ym_tables(void) {
    for (int i = 0; i < 256; i++) {
        logsin[i] = (int16_t)lround(-log2(sin((i + 0.5) * M_PI / 512.0)) * 256.0);
        exptab[i] = (int16_t)lround((pow(2.0, i / 256.0) - 1.0) * 1024.0);
    }
}

static void ym_init(void) {
    memset(ch, 0, sizeof ch);
    for (int c = 0; c < 6; c++) {
        ch[c].pan_l = ch[c].pan_r = 1;
        for (int o = 0; o < 4; o++) { ch[c].op[o].state = 4; ch[c].op[o].env = 1023; }
    }
    dac_en = 0; dac_val = 128; eg_div = 0; eg_cnt = 1;
}

static void key_on(Op *o, int on) {
    if (on && !o->key) { o->phase = 0; o->state = 0; o->key = 1; if (o->env > 1023) o->env = 1023; }
    else if (!on && o->key) { o->key = 0; if (o->state != 4) o->state = 3; }
}

static void ym_reg(int port, int reg, int v) {
    if (port == 0 && reg < 0x30) {
        switch (reg) {
        case 0x28: {
            int c = v & 7;
            if ((c & 3) == 3) return;
            c = (c & 3) + (c >> 2) * 3;
            for (int o = 0; o < 4; o++) key_on(&ch[c].op[o], (v >> (4 + o)) & 1);
            break; }
        case 0x2A: dac_val = v; break;
        case 0x2B: dac_en = v >> 7; break;
        }
        return;
    }
    int c = reg & 3;
    if (c == 3 && reg < 0xA0) return;
    if (reg >= 0xA0) {
        if (c == 3) return;
        c += port * 3;
        switch (reg & 0xFC) {
        case 0xA0: ch[c].fnum = ((ch[c].latch & 7) << 8) | v; ch[c].blk = (ch[c].latch >> 3) & 7; break;
        case 0xA4: ch[c].latch = v & 0x3F; break;
        case 0xB0: ch[c].algo = v & 7; ch[c].fb = (v >> 3) & 7; break;
        case 0xB4: ch[c].pan_l = (v >> 7) & 1; ch[c].pan_r = (v >> 6) & 1; break;
        }
        return;
    }
    c += port * 3;
    Op *o = &ch[c].op[op_map[(reg >> 2) & 3]];
    switch (reg & 0xF0) {
    case 0x30: o->dt = (v >> 4) & 7; o->mul = v & 15; break;
    case 0x40: o->tl = v & 0x7F; break;
    case 0x50: o->ks = v >> 6; o->ar = v & 0x1F; break;
    case 0x60: o->d1r = v & 0x1F; break;
    case 0x70: o->d2r = v & 0x1F; break;
    case 0x80: o->sl = v >> 4; o->rr = v & 15; break;
    }
}

void ym_write(int a0, uint8_t v) {
    switch (a0 & 3) {
    case 0: ym_addr[0] = v; break;
    case 1: ym_reg(0, ym_addr[0], v); break;
    case 2: ym_addr[1] = v; break;
    case 3: ym_reg(1, ym_addr[1], v); break;
    }
}

static int kc_of(const Ch *c) {
    int f = c->fnum;
    int top = (f >> 10) & 1;
    int n = top ? (((f >> 9) | (f >> 8) | (f >> 7)) & 1) : (((f >> 9) & (f >> 8) & (f >> 7)) & 1);
    return (c->blk << 2) | (top << 1) | n;
}

static void eg_step(Op *o, int kc) {
    int R;
    switch (o->state) {
    case 0: R = o->ar; break;
    case 1: R = o->d1r; break;
    case 2: R = o->d2r; break;
    case 3: R = o->rr * 2 + 1; if (R > 31) R = 31; break;
    default: return;
    }
    int rate = o->state == 3 ? R * 2 + 1 - 1 : R * 2;     /* release is already (rr*2+1) in 5-bit space */
    if (o->state == 3) rate = (o->rr * 2 + 1) * 2;
    if (R == 0 && o->state != 3) return;
    rate += kc >> (3 - o->ks);
    if (rate > 63) rate = 63;
    int inc;
    int sh = 11 - (rate >> 2);
    if (rate < 48) {
        if (sh < 0) sh = 0;
        if (eg_cnt & ((1 << sh) - 1)) return;
        inc = eg_pat[rate & 3][(eg_cnt >> sh) & 7];
    } else {
        int mult = (rate >> 2) - 12;
        inc = eg_pat_hi[rate & 3][eg_cnt & 7] << mult;
        if (rate >= 60) inc = 8;
    }
    if (!inc) return;
    switch (o->state) {
    case 0:
        if (rate >= 62) { o->env = 0; }
        else o->env += ((~o->env) * inc) >> 4;
        if (o->env <= 0) { o->env = 0; o->state = 1; }
        break;
    case 1:
        o->env += inc;
        if (o->env >= (o->sl == 15 ? 0x3E0 : (o->sl << 5))) o->state = 2;
        break;
    case 2:
        o->env += inc;
        break;
    case 3:
        o->env += inc;
        break;
    }
    if (o->env >= 1023) { o->env = 1023; if (o->state == 3) o->state = 4; }
}

static inline int op_out(const Op *o, int mod) {
    int p = (int)((o->phase >> 10) + (uint32_t)mod) & 1023;
    int idx = p & 0xFF;
    if (p & 0x100) idx ^= 0xFF;
    int lev = logsin[idx] + ((o->env + (o->tl << 3)) << 2);
    if (lev > 0x1FFF) return 0;
    int val = ((exptab[(lev & 0xFF) ^ 0xFF] | 0x400) << 1) >> (lev >> 8);
    return (p & 0x200) ? -val : val;
}

static void ym_sample(int *L, int *R) {
    if (++eg_div == 3) {
        eg_div = 0;
        eg_cnt++;
        for (int c = 0; c < 6; c++) {
            int kc = kc_of(&ch[c]);
            for (int o = 0; o < 4; o++) eg_step(&ch[c].op[o], kc);
        }
    }
    int l = 0, r = 0;
    for (int c = 0; c < 6; c++) {
        Ch *h = &ch[c];
        Op *o1 = &h->op[0], *o2 = &h->op[1], *o3 = &h->op[2], *o4 = &h->op[3];
        int out;
        int fbm = h->fb ? (h->prev1 + h->prev2) >> (9 - h->fb) : 0;
        int a = op_out(o1, fbm), b, d, e;
        h->prev2 = h->prev1; h->prev1 = a;
        switch (h->algo) {
        case 0: b = op_out(o2, a >> 1); d = op_out(o3, b >> 1); out = op_out(o4, d >> 1); break;
        case 1: b = op_out(o2, 0); d = op_out(o3, (a + b) >> 1); out = op_out(o4, d >> 1); break;
        case 2: b = op_out(o2, 0); d = op_out(o3, b >> 1); out = op_out(o4, (a + d) >> 1); break;
        case 3: b = op_out(o2, a >> 1); d = op_out(o3, 0); out = op_out(o4, (b + d) >> 1); break;
        case 4: b = op_out(o2, a >> 1); d = op_out(o3, 0); e = op_out(o4, d >> 1); out = b + e; break;
        case 5: b = op_out(o2, a >> 1); d = op_out(o3, a >> 1); e = op_out(o4, a >> 1); out = b + d + e; break;
        case 6: b = op_out(o2, a >> 1); d = op_out(o3, 0); e = op_out(o4, 0); out = b + d + e; break;
        default: b = op_out(o2, 0); d = op_out(o3, 0); e = op_out(o4, 0); out = a + b + d + e; break;
        }
        if (out > 8191) out = 8191; else if (out < -8192) out = -8192;
        if (c == 5 && dac_en) out = (dac_val - 128) * 64;
        if (h->pan_l) l += out;
        if (h->pan_r) r += out;
        /* advance phases */
        int kc = kc_of(h);
        uint32_t base = ((uint32_t)h->fnum << h->blk) >> 1;
        for (int o = 0; o < 4; o++) {
            Op *p = &h->op[o];
            int dv = dt_tab[p->dt & 3][kc];
            int inc = (int)base + ((p->dt & 4) ? -dv : dv);
            if (inc < 0) inc += 0x20000;
            inc &= 0x1FFFF;
            inc = p->mul ? inc * p->mul : inc >> 1;
            p->phase = (p->phase + (uint32_t)inc) & 0xFFFFF;
        }
    }
    *L = l; *R = r;
}

/* =================================================================== PSG */
static struct {
    int tone[3], cnt[3], out[3], vol[4], noise, ncnt, nout;
    uint32_t lfsr;
    int latch_ch, latch_vol;
    double acc;
} P;
static double psg_amp[16];

static void psg_init(void) {
    memset(&P, 0, sizeof P);
    for (int i = 0; i < 4; i++) P.vol[i] = 15;
    P.lfsr = 0x8000; P.noise = 0;
    for (int i = 0; i < 15; i++) psg_amp[i] = 2600.0 * pow(10.0, -2.0 * i / 20.0);
    psg_amp[15] = 0;
}

void psg_write(uint8_t v) {
    if (v & 0x80) {
        P.latch_ch = (v >> 5) & 3;
        P.latch_vol = (v >> 4) & 1;
        int d = v & 15;
        if (P.latch_vol) P.vol[P.latch_ch] = d;
        else if (P.latch_ch < 3) P.tone[P.latch_ch] = (P.tone[P.latch_ch] & 0x3F0) | d;
        else { P.noise = d & 7; P.lfsr = 0x8000; }
    } else {
        int d = v & 0x3F;
        if (P.latch_vol) P.vol[P.latch_ch] = d & 15;
        else if (P.latch_ch < 3) P.tone[P.latch_ch] = (P.tone[P.latch_ch] & 0x00F) | (d << 4);
        else { P.noise = d & 7; P.lfsr = 0x8000; }
    }
}

static void psg_clock(void) {
    for (int i = 0; i < 3; i++) {
        if (--P.cnt[i] <= 0) {
            int t = P.tone[i] ? P.tone[i] : 1;
            P.cnt[i] = t;
            P.out[i] ^= 1;
        }
    }
    if (--P.ncnt <= 0) {
        int r = P.noise & 3;
        P.ncnt = r == 3 ? (P.tone[2] ? P.tone[2] : 1) : (0x10 << r);
        P.nout ^= 1;
        if (P.nout) {
            int fb = (P.noise & 4) ? ((P.lfsr ^ (P.lfsr >> 3)) & 1) : (P.lfsr & 1);
            P.lfsr = (P.lfsr >> 1) | (fb << 15);
        }
    }
}

static double psg_sample(void) {
    P.acc += 3579545.0 / 16.0 / AUDIO_RATE;
    int n = (int)P.acc;
    P.acc -= n;
    double sum = 0;
    for (int k = 0; k < n; k++) {
        psg_clock();
        double s = 0;
        for (int i = 0; i < 3; i++) s += (P.out[i] ? 1 : -1) * psg_amp[P.vol[i]] * 0.5;
        s += ((P.lfsr & 1) ? 1 : -1) * psg_amp[P.vol[3]] * 0.5;
        sum += s;
    }
    return n ? sum / n : 0;
}

/* =================================================================== Z80 */
typedef struct {
    uint8_t r[8];            /* B C D E H L (hl) A */
    uint8_t s[6];            /* shadow B C D E H L */
    uint8_t f, f2, a2;
    uint16_t ix, iy, sp, pc;
    int running, halted;
} Z80;
static Z80 Z;
static int z80_reset_released, z80_req, z80_bank;

void z80_busreq(int req) { z80_req = req; }
int z80_bus_granted(void) { return z80_req; }
void z80_reset_line(int released) {
    if (released && !z80_reset_released) {
        memset(&Z, 0, sizeof Z);
        Z.sp = 0xFFFF;
        z80_bank = 0;
        Z.running = 1;
    }
    z80_reset_released = released;
}

static uint8_t z_rd(uint16_t a) {
    if (a < 0x4000) return z80ram[a & 0x1FFF];
    if (a < 0x6000) return 0;
    if (a >= 0x8000) {
        uint32_t ad = ((uint32_t)z80_bank << 15) | (a & 0x7FFF);
        return ad < 0x400000 ? rom[ad] : 0xFF;
    }
    return 0xFF;
}
static void z_wr(uint16_t a, uint8_t v) {
    if (a < 0x4000) { z80ram[a & 0x1FFF] = v; return; }
    if (a < 0x6000) { ym_write(a & 3, v); return; }
    if (a >= 0x6000 && a < 0x6100) { z80_bank = ((z80_bank >> 1) | ((v & 1) << 8)) & 0x1FF; return; }
    if (a == 0x7F11) psg_write(v);
}

#define FS 0x80
#define FZ 0x40
#define FH 0x10
#define FP 0x04
#define FN 0x02
#define FC 0x01
#define A_ Z.r[7]
#define HL() ((Z.r[4] << 8) | Z.r[5])
#define BC() ((Z.r[0] << 8) | Z.r[1])
#define DE() ((Z.r[2] << 8) | Z.r[3])

static uint8_t parity(uint8_t v) { v ^= v >> 4; v ^= v >> 2; v ^= v >> 1; return (v & 1) ? 0 : FP; }
static uint8_t fetch8(void) { return z_rd(Z.pc++); }
static uint16_t fetch16(void) { uint16_t l = fetch8(); return l | (fetch8() << 8); }
static void set_hl(uint16_t v) { Z.r[4] = v >> 8; Z.r[5] = v; }
static uint16_t get_rr(int i) { switch (i) { case 0: return BC(); case 1: return DE(); case 2: return HL(); default: return Z.sp; } }
static void set_rr(int i, uint16_t v) {
    switch (i) { case 0: Z.r[0] = v >> 8; Z.r[1] = v; break; case 1: Z.r[2] = v >> 8; Z.r[3] = v; break;
                 case 2: set_hl(v); break; default: Z.sp = v; }
}
static void push16(uint16_t v) { z_wr(--Z.sp, v >> 8); z_wr(--Z.sp, v & 0xFF); }
static uint16_t pop16(void) { uint16_t l = z_rd(Z.sp++); return l | (z_rd(Z.sp++) << 8); }

static void alu(int op, uint8_t v) {
    uint8_t a = A_;
    int r, c = Z.f & FC;
    switch (op) {
    case 0: case 1:
        if (op == 0) c = 0;
        r = a + v + c;
        Z.f = (r & FS) | ((r & 0xFF) ? 0 : FZ) | (((a ^ v ^ r) & 0x10) ? FH : 0) |
              ((~(a ^ v) & (a ^ r) & 0x80) ? FP : 0) | (r > 0xFF ? FC : 0);
        A_ = r; break;
    case 2: case 3: case 7:
        if (op == 2 || op == 7) c = 0;
        r = a - v - c;
        Z.f = (r & FS) | ((r & 0xFF) ? 0 : FZ) | (((a ^ v ^ r) & 0x10) ? FH : 0) |
              (((a ^ v) & (a ^ r) & 0x80) ? FP : 0) | FN | (r < 0 ? FC : 0);
        if (op != 7) A_ = r;
        break;
    case 4: A_ = a & v; Z.f = (A_ & FS) | (A_ ? 0 : FZ) | FH | parity(A_); break;
    case 5: A_ = a ^ v; Z.f = (A_ & FS) | (A_ ? 0 : FZ) | parity(A_); break;
    case 6: A_ = a | v; Z.f = (A_ & FS) | (A_ ? 0 : FZ) | parity(A_); break;
    }
}
static uint8_t inc8(uint8_t v) {
    uint8_t r = v + 1;
    Z.f = (Z.f & FC) | (r & FS) | (r ? 0 : FZ) | (((v & 0xF) == 0xF) ? FH : 0) | (v == 0x7F ? FP : 0);
    return r;
}
static uint8_t dec8(uint8_t v) {
    uint8_t r = v - 1;
    Z.f = (Z.f & FC) | (r & FS) | (r ? 0 : FZ) | (((v & 0xF) == 0) ? FH : 0) | (v == 0x80 ? FP : 0) | FN;
    return r;
}
static int cond(int cc) {
    switch (cc) {
    case 0: return !(Z.f & FZ); case 1: return Z.f & FZ; case 2: return !(Z.f & FC); case 3: return Z.f & FC;
    case 4: return !(Z.f & FP); case 5: return Z.f & FP; case 6: return !(Z.f & FS); default: return Z.f & FS;
    }
}
static uint8_t shift_op(int op, uint8_t v) {
    uint8_t c, r;
    switch (op) {
    case 0: c = v >> 7; r = (v << 1) | c; break;
    case 1: c = v & 1; r = (v >> 1) | (c << 7); break;
    case 2: c = v >> 7; r = (v << 1) | (Z.f & FC); break;
    case 3: c = v & 1; r = (v >> 1) | ((Z.f & FC) << 7); break;
    case 4: c = v >> 7; r = v << 1; break;
    case 5: c = v & 1; r = (v >> 1) | (v & 0x80); break;
    case 6: c = v >> 7; r = (v << 1) | 1; break;
    default: c = v & 1; r = v >> 1; break;
    }
    Z.f = (r & FS) | (r ? 0 : FZ) | parity(r) | c;
    return r;
}

static void z80_bad(uint8_t op, int pfx) {
    fprintf(stderr, "z80: unsupported opcode %02X%s at %04X\n", op, pfx ? " (prefixed)" : "", Z.pc - 1);
    Z.running = 0; Z.halted = 1;
}

/* executes one instruction, returns T-states */
static int z80_step(void) {
    uint16_t *ixy = NULL;
    int pfx = 0;
    uint8_t op = fetch8();
    if (op == 0xDD || op == 0xFD) { pfx = op; ixy = op == 0xDD ? &Z.ix : &Z.iy; op = fetch8(); }
    int t = 4;
    uint16_t addr = 0;
    int dsp = 0;
    /* helper to compute indexed address */
#define IDX() do { dsp = (int8_t)fetch8(); addr = (uint16_t)(*ixy + dsp); } while (0)
    if (op == 0xCB) {
        uint8_t o2;
        if (pfx) { IDX(); o2 = fetch8(); t = 23; }
        else { o2 = fetch8(); t = 8; }
        int rr = o2 & 7, y = (o2 >> 3) & 7, x = o2 >> 6;
        uint8_t v;
        if (pfx) v = z_rd(addr);
        else if (rr == 6) { v = z_rd(HL()); t = x == 1 ? 12 : 15; }
        else v = Z.r[rr];
        if (x == 1) {
            Z.f = (Z.f & FC) | FH | ((v & (1 << y)) ? 0 : (FZ | FP)) | ((y == 7 && (v & 0x80)) ? FS : 0);
            return t;
        }
        if (x == 0) v = shift_op(y, v);
        else if (x == 2) v &= ~(1 << y);
        else v |= (1 << y);
        if (pfx) z_wr(addr, v); else if (rr == 6) z_wr(HL(), v); else Z.r[rr] = v;
        return t;
    }
    if (op == 0xED) {
        uint8_t o2 = fetch8();
        if (o2 == 0xB0 || o2 == 0xB8 || o2 == 0xA0 || o2 == 0xA8) {
            int d = (o2 & 8) ? -1 : 1;
            z_wr(DE(), z_rd(HL()));
            set_rr(2, HL() + d); set_rr(1, DE() + d); set_rr(0, BC() - 1);
            Z.f = (Z.f & (FS | FZ | FC)) | (BC() ? FP : 0);
            if ((o2 & 0x10) && BC()) { Z.pc -= 2; return 21; }
            return 16;
        }
        if (o2 == 0x44) { uint8_t a = A_; A_ = 0; alu(2, a); A_ = (uint8_t)-a; return 8; }
        if (o2 == 0x56 || o2 == 0x5E || o2 == 0x46) return 8;
        z80_bad(o2, 1);
        return 8;
    }
    switch (op >> 6) {
    case 1: {   /* LD r,r' / HALT */
        if (op == 0x76) { Z.halted = 1; Z.running = 0; return 4; }
        int d = (op >> 3) & 7, s = op & 7;
        if (pfx && (d == 6 || s == 6)) {
            IDX(); t = 19;
            if (d == 6) z_wr(addr, Z.r[s]); else Z.r[d] = z_rd(addr);
            return t;
        }
        uint8_t v = s == 6 ? z_rd(HL()) : Z.r[s];
        if (d == 6) z_wr(HL(), v); else Z.r[d] = v;
        return (s == 6 || d == 6) ? 7 : 4;
    }
    case 2: {   /* ALU r */
        int s = op & 7;
        uint8_t v;
        if (pfx && s == 6) { IDX(); v = z_rd(addr); t = 19; }
        else if (s == 6) { v = z_rd(HL()); t = 7; }
        else v = Z.r[s];
        alu((op >> 3) & 7, v);
        return t;
    }
    }
    int y = (op >> 3) & 7, p = (op >> 4) & 3;
    switch (op) {
    case 0x00: return 4;
    case 0x08: { uint8_t f = Z.f; Z.f = Z.f2; Z.f2 = f; uint8_t a = A_; A_ = Z.a2; Z.a2 = a; return 4; }
    case 0x10: { int8_t d = (int8_t)fetch8(); if (--Z.r[0]) { Z.pc += d; return 13; } return 8; }
    case 0x18: { int8_t d = (int8_t)fetch8(); Z.pc += d; return 12; }
    case 0x20: case 0x28: case 0x30: case 0x38: {
        int8_t d = (int8_t)fetch8();
        if (cond(y - 4)) { Z.pc += d; return 12; }
        return 7; }
    case 0x01: case 0x11: case 0x21: case 0x31:
        if (p == 2 && pfx) *ixy = fetch16(); else set_rr(p, fetch16());
        return pfx ? 14 : 10;
    case 0x09: case 0x19: case 0x29: case 0x39: {
        uint32_t a = pfx ? *ixy : HL();
        uint32_t b = (p == 2 && pfx) ? *ixy : get_rr(p);
        uint32_t r = a + b;
        Z.f = (Z.f & (FS | FZ | FP)) | (((a ^ b ^ r) & 0x1000) ? FH : 0) | (r > 0xFFFF ? FC : 0);
        if (pfx) *ixy = r; else set_hl(r);
        return pfx ? 15 : 11; }
    case 0x02: z_wr(BC(), A_); return 7;
    case 0x12: z_wr(DE(), A_); return 7;
    case 0x0A: A_ = z_rd(BC()); return 7;
    case 0x1A: A_ = z_rd(DE()); return 7;
    case 0x22: { uint16_t a = fetch16(); uint16_t v = pfx ? *ixy : HL(); z_wr(a, v); z_wr(a + 1, v >> 8); return 16; }
    case 0x2A: { uint16_t a = fetch16(); uint16_t v = z_rd(a) | (z_rd(a + 1) << 8); if (pfx) *ixy = v; else set_hl(v); return 16; }
    case 0x32: z_wr(fetch16(), A_); return 13;
    case 0x3A: A_ = z_rd(fetch16()); return 13;
    case 0x03: case 0x13: case 0x23: case 0x33:
        if (p == 2 && pfx) (*ixy)++; else set_rr(p, get_rr(p) + 1);
        return pfx ? 10 : 6;
    case 0x0B: case 0x1B: case 0x2B: case 0x3B:
        if (p == 2 && pfx) (*ixy)--; else set_rr(p, get_rr(p) - 1);
        return pfx ? 10 : 6;
    case 0x04: case 0x0C: case 0x14: case 0x1C: case 0x24: case 0x2C: case 0x3C:
        Z.r[y] = inc8(Z.r[y]); return 4;
    case 0x05: case 0x0D: case 0x15: case 0x1D: case 0x25: case 0x2D: case 0x3D:
        Z.r[y] = dec8(Z.r[y]); return 4;
    case 0x34: case 0x35: {
        uint16_t a; if (pfx) { IDX(); a = addr; t = 23; } else { a = HL(); t = 11; }
        z_wr(a, op == 0x34 ? inc8(z_rd(a)) : dec8(z_rd(a)));
        return t; }
    case 0x06: case 0x0E: case 0x16: case 0x1E: case 0x26: case 0x2E: case 0x3E:
        Z.r[y] = fetch8(); return 7;
    case 0x36:
        if (pfx) { IDX(); z_wr(addr, fetch8()); return 19; }
        z_wr(HL(), fetch8()); return 10;
    case 0x07: { uint8_t c = A_ >> 7; A_ = (A_ << 1) | c; Z.f = (Z.f & (FS | FZ | FP)) | c; return 4; }
    case 0x0F: { uint8_t c = A_ & 1; A_ = (A_ >> 1) | (c << 7); Z.f = (Z.f & (FS | FZ | FP)) | c; return 4; }
    case 0x17: { uint8_t c = A_ >> 7; A_ = (A_ << 1) | (Z.f & FC); Z.f = (Z.f & (FS | FZ | FP)) | c; return 4; }
    case 0x1F: { uint8_t c = A_ & 1; A_ = (A_ >> 1) | ((Z.f & FC) << 7); Z.f = (Z.f & (FS | FZ | FP)) | c; return 4; }
    case 0x2F: A_ = ~A_; Z.f |= FH | FN; return 4;
    case 0x37: Z.f = (Z.f & (FS | FZ | FP)) | FC; return 4;
    case 0x3F: Z.f = (Z.f & (FS | FZ | FP)) | ((Z.f & FC) ? FH : FC); return 4;
    case 0xC3: Z.pc = fetch16(); return 10;
    case 0xC2: case 0xCA: case 0xD2: case 0xDA: case 0xE2: case 0xEA: case 0xF2: case 0xFA: {
        uint16_t a = fetch16(); if (cond(y)) Z.pc = a; return 10; }
    case 0xE9: Z.pc = pfx ? *ixy : HL(); return 4;
    case 0xCD: { uint16_t a = fetch16(); push16(Z.pc); Z.pc = a; return 17; }
    case 0xC4: case 0xCC: case 0xD4: case 0xDC: case 0xE4: case 0xEC: case 0xF4: case 0xFC: {
        uint16_t a = fetch16(); if (cond(y)) { push16(Z.pc); Z.pc = a; return 17; } return 10; }
    case 0xC9: Z.pc = pop16(); return 10;
    case 0xC0: case 0xC8: case 0xD0: case 0xD8: case 0xE0: case 0xE8: case 0xF0: case 0xF8:
        if (cond(y)) { Z.pc = pop16(); return 11; } return 5;
    case 0xC1: case 0xD1: case 0xE1: { uint16_t v = pop16(); if (p == 2 && pfx) *ixy = v; else set_rr(p, v); return 10; }
    case 0xF1: { uint16_t v = pop16(); Z.f = v & 0xFF; A_ = v >> 8; return 10; }
    case 0xC5: case 0xD5: case 0xE5: push16((p == 2 && pfx) ? *ixy : get_rr(p)); return 11;
    case 0xF5: push16((A_ << 8) | Z.f); return 11;
    case 0xC7: case 0xCF: case 0xD7: case 0xDF: case 0xE7: case 0xEF: case 0xF7: case 0xFF:
        push16(Z.pc); Z.pc = op & 0x38; return 11;
    case 0xC6: case 0xCE: case 0xD6: case 0xDE: case 0xE6: case 0xEE: case 0xF6: case 0xFE:
        alu(y, fetch8()); return 7;
    case 0xD9: for (int i = 0; i < 6; i++) { uint8_t t2 = Z.r[i]; Z.r[i] = Z.s[i]; Z.s[i] = t2; } return 4;
    case 0xEB: { uint16_t d = DE(), h = HL(); set_rr(1, h); set_hl(d); return 4; }
    case 0xF3: case 0xFB: return 4;
    case 0xF9: Z.sp = pfx ? *ixy : HL(); return 6;
    case 0xD3: case 0xDB: fetch8(); return 11;
    }
    z80_bad(op, pfx);
    return 4;
}

/* =================================================================== mixer */
static double z80_acc, frame_acc;
static int16_t outbuf[2048 * 2];

void audio_init(void) {
    ym_tables();
    ym_init();
    psg_init();
    memset(&Z, 0, sizeof Z);
    z80_reset_released = 0; z80_req = 0; z80_acc = frame_acc = 0;
}

void audio_frame(void) {
    frame_acc += (double)AUDIO_RATE / 60.0988;
    int n = (int)frame_acc;
    frame_acc -= n;
    if (n > 2048) n = 2048;
    for (int i = 0; i < n; i++) {
        z80_acc += 3579545.0 / AUDIO_RATE;
        while (z80_acc > 0) {
            if (z80_reset_released && !z80_req && Z.running) z80_acc -= z80_step();
            else { z80_acc = 0; break; }
        }
        int l, r;
        ym_sample(&l, &r);
        double ps = psg_sample();
        int ol = l + (int)ps, or_ = r + (int)ps;
        if (ol > 32767) ol = 32767; else if (ol < -32768) ol = -32768;
        if (or_ > 32767) or_ = 32767; else if (or_ < -32768) or_ = -32768;
        outbuf[2 * i] = (int16_t)ol;
        outbuf[2 * i + 1] = (int16_t)or_;
    }
    if (audio_sink) audio_sink(outbuf, n);
}
