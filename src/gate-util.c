/* Pure and file helpers for subhurd-gate: path/config line IO,
   process spawning, the SSH banner probe, ephemeral naming and
   slot addressing, and the allowlist / per-source rate checks.
   Nothing here boots or tears down a subhurd (gate-boot.c) or
   serves clients (subhurd-gate.c); the rate buckets are the only
   state, kept process-local as before. */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <syslog.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "gate-config.h"
#include "gate-util.h"

/* Per-source rate buckets: small fixed table keyed by IPv4 (the
   gate serves few sources; a linear scan is fine and avoids a
   hash).  Each entry counts connects in the current minute
   window; the window rolls on wall-clock minute. */
#define MAX_RATE_SOURCES 128
struct rate_bucket { unsigned int addr; long window; int count; };
static struct rate_bucket rate_buckets[MAX_RATE_SOURCES];
static int rate_nbuckets;

int
mkdir_p (const char *path)
{
  char tmp[GATE_LINE_BUFLEN], *p;
  /* A truncated copy would mkdir the wrong (shorter) path and then
     fail the final mkdir on the full path with a misleading error;
     refuse outright instead (paths here are short by construction). */
  if (snprintf (tmp, sizeof tmp, "%s", path) >= (int) sizeof tmp)
    return -1;
  for (p = tmp + 1; *p; p++)
    if (*p == '/')
      {
	*p = '\0';
	mkdir (tmp, 0755);
	*p = '/';
      }
  return mkdir (path, 0755);
}

void
write_line (const char *path, const char *fmt, ...)
{
  va_list ap;
  FILE *f = fopen (path, "w");
  if (! f)
    return;
  va_start (ap, fmt);
  vfprintf (f, fmt, ap);
  va_end (ap);
  fclose (f);
}

int
read_line (const char *path, char *buf, size_t len)
{
  FILE *f = fopen (path, "r");
  if (! f)
    return -1;
  if (! fgets (buf, len, f))
    buf[0] = '\0';
  fclose (f);
  return buf[0] ? 0 : -1;
}

/* Read KEY's value from NAME's config into VAL (VALSZ bytes).
   The value width is derived from VALSZ so a long token in a
   corrupt/planted config truncates instead of overflowing the
   caller's buffer (the old fixed %255s smashed ipbuf[64]).
   Returns 0 on hit, -1 on miss/unreadable. */
int
config_get (const char *base_dir, const char *name, const char *key,
	     char *val, size_t valsz)
{
  char path[GATE_LINE_BUFLEN], line[GATE_LINE_BUFLEN], k[64], fmt[16];
  FILE *f;
  /* VALSZ is a caller buffer size; 0 would underflow the width
     computation below.  Callers pass >= 16 by construction. */
  if (valsz < 2)
    return -1;
  snprintf (path, sizeof path, "%s/%s/config", base_dir, name);
  f = fopen (path, "r");
  if (! f)
    return -1;
  snprintf (fmt, sizeof fmt, "%%63s %%%zus", valsz - 1);
  while (fgets (line, sizeof line, f))
    if (sscanf (line, fmt, k, val) == 2 && ! strcmp (k, key))
      {
	fclose (f);
	return 0;
      }
  fclose (f);
  return -1;
}

/* Run PROG with ARGS (NULL-terminated) in a child and wait.
   fork/exec instead of system(): paths must never be interpreted
   by a shell.  Returns the exit status, or -1 on fork failure. */
int
run_and_wait (const char *prog, char *const args[])
{
  pid_t pid = fork ();
  int status;
  if (pid < 0)
    return -1;
  if (pid == 0)
    {
      execv (prog, args);
      _exit (127);
    }
  while (waitpid (pid, &status, 0) < 0)
    if (errno != EINTR)
      return -1;
  return WIFEXITED (status) ? WEXITSTATUS (status) : -1;
}

void
rm_rf (const char *path)
{
  char *args[] = { "/bin/rm", "-rf", "--", (char *) path, NULL };
  int rc = run_and_wait ("/bin/rm", args);
  if (rc != 0)
    syslog (LOG_WARNING, "rm -rf %s: %d", path, rc);
}

/* Nonblocking connect+banner probe: is sshd up *and answering*?
   A bare connect succeeds against a half-started sshd whose
   listener is bound but whose session children die instantly
   (observed: gate splices, client gets a kex reset).  Require
   the SSH banner line before declaring the child ready. */
int
tcp_probe (const char *ip, int port, int timeout_ms)
{
  struct sockaddr_in sa;
  struct pollfd pfd;
  int fd, r, err = 0;
  socklen_t len = sizeof err;

  memset (&sa, 0, sizeof sa);
  sa.sin_family = AF_INET;
  sa.sin_port = htons (port);
  if (inet_pton (AF_INET, ip, &sa.sin_addr) != 1)
    return -1;
  fd = socket (AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  fcntl (fd, F_SETFL, O_NONBLOCK);
  r = connect (fd, (struct sockaddr *) &sa, sizeof sa);
  if (r < 0 && errno == EINPROGRESS)
    {
      pfd.fd = fd;
      pfd.events = POLLOUT;
      if (poll (&pfd, 1, timeout_ms) <= 0
	  || getsockopt (fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err)
	{
	  close (fd);
	  return -1;
	}
    }
  else if (r < 0)
    {
      close (fd);
      return -1;
    }
  /* Connected: require the SSH banner within the same budget. */
  {
    char buf[16];
    int n = 0;
    pfd.fd = fd;
    pfd.events = POLLIN;
    while (n < (int) sizeof buf - 1)
      {
	struct pollfd q = { fd, POLLIN, 0 };
	int got;
	if (poll (&q, 1, timeout_ms) <= 0)
	  { close (fd); return -1; }
	got = recv (fd, buf + n, sizeof buf - 1 - n, 0);
	if (got <= 0)
	  { close (fd); return -1; }
	n += got;
	buf[n] = '\0';
	if (strstr (buf, "SSH-") != NULL)
	  { close (fd); return 0; }
      }
    close (fd);
    return -1;
  }
}

/* Ephemeral subhurd naming and addressing, shared by the parked-pool
   refill loop and the on-demand cold-boot path.  The name must be
   unique per boot: two concurrent cold boots from one gate process
   previously both used "eph-<pid>", so the second mkdir_p'd over the
   first's live directory and stomped its config/pids.  The counter
   makes the name unique within the process; the timestamp separates
   gate restarts.  Addressing matches subhurd-add (10.0.2.(slot+10)):
   subhurd-init hardcodes gateway 10.0.2.2 and the mux fabric routes
   only 10.0.2.0/24, so a separate episodic network can never answer
   (NIC up, sshd up, no route back).  Slot is unique at any time, so
   reuse after teardown is safe.  */
static int eph_counter;

void
eph_name (char *buf, size_t len)
{
  snprintf (buf, len, "eph-%d-%ld-%d", (int) getpid (),
	    (long) time (0), eph_counter++);
}

void
slot_ip (int slot, char *buf, size_t len)
{
  snprintf (buf, len, "10.0.2.%d", slot + 10);
}

/* Is ADDR allowed by the -A allowlist?  LIST is comma-separated
   IPv4 addresses or IPv4/prefixlen (0..32).  Empty/NULL list
   allows everything (the historical default).  A malformed entry
   never matches, so a typo fails closed for that entry rather
   than opening the gate. */
int
ip_allowed (const char *addr, const char *list)
{
  unsigned int want_host;
  struct in_addr ia;
  const char *p;
  if (! list || ! *list)
    return 1;
  if (inet_pton (AF_INET, addr, &ia) != 1)
    return 0;
  want_host = ntohl (ia.s_addr);
  p = list;
  while (*p)
    {
      char entry[64];
      const char *comma = strchr (p, ',');
      size_t n = comma ? (size_t) (comma - p) : strlen (p);
      char *slash;
      unsigned int net_host;
      int prefix = 32;
      if (n == 0 || n >= sizeof entry)
	{
	  p = comma ? comma + 1 : p + n;
	  continue;
	}
      memcpy (entry, p, n);
      entry[n] = '\0';
      /* trim surrounding spaces (comma lists are hand-written) */
      {
	char *s = entry, *e;
	while (*s == ' ' || *s == '\t') s++;
	e = s + strlen (s);
	while (e > s && (e[-1] == ' ' || e[-1] == '\t')) *--e = '\0';
	if (s != entry) memmove (entry, s, strlen (s) + 1);
      }
      slash = strchr (entry, '/');
      if (slash)
	{
	  prefix = atoi (slash + 1);
	  *slash = '\0';
	  if (prefix < 0 || prefix > 32)
	    prefix = 32;
	}
      if (inet_pton (AF_INET, entry, &ia) == 1)
	{
	  unsigned int mask = prefix == 0 ? 0u : (0xffffffffu << (32 - prefix));
	  net_host = ntohl (ia.s_addr);
	  if ((want_host & mask) == (net_host & mask))
	    return 1;
	}
      p = comma ? comma + 1 : p + n;
    }
  return 0;
}

/* Per-source per-minute connect budget.  Returns 1 when ADDR may
   proceed (and records the connect), 0 when over budget.  The
   limit 0 disables.  Buckets roll every wall-clock minute; the
   table is capped (oldest window evicted when full). */
int
rate_check (const char *addr, int permin)
{
  unsigned int key;
  struct in_addr ia;
  long window;
  int i, slot_free = -1;
  if (permin <= 0)
    return 1;
  if (inet_pton (AF_INET, addr, &ia) != 1)
    return 1;
  key = ia.s_addr;
  window = (long) (time (0) / 60);
  for (i = 0; i < rate_nbuckets; i++)
    {
      if (rate_buckets[i].addr == key)
	{
	  if (rate_buckets[i].window != window)
	    {
	      rate_buckets[i].window = window;
	      rate_buckets[i].count = 0;
	    }
	  if (rate_buckets[i].count >= permin)
	    return 0;
	  rate_buckets[i].count++;
	  return 1;
	}
      if (rate_buckets[i].window != window && slot_free < 0)
	slot_free = i;
    }
  if (rate_nbuckets < MAX_RATE_SOURCES)
    slot_free = rate_nbuckets++;
  if (slot_free < 0)
    return 1;		/* table full of current-minute sources: allow */
  rate_buckets[slot_free].addr = key;
  rate_buckets[slot_free].window = window;
  rate_buckets[slot_free].count = 1;
  return 1;
}

/* Clear all per-source rate buckets (host tests pin the budget
   logic from a known-empty table). */
void
gate_rate_reset (void)
{
  rate_nbuckets = 0;
}
