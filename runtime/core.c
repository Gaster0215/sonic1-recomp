/* CPU state, dispatcher, interrupts, memory map and I/O */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "m68k.h"
#include "vdp.h"
#include "host.h"
#include "audio.h"

uint32_t D[8], A[8];
uint8_t fN, fZ, fV, fC, fX;
uint16_t sr_sys = 0x2700;
uint32_t usp_reg;
uint32_t cyc, next_ev;
uint8_t *rom;
uint32_t rom_size;
uint8_t ram[0x10000];
uint8_t z80ram[0x2000];
uint8_t pad_buttons[2];                 /* bit0 up,1 down,2 left,3 right,4 B,5 C,6 A,7 start (1 = pressed) */
static uint8_t pad_data[3], pad_ctrl[3];
static int quit_req;
uint64_t tick_count;

extern uint32_t (*const chunk_table[])(uint32_t);

/* ---- bus -------------------------------------------------------------------- */
static uint8_t pad_read(int n) {
    uint8_t b = pad_buttons[n];
    uint8_t th = pad_data[n] & 0x40;
    uint8_t v;
    if (th) v = 0x40 | (~b & 0x0F) | ((~b >> 0) & 0x30 & ~0x0F);  /* placeholder, fixed below */
    if (th) {
        v = 0x40 | (~b & 0x0F) | (((~b >> 4) & 3) << 4);          /* U D L R B C */
    } else {
        v = (~b & 3) | (((~b >> 6) & 3) << 4);                      /* U D 0 0 A Start */
    }
    return v;
}

uint8_t spram[0x10000];                       /* extra sprite RAM at 0x800000 (more than 80 sprites) */
uint8_t bus_rd8(uint32_t a) {
    a &= 0xFFFFFF;
    if ((a >> 16) == 0x80) return spram[a & 0xFFFF];
    if (a >= 0xA04000 && a < 0xA06000) return 0;   /* YM2612 status: never busy */
    if (a >= 0xA00000 && a < 0xA10000) return z80ram[a & 0x1FFF];
    if (a >= 0xA10000 && a < 0xA10020) {
        switch ((a & 0x1F) | 1) {
        case 0x01: return 0xA0;
        case 0x03: return pad_read(0);
        case 0x05: return pad_read(1);
        case 0x07: return 0x7F;
        case 0x09: return pad_ctrl[0];
        case 0x0B: return pad_ctrl[1];
        case 0x0D: return pad_ctrl[2];
        }
        return 0;
    }
    if (a == 0xA11100) return z80_bus_granted() ? 0 : 1;   /* bit 0: 0 = bus granted to the 68000 */
    if (a == 0xA11101) return 0;
    if (a >= 0xC00000 && a < 0xC00010) {
        uint16_t v = bus_rd16(a & ~1u);
        return (a & 1) ? (v & 0xFF) : (v >> 8);
    }
    return 0xFF;
}

uint16_t bus_rd16(uint32_t a) {
    a &= 0xFFFFFE;
    if (a >= 0xC00000 && a < 0xC00010) {
        switch (a & 0xC) {
        case 0: return vdp_read_data();
        case 4: return vdp_read_ctrl();
        case 8: return vdp_read_hv();
        }
    }
    if (a >= 0xA04000 && a < 0xA06000) return 0;
    if (a >= 0xA00000 && a < 0xA10000) return (z80ram[a & 0x1FFF] << 8) | z80ram[a & 0x1FFF];
    if (a == 0xA11100) return z80_bus_granted() ? 0 : 0x100;
    return (uint16_t)((bus_rd8(a) << 8) | bus_rd8(a + 1));
}

void bus_wr8(uint32_t a, uint32_t v) {
    a &= 0xFFFFFF;
    v &= 0xFF;
    if ((a >> 16) == 0x80) { spram[a & 0xFFFF] = (uint8_t)v; return; }
    if (a >= 0xA04000 && a < 0xA06000) { ym_write(a & 3, (uint8_t)v); return; }
    if (a >= 0xA00000 && a < 0xA10000) { z80ram[a & 0x1FFF] = (uint8_t)v; return; }
    if (a == 0xA11100) { z80_busreq(v & 1); return; }
    if (a == 0xA11200) { z80_reset_line(v & 1); return; }
    if (a >= 0xC00010 && a < 0xC00018) { if (a & 1) psg_write((uint8_t)v); return; }
    if (a >= 0xA10000 && a < 0xA10020) {
        switch ((a & 0x1F) | 1) {
        case 0x03: pad_data[0] = v; break;
        case 0x05: pad_data[1] = v; break;
        case 0x07: pad_data[2] = v; break;
        case 0x09: pad_ctrl[0] = v; break;
        case 0x0B: pad_ctrl[1] = v; break;
        case 0x0D: pad_ctrl[2] = v; break;
        }
        return;
    }
    if (a >= 0xC00000 && a < 0xC00010) { bus_wr16(a & ~1u, (v << 8) | v); return; }
    /* PSG (C00011), Z80 bus/reset, TMSS and the rest are ignored */
}

void bus_wr16(uint32_t a, uint32_t v) {
    a &= 0xFFFFFE;
    if (a >= 0xC00000 && a < 0xC00010) {
        if ((a & 0xC) == 0) vdp_write_data((uint16_t)v);
        else if ((a & 0xC) == 4) vdp_write_ctrl((uint16_t)v);
        return;
    }
    if (a >= 0xA04000 && a < 0xA06000) { ym_write(a & 3, (uint8_t)(v >> 8)); return; }
    if (a >= 0xA00000 && a < 0xA10000) { z80ram[a & 0x1FFF] = (uint8_t)(v >> 8); return; }
    if (a == 0xA11100) { z80_busreq((v >> 8) & 1); return; }
    if (a == 0xA11200) { z80_reset_line((v >> 8) & 1); return; }
    if (a >= 0xC00010 && a < 0xC00018) { psg_write((uint8_t)v); return; }
    bus_wr8(a, v >> 8);
    bus_wr8(a + 1, v & 0xFF);
}

/* ---- error paths -------------------------------------------------------------- */
uint32_t cpu_miss(uint32_t pc) {
    FILE *f = fopen("missing_pcs.txt", "a");
    if (f) { fprintf(f, "%06X\n", pc & 0xFFFFFF); fclose(f); }
    fprintf(stderr, "recomp: execution reached %06X which was not translated (tick %llu)\n", pc & 0xFFFFFF, (unsigned long long)tick_count);
    fprintf(stderr, "        add it to seeds.txt and rebuild\n");
    exit(3);
}
void cpu_unsupported(uint32_t pc, const char *what) {
    fprintf(stderr, "recomp: unsupported instruction (%s) at %06X\n", what, pc);
    exit(4);
}
void cpu_div0(void) { fprintf(stderr, "recomp: divide by zero\n"); }
void cpu_stop(void) {}

/* ---- events and interrupts ---------------------------------------------------- */
static int ev_line = 1;
static int vint_pend, hint_pend;

static uint32_t take_irq(uint32_t pc, int level, int vec) {
    A[7] -= 4; wr32(A[7], pc);
    A[7] -= 2; wr16(A[7], get_sr());
    sr_sys = (uint16_t)((sr_sys & ~0x0700) | (level << 8) | 0x2000);
    cyc += 44;
    return rd32(vec * 4);
}

uint32_t dbg_pc; static int dbg_n, dbg_trace, dbg_done = 1;
static uint32_t service(uint32_t pc) {
    dbg_pc = pc;
    while ((uint64_t)ev_line * LINE_CYC <= cyc) {
        int L = ev_line;
        if (L >= FRAME_LINES) {
            cyc -= FRAME_LINES * LINE_CYC;
            ev_line = 1;
            vdp_reset_frame();
            if (vdp_line_event(0) & 1) hint_pend = 1;
            continue;
        }
        int ev = vdp_line_event(L);
        if (ev & 1) hint_pend = 1;
        if (ev & 2) {
            if (vdp_vint_enabled()) vint_pend = 1;
            tick_count++;
            host_frame(vdp_take_snapshot());
        }
        ev_line++;
    }
    int mask = (sr_sys >> 8) & 7;
    if (vint_pend && mask < 6) { vint_pend = 0; pc = take_irq(pc, 6, 30); }
    else if (hint_pend && mask < 4) { hint_pend = 0; pc = take_irq(pc, 4, 28); }
    next_ev = (uint32_t)ev_line * LINE_CYC;
    return pc;
}

void cpu_quit(void) { quit_req = 1; }

void cpu_run(void) {
    dbg_trace = getenv("S1_PCS") != NULL;
    uint32_t pc = rd32(4);
    A[7] = rd32(0);
    sr_sys = 0x2700;
    next_ev = 0;
    while (!quit_req) {
        if (cyc >= next_ev) pc = service(pc);
        { static uint32_t hist[32]; static int hi; hist[hi++ & 31] = pc; if (pc >= 0x72700 && !dbg_done) { dbg_done = 1; for (int k = 0; k < 32; k++) fprintf(stderr, "%06X ", hist[(hi + k) & 31]); fprintf(stderr, "\n"); } }
        if (dbg_trace && tick_count >= 100 && dbg_n < 60) { fprintf(stderr, "%06X ", pc); dbg_n++; }
        uint32_t (*fn)(uint32_t) = chunk_table[(pc & 0xFFFFFF) >> 11];
        pc = fn ? fn(pc) : cpu_miss(pc);
    }
}
