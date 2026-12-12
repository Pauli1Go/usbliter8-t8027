// SPDX-License-Identifier: MIT
#include "ringlog.h"
#include <string.h>
#include "pico/stdio/driver.h"
#include "pico/stdio.h"

// Linear: the first 4 KiB are kept (exploit log), later lines are dropped
// once full except for a short tail window that keeps rotating.
#define LOG_SIZE  4096
#define TAIL_SIZE 1024
static char logbuf[LOG_SIZE];
static size_t loglen;

void ringlog_write(const char *buf, int len) {
    if (len <= 0) return;
    if (loglen + (size_t)len > LOG_SIZE) {
        // keep the head, rotate the tail window
        size_t head = LOG_SIZE - TAIL_SIZE;
        if ((size_t)len >= TAIL_SIZE) { buf += len - TAIL_SIZE; len = TAIL_SIZE; }
        size_t keep = TAIL_SIZE - len;
        memmove(logbuf + head, logbuf + loglen - keep, keep);
        loglen = head + keep;
    }
    memcpy(logbuf + loglen, buf, len);
    loglen += len;
}

const char *ringlog_buf(void) { return logbuf; }
size_t ringlog_len(void) { return loglen; }

static void out_chars(const char *buf, int len) { ringlog_write(buf, len); }

static stdio_driver_t ringlog_driver = {
    .out_chars = out_chars,
    .crlf_enabled = false,
};

void ringlog_init(void) { stdio_set_driver_enabled(&ringlog_driver, true); }
