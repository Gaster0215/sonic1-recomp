#pragma once
#include <stdint.h>

#define LINE_CYC 488
#define FRAME_LINES 262
#define ACTIVE_LINES 224
#define MAX_LINES 240

typedef struct {
    uint8_t  reg[24];
    uint16_t cram[64];
    uint16_t vsram[40];
} LineState;

#define SPR_N 128                  /* sprites the emulation can show (hardware: 80) */

typedef struct {
    uint8_t   vram[0x10000];
    LineState line[MAX_LINES];
    int       nlines;
    uint16_t  spr_owner[SPR_N];     /* owner object (RAM address) of each sprite slot, 0 = unknown */
    /* object screen positions recorded while sprites were built, indexed by owner slot */
    struct { uint16_t id, x, y; uint8_t valid; } obj[0x40 * 1];
} Frame;

/* object table used for interpolation: key = (owner - OBJ_BASE) / OBJ_SIZE */
#define OBJ_BASE 0xD000
#define OBJ_SIZE 0x40
#define OBJ_COUNT 0x80          /* object RAM D000-EFFF = 128 slots */

typedef struct {
    int      valid[OBJ_COUNT];
    uint16_t id[OBJ_COUNT];
    int16_t  x[OBJ_COUNT], y[OBJ_COUNT];
} ObjPos;

typedef struct {
    Frame    f;
    ObjPos   op;
    uint8_t  spr_tab[SPR_N * 8]; /* full sprite table when the game builds more than 80 sprites */
    int      spr_ext;
    uint8_t  wide[2][0x2000];    /* 128x32 tile level planes (0 = foreground, 1 = background), see wide_plane() */
    uint8_t  mode;               /* game mode (v_gamemode & 0x7F) when the frame was taken */
    uint8_t  wide_on[2];         /* plane holds a wide level plane (otherwise it lives in VRAM as usual) */
} Snapshot;

void vdp_init(void);
void vdp_reset_frame(void);
uint16_t vdp_read_data(void);
uint16_t vdp_read_ctrl(void);
uint16_t vdp_read_hv(void);
void vdp_write_data(uint16_t v);
void vdp_write_ctrl(uint16_t v);
void vdp_sync(void);                   /* snapshot lines whose end has passed */
void vdp_ram_dma_tag(uint32_t src, uint32_t dst, uint32_t bytes);

/* events (called from cpu.c) */
int  vdp_line_event(int line);         /* returns bitmask: 1 = hint, 2 = vint */
int  vdp_hint_enabled(void);
int  vdp_vint_enabled(void);

/* frames */
extern Snapshot *vdp_cur;              /* frame being built */
Snapshot *vdp_take_snapshot(void);     /* called at start of vblank */

/* renderer */
extern int view_ex;                    /* extra pixels left and right of the 320 px picture */
void render_frame(const Snapshot *prev, const Snapshot *cur, float alpha, uint32_t *out, int w, int h);

/* hooks recorded by recompiled code */
