#pragma once
// RAM log of everything printed, read over USB in passthrough/status mode
// (vendor request 0xc0/0x47, wValue = wIndex = 0x3838).
#include <stddef.h>
void ringlog_init(void);
void ringlog_write(const char *buf, int len);
const char *ringlog_buf(void);
size_t ringlog_len(void);
