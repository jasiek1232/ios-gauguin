#pragma once
#include <stdint.h>
#include "device.h"

#define RED	0xffff0000U
#define BLUE	0xff0000a0U
#define WHITE	0xffffffffU
#define YELLOW	0xffffff00U
#define GREEN	0xff00ff00U

extern volatile uint32_t *con_fb;

void con_clear(uint32_t bg);
void con_skip(void);
int con_row(void);
void con_at(int r);		/* next line redraws row r in place */
void con_mute(int m);		/* 1: drop all output (display not scanning out) */
void con_scale(int s);		/* font scale, default 3; set before con_clear */
int con_cols(void);
int con_rows_left(void);
void con_line(const char *s, uint32_t fg);
void con_str(const char *label, const char *s);
void con_hex(const char *label, uint64_t v);
/* label, then "a=xxxxxxxx b=xxxxxxxx" style pairs of 32-bit values */
void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb);
