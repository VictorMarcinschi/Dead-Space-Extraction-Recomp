// Replaces the package's compat.cpp (which logs through PPSSPP's logger): decoder messages go to stderr,
// errors and warnings only.
#include <cstdarg>
#include <cstdio>
#include "compat.h"

void av_log(int level, const char* fmt, ...) {
    if (level > AV_LOG_WARNING) return;
    char buffer[512];
    va_list vl;
    va_start(vl, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, vl);
    va_end(vl);
    std::fprintf(stderr, "[warn] atrac3plus: %s\n", buffer);
}
