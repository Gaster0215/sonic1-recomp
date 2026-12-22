#pragma once
#include <stdint.h>
#include "vdp.h"
void host_frame(Snapshot *s);
void cpu_run(void);
void cpu_quit(void);
extern uint8_t pad_buttons[2];
extern uint64_t tick_count;
