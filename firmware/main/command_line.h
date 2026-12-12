#pragma once
#include <stddef.h>

/* "aiask " + 255 UTF-8 bytes + NUL. Discard an oversized line in full. */
#define COMMAND_CAP 262
typedef struct { char data[COMMAND_CAP]; size_t len; } command_line_t;

static inline char *command_feed(command_line_t *line, unsigned char byte)
{
    if (byte == '\r') return NULL;
    if (byte == '\n') {
        size_t len = line->len;
        line->len = 0;
        if (len >= COMMAND_CAP) return NULL;
        line->data[len] = 0;
        return len ? line->data : NULL;
    }
    if (!byte) line->len = COMMAND_CAP;
    else if (line->len < COMMAND_CAP) line->data[line->len++] = (char)byte;
    return NULL;
}
