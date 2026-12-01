// (ps5) The software keyboard (swkbd.c): no text entry on the console yet (sceImeDialog is a later step). The entry is
// reported cancelled, as a player closing the keyboard without typing; the game keeps its default name.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "swkbd.h"

int text_entry_run(const SwkbdRequest *req, uint16_t *out, size_t cap, size_t *n) {
    (void)req, (void)out, (void)cap;
    *n = 0;
    return 0;
}
