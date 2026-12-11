#ifndef SUBHURD_GATE_BOOT_H
#define SUBHURD_GATE_BOOT_H

#include <stddef.h>
#include <sys/types.h>
#include <time.h>

#include "gate-config.h"

/* Slot claiming (atomic mkdir; reserved slot skipped) and cold
   boot of one ephemeral subhurd.  boot_eph returns 0 with
   *BOOT_PID set on success. */
int claim_slot (const struct gate_config *cfg);
int boot_eph (const struct gate_config *cfg, const char *name, int slot,
	      const char *ip, int parked, int clientfd, pid_t *boot_pid);

/* Poll PID with kill(0) until dead or the timeout elapses;
   returns 1 when dead.  For non-children and auto-reaped pids
   where waitpid cannot be used. */
int gate_wait_pid_dead (pid_t pid, int timeout_ms);

/* Teardown: lease splices/boot processes, goaway the overlay via
   the shared subhurd-teardown script, drop upper/work, release
   the slot. */
void overlay_teardown (const struct gate_config *cfg, const char *name);
void teardown (const struct gate_config *cfg, const char *name, int slot,
	       pid_t boot_pid, pid_t splice_pid);

/* Parked pool: claim by atomic rename, live/parked counts, the
   refill loop, and startup reaping of a previous gate. */
int claim_parked (const struct gate_config *cfg, char *name, size_t namelen,
		  char *ip, size_t iplen, pid_t *boot_pid, int *slot);
int count_running (const struct gate_config *cfg);
int count_parked (const struct gate_config *cfg);
void refill (const struct gate_config *cfg, int k, int cap);
void reap_old_refill (const struct gate_config *cfg);
void sweep (const struct gate_config *cfg, time_t start_time);

#endif
