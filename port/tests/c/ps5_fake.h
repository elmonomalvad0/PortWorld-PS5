// The imitated console's state that t_ps5_layer.c scripts and reads back (ps5_fake.c).
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>

typedef struct {   // a pad sample as the console writes it (120 bytes; sdl_ps5.c's struct pad_sample)
    uint32_t buttons;
    uint8_t left_x, left_y, right_x, right_y, l2, r2;
    uint8_t reserved[66];
    int32_t connected;
    uint64_t timestamp_us;
    uint8_t extension[16];
    uint8_t connected_count;
    uint8_t remaining[15];
} FakePadSample;

extern int32_t fake_initial_user, fake_users[4];
extern FakePadSample fake_pad[8];
extern uint8_t fake_vibration[8][2];

#define FAKE_GRAINS 16
extern int16_t fake_grains[FAKE_GRAINS][512];
extern volatile int fake_grain_count, fake_audio_closed;

extern volatile int fake_mprotect_refused;
extern uint64_t fake_draw[5], fake_barrier[10];
