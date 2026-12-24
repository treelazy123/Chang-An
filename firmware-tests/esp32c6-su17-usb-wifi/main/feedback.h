#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

// No arbitrary serial forwarding. Q: token, N: session + first sequence +
// 16-bit missing mask, M: session + mode (fec, arq, normal). No trailing LF.
#define FEEDBACK_MAX 25
static inline bool valid_feedback(const char *p, size_t n)
{
    if (n < 5 || memcmp(p, "S17", 3) || p[4] != ' ') return false;
    if (p[3] == 'M' && n == 14 &&
        (p[13] == 'f' || p[13] == 'a' || p[13] == 'n')) {
        --n;
    } else if (!((p[3] == 'Q' && n == 13) || (p[3] == 'N' && n == 25))) {
        return false;
    }
    for (size_t i = 5; i < n; ++i) {
        if (!(p[i] >= '0' && p[i] <= '9') && !(p[i] >= 'a' && p[i] <= 'f')) return false;
    }
    return true;
}
