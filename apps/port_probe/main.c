/* SPDX-License-Identifier: MIT */
/* Emulator-only proof that Moth's portable sequencer code runs on both M7 boards. */
#include "hal_board.h"
#include "scales.h"
#include <stdint.h>

int main(void)
{
    const hal_board_info_t *board = hal_board_info();
    volatile uint32_t *marker = (volatile uint32_t *)0x20000000u;
    seq_scale_t major;
    seq_scale_init(&major, 0, 0);
    marker[0] = 0x4D4F5448u; /* MOTH */
    marker[1] = (uint32_t)board->id;
    marker[2] = board->app_origin;
    marker[3] = board->ext_ram_base;
    marker[4] = (uint32_t)seq_scale_quantise(&major, 61);
    for (;;) { }
}
