#ifndef SUBHURD_GATE_CONFIG_H
#define SUBHURD_GATE_CONFIG_H

/* Gate configuration and addressing constants, shared by the daemon
   (subhurd-gate.c), its boot/teardown half (gate-boot.c) and the
   pure helpers (gate-util.c).  main() fills one struct from argv
   and the environment and passes it down; forked handlers and the
   refill child inherit it unchanged. */

/* Default listen port.  Deliberately not 3333 (a common other-tenant
   default on this host) and not in the 2201+ slot-forward range
   (host HOSTFWDS talk to guest 2201+ directly).  2222 is the
   conventional alternate-SSH port and is unused by smoke, which
   passes -p 3399 inside the guest. */
#define DEF_PORT	2222
#define DEF_ADDR	"127.0.0.1"
#define DEF_CAP		8
#define DEF_IDLE	(2 * 3600)
/* Connect-and-hold bound: a client that connects and sends nothing
   must not burn a cold boot/slot until the session idle timeout.
   The handler waits this long for the client's first bytes before
   claiming/booting anything; past it the connection is dropped.
   30s matches sshd's own LoginGraceTime default order of magnitude
   and leaves a real ssh client (which speaks immediately) ample
   room, including over a slow link. */
#define DEF_HELLO	30
/* Per-source rate limit (env SUBHURD_GATE_RATELIMIT, connections
   per minute; -r PERMIN): bounds connect-and-hold churn from one
   source beyond the global cap.  0 disables (default). */
#define DEF_RATELIMIT	0
/* Slot N addresses as 10.0.2.(N+10) (slot_ip(), subhurd-add), so
   N+10 must stay <= 255: the compile-time ceiling is 245, not 255
   (256+ would format an invalid "10.0.2.256").  Runtime limit via
   SUBHURD_MAXSLOTS, clamped to this ceiling at startup. */
#define MAX_SLOTS	245
#define FIRST_SLOT	1
/* Slot 5 maps to 10.0.2.15 (slot+10): the top-level guest's own
   address on eth0m/0 (QEMU slirp guest IP).  A subhurd allocated
   there is unreachable -- connections to 10.0.2.15 always land on
   the top level.  Never allocate slot 5. */
#define RESERVED_SLOT	5
#define DEF_MAXSLOTS	63

/* Path buffer sizes.  GATE_PATH_BUFLEN covers BASE/<name>/pids/<file>
   and store/mnt joins for in-spec names (NAME validation bounds
   <name>; BASE is the one operator-controlled prefix).  The daemon
   checks the one truncation that would mislead: boot_eph's
   --mask-file argument (mfarg, GATE_MFARG_BUFLEN) refuses rather
   than truncating.  GATE_LINE_BUFLEN is a config/status line. */
#define GATE_PATH_BUFLEN	600
#define GATE_MFARG_BUFLEN	640
#define GATE_LINE_BUFLEN	512

struct gate_config
{
  const char *base_dir;
  const char *boot_wrapper;
  const char *mask_file;		/* extra first-boot masks, or NULL */
  const char *tcpsplice;
  const char *allowlist;		/* comma-separated IPv4/prefixes, NULL/empty allows all */
  const char *store_dir;
  const char *mnt_root;
  int max_slots;
  int boot_timeout;
  long parked_mem_kb;
  int hello_timeout;
  int ratelimit_permin;
};

#endif
