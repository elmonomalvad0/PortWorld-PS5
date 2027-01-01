#include "bc7enc.h"
extern "C" void bc7_init(void) { bc7enc_compress_block_init(); }
extern "C" void bc7_blocco(void *out, const void *rgba) {
    static bc7enc_compress_block_params p; static bool ok;
    if (!ok) { bc7enc_compress_block_params_init(&p); bc7enc_compress_block_params_init_linear_weights(&p); p.m_mode_mask = 1u << 6; p.m_uber_level = 1; ok = true; }
    bc7enc_compress_block(out, rgba, &p);
}
