#ifndef SUBHURD_GATE_UTIL_H
#define SUBHURD_GATE_UTIL_H

#include <stddef.h>

/* File helpers: recursive mkdir, one-line write/read, per-subhurd
   config lookup under BASE_DIR, child spawn-and-wait, rm -rf. */
int mkdir_p (const char *path);
void write_line (const char *path, const char *fmt, ...);
int read_line (const char *path, char *buf, size_t len);
int config_get (const char *base_dir, const char *name, const char *key,
		char *val, size_t valsz);
int run_and_wait (const char *prog, char *const args[]);
void rm_rf (const char *path);

/* Nonblocking connect + SSH banner probe (1s-scale timeouts). */
int tcp_probe (const char *ip, int port, int timeout_ms);

/* Ephemeral naming/addressing: unique eph- names, slot N ->
   10.0.2.(N+10). */
void eph_name (char *buf, size_t len);
void slot_ip (int slot, char *buf, size_t len);

/* Allowlist (comma IPv4[/prefix], empty allows all, malformed
   fails closed) and the per-source per-minute connect budget
   (0 disables). */
int ip_allowed (const char *addr, const char *list);
int rate_check (const char *addr, int permin);
void gate_rate_reset (void);

#endif
