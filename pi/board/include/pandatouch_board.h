#pragma once
/* The Raspberry Pi build's stand-in for the PandaTouch board: an 800x480
 * screen and a single-point touch. */
#define PT_LCD_H_RES 800
#define PT_LCD_V_RES 480
#define PT_GT911_MAX_POINTS 5

/* The Pi's own: wake the panel from sleep as a touch would (an NFC chip shown
 * to the reader). Any task. */
void pt_board_wake(void);
