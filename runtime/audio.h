#pragma once
#include <stdint.h>

#define AUDIO_RATE 53267            /* YM2612 native rate: 7670454 / 144 */

void audio_init(void);
void audio_frame(void);                         /* generate one logic tick worth of samples (called at vblank) */

/* chip access from the 68000 bus */
void ym_write(int port_a0, uint8_t v);          /* a0 = low 2 address bits (0 addr1, 1 data1, 2 addr2, 3 data2) */
void psg_write(uint8_t v);

/* Z80 control (A11100 / A11200) */
void z80_busreq(int req);
int  z80_bus_granted(void);
void z80_reset_line(int released);

/* sample sink: 16-bit stereo interleaved */
extern void (*audio_sink)(const int16_t *lr, int frames);
