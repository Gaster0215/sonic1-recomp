/* Mega Drive VDP: ports, DMA, per-line state capture and a software renderer
   that can draw an arbitrary-width picture and interpolate between ticks. */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "m68k.h"
#include "vdp.h"

#define OBJ_COUNT_N OBJ_COUNT

static struct {
    uint8_t  reg[24];
    uint8_t  vram[0x10000];
    uint16_t cram[64];
    uint16_t vsram[64];
    uint16_t addr, code, cmd1;
    int      pending;
    int      fill_pending;
    uint16_t read_buf;
} V;

static int snap_line;                     /* next line to snapshot */
static Snapshot live;                     /* per-line states of the frame being generated */
static Snapshot pool[4];
static int pool_i;
static uint16_t ram_owner[SPR_N], vram_owner[SPR_N];
static ObjPos ram_op, vram_op;
static uint32_t cur_owner_slot;
static int hcnt;
Snapshot *vdp_cur = &live;
int view_ex = 0;

/* ---- wide level planes -------------------------------------------------------------------
 * The patched level drawing code (tools/patches_rev00.txt) uses 128 tile wide planes.  Real VRAM
 * cannot hold two of those, so the nametable writes made while wide_plane(1) is active are
 * redirected into shadow buffers: addresses C000-DFFF = foreground, E000-FFFF = background.     */
int wide_ext = 64, wide_cull = 0, opl_ext = 0;
int sprites_max = 80, spram_active = 0, ss_m = 16, ss_xext = 0;
static uint8_t wide_buf[2][0x2000];
static uint8_t wide_valid[2];
extern uint8_t spram[0x10000];
static uint8_t spr_ext_tab[SPR_N * 8];
static int spr_ext_on, spr_idle;

static int wide_writing;
void wide_plane(int on) { wide_writing = on; }

#define SPR_TABLE_ADDR() (((V.reg[5] & 0x7F) << 9))

void vdp_init(void) {
    memset(&V, 0, sizeof V);
    memset(&live, 0, sizeof live);
    snap_line = 0;
}

void vdp_reset_frame(void) { snap_line = 0; }

/* ---- per line capture ------------------------------------------------------- */
void vdp_sync(void) {
    int now = cyc / LINE_CYC;
    if (now > ACTIVE_LINES) now = ACTIVE_LINES;
    while (snap_line < now) {
        LineState *L = &live.f.line[snap_line];
        memcpy(L->reg, V.reg, 24);
        memcpy(L->cram, V.cram, sizeof L->cram);
        memcpy(L->vsram, V.vsram, 80);
        snap_line++;
    }
}

int vdp_hint_enabled(void) { return (V.reg[0] & 0x10) != 0; }
int vdp_vint_enabled(void) { return (V.reg[1] & 0x20) != 0; }

int vdp_line_event(int line) {
    int ev = 0;
    if (line < ACTIVE_LINES) {
        if (hcnt == 0) { hcnt = V.reg[10]; if (vdp_hint_enabled()) ev |= 1; }
        else hcnt--;
    } else if (line == ACTIVE_LINES) {
        hcnt = V.reg[10];
        ev |= 2;
    } else {
        hcnt = V.reg[10];
    }
    return ev;
}

Snapshot *vdp_take_snapshot(void) {
    vdp_sync();
    Snapshot *s = &pool[pool_i++ & 3];
    memcpy(s->f.line, live.f.line, sizeof s->f.line);
    memcpy(s->f.vram, V.vram, sizeof V.vram);
    memcpy(s->spr_tab, spr_ext_tab, sizeof spr_ext_tab); s->spr_ext = spr_ext_on;
    s->f.nlines = ACTIVE_LINES;
    for (int i = 0; i < SPR_N; i++) s->f.spr_owner[i] = vram_owner[i];
    s->op = vram_op;
    /* a change of game mode throws the wide planes away (the next screen draws its own planes) */
    static int last_mode = -1;
    int mode = rd8(0xFFF600) & 0x7F;
    if (mode != last_mode) { last_mode = mode; memset(wide_buf, 0, sizeof wide_buf); wide_valid[0] = wide_valid[1] = 0; }
    memcpy(s->wide, wide_buf, sizeof wide_buf);
    s->mode = (uint8_t)mode;
    s->wide_on[0] = wide_valid[0]; s->wide_on[1] = wide_valid[1];
    return s;
}

/* ---- hooks ---------------------------------------------------------------------- */
void hook_obj_begin(uint32_t a0, int idx) {
    a0 &= 0xFFFF;
    if (a0 < 0xD000 || a0 >= 0xF000) { cur_owner_slot = 0; }
    else cur_owner_slot = (a0 - OBJ_BASE) / OBJ_SIZE + 1;
    if (idx < 0) { for (int i = 0; i < SPR_N; i++) ram_owner[i] = 0; memset(&ram_op, 0, sizeof ram_op); return; }
    for (int i = idx; i < SPR_N; i++) ram_owner[i] = (uint16_t)cur_owner_slot;
}
void hook_obj_pos(uint32_t a0, int x, int y) {
    a0 &= 0xFFFF;
    if (!cur_owner_slot) return;
    int s = cur_owner_slot - 1;
    if (s >= OBJ_COUNT_N) return;
    ram_op.valid[s] = 1;
    ram_op.id[s] = rd8(0xFF0000 | a0);
    ram_op.x[s] = (int16_t)x; ram_op.y[s] = (int16_t)y;
}

/* ---- memory writes ---------------------------------------------------------------- */
static void vram_wr16(uint16_t a, uint16_t v) {
    if (a & 1) { V.vram[a] = (uint8_t)v; V.vram[a ^ 1] = v >> 8; }
    else { V.vram[a] = v >> 8; V.vram[a + 1] = (uint8_t)v; }
}

static void data_write(uint16_t v) {
    switch (V.code & 0xF) {
    case 1:
        if (wide_writing && V.addr >= 0xC000) {
            int k = V.addr >= 0xE000;
            uint16_t o = (uint16_t)((V.addr - (k ? 0xE000 : 0xC000)) & 0x1FFE);
            wide_buf[k][o] = v >> 8; wide_buf[k][o + 1] = (uint8_t)v;
            wide_valid[k] = 1;
        } else vram_wr16(V.addr, v);
        break;
    case 3: vdp_sync(); V.cram[(V.addr >> 1) & 63] = v & 0x0EEE; break;
    case 5: vdp_sync(); V.vsram[(V.addr >> 1) % 40] = v & 0x7FF; break;
    default: break;
    }
    V.addr += V.reg[15];
}

void vdp_write_data(uint16_t v) {
    V.pending = 0;
    if (V.fill_pending) {
        V.fill_pending = 0;
        uint32_t len = V.reg[19] | (V.reg[20] << 8);
        if (!len) len = 0x10000;
        vram_wr16(V.addr, v);
        V.addr += V.reg[15];
        uint8_t hi = v >> 8;
        while (len--) { V.vram[V.addr ^ 1] = hi; V.addr += V.reg[15]; }
        V.reg[19] = V.reg[20] = 0;
        return;
    }
    data_write(v);
}

static void run_dma(void) {
    uint32_t len = V.reg[19] | (V.reg[20] << 8);
    uint32_t src = ((V.reg[21] | (V.reg[22] << 8) | ((V.reg[23] & 0x7F) << 16)) << 1);
    int mode = V.reg[23] >> 6;
    if (mode < 2) {
        if (!len) len = 0x10000;
        if ((V.code & 0xF) == 1 && src == 0xFFF800 && spr_ext_on && !spram_active) {
            /* no BuildSprites this frame: paused, or the first frame after unpausing -> show the last table again */
            if (rd16(0xFFF63A) != 0) spr_idle = 0; else if (spr_idle < 2) spr_idle++; else spr_ext_on = 0;
            if (spr_ext_on) spram_active = 1;
        } else if (spram_active) spr_idle = 0;
        if (spram_active && (V.code & 0xF) == 1 && src == 0xFFF800 && len == 0x140 && (V.addr & ~0x1FF) == (uint16_t)SPR_TABLE_ADDR()) {
            /* BuildSprites wrote the table into the extra sprite RAM: DMA that instead (more than 80 sprites) */
            spram_active = 0;   /* (while paused BuildSprites does not run: the last table in sprite RAM is simply shown again) */
            src = 0x800000;
            /* VRAM only has room for the usual 80 entries (the lives counter art sits right behind them),
               the full table is kept on the side for the renderer */
            memcpy(spr_ext_tab, spram, (size_t)sprites_max * 8);
            spr_ext_on = 1;
        } else if ((V.code & 0xF) == 1 && (V.addr & ~0x1FF) == (uint16_t)SPR_TABLE_ADDR() && src != 0x800000) spr_ext_on = 0;
        if ((V.code & 0xF) == 1 && (src >= 0xE00000 || src == 0x800000) && (V.addr & ~0x1FF) == (uint16_t)SPR_TABLE_ADDR() ) {
            /* sprite table upload: remember who owns which sprite */
            memcpy(vram_owner, ram_owner, sizeof vram_owner);
            vram_op = ram_op;
        }
        for (uint32_t i = 0; i < len; i++) {
            uint16_t v = rd16(src);
            data_write(v);
            src += 2;
            src = (src & 0xFE0000) | (src & 0x1FFFF);
        }
        uint32_t s = src >> 1;
        V.reg[21] = s & 0xFF; V.reg[22] = (s >> 8) & 0xFF; V.reg[23] = (V.reg[23] & 0x80) | ((s >> 16) & 0x7F);
        V.reg[19] = V.reg[20] = 0;
    } else if (mode == 2) {
        V.fill_pending = 1;
    } else {
        if (!len) len = 0x10000;
        uint16_t s = V.reg[21] | (V.reg[22] << 8);
        while (len--) { V.vram[V.addr] = V.vram[s]; s++; V.addr += V.reg[15]; }
    }
}

void vdp_write_ctrl(uint16_t v) {
    if (V.pending) {
        V.pending = 0;
        V.addr = (V.cmd1 & 0x3FFF) | ((v & 3) << 14);
        V.code = ((V.cmd1 >> 14) & 3) | ((v >> 2) & 0x3C);
        if ((V.code & 0x20) && (V.reg[1] & 0x10)) run_dma();
        return;
    }
    if ((v & 0xC000) == 0x8000) {
        int r = (v >> 8) & 0x1F;
        if (r < 24) {
            vdp_sync();
            V.reg[r] = (uint8_t)v;
        }
        V.code = 0;
        return;
    }
    V.cmd1 = v;
    V.pending = 1;
    V.addr = (V.addr & 0xC000) | (v & 0x3FFF);
    V.code = (V.code & 0x3C) | ((v >> 14) & 3);
}

uint16_t vdp_read_data(void) {
    uint16_t r = 0;
    V.pending = 0;
    switch (V.code & 0xF) {
    case 0: r = (V.vram[V.addr & ~1] << 8) | V.vram[(V.addr & ~1) + 1]; break;
    case 8: r = V.cram[(V.addr >> 1) & 63]; break;
    case 4: r = V.vsram[(V.addr >> 1) % 40]; break;
    }
    V.addr += V.reg[15];
    return r;
}

uint16_t vdp_read_ctrl(void) {
    V.pending = 0;
    int line = cyc / LINE_CYC;
    int inl = cyc % LINE_CYC;
    uint16_t s = 0x3400;                  /* fifo empty */
    if (line >= ACTIVE_LINES) s |= 8;
    if (inl > 400) s |= 4;
    return s;
}

uint16_t vdp_read_hv(void) {
    int line = cyc / LINE_CYC;
    int h = ((cyc % LINE_CYC) * 170 / LINE_CYC) & 0xFF;
    return (uint16_t)(((line > 0xEA ? line + 0xA5 : line) << 8) | h);
}

/* ===================================================================================
 *  Renderer
 * =================================================================================== */
static const uint8_t lvl[8] = { 0, 36, 73, 109, 146, 182, 219, 255 };
static uint32_t cram_rgb(uint16_t c) {
    return 0xFF000000u | (lvl[(c >> 1) & 7] << 16) | (lvl[(c >> 5) & 7] << 8) | lvl[(c >> 9) & 7];
}
static inline int be16(const uint8_t *p) { return (p[0] << 8) | p[1]; }

static int lerp_wrap(int p, int c, float alpha, int mod, int thr) {
    int d = ((c - p + mod / 2) & (mod - 1)) - mod / 2;
    if (d > thr || d < -thr) return c;
    return c - (int)((1.0f - alpha) * d + (d >= 0 ? 0.5f : -0.5f));
}

typedef struct { int x, y, w, h, tile, pal, pri, hf, vf; } Spr;

static int plane_px(const uint8_t *vram, const uint8_t *wide, int base, int pw, int ph, int px, int py, int *pri) {
    int cx = (px >> 3) & (pw - 1), cy = (py >> 3) & (ph - 1);
    int e = wide ? be16(&wide[(cy * pw + cx) * 2]) : be16(&vram[(base + (cy * pw + cx) * 2) & 0xFFFF]);
    int row = py & 7, col = px & 7;
    if (e & 0x1000) row = 7 - row;
    if (e & 0x0800) col = 7 - col;
    uint8_t b = vram[((e & 0x7FF) * 32 + row * 4 + (col >> 1)) & 0xFFFF];
    int idx = (col & 1) ? (b & 15) : (b >> 4);
    *pri = e >> 15;
    return idx ? (((e >> 13) & 3) * 16 + idx) : 0;
}

static int build_sprites(const Snapshot *prev, const Snapshot *cur, float alpha, Spr *out, int ex) {
    const uint8_t *vram = cur->f.vram;
    const uint8_t *r = cur->f.line[0].reg;
    int base = (r[5] & 0x7F) << 9;
    int n = 0, i = 0, guard = 0;
    int first_of_owner[OBJ_COUNT_N + 1];
    memset(first_of_owner, -1, sizeof first_of_owner);
    do {
        const uint8_t *e = cur->spr_ext ? &cur->spr_tab[i * 8] : &vram[(base + i * 8) & 0xFFFF];
        int w1 = be16(e + 2), w2 = be16(e + 4);
        Spr *s = &out[n++];
        s->y = (be16(e) & 0x3FF) - 128;
        s->x = (int16_t)be16(e + 6) - 128;       /* the game keeps the full 16 bit X in the table */
        s->w = ((w1 >> 10) & 3) + 1;
        s->h = ((w1 >> 8) & 3) + 1;
        s->tile = w2 & 0x7FF; s->pal = (w2 >> 13) & 3; s->pri = w2 >> 15;
        s->hf = (w2 >> 11) & 1; s->vf = (w2 >> 12) & 1;
        int ow = cur->f.spr_owner[i];
        if (prev && ow > 0 && ow <= OBJ_COUNT_N) {
            int sl = ow - 1;
            if (cur->op.valid[sl] && prev->op.valid[sl] && cur->op.id[sl] == prev->op.id[sl]) {
                int dx = cur->op.x[sl] - prev->op.x[sl], dy = cur->op.y[sl] - prev->op.y[sl];
                if (dx > -64 && dx < 64 && dy > -64 && dy < 64) {
                    s->x -= (int)((1.0f - alpha) * dx + (dx >= 0 ? 0.5f : -0.5f));
                    s->y -= (int)((1.0f - alpha) * dy + (dy >= 0 ? 0.5f : -0.5f));
                }
            }
        }
        if (ow > 0 && ow <= OBJ_COUNT_N && cur->op.valid[ow - 1] && cur->op.id[ow - 1] == 0x21)
            s->x -= ex;                      /* HUD sticks to the left edge of the wide view */
        i = e[3] & 0x7F;
    } while (i != 0 && n < SPR_N && ++guard < 200);
    return n;
}

void render_frame(const Snapshot *prev, const Snapshot *cur, float alpha, uint32_t *out, int w, int h) {
    int ex = (w - 320) / 2;
    if (prev == cur || alpha >= 1.0f) prev = NULL;
    Spr spr[SPR_N];
    int nspr = build_sprites(prev, cur, alpha, spr, ex);
    int clip = !(cur->wide_on[0] || cur->wide_on[1] || cur->mode == 0x10);   /* screens that are not wide levels only exist in the 320 px picture */
    const uint8_t *vram = cur->f.vram;
    uint8_t sbuf[1024];
    for (int y = 0; y < h; y++) {
        uint32_t *dst = out + (size_t)y * w;
        if (y >= ACTIVE_LINES) { for (int x = 0; x < w; x++) dst[x] = 0xFF000000u; continue; }
        const LineState *L = &cur->f.line[y];
        const uint8_t *r = L->reg;
        uint32_t back = cram_rgb(L->cram[r[7] & 0x3F]);
        if (!(r[1] & 0x40)) { for (int x = 0; x < w; x++) dst[x] = back; continue; }
        int pwA = (int[]){32, 64, 32, 128}[r[16] & 3], phA = (int[]){32, 64, 32, 128}[(r[16] >> 4) & 3];
        int ntA = (r[2] & 0x38) << 10, ntB = (r[4] & 7) << 13;
        int hmode = r[11] & 3;
        int hbase = (r[13] & 0x3F) << 10;
        int hi = hmode == 0 ? 0 : (hmode == 2 ? (y & ~7) : y);
        int rawA = (int16_t)be16(&vram[(hbase + hi * 4) & 0xFFFF]);      /* the game writes -camera x */
        int rawB = (int16_t)be16(&vram[(hbase + hi * 4 + 2) & 0xFFFF]);
        if (prev) {
            const LineState *P = &prev->f.line[y];
            if (P->reg[11] == r[11] && P->reg[13] == r[13]) {
                int pA = (int16_t)be16(&prev->f.vram[(hbase + hi * 4) & 0xFFFF]);
                int pB = (int16_t)be16(&prev->f.vram[(hbase + hi * 4 + 2) & 0xFFFF]);
                int dA = rawA - pA, dB = rawB - pB;
                if (dA > -64 && dA < 64) rawA -= (int)((1.0f - alpha) * dA + (dA >= 0 ? 0.5f : -0.5f));
                if (dB > -64 && dB < 64) rawB -= (int)((1.0f - alpha) * dB + (dB >= 0 ? 0.5f : -0.5f));
            }
        }
        int hsA = rawA & 0x3FF, hsB = rawB & 0x3FF;
        /* sprites for this line */
        memset(sbuf, 0, w);
        for (int si = 0; si < nspr; si++) {
            const Spr *s = &spr[si];
            int ph = s->h * 8;
            int sy = y - s->y;
            if (sy < 0 || sy >= ph) continue;
            int cy = sy >> 3, py = sy & 7;
            if (s->vf) { cy = s->h - 1 - cy; py = 7 - py; }
            for (int cx0 = 0; cx0 < s->w; cx0++) {
                int cx = s->hf ? s->w - 1 - cx0 : cx0;
                int tile = (s->tile + cx * s->h + cy) & 0x7FF;
                int x0 = s->x + cx0 * 8;
                if (x0 + 8 <= -ex || x0 >= 320 + ex) continue;
                if (clip && (x0 + 8 <= 0 || x0 >= 320)) continue;
                for (int px = 0; px < 8; px++) {
                    int xx = x0 + px + ex;
                    if (xx < 0 || xx >= w) continue;
                    if (clip && (x0 + px < 0 || x0 + px > 319)) continue;
                    if (sbuf[xx]) continue;
                    int col = s->hf ? 7 - px : px;
                    uint8_t b = vram[(tile * 32 + py * 4 + (col >> 1)) & 0xFFFF];
                    int idx = (col & 1) ? (b & 15) : (b >> 4);
                    if (idx) sbuf[xx] = (uint8_t)(0x80 | (s->pri << 6) | (s->pal * 16 + idx));
                }
            }
        }
        int vmode = (r[11] >> 2) & 1;
        for (int x = 0; x < w; x++) {
            int sx = x - ex;                       /* screen x relative to the 320 px picture */
            int col = sx < 0 ? 0 : (sx > 319 ? 319 : sx);
            int vsi = vmode ? (col >> 4) * 2 : 0;
            int vsA = L->vsram[vsi] & 0x3FF, vsB = L->vsram[vsi + 1] & 0x3FF;
            if (prev) {
                const LineState *P = &prev->f.line[y];
                vsA = lerp_wrap(P->vsram[vsi] & 0x3FF, vsA, alpha, 1024, 64);
                vsB = lerp_wrap(P->vsram[vsi + 1] & 0x3FF, vsB, alpha, 1024, 64);
            }
            int pb, pa;
            int cb, ca;
            if (cur->wide_on[1]) { if (sx - rawB < 0) { cb = 0; pb = 0; } else cb = plane_px(vram, cur->wide[1], 0, 128, 32, sx - hsB, y + vsB, &pb); }
            else if ((sx < 0 || sx > 319) && cur->mode != 0x10) { cb = 0; pb = 0; }   /* ordinary planes only exist in the 320 px picture (the special stage's background wraps seamlessly) */
            else cb = plane_px(vram, NULL, ntB, pwA, phA, sx - hsB, y + vsB, &pb);
            if (cur->wide_on[0]) { if (sx - rawA < 0) { ca = 0; pa = 0; } else ca = plane_px(vram, cur->wide[0], 0, 128, 32, sx - hsA, y + vsA, &pa); }
            else if ((sx < 0 || sx > 319) && cur->mode != 0x10) { ca = 0; pa = 0; }
            else ca = plane_px(vram, NULL, ntA, pwA, phA, sx - hsA, y + vsA, &pa);
            int c = 0;
            int sp = sbuf[x];
            int cs = sp & 0x3F, ps = (sp >> 6) & 1;
            if (cb && !pb) c = cb;
            if (ca && !pa) c = ca;
            if (sp && !ps) c = cs;
            if (cb && pb) c = cb;
            if (ca && pa) c = ca;
            if (sp && ps) c = cs;
            dst[x] = c ? cram_rgb(L->cram[c]) : back;
        }
    }
}
