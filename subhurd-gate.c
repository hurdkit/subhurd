/* subhurd-gate: ephemeral subhurd ssh gatekeeper.

   Listens on 127.0.0.1:2222 by default; each connection gets a fresh,
   masked subhurd over an overlay root (the top-level overlayfs mount
   started by subhurd-boot), destroyed on disconnect.  An
   optional -m/SUBHURD_MASK_FILE list adds operator-chosen paths to
   truncate in every ephemeral subhurd on first boot (see
   subhurd-init.c's apply_extra_masks).  Keeps K
   subhurds parked (booted, sshd up, no client) to hide boot latency;
   a parked subhurd is claimed by the atomic rename pids/parked ->
   pids/busy, so two connections can never get the same one.  State is
   the per-subhurd directory itself; there is no registry and no lock.

   Runs as root (subhurd-boot starts the overlay mount and `boot`
   needs root to open its stores); the subhurds it creates stay
   unprivileged (`boot` is called without --privileged).  */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <time.h>
#include <syslog.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>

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

static char *base_dir;
static char *boot_wrapper;
static char *mask_file;		/* extra first-boot masks, or NULL */
static char *tcpsplice;
static int max_slots = DEF_MAXSLOTS;
static int boot_timeout = 60;
static long parked_mem_kb = 256 * 1024;
static int hello_timeout = DEF_HELLO;
static int ratelimit_permin = DEF_RATELIMIT;
/* Drain state: SIGTERM/SIGINT set draining; the accept loop stops
   accepting (closes the listen socket) and exits once no handler
   children remain.  Refill is killed first (it would keep parking
   fresh ephemerals nobody claims).  Without this, SIGTERM orphaned
   handlers + refill, each holding ephemerals until idle timeout. */
static volatile sig_atomic_t draining;
/* Allowlist: comma-separated IPv4/prefixes (env
   SUBHURD_GATE_ALLOWLIST, -A LIST).  NULL/empty allows all. */
static char *allowlist;
/* Per-source rate buckets: small fixed table keyed by IPv4 (the
   gate serves few sources; a linear scan is fine and avoids a
   hash).  Each entry counts connects in the current minute
   window; the window rolls on wall-clock minute. */
#define MAX_RATE_SOURCES 128
struct rate_bucket { unsigned int addr; long window; int count; };
static struct rate_bucket rate_buckets[MAX_RATE_SOURCES];
static int rate_nbuckets;

static int
mkdir_p (const char *path)
{
  char tmp[512], *p;
  snprintf (tmp, sizeof tmp, "%s", path);
  for (p = tmp + 1; *p; p++)
    if (*p == '/')
      {
	*p = '\0';
	mkdir (tmp, 0755);
	*p = '/';
      }
  return mkdir (path, 0755);
}

static void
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

static int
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
static int
config_get (const char *name, const char *key, char *val, size_t valsz)
{
  char path[512], line[512], k[64], fmt[16];
  FILE *f;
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
static int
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

static void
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
static int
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

static void
eph_name (char *buf, size_t len)
{
  snprintf (buf, len, "eph-%d-%ld-%d", (int) getpid (),
	    (long) time (0), eph_counter++);
}

static void
slot_ip (int slot, char *buf, size_t len)
{
  snprintf (buf, len, "10.0.2.%d", slot + 10);
}

/* Is ADDR allowed by the -A allowlist?  LIST is comma-separated
   IPv4 addresses or IPv4/prefixlen (0..32).  Empty/NULL list
   allows everything (the historical default).  A malformed entry
   never matches, so a typo fails closed for that entry rather
   than opening the gate. */
static int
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
static int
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

static int
claim_slot (void)
{
  char path[64];
  int i;
  for (i = FIRST_SLOT; i <= max_slots; i++)
    {
      if (i == RESERVED_SLOT)
	continue;
      snprintf (path, sizeof path, "%s/.slots/%d", base_dir, i);
      if (mkdir (path, 0755) == 0)
	return i;
    }
  return -1;
}

/* Boot NAME in SLOT with IP; wait for sshd, watching the boot process
   and (for a connection) the client socket.  With PARKED, marks the
   result parked for the warm pool instead of busy.  */
static int
boot_eph (const char *name, int slot, const char *ip, int parked,
	  int clientfd, pid_t *boot_pid)
{
  char dir[512], path[600], buf[1024], slotstr[16], ip_port[64];
  pid_t pid;

  snprintf (dir, sizeof dir, "%s/%s", base_dir, name);
  mkdir_p (dir);
  snprintf (path, sizeof path, "%s/pids", dir);
  mkdir (path, 0755);

  snprintf (buf, sizeof buf, "%s/config", dir);
  write_line (buf,
	      "name %s\nslot %d\nip %s\nmux eth0m/%d\nport %d\n"
	      "mode ephemeral\ncreated %ld\n",
	      name, slot, ip, slot, 2200 + slot, (long) time (0));

  /* Stage the operator's mask list into this subhurd's directory
     (like subhurd-add): subhurd-init reads it inside the subhurd,
     through the overlay, so the gate's -m path (a top-level path)
     must be copied there first.  The staged copy is what
     --mask-file points at; a copy failure aborts this boot (caller
     tears down) rather than booting unmasked silently.  */
  char staged_mask[600] = "";
  if (mask_file)
    {
      char *args[] = { "/bin/cp", "--", mask_file, staged_mask, NULL };
      snprintf (staged_mask, sizeof staged_mask, "%s/extra-mask", dir);
      if (run_and_wait ("/bin/cp", args) != 0)
	{
	  syslog (LOG_WARNING, "subhurd-gate: cannot stage mask file %s", mask_file);
	  return -1;
	}
    }

  snprintf (slotstr, sizeof slotstr, "%d", slot);
  /* Reserve the boot pidfile with OUR pid before fork: concurrent
     handlers count_running() must see this in-flight boot (the
     file holds a live pid: ours) or two handlers can both pass
     cap=<n> before either child's pidfile lands and over-admit.
     Overwritten with the child pid immediately after fork; a
     failed boot's teardown kills the child explicitly, and the
     placeholder pid (the handler) is never killed by count
     logic, only existence-checked. */
  snprintf (path, sizeof path, "%s/pids/boot", dir);
  write_line (path, "%d\n", (int) getpid ());
  pid = fork ();
  if (pid < 0)
    return -1;
  if (pid == 0)
    {
      /* Extra masks ride along as subhurd-boot's --mask-file arg
	 pointing at the staged per-subhurd copy (above).  The buffer
	 is sized for the longest staged path; refuse rather than
	 silently truncate (a truncated path would mask the wrong
	 file or none at all).  */
      if (mask_file)
	{
	  char mfarg[640];
	  int n = snprintf (mfarg, sizeof mfarg, "--mask-file=%s", staged_mask);
	  if (n < 0 || (size_t) n >= sizeof mfarg)
	    _exit (126);
	  execl (boot_wrapper, "subhurd-boot", name, slotstr, ip, mfarg,
		 (char *) 0);
	}
      else
	execl (boot_wrapper, "subhurd-boot", name, slotstr, ip, (char *) 0);
      _exit (127);
    }
  snprintf (path, sizeof path, "%s/pids/boot", dir);
  write_line (path, "%d\n", (int) pid);
  *boot_pid = pid;

  snprintf (ip_port, sizeof ip_port, "%s:22", ip);
  {
    int i;
    for (i = 0; i < boot_timeout; i++)
      {
	if (tcp_probe (ip, 22, 1000) == 0)
	  break;
	if (clientfd >= 0)
	  {
	    struct pollfd p = { clientfd, POLLIN, 0 };
	    if (poll (&p, 1, 0) > 0
		&& (p.revents & (POLLIN | POLLHUP))
		&& recv (clientfd, buf, 1, MSG_PEEK | MSG_DONTWAIT) == 0)
	      {
		kill (pid, SIGTERM);
		return -1;
	      }
	  }
	if (waitpid (pid, 0, WNOHANG) > 0)
	  return -1;
	sleep (1);
      }
    if (i == boot_timeout)
      {
	kill (pid, SIGTERM);
	return -1;
      }
  }

  if (parked)
    {
      snprintf (path, sizeof path, "%s/pids/parked", dir);
      write_line (path, "%d\n", (int) pid);
    }
  return 0;
}

/* Overlay store/mount roots: upper/<NAME> and work/<NAME>
   live under the sealed store; the mount point is
   $SUBHURD_OVERLAY_MNT/<NAME>.  Resolved once in main (env
   SUBHURD_UPPER_STORE / SUBHURD_OVERLAY_MNT, defaulting under
   base_dir) so teardown removes exactly this subhurd's upper/work,
   plus the mount goaway, in place of the retired root.delta. */
static char *store_dir;
static char *mnt_root;

static void
overlay_paths (const char *name, char *mount, size_t mountlen,
	       char *upper, size_t upperlen,
	       char *work, size_t worklen)
{
  snprintf (mount, mountlen, "%s/%s", mnt_root, name);
  snprintf (upper, upperlen, "%s/upper/%s", store_dir, name);
  snprintf (work, worklen, "%s/work/%s", store_dir, name);
}

/* Best-effort overlay teardown for NAME, via the shared
   subhurd-teardown script (the one stop order: goaway, overlay
   pidfile, argv reap TERM/KILL), then rm upper/work.  The caller
   has already killed the boot (child) process, so no client still
   holds the overlay root.  The argv reap matters here: the
   launcher pidfile can hold 0, and without the reap this teardown
   deleted the upper store from under a live overlay (the drift
   that motivated the shared script).  fork/exec, not system():
   the mount path must never be shell-interpreted. */
static void
overlay_teardown (const char *name)
{
  char mount[600], upper[600], work[600], path[768];
  char *args[] = { "subhurd-teardown", (char *) name, NULL };

  overlay_paths (name, mount, sizeof mount, upper, sizeof upper,
		 work, sizeof work);
  snprintf (path, sizeof path, "%s/bin/subhurd-teardown", base_dir);
  args[0] = path;
  if (run_and_wait (path, args) != 0)
    syslog (LOG_WARNING, "subhurd-teardown %s failed (continuing)", name);
  rm_rf (upper);
  rm_rf (work);
}

/* Kill the boot process, let the proc server reap the subhurd tasks,
   goaway the overlay mount and remove upper/work, remove the
   directory and release the slot.  */
static void
teardown (const char *name, int slot, pid_t boot_pid, pid_t splice_pid)
{
  char dir[512], slotpath[64];
  int i;

  if (splice_pid > 0)
    {
      kill (splice_pid, SIGTERM);
      for (i = 0; i < 20; i++)
	{
	  if (waitpid (splice_pid, 0, WNOHANG) != 0)	/* 0: still live */
	    break;
	  usleep (100000);
	}
      if (i == 20)
	{
	  kill (splice_pid, SIGKILL);
	  waitpid (splice_pid, 0, 0);
	}
    }
  if (boot_pid > 0)
    {
      kill (boot_pid, SIGTERM);
      for (i = 0; i < 100; i++)
	{
	  if (waitpid (boot_pid, 0, WNOHANG) != 0)	/* 0: still live */
	    break;
	  usleep (100000);
	}
      if (i == 100)
	{
	  kill (boot_pid, SIGKILL);
	  waitpid (boot_pid, 0, 0);
	}
    }
  sleep (2);		/* proc server reaps the subhurd tasks */
  overlay_teardown (name);
  snprintf (dir, sizeof dir, "%s/%s", base_dir, name);
  rm_rf (dir);
  snprintf (slotpath, sizeof slotpath, "%s/.slots/%d", base_dir, slot);
  rmdir (slotpath);
}

/* Claim a parked subhurd by the atomic rename pids/parked -> pids/busy.
   A claim whose sshd never answers tears that subhurd down and returns
   -1 so the caller claims the next one.  */
static int
claim_parked (char *name, size_t namelen, char *ip, size_t iplen,
	      pid_t *boot_pid, int *slot)
{
  DIR *d = opendir (base_dir);
  struct dirent *e;
  if (! d)
    return -1;
  while ((e = readdir (d)) != 0)
    {
      char parked[600], busy[600], bootpath[600], val[256], ipbuf[64];
      pid_t pid;
      int sl;
      if (strncmp (e->d_name, "eph-", 4) != 0)
	continue;
      snprintf (parked, sizeof parked, "%s/%s/pids/parked", base_dir,
		e->d_name);
      snprintf (busy, sizeof busy, "%s/%s/pids/busy", base_dir, e->d_name);
      if (access (parked, F_OK) != 0 || rename (parked, busy) != 0)
	continue;
      if (config_get (e->d_name, "slot", val, sizeof val) != 0
	  || config_get (e->d_name, "ip", ipbuf, sizeof ipbuf) != 0)
	{
	  /* Malformed record: tear it down.  Returning it to parked
	     (the old behavior) left count_parked reporting the pool
	     full with an unclaimable entry, so refill never ran and
	     every later claim spun on the same broken record.  The
	     boot pid is unreadable here only if the pidfile exists;
	     teardown with pid 0 still removes dir/slot/upper, and
	     the shared teardown argv-reaps any live straggler. */
	  pid_t deadpid = 0;
	  char deadpath[600];
	  snprintf (deadpath, sizeof deadpath, "%s/%s/pids/boot",
		    base_dir, e->d_name);
	  if (read_line (deadpath, val, sizeof val) == 0)
	    deadpid = atoi (val);
	  syslog (LOG_WARNING, "subhurd-gate: tearing down malformed "
		  "parked %s (bad/missing config)", e->d_name);
	  teardown (e->d_name, 0, deadpid, 0);
	  continue;
	}
      sl = atoi (val);
      snprintf (bootpath, sizeof bootpath, "%s/%s/pids/boot", base_dir,
		e->d_name);
      if (read_line (bootpath, val, sizeof val) != 0)
	{
	  /* Claimed (parked->busy) but no boot pidfile: the record is
	     unusable and must not strand in busy holding its slot.
	     Tear down (pid 0: argv reap in shared teardown catches
	     any live boot child). */
	  syslog (LOG_WARNING, "subhurd-gate: tearing down claimed %s "
		  "(no boot pidfile)", e->d_name);
	  teardown (e->d_name, sl, 0, 0);
	  continue;
	}
      pid = atoi (val);
      if (pid <= 1)
	{
	  syslog (LOG_WARNING, "subhurd-gate: tearing down claimed %s "
		  "(bad boot pid %d)", e->d_name, pid);
	  teardown (e->d_name, sl, 0, 0);
	  continue;
	}
      if (tcp_probe (ipbuf, 22, 2000) != 0)
	{
	  /* Parked but sshd never answered: tear it down, claim next.  */
	  teardown (e->d_name, sl, pid, 0);
	  continue;
	}
      snprintf (name, namelen, "%s", e->d_name);
      snprintf (ip, iplen, "%s", ipbuf);
      *boot_pid = pid;
      *slot = sl;
      closedir (d);
      return 0;
    }
  closedir (d);
  return -1;
}

static int
count_running (void)
{
  DIR *d = opendir (base_dir);
  struct dirent *e;
  int n = 0;
  char path[600];
  if (! d)
    return 0;
  while ((e = readdir (d)) != 0)
    {
      if (strncmp (e->d_name, "eph-", 4) != 0)
	continue;
      /* Count only *live* boots (the subhurd-list stale rule):
	 a leftover eph dir whose boot already exited -- e.g. the
	 previous gate's sessions sweep() is still tearing down --
	 must not consume cap.  Counting dirs made a fresh cap=1
	 gate refuse its first client deterministically whenever
	 any prior ephemeral dir remained. */
      char val[64];
      snprintf (path, sizeof path, "%s/%s/pids/boot", base_dir, e->d_name);
      if (read_line (path, val, sizeof val) == 0)
	{
	  int pid = atoi (val);
	  if (pid > 1 && kill (pid, 0) == 0)
	    n++;
	}
    }
  closedir (d);
  return n;
}

static int
count_parked (void)
{
  DIR *d = opendir (base_dir);
  struct dirent *e;
  int n = 0;
  char path[600];
  if (! d)
    return 0;
  while ((e = readdir (d)) != 0)
    {
      if (strncmp (e->d_name, "eph-", 4) != 0)
	continue;
      snprintf (path, sizeof path, "%s/%s/pids/parked", base_dir, e->d_name);
      if (access (path, F_OK) == 0)
	n++;
    }
  closedir (d);
  return n;
}

static void
refill (int k, int cap)
{
  char name[64], ip[64], dir[600];
  pid_t pid;
  int slot;

  for (;;)
    {
      while (count_parked () < k && count_running () < cap)
	{
	  eph_name (name, sizeof name);
	  slot = claim_slot ();
	  if (slot < 0)
	    break;
	  slot_ip (slot, ip, sizeof ip);
	  if (boot_eph (name, slot, ip, 1, -1, &pid) != 0)
	    {
	      char slotpath[64];
	      snprintf (dir, sizeof dir, "%s/%s", base_dir, name);
	      /* The failed boot may have created upper/work (and a
		 live mount if boot got that far): tear the overlay
		 down whole instead of leaking the store. */
	      overlay_teardown (name);
	      rm_rf (dir);
	      snprintf (slotpath, sizeof slotpath, "%s/.slots/%d", base_dir,
			slot);
	      rmdir (slotpath);
	    }
	}
      sleep (5);
    }
}

/* Orphans of a crashed gatekeeper: kill every eph boot, goaway its
   overlay mount and remove upper/work, remove every eph directory,
   release slots nothing claims.  Persistent subhurds
   (no eph- prefix) are untouched.  Runs before this gate's own
   refill fork; a previous gate's refill child must be dead first:
   it survives its parent's death, keeps parking ephemerals and
   holding the slot pool at cap, and its parked boots then answer
   (or hang) cold clients of the new gate.  The refill pid is
   recorded at fork time in a dotfile under base_dir (not a
   subhurd dir, so listing/slot logic never sees it).
   START_TIME (0 = sweep everything) bounds the ephemeral pass:
   main listens first, then sweeps, so ephemerals created after
   this gate started belong to live handlers and are skipped. */
/* Kill a previous gate's refill child (recorded pidfile) and wait
   for it to die.  Split from sweep() so main can reap before
   listening -- a live orphan holding the inherited listen socket
   makes our bind fail EADDRINUSE -- while the slow ephemeral
   teardown runs after listen. */
static void
reap_old_refill (void)
{
  char refillpid_path[600];
  char refill_val[64];
  snprintf (refillpid_path, sizeof refillpid_path, "%s/.gate-refill.pid",
	    base_dir);
  if (read_line (refillpid_path, refill_val, sizeof refill_val) == 0)
    {
      int rpid = atoi (refill_val);
      /* TERM, grace, KILL, grace: a refill blocked inside a boot
	 (boot_eph waitpid / ssh probe) may not act on SIGTERM
	 promptly, and it must be *dead* before we bind. */
      int i;
      if (rpid > 1)
	{
	  kill (rpid, SIGTERM);
	  for (i = 0; i < 40 && kill (rpid, 0) == 0; i++)
	    usleep (100000);
	  if (kill (rpid, 0) == 0)
	    {
	      kill (rpid, SIGKILL);
	      for (i = 0; i < 40 && kill (rpid, 0) == 0; i++)
		usleep (100000);
	    }
	}
      unlink (refillpid_path);
    }
}

static void
sweep (time_t start_time)
{
  DIR *d = opendir (base_dir);
  struct dirent *e;
  int slots[MAX_SLOTS + 1];
  char path[600], val[256];
  int i;

  if (! d)
    return;
  memset (slots, 0, sizeof slots);
  while ((e = readdir (d)) != 0)
    {
      /* Persistent subhurds keep their slot allocation across a gate
	 restart: record every config's slot before sweeping ephemerals,
	 so the release pass below never frees a live persistent slot
	 (which would let a later boot reuse its IP/mux port while the
	 original still runs).  */
      if (config_get (e->d_name, "slot", val, sizeof val) == 0)
	{
	  int sl = atoi (val);
	  if (sl >= FIRST_SLOT && sl <= MAX_SLOTS)
	    slots[sl] = 1;
	}
      if (strncmp (e->d_name, "eph-", 4) != 0)
	continue;
      if (start_time)
	{
	  /* Skip ephemerals created after this gate started: they
	     belong to live handlers (main listens before sweeping). */
	  struct stat st;
	  snprintf (path, sizeof path, "%s/%s", base_dir, e->d_name);
	  if (stat (path, &st) == 0 && st.st_mtime >= start_time)
	    continue;
	}
      snprintf (path, sizeof path, "%s/%s/pids/boot", base_dir, e->d_name);
      if (read_line (path, val, sizeof val) == 0)
	{
	  pid_t pid = atoi (val);
	  if (pid > 1)
	    kill (pid, SIGTERM);
	}
      /* Brief reap window so the child releases the overlay root
	 before goaway (same ordering as subhurd-del and teardown()). */
      sleep (2);
      overlay_teardown (e->d_name);
      snprintf (path, sizeof path, "%s/%s", base_dir, e->d_name);
      rm_rf (path);
    }
  closedir (d);
  for (i = FIRST_SLOT; i <= max_slots; i++)
    if (! slots[i])
      {
	/* A handler may have claimed this slot after the record
	   pass (main listens before sweeping): its marker dir is
	   younger than start_time.  Never free a live claim. */
	struct stat st;
	snprintf (path, sizeof path, "%s/.slots/%d", base_dir, i);
	if (start_time && stat (path, &st) == 0 && st.st_mtime >= start_time)
	  continue;
	rmdir (path);
      }
}

static void
handle_client (int clientfd, int idle_timeout, int cap)
{
  char name[256], ip[64], ip_port[80];
  char path[600], buf[1024];
  pid_t boot_pid = 0, splice_pid;
  int slot = -1, started = (int) time (0);

  if (claim_parked (name, sizeof name, ip, sizeof ip, &boot_pid, &slot) != 0)
    {
      slot = claim_slot ();
      if (slot < 0 || count_running () >= cap)
	{
	  /* Slot exhaustion: refuse; ssh clients will retry.  */
	  if (slot >= 0)
	    {
	      snprintf (path, sizeof path, "%s/.slots/%d", base_dir, slot);
	      rmdir (path);
	    }
	  return;
	}
      /* Cold boot, with one retry on a fresh slot: a fresh child
	 intermittently dies right after its sshd answers the probe
	 (observed: clean serial boot, splice reset at kex).  The
	 client cannot retry mid-splice, so absorb one failure here
	 instead of handing it a reset. */
      int attempt;
      eph_name (name, sizeof name);
      slot_ip (slot, ip, sizeof ip);
      for (attempt = 0; attempt < 2; attempt++)
	{
	  if (boot_eph (name, slot, ip, 0, clientfd, &boot_pid) == 0)
	    break;
	  teardown (name, slot, boot_pid, 0);
	  if (attempt == 0)
	    {
	      slot = claim_slot ();
	      if (slot < 0)
		return;
	      eph_name (name, sizeof name);
	      slot_ip (slot, ip, sizeof ip);
	      boot_pid = 0;
	    }
	}
      if (attempt == 2)
	return;
    }

  syslog (LOG_INFO, "subhurd %s up for client", name);

  /* Splice fork with one retry: a parked claim proved sshd answers
     (claim_parked tcp_probe) but the splice connect can still lose
     the race against a child that answered the probe and died
     right after (the cold-boot retry in handle_client covers the
     boot side; this covers the warm side).  Retry means
     re-probing and, if sshd is gone, tearing down so the client
     does not get a spliced-to-nothing session. */
  splice_pid = -1;
  {
    int attempt;
    for (attempt = 0; attempt < 2; attempt++)
      {
	if (attempt > 0 && tcp_probe (ip, 22, 2000) != 0)
	  break;
	splice_pid = fork ();
	if (splice_pid < 0)
	  continue;
	if (splice_pid == 0)
	  {
	    dup2 (clientfd, 0);
	    dup2 (clientfd, 1);
	    close (clientfd);
	    snprintf (ip_port, sizeof ip_port, "%s:22", ip);
	    execl (tcpsplice, "tcpsplice", ip_port, (char *) 0);
	    _exit (127);
	  }
	break;
      }
  }
  if (splice_pid < 0)
    {
      teardown (name, slot, boot_pid, 0);
      return;
    }

  /* One owner per connection: teardown on splice exit, client hangup,
     idle timeout, or boot death.  The splice-child instant-death fix:
     a splice that exits within the first second while boot/sshd is
     still live almost always means the spliced connect lost the
     race (child answered probe, then died, or splice raced the
     banner).  Re-probe once and re-splice a fresh child; the client
     socket is still ours (the dead splice only dup'd it), so the
     handshake the client is waiting on is unaffected. */
  for (;;)
    {
      struct pollfd p = { clientfd, POLLIN, 0 };
      int splice_dead = waitpid (splice_pid, 0, WNOHANG) > 0;
      if (splice_dead)
	{
	  if (time (0) - started < 2 && kill (boot_pid, 0) == 0
	      && tcp_probe (ip, 22, 2000) == 0)
	    {
	      pid_t np = fork ();
	      if (np == 0)
		{
		  dup2 (clientfd, 0);
		  dup2 (clientfd, 1);
		  close (clientfd);
		  snprintf (ip_port, sizeof ip_port, "%s:22", ip);
		  execl (tcpsplice, "tcpsplice", ip_port, (char *) 0);
		  _exit (127);
		}
	      if (np > 0)
		{
		  splice_pid = np;
		  continue;
		}
	    }
	  break;
	}
      if (waitpid (boot_pid, 0, WNOHANG) > 0)
	break;
      if (poll (&p, 1, 1000) > 0
	  && (p.revents & (POLLIN | POLLHUP))
	  && recv (clientfd, buf, 1, MSG_PEEK | MSG_DONTWAIT) == 0)
	break;
      if (time (0) - started > idle_timeout)
	break;
    }

  teardown (name, slot, boot_pid, splice_pid);
  syslog (LOG_INFO, "subhurd %s torn down", name);
}

/* Status dump (admin surface): one line per ephemeral subhurd
   plus gate totals, written to $BASE/.gate-status (mode 0644) and
   mirrored to syslog.  Operators read the file instead of guessing
   from pidfiles; handlers refresh it on claim/teardown, refill on
   park.  Best-effort: a failed write never fails a session. */
static void
dump_status (int cap, int pool)
{
  char path[600], line[512];
  FILE *f;
  DIR *d;
  struct dirent *e;
  int nrunning = 0, nparked = 0;

  snprintf (path, sizeof path, "%s/.gate-status", base_dir);
  f = fopen (path, "w");
  if (! f)
    return;
  fprintf (f, "gate %d cap %d pool %d draining %d\n",
	   (int) getpid (), cap, pool, draining ? 1 : 0);
  fprintf (f, "running %d parked %d\n", count_running (), count_parked ());
  d = opendir (base_dir);
  if (d)
    {
      while ((e = readdir (d)) != 0)
	{
	  char val[256], ipbuf[64], slotbuf[32];
	  if (strncmp (e->d_name, "eph-", 4) != 0)
	    continue;
	  nrunning++;	/* per-eph lines below; totals from counters */
	  (void) nrunning;
	  if (config_get (e->d_name, "slot", slotbuf, sizeof slotbuf) != 0)
	    snprintf (slotbuf, sizeof slotbuf, "?");
	  if (config_get (e->d_name, "ip", ipbuf, sizeof ipbuf) != 0)
	    snprintf (ipbuf, sizeof ipbuf, "?");
	  {
	    char bp[600];
	    const char *st = "stale";
	    snprintf (bp, sizeof bp, "%s/%s/pids/boot", base_dir, e->d_name);
	    if (read_line (bp, val, sizeof val) == 0)
	      {
		int pid = atoi (val);
		char pp[600];
		snprintf (pp, sizeof pp, "%s/%s/pids/parked", base_dir, e->d_name);
		if (pid > 1 && kill (pid, 0) == 0)
		  st = access (pp, F_OK) == 0 ? "parked" : "running";
	      }
	    snprintf (line, sizeof line, "eph %s slot %s ip %s state %s\n",
		      e->d_name, slotbuf, ipbuf, st);
	    fputs (line, f);
	    syslog (LOG_INFO, "%s", line);
	  }
	}
      closedir (d);
    }
  fclose (f);
  (void) nparked;
}

/* SIGTERM/SIGINT: start draining.  Only flag state here (signal
   safety); the accept loop acts on it. */
static void
on_term (int sig)
{
  (void) sig;
  draining = 1;
}

static int
listen_on (const char *addr, int port)
{
  struct sockaddr_in sa;
  int fd, on = 1;
  memset (&sa, 0, sizeof sa);
  sa.sin_family = AF_INET;
  sa.sin_port = htons (port);
  if (inet_pton (AF_INET, addr, &sa.sin_addr) != 1)
    return -1;
  fd = socket (AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  setsockopt (fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
  if (bind (fd, (struct sockaddr *) &sa, sizeof sa) != 0
      || listen (fd, 16) != 0)
    {
      close (fd);
      return -1;
    }
  return fd;
}

static void
gate_usage (FILE *out)
{
  fprintf (out,
	   "usage: subhurd-gate [-p PORT] [-a ADDR] [-c CAP] [-k POOL]\n"
	   "                    [-t IDLE] [-d BASEDIR] [-b BOOT] [-S TCPSPLICE]\n"
	   "                    [-m MASKS] [-A ALLOWLIST] [-r PERMIN] [-e HELLO]\n"
	   "Ephemeral subhurd SSH gatekeeper: each connection gets a fresh\n"
	   "subhurd (parked pool of -k, cap -c), torn down on disconnect.\n"
	   "  -p PORT        listen port (default 2222)\n"
	   "  -a ADDR        listen address (default 127.0.0.1)\n"
	   "  -c CAP         max concurrent subhurds (default 8)\n"
	   "  -k POOL        parked warm pool size (default: memory budget)\n"
	   "  -t IDLE        session idle timeout seconds (default 7200)\n"
	   "  -d BASEDIR     state dir (SUBHURD_BASE, default /var/lib/subhurds)\n"
	   "  -b BOOT        subhurd-boot path (SUBHURD_BOOT)\n"
	   "  -S TCPSPLICE   tcpsplice path (SUBHURD_TCPSPLICE)\n"
	   "  -m MASKS       extra first-boot mask list (SUBHURD_MASK_FILE)\n"
	   "  -A ALLOWLIST   comma IPv4[/prefix] allowlist (SUBHURD_GATE_ALLOWLIST)\n"
	   "  -r PERMIN      per-source connects/minute, 0=off (default 0)\n"
	   "  -e HELLO       seconds to wait for client first bytes (default 30)\n"
	   "SIGTERM/SIGINT drains: stops accepting, waits for handlers,\n"
	   "then exits (parked ephemerals are swept by the next gate).\n"
	   "Status dump: $BASE/.gate-status refreshed on claim/teardown.\n");
}

int
main (int argc, char **argv)
{
  int port = DEF_PORT, cap = DEF_CAP, pool = -1, idle = DEF_IDLE;
  char *addr = DEF_ADDR;
  int lfd, c, clientfd;
  pid_t refill_pid = 0;
  struct sockaddr_in peer;
  socklen_t plen = sizeof peer;

  while ((c = getopt (argc, argv, "p:a:c:k:t:d:b:S:m:A:r:e:h")) != -1)
    switch (c)
      {
      case 'p':
	port = atoi (optarg);
	break;
      case 'a':
	addr = optarg;
	break;
      case 'c':
	cap = atoi (optarg);
	break;
      case 'k':
	pool = atoi (optarg);
	break;
      case 't':
	idle = atoi (optarg);
	break;
      case 'd':
	base_dir = optarg;
	break;
      case 'b':
	boot_wrapper = optarg;
	break;
      case 'S':
	tcpsplice = optarg;
	break;
      case 'm':
	mask_file = optarg;
	break;
      case 'A':
	allowlist = optarg;
	break;
      case 'r':
	ratelimit_permin = atoi (optarg);
	break;
      case 'e':
	hello_timeout = atoi (optarg);
	break;
      case 'h':
	gate_usage (stdout);
	return 0;
      default:
	gate_usage (stderr);
	return 2;
      }

  if (pool < 0)
    {
      /* Default K: smaller of the cap and a free-memory budget of
	 256 MiB per parked subhurd (04-gatekeeper.md).  */
      FILE *f = fopen ("/proc/meminfo", "r");
      long kb = 0;
      char line[256];
      if (f)
	{
	  while (fgets (line, sizeof line, f))
	    if (sscanf (line, "MemFree: %ld", &kb) == 1)
	      break;
	  fclose (f);
	}
      pool = kb / parked_mem_kb;
      if (pool > cap)
	pool = cap;
    }

  if (! base_dir)
    base_dir = getenv ("SUBHURD_BASE") ?: "/var/lib/subhurds";
  {
    const char *st = getenv ("SUBHURD_UPPER_STORE");
    const char *mn = getenv ("SUBHURD_OVERLAY_MNT");
    char *def;
    if (st && *st)
      store_dir = strdup (st);
    else if (asprintf (&def, "%s/upper-store", base_dir) >= 0)
      store_dir = def;
    if (mn && *mn)
      mnt_root = strdup (mn);
    else if (asprintf (&def, "%s/mnt", base_dir) >= 0)
      mnt_root = def;
    if (! store_dir || ! mnt_root)
      {
	syslog (LOG_ERR, "cannot allocate overlay store/mnt paths");
	return 1;
      }
  }
  if (! boot_wrapper)
    boot_wrapper = getenv ("SUBHURD_BOOT") ?: "/var/lib/subhurds/bin/subhurd-boot";
  if (! tcpsplice)
    tcpsplice = getenv ("SUBHURD_TCPSPLICE") ?: "/var/lib/subhurds/bin/tcpsplice";
  if (! mask_file)
    mask_file = getenv ("SUBHURD_MASK_FILE");
  if (! allowlist)
    allowlist = getenv ("SUBHURD_GATE_ALLOWLIST");
  {
    const char *rl = getenv ("SUBHURD_GATE_RATELIMIT");
    if (rl && *rl && ratelimit_permin == DEF_RATELIMIT)
      ratelimit_permin = atoi (rl);
    const char *ht = getenv ("SUBHURD_GATE_HELLO_TIMEOUT");
    if (ht && *ht && hello_timeout == DEF_HELLO)
      hello_timeout = atoi (ht);
    if (hello_timeout < 0)
      hello_timeout = 0;
    const char *ms = getenv ("SUBHURD_MAXSLOTS");
    if (ms && *ms)
      {
	int v = atoi (ms);
	if (v >= FIRST_SLOT && v <= MAX_SLOTS)
	  max_slots = v;
      }
  }
  {
    const char *bt = getenv ("SUBHURD_BOOT_TIMEOUT");
    if (bt && *bt)
      {
	int v = atoi (bt);
	if (v > 0)
	  boot_timeout = v;
      }
    const char *pm = getenv ("SUBHURD_PARKED_MEM_MB");
    if (pm && *pm)
      {
	int v = atoi (pm);
	if (v > 0)
	  parked_mem_kb = (long) v * 1024;
      }
  }

  openlog ("subhurd-gate", LOG_PID, LOG_DAEMON);
  {
    char slots[600];
    snprintf (slots, sizeof slots, "%s/.slots", base_dir);
    mkdir_p (slots);
  }
  /* Startup order (each step's failure mode observed live):
     1. reap_old_refill(): a surviving orphan refill holds the
        inherited listen socket (successor bind fails EADDRINUSE,
        clients land in a queue nobody accepts) and keeps parking
        ephemerals.  Must die before we bind.
     2. listen: clients get a handler promptly; the ephemeral
        sweep below is slow (per-eph teardown) and must not delay
        the bind (clients saw only "Connection refused").
     3. sweep(start_time): tear down pre-start ephemerals only;
        handlers may already be cold-booting new ones. */
  {
    time_t start_time = time (0);
    reap_old_refill ();
    lfd = listen_on (addr, port);
    if (lfd < 0)
      {
	syslog (LOG_ERR, "cannot listen on %s:%d: %s", addr, port,
		strerror (errno));
	return 1;
      }
    syslog (LOG_INFO, "listening on %s:%d, cap %d, pool %d", addr, port, cap,
	    pool);
    /* Ready file for supervisors/tests: poll this instead of
       connect-probing the listen port -- a probe connect forces
       a handler fork that cold-boots an ephemeral (and at cap=1
       blocks the real first client behind it).  Content is our
       pid; a successor unlinks it in reap_old_refill's stead at
       its own startup via the pid check a poller performs. */
    {
      char ready_path[600];
      snprintf (ready_path, sizeof ready_path, "%s/.gate-ready.%d",
		base_dir, port);
      write_line (ready_path, "%d\n", (int) getpid ());
    }
    sweep (start_time);
  }

  if (pool > 0)
    {
      pid_t pid = fork ();
      if (pid == 0)
	{
	  close (lfd);	/* refill never accepts; don't hold the socket */
	  signal (SIGTERM, SIG_DFL);
	  signal (SIGINT, SIG_DFL);
	  refill (pool, cap);
	}
      else if (pid > 0)
	{
	  refill_pid = pid;
	  /* Record for the next gate's sweep (see there): if this
	     gate is killed, the refill child orphans and keeps
	     parking ephemerals unless the successor reaps it. */
	  char refillpid_path[600];
	  snprintf (refillpid_path, sizeof refillpid_path,
		    "%s/.gate-refill.pid", base_dir);
	  write_line (refillpid_path, "%d\n", (int) pid);
	}
    }

  /* Drain handlers (see on_term): SIGTERM/SIGINT flag `draining`
     instead of dying mid-session.  The accept loop notices, closes
     the listen socket, kills refill (it must not park fresh
     ephemerals during drain), waits for live handlers, and exits.
     Handlers restore SIG_DFL so they do not inherit the flag. */
  signal (SIGTERM, on_term);
  signal (SIGINT, on_term);
  signal (SIGHUP, on_term);

  /* Per-client handlers are forked children of the accept loop;
     without reaping they accumulate as zombies for the gate's whole
     lifetime.  SIG_IGN auto-reaps on POSIX/Hurd.  Set it only here,
     in the parent: the refill child (above) never waitpids, but
     handle_client() does waitpid its own splice/boot children, so
     each handler child restores SIG_DFL before calling it.  */
  signal (SIGCHLD, SIG_IGN);

  dump_status (cap, pool);

  for (;;)
    {
      char peeraddr[64];
      struct pollfd lpfd;
      if (draining)
	break;
      lpfd.fd = lfd;
      lpfd.events = POLLIN;
      if (poll (&lpfd, 1, 1000) < 0)
	{
	  if (errno == EINTR)
	    continue;
	  break;
	}
      if (draining || ! (lpfd.revents & POLLIN))
	continue;
      plen = sizeof peer;
      clientfd = accept (lfd, (struct sockaddr *) &peer, &plen);
      if (clientfd < 0)
	{
	  if (errno == EINTR || errno == EAGAIN)
	    continue;
	  break;
	}
      inet_ntop (AF_INET, &peer.sin_addr, peeraddr, sizeof peeraddr);
      /* Admin gates first (cheap, no boot burned): allowlist, then
	 per-source rate.  Refusals close immediately with no handler
	 fork, so a refused probe costs the gate nothing. */
      if (! ip_allowed (peeraddr, allowlist))
	{
	  syslog (LOG_WARNING, "subhurd-gate: refused %s (allowlist)", peeraddr);
	  close (clientfd);
	  continue;
	}
      if (! rate_check (peeraddr, ratelimit_permin))
	{
	  syslog (LOG_WARNING, "subhurd-gate: refused %s (rate limit %d/min)",
		  peeraddr, ratelimit_permin);
	  close (clientfd);
	  continue;
	}
      /* Hello bound: a connect-and-hold client (including a naive
	 TCP health probe) must not burn a parked/cold boot until the
	 idle timeout.  Wait for the client's first bytes here in the
	 parent *before* forking the handler: no bytes within the
	 hello window means drop.  A real ssh client sends its banner
	 immediately, so the wait is normally already satisfied; the
	 peek leaves the bytes for the splice. */
      if (hello_timeout > 0)
	{
	  struct pollfd hpfd = { clientfd, POLLIN, 0 };
	  int hr = poll (&hpfd, 1, hello_timeout * 1000);
	  if (hr <= 0)
	    {
	      syslog (LOG_INFO, "subhurd-gate: dropped silent %s (hello timeout %ds)",
		      peeraddr, hello_timeout);
	      close (clientfd);
	      continue;
	    }
	  if (recv (clientfd, &peeraddr[0], 1, MSG_PEEK | MSG_DONTWAIT) == 0)
	    {
	      close (clientfd);
	      continue;
	    }
	}
      if (fork () == 0)
	{
	  close (lfd);
	  /* Undo the parent's auto-reap: handle_client waitpids its
	     own children, which SIG_IGN would turn into ECHILD.  */
	  signal (SIGCHLD, SIG_DFL);
	  signal (SIGTERM, SIG_DFL);
	  signal (SIGINT, SIG_DFL);
	  signal (SIGHUP, SIG_DFL);
	  handle_client (clientfd, idle, cap);
	  dump_status (cap, pool);
	  close (clientfd);
	  _exit (0);
	}
      close (clientfd);
      dump_status (cap, pool);
    }

  if (draining)
    {
      syslog (LOG_INFO, "subhurd-gate: draining (SIGTERM)...");
      close (lfd);
      if (refill_pid > 0)
	{
	  char refillpid_path[600];
	  kill (refill_pid, SIGTERM);
	  /* Refill may be blocked in a boot; give it a grace window,
	     then KILL.  (Its parked ephemerals are swept by the next
	     gate startup, which already handles orphans.) */
	  int i;
	  for (i = 0; i < 50 && kill (refill_pid, 0) == 0; i++)
	    usleep (100000);
	  if (kill (refill_pid, 0) == 0)
	    kill (refill_pid, SIGKILL);
	  snprintf (refillpid_path, sizeof refillpid_path,
		    "%s/.gate-refill.pid", base_dir);
	  unlink (refillpid_path);
	}
      /* Wait for live handlers: SIGCHLD is SIG_IGN (auto-reap), so
	 poll count_running for ephemerals instead.  Parked ones are
	 not handlers' sessions; stop when only parked (or none)
	 remain.  Bounded so a wedged handler cannot hang drain
	 forever. */
      {
	int i;
	for (i = 0; i < 120; i++)
	  {
	    if (count_running () <= count_parked ())
	      break;
	    usleep (500000);
	  }
      }
      dump_status (cap, pool);
      syslog (LOG_INFO, "subhurd-gate: drained, exiting");
    }
  return 0;
}
