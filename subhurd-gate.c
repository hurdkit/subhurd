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

  splice_pid = fork ();
  if (splice_pid < 0)
    {
      teardown (name, slot, boot_pid, 0);
      return;
    }
  if (splice_pid == 0)
    {
      dup2 (clientfd, 0);
      dup2 (clientfd, 1);
      close (clientfd);
      snprintf (ip_port, sizeof ip_port, "%s:22", ip);
      execl (tcpsplice, "tcpsplice", ip_port, (char *) 0);
      _exit (127);
    }

  /* One owner per connection: teardown on splice exit, client hangup,
     idle timeout, or boot death.  */
  for (;;)
    {
      struct pollfd p = { clientfd, POLLIN, 0 };
      if (waitpid (splice_pid, 0, WNOHANG) > 0)
	break;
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

int
main (int argc, char **argv)
{
  int port = DEF_PORT, cap = DEF_CAP, pool = -1, idle = DEF_IDLE;
  char *addr = DEF_ADDR;
  int lfd, c, clientfd;
  struct sockaddr_in peer;
  socklen_t plen = sizeof peer;

  while ((c = getopt (argc, argv, "p:a:c:k:t:d:b:S:m:")) != -1)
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
      default:
	fprintf (stderr,
		 "usage: subhurd-gate [-p PORT] [-a ADDR] [-c CAP] [-k POOL]"
		 " [-t IDLE] [-d BASEDIR] [-b BOOT] [-S TCPSPLICE] [-m MASKS]\n");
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
  {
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
	  refill (pool, cap);
	}
      else if (pid > 0)
	{
	  /* Record for the next gate's sweep (see there): if this
	     gate is killed, the refill child orphans and keeps
	     parking ephemerals unless the successor reaps it. */
	  char refillpid_path[600];
	  snprintf (refillpid_path, sizeof refillpid_path,
		    "%s/.gate-refill.pid", base_dir);
	  write_line (refillpid_path, "%d\n", (int) pid);
	}
    }

  /* Per-client handlers are forked children of the accept loop;
     without reaping they accumulate as zombies for the gate's whole
     lifetime.  SIG_IGN auto-reaps on POSIX/Hurd.  Set it only here,
     in the parent: the refill child (above) never waitpids, but
     handle_client() does waitpid its own splice/boot children, so
     each handler child restores SIG_DFL before calling it.  */
  signal (SIGCHLD, SIG_IGN);

  for (;;)
    {
      clientfd = accept (lfd, (struct sockaddr *) &peer, &plen);
      if (clientfd < 0)
	{
	  if (errno == EINTR)
	    continue;
	  break;
	}
      if (fork () == 0)
	{
	  close (lfd);
	  /* Undo the parent's auto-reap: handle_client waitpids its
	     own children, which SIG_IGN would turn into ECHILD.  */
	  signal (SIGCHLD, SIG_DFL);
	  handle_client (clientfd, idle, cap);
	  close (clientfd);
	  _exit (0);
	}
      close (clientfd);
    }
  return 0;
}
