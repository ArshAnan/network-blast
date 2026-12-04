/*
 * stats.c — run statistics as CSV (Phase 6). See stats.h.
 */
#include "stats.h"

#include <stdarg.h>
#include <stdio.h>

int csv_append(const char *path, const char *header, const char *fmt, ...) {
    FILE *f = fopen(path, "a");
    if (!f) {
        perror(path);
        return -1;
    }
    /* In append mode the position starts at the end: 0 means empty. */
    if (fseek(f, 0, SEEK_END) == 0 && ftell(f) == 0)
        fprintf(f, "%s\n", header);

    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);

    if (fclose(f) != 0) {
        perror(path);
        return -1;
    }
    return 0;
}

const char *csv_quote(const char *s, char *out, size_t outlen) {
    size_t j = 0;
    if (outlen < 3) {
        if (outlen)
            out[0] = '\0';
        return out;
    }
    out[j++] = '"';
    for (; *s && j + 3 < outlen; s++) {
        if (*s == '"')
            out[j++] = '"';
        out[j++] = *s;
    }
    out[j++] = '"';
    out[j] = '\0';
    return out;
}

double mbps(uint64_t bytes, uint64_t us) {
    return us ? (double)bytes / (double)us : 0.0;   /* bytes/us == MB/s */
}
