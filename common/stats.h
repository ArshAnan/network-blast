/*
 * stats.h — run statistics as CSV (Phase 6).
 *
 * Both programs take -c <file>. When it is given, each run appends one line
 * to that file when the program exits; a new or empty file gets a header
 * line first. The sender and the receiver write different columns, so give
 * them different files (e.g. results.csv for the receiver and
 * sender_results.csv for the sender).
 */
#ifndef BLAST_STATS_H
#define BLAST_STATS_H

#include <stddef.h>
#include <stdint.h>

/*
 * Append one CSV line (printf-style fmt, no trailing newline needed) to
 * path. If the file is new or empty, write header first. Returns 0, or -1
 * (with a message on stderr) if the file cannot be written.
 */
int csv_append(const char *path, const char *header, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* Copy s into out as one quoted CSV field ("a""b" for a"b). Returns out. */
const char *csv_quote(const char *s, char *out, size_t outlen);

/* Throughput in MB/s (10^6 bytes) of bytes moved in us microseconds; 0 if us is 0. */
double mbps(uint64_t bytes, uint64_t us);

#endif /* BLAST_STATS_H */
