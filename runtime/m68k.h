/* 68000 helpers used by the recompiled code */
#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

extern uint32_t D[8], A[8];
extern uint8_t fN, fZ, fV, fC, fX;
extern uint32_t usp_reg;
extern uint16_t sr_sys;               /* T, S, interrupt mask bits */
extern uint32_t cyc, next_ev;         /* emulated cycle counter inside the frame / next event */

extern uint8_t *rom;                  /* 4 MiB padded */
extern uint32_t rom_size;
extern uint8_t ram[0x10000];

uint8_t  bus_rd8(uint32_t a);
uint16_t bus_rd16(uint32_t a);
void     bus_wr8(uint32_t a, uint32_t v);
void     bus_wr16(uint32_t a, uint32_t v);

uint32_t cpu_miss(uint32_t pc);
void     cpu_unsupported(uint32_t pc, const char *what);
void     cpu_div0(void);
void     cpu_stop(void);

#define FORCE_SERVICE do { next_ev = 0; } while (0)

static inline uint8_t rd8(uint32_t a) {
    a &= 0xFFFFFF;
    if (a < 0x400000) return rom[a];
    if (a >= 0xE00000) return ram[a & 0xFFFF];
    return bus_rd8(a);
}
static inline uint16_t rd16(uint32_t a) {
    a &= 0xFFFFFF;
    if (a < 0x400000) return (uint16_t)((rom[a] << 8) | rom[a + 1]);
    if (a >= 0xE00000) { a &= 0xFFFF; return (uint16_t)((ram[a] << 8) | ram[(a + 1) & 0xFFFF]); }
    return bus_rd16(a);
}
static inline uint32_t rd32(uint32_t a) {
    return ((uint32_t)rd16(a) << 16) | rd16(a + 2);
}
static inline void wr8(uint32_t a, uint32_t v) {
    a &= 0xFFFFFF;
    if (a >= 0xE00000) { ram[a & 0xFFFF] = (uint8_t)v; return; }
    bus_wr8(a, v);
}
static inline void wr16(uint32_t a, uint32_t v) {
    a &= 0xFFFFFF;
    if (a >= 0xE00000) { a &= 0xFFFF; ram[a] = (uint8_t)(v >> 8); ram[(a + 1) & 0xFFFF] = (uint8_t)v; return; }
    bus_wr16(a, v);
}
static inline void wr32(uint32_t a, uint32_t v) {
    wr16(a, v >> 16);
    wr16(a + 2, v & 0xFFFF);
}

/* ---- status register -------------------------------------------------- */
static inline uint32_t get_ccr(void) {
    return (fX << 4) | (fN << 3) | (fZ << 2) | (fV << 1) | fC;
}
static inline void set_ccr(uint32_t v) {
    fX = (v >> 4) & 1; fN = (v >> 3) & 1; fZ = (v >> 2) & 1; fV = (v >> 1) & 1; fC = v & 1;
}
static inline uint32_t get_sr(void) { return sr_sys | get_ccr(); }
static inline void set_sr(uint32_t v) { sr_sys = (uint16_t)(v & 0xA700); set_ccr(v); }

/* ---- flag helpers ------------------------------------------------------ */
static inline uint32_t sz_mask(int sz) { return sz == 1 ? 0xFFu : sz == 2 ? 0xFFFFu : 0xFFFFFFFFu; }
static inline uint32_t sz_msb(int sz)  { return sz == 1 ? 0x80u : sz == 2 ? 0x8000u : 0x80000000u; }

static inline void f_logic(uint32_t r, int sz) {
    r &= sz_mask(sz);
    fN = (r & sz_msb(sz)) != 0; fZ = r == 0; fV = fC = 0;
}
static inline void f_move(uint32_t r, int sz) { f_logic(r, sz); }

static inline uint32_t f_add(uint32_t s, uint32_t d, int sz) {
    uint32_t m = sz_mask(sz), b = sz_msb(sz);
    s &= m; d &= m;
    uint64_t t = (uint64_t)s + d;
    uint32_t r = (uint32_t)t & m;
    fC = fX = t > m;
    fV = ((s ^ r) & (d ^ r) & b) != 0;
    fN = (r & b) != 0; fZ = r == 0;
    return r;
}
static inline uint32_t f_sub(uint32_t s, uint32_t d, int sz) { /* d - s */
    uint32_t m = sz_mask(sz), b = sz_msb(sz);
    s &= m; d &= m;
    uint32_t r = (d - s) & m;
    fC = fX = s > d;
    fV = ((s ^ d) & (r ^ d) & b) != 0;
    fN = (r & b) != 0; fZ = r == 0;
    return r;
}
static inline void f_cmp(uint32_t s, uint32_t d, int sz) {
    uint32_t m = sz_mask(sz), b = sz_msb(sz);
    s &= m; d &= m;
    uint32_t r = (d - s) & m;
    fC = s > d;
    fV = ((s ^ d) & (r ^ d) & b) != 0;
    fN = (r & b) != 0; fZ = r == 0;
}
static inline uint32_t f_addx(uint32_t s, uint32_t d, int sz) {
    uint32_t m = sz_mask(sz), b = sz_msb(sz);
    s &= m; d &= m;
    uint64_t t = (uint64_t)s + d + fX;
    uint32_t r = (uint32_t)t & m;
    fC = fX = t > m;
    fV = ((s ^ r) & (d ^ r) & b) != 0;
    fN = (r & b) != 0;
    if (r) fZ = 0;
    return r;
}
static inline uint32_t f_subx(uint32_t s, uint32_t d, int sz) {
    uint32_t m = sz_mask(sz), b = sz_msb(sz);
    s &= m; d &= m;
    uint32_t r = (d - s - fX) & m;
    fC = fX = ((uint64_t)s + fX) > d;
    fV = ((s ^ d) & (r ^ d) & b) != 0;
    fN = (r & b) != 0;
    if (r) fZ = 0;
    return r;
}

static inline uint32_t f_shift(int type, int left, int sz, uint32_t v, uint32_t cnt) {
    uint32_t m = sz_mask(sz), b = sz_msb(sz);
    uint32_t r = v & m;
    uint32_t c = 0, ovf = 0;
    if (cnt == 0) {
        fC = (type == 2) ? fX : 0;
        fV = 0; fN = (r & b) != 0; fZ = r == 0;
        return r;
    }
    switch (type) {
    case 0:
        if (left) {
            for (uint32_t i = 0; i < cnt; i++) {
                c = (r & b) != 0;
                uint32_t nr = (r << 1) & m;
                if ((r ^ nr) & b) ovf = 1;
                r = nr;
            }
            fX = fC = c; fV = ovf;
        } else {
            for (uint32_t i = 0; i < cnt; i++) { c = r & 1; r = (r >> 1) | (r & b); }
            fX = fC = c; fV = 0;
        }
        break;
    case 1:
        for (uint32_t i = 0; i < cnt; i++) {
            if (left) { c = (r & b) != 0; r = (r << 1) & m; }
            else      { c = r & 1; r >>= 1; }
        }
        fX = fC = c; fV = 0;
        break;
    case 2:
        for (uint32_t i = 0; i < cnt; i++) {
            if (left) { c = (r & b) != 0; r = ((r << 1) & m) | fX; }
            else      { c = r & 1; r = (r >> 1) | (fX ? b : 0); }
            fX = c;
        }
        fC = fX; fV = 0;
        break;
    default:
        for (uint32_t i = 0; i < cnt; i++) {
            if (left) { c = (r & b) != 0; r = ((r << 1) | c) & m; }
            else      { c = r & 1; r = (r >> 1) | (c ? b : 0); }
        }
        fC = c; fV = 0;
        break;
    }
    fN = (r & b) != 0; fZ = r == 0;
    return r;
}

static inline uint32_t f_mulu(uint32_t d, uint32_t s) {
    uint32_t r = (d & 0xFFFF) * (s & 0xFFFF);
    fN = r >> 31; fZ = r == 0; fV = fC = 0;
    return r;
}
static inline uint32_t f_muls(uint32_t d, uint32_t s) {
    int32_t r = (int32_t)(int16_t)d * (int32_t)(int16_t)s;
    fN = (uint32_t)r >> 31; fZ = r == 0; fV = fC = 0;
    return (uint32_t)r;
}
static inline uint32_t f_divu(uint32_t d, uint32_t s) {
    s &= 0xFFFF;
    if (!s) { cpu_div0(); return d; }
    uint32_t q = d / s, rem = d % s;
    if (q > 0xFFFF) { fV = 1; fC = 0; fN = 1; return d; }
    fN = (q >> 15) & 1; fZ = q == 0; fV = fC = 0;
    return (rem << 16) | q;
}
static inline uint32_t f_divs(uint32_t d, uint32_t s) {
    int32_t sd = (int32_t)d, ss = (int16_t)s;
    if (!ss) { cpu_div0(); return d; }
    int64_t q = (int64_t)sd / ss;
    int32_t rem = sd % ss;
    if (q > 32767 || q < -32768) { fV = 1; fC = 0; fN = 1; return d; }
    fN = (q < 0); fZ = q == 0; fV = fC = 0;
    return ((uint32_t)rem << 16) | ((uint32_t)q & 0xFFFF);
}

/* ---- widescreen support (see tools/patches_rev00.txt) -------------------- */
extern int wide_ext;     /* extra pixels of level graphics kept on each side of the 320 px picture (multiple of 16) */
extern int wide_cull;    /* extra pixels objects are still drawn on each side (current picture) */
extern int opl_ext;      /* extra pixels (multiple of 128) of the object spawn window on each side */
void hook_obj_begin(uint32_t a0, int sprite_index);
void hook_obj_pos(uint32_t a0, int x, int y);
extern int sprites_max;  /* sprite limit (80 on hardware) */
extern int spram_active; /* BuildSprites ran: the next sprite table DMA comes from extra sprite RAM */
extern int ss_m, ss_xext;/* special stage: grid size and extra on-screen range */
#define ss_base ((uint32_t)(0x10000 - (ss_m - 1) * 12) & 0xFFFFu)
void wide_plane(int on); /* the next nametable writes belong to the 128 tile wide level planes */
static inline void wide_x5(void) {
    int16_t v = (int16_t)D[5];
    if (v == -16) v = (int16_t)(-16 - wide_ext);
    else if (v == 320) v = (int16_t)(320 + wide_ext);
    else if (v == 0) v = (int16_t)(-16 - wide_ext);
    D[5] = (uint32_t)(int32_t)v;
}
static inline void wide_nblk(void) {          /* strip length: full 512 px / one screen -> wide strip */
    uint32_t n = D[6] & 0xFFFFu;
    if (n == 21 || n == 31) D[6] = (D[6] & ~0xFFFFu) | (uint32_t)((320 + 32 + 2 * wide_ext) / 16 - 1);
}

#ifdef __cplusplus
}
#endif
