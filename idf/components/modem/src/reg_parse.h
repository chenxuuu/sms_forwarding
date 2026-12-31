#pragma once

#include <stdlib.h>
#include <string.h>

#include "core/util.h"

/** 查询应答为 <n>,<stat>，URC 为 <stat>[,"<lac>",...]。 */
static inline int parse_reg_line(const char *line)
{
    const char *p = strchr(line, ':');
    if (!p) {
        return -1;
    }
    p++;
    char buf[96];
    size_t n = 0;
    while (*p && *p != '\r' && *p != '\n' && n + 1 < sizeof(buf)) {
        buf[n++] = *p++;
    }
    buf[n] = '\0';

    char *save = NULL;
    char *first = strtok_r(buf, ",", &save);
    if (!first) return -1;
    char *second = strtok_r(NULL, ",", &save);
    if (second) {
        util_trim(second);
        if (second[0] >= '0' && second[0] <= '9') return atoi(second);
    }
    return atoi(first);
}
