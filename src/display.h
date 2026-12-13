#pragma once
#include <stdint.h>

#define DISP_W   320
#define DISP_H   240
#define DISP_TOP 40              /* first text row below the title */

/* RGB565 colours */
#define COL_BG     0x0010        /* dark blue */
#define COL_TITLE  0x041F        /* blue */
#define COL_TEXT   0xFFFF
#define COL_DIM    0xBDF7
#define COL_YELLOW 0xFFE0
#define COL_GREEN  0x07E0
#define COL_RED    0xF800

void disp_init(void);
void disp_fill(int x, int y, int w, int h, uint16_t color);
int disp_text(int x, int y, const char *s, uint16_t fg, uint16_t bg, int scale);
void disp_line(int row, const char *s, uint16_t fg, uint16_t bg);
void disp_power(int on);
