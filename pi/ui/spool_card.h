#pragma once

#include "tigertag.h"

/* Shows what a chip held to the reader says, over whatever screen is on, and
 * wakes the panel if it sleeps. A touch or 30 seconds close it; the next chip
 * replaces it. Any task. */
void spool_card_show(const spool_info_t *s);
