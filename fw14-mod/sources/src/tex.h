#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
void astc_decode_ldr(const uint8_t *blocks, uint32_t width, uint32_t height, uint32_t bw, uint32_t bh,
                     bool srgb, uint8_t *rgba_out);
bool astc_decode_block(const uint8_t block[16], uint32_t bw, uint32_t bh, bool srgb, uint8_t *rgba_out);
bool astc_block_alpha_one(const uint8_t block[16], uint32_t bw, uint32_t bh);
