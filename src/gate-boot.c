/* Boot, claim and teardown of ephemeral subhurds for
   subhurd-gate: slot claiming, cold boots, the parked pool
   (claim/refill), live counts, overlay teardown, and the startup
   sweep of a previous gate's orphans.  Client serving and argv
   parsing stay in subhurd-gate.c; pure helpers are in
   gate-util.c.  All entry points take the gate_config main built. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <poll.h>
#include <time.h>
#include <syslog.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <dirent.h>

#include "gate-boot.h"
#include "gate-util.h"

int
claim_slot (const struct gate_config *cfg)
{
  char path[64];
  int i;
  for (i = FIRST_SLOT; i <= cfg->max_slots; i++)
    {
      if (i == RESERVED_SLOT)
	continue;
      snprintf (path, sizeof path, "%s/.slots/%d", cfg->base_dir, i);
      if (mkdir (path, 0755) == 0)
	return i;
    }
  return -1;
}

/* Boot NAME in SLOT with IP; wait for sshd, watching the boot process
   and (for a connection) the client socket.  With PARKED, marks the
   result parked for the warm pool instead of busy.  */
int
boot_eph (const struct gate_config *cfg, const char *name, int slot, const char *ip, int parked,
	  int clientfd, pid_t *boot_pid)
{
  char dir[GATE_LINE_BUFLEN], path[GATE_PATH_BUFLEN], buf[1024], slotstr[16], ip_port[64];
  pid_t pid;

  snprintf (dir, sizeof dir, "%s/%s", cfg->base_dir, name);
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
  char staged_mask[GATE_PATH_BUFLEN] = "";
  if (cfg->mask_file)
    {
      char *args[] = { "/bin/cp", "--", (char *) cfg->mask_file, staged_mask, NULL };
      snprintf (staged_mask, sizeof staged_mask, "%s/extra-mask", dir);
      if (run_and_wait ("/bin/cp", args) != 0)
	{
	  syslog (LOG_WARNING, "subhurd-gate: cannot stage mask file %s", cfg->mask_file);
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
      if (cfg->mask_file)
	{
	  char mfarg[GATE_MFARG_BUFLEN];
	  int n = snprintf (mfarg, sizeof mfarg, "--mask-file=%s", staged_mask);
	  if (n < 0 || (size_t) n >= sizeof mfarg)
	    _exit (126);
	  execl (cfg->boot_wrapper, "subhurd-boot", name, slotstr, ip, mfarg,
		 (char *) 0);
	}
      else
	execl (cfg->boot_wrapper, "subhurd-boot", name, slotstr, ip, (char *) 0);
      _exit (127);
    }
  snprintf (path, sizeof path, "%s/pids/boot", dir);
  write_line (path, "%d\n", (int) pid);
  *boot_pid = pid;

  snprintf (ip_port, sizeof ip_port, "%s:22", ip);
  {
    int i;
    for (i = 0; i < cfg->boot_timeout; i++)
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
    if (i == cfg->boot_timeout)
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
   cfg->base_dir) so teardown removes exactly this subhurd's upper/work,
   plus the mount goaway, in place of the retired root.delta. */
static void
overlay_paths (const struct gate_config *cfg, const char *name, char *mount, size_t mountlen,
	       char *upper, size_t upperlen,
	       char *work, size_t worklen)
{
  snprintf (mount, mountlen, "%s/%s", cfg->mnt_root, name);
  snprintf (upper, upperlen, "%s/upper/%s", cfg->store_dir, name);
  snprintf (work, worklen, "%s/work/%s", cfg->store_dir, name);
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
void
overlay_teardown (const struct gate_config *cfg, const char *name)
{
  char mount[GATE_PATH_BUFLEN], upper[GATE_PATH_BUFLEN], work[GATE_PATH_BUFLEN], path[768];
  char *args[] = { "subhurd-teardown", (char *) name, NULL };

  overlay_paths (cfg, name, mount, sizeof mount, upper, sizeof upper,
		 work, sizeof work);
  snprintf (path, sizeof path, "%s/bin/subhurd-teardown", cfg->base_dir);
  args[0] = path;
  if (run_and_wait (path, args) != 0)
    syslog (LOG_WARNING, "subhurd-teardown %s failed (continuing)", name);
  rm_rf (upper);
  rm_rf (work);
}

/* TERM PID, poll-reap for TIMEOUT_MS at 100 ms steps, then KILL and
   reap blocking.  Shared by teardown's splice/boot kills: the grace
   windows differed only in length (2 s splice, 10 s boot).  A
   waitpid error (-1, e.g. ECHILD after auto-reap) counts as dead,
   matching the old `!= 0` break condition. */
static void
kill_and_reap (pid_t pid, int timeout_ms)
{
  int i, steps = timeout_ms / 100;

  kill (pid, SIGTERM);
  for (i = 0; i < steps; i++)
    {
      if (waitpid (pid, 0, WNOHANG) != 0)	/* 0: still live */
	break;
      usleep (100000);
    }
  if (i == steps)
    {
      kill (pid, SIGKILL);
      waitpid (pid, 0, 0);
    }
}

/* Poll PID with kill(0) until it dies or TIMEOUT_MS elapses at
   100 ms steps; returns 1 when dead.  For processes that are not
   our children (a previous gate's refill) or whose parent set
   SIGCHLD SIG_IGN (auto-reap breaks waitpid): both must poll
   liveness instead of waitpid. */
int
gate_wait_pid_dead (pid_t pid, int timeout_ms)
{
  int i, steps = timeout_ms / 100;

  for (i = 0; i < steps; i++)
    {
      if (kill (pid, 0) != 0)
	return 1;
      usleep (100000);
    }
  return kill (pid, 0) != 0;
}

/* Kill the boot process, let the proc server reap the subhurd tasks,
   goaway the overlay mount and remove upper/work, remove the
   directory and release the slot.  */
void
teardown (const struct gate_config *cfg, const char *name, int slot, pid_t boot_pid, pid_t splice_pid)
{
  char dir[GATE_LINE_BUFLEN], slotpath[64];

  if (splice_pid > 0)
    kill_and_reap (splice_pid, 2000);
  if (boot_pid > 0)
    kill_and_reap (boot_pid, 10000);
  sleep (2);		/* proc server reaps the subhurd tasks */
  overlay_teardown (cfg, name);
  snprintf (dir, sizeof dir, "%s/%s", cfg->base_dir, name);
  rm_rf (dir);
  snprintf (slotpath, sizeof slotpath, "%s/.slots/%d", cfg->base_dir, slot);
  rmdir (slotpath);
}

/* Claim a parked subhurd by the atomic rename pids/parked -> pids/busy.
   A claim whose sshd never answers tears that subhurd down and returns
   -1 so the caller claims the next one.  */
int
claim_parked (const struct gate_config *cfg, char *name, size_t namelen, char *ip, size_t iplen,
	      pid_t *boot_pid, int *slot)
{
  DIR *d = opendir (cfg->base_dir);
  struct dirent *e;
  if (! d)
    return -1;
  while ((e = readdir (d)) != 0)
    {
      char parked[GATE_PATH_BUFLEN], busy[GATE_PATH_BUFLEN], bootpath[GATE_PATH_BUFLEN], val[256], ipbuf[64];
      pid_t pid;
      int sl;
      if (strncmp (e->d_name, "eph-", 4) != 0)
	continue;
      snprintf (parked, sizeof parked, "%s/%s/pids/parked", cfg->base_dir,
		e->d_name);
      snprintf (busy, sizeof busy, "%s/%s/pids/busy", cfg->base_dir, e->d_name);
      if (access (parked, F_OK) != 0 || rename (parked, busy) != 0)
	continue;
      if (config_get (cfg->base_dir, e->d_name, "slot", val, sizeof val) != 0
	  || config_get (cfg->base_dir, e->d_name, "ip", ipbuf, sizeof ipbuf) != 0)
	{
	  /* Malformed record: tear it down.  Returning it to parked
	     (the old behavior) left count_parked reporting the pool
	     full with an unclaimable entry, so refill never ran and
	     every later claim spun on the same broken record.  The
	     boot pid is unreadable here only if the pidfile exists;
	     teardown with pid 0 still removes dir/slot/upper, and
	     the shared teardown argv-reaps any live straggler. */
	  pid_t deadpid = 0;
	  char deadpath[GATE_PATH_BUFLEN];
	  snprintf (deadpath, sizeof deadpath, "%s/%s/pids/boot",
		    cfg->base_dir, e->d_name);
	  if (read_line (deadpath, val, sizeof val) == 0)
	    deadpid = atoi (val);
	  syslog (LOG_WARNING, "subhurd-gate: tearing down malformed "
		  "parked %s (bad/missing config)", e->d_name);
	  teardown (cfg, e->d_name, 0, deadpid, 0);
	  continue;
	}
      sl = atoi (val);
      snprintf (bootpath, sizeof bootpath, "%s/%s/pids/boot", cfg->base_dir,
		e->d_name);
      if (read_line (bootpath, val, sizeof val) != 0)
	{
	  /* Claimed (parked->busy) but no boot pidfile: the record is
	     unusable and must not strand in busy holding its slot.
	     Tear down (pid 0: argv reap in shared teardown catches
	     any live boot child). */
	  syslog (LOG_WARNING, "subhurd-gate: tearing down claimed %s "
		  "(no boot pidfile)", e->d_name);
	  teardown (cfg, e->d_name, sl, 0, 0);
	  continue;
	}
      pid = atoi (val);
      if (pid <= 1)
	{
	  syslog (LOG_WARNING, "subhurd-gate: tearing down claimed %s "
		  "(bad boot pid %d)", e->d_name, pid);
	  teardown (cfg, e->d_name, sl, 0, 0);
	  continue;
	}
      if (tcp_probe (ipbuf, 22, 2000) != 0)
	{
	  /* Parked but sshd never answered: tear it down, claim next.  */
	  teardown (cfg, e->d_name, sl, pid, 0);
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

int
count_running (const struct gate_config *cfg)
{
  DIR *d = opendir (cfg->base_dir);
  struct dirent *e;
  int n = 0;
  char path[GATE_PATH_BUFLEN];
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
      snprintf (path, sizeof path, "%s/%s/pids/boot", cfg->base_dir, e->d_name);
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

int
count_parked (const struct gate_config *cfg)
{
  DIR *d = opendir (cfg->base_dir);
  struct dirent *e;
  int n = 0;
  char path[GATE_PATH_BUFLEN];
  if (! d)
    return 0;
  while ((e = readdir (d)) != 0)
    {
      if (strncmp (e->d_name, "eph-", 4) != 0)
	continue;
      snprintf (path, sizeof path, "%s/%s/pids/parked", cfg->base_dir, e->d_name);
      if (access (path, F_OK) == 0)
	n++;
    }
  closedir (d);
  return n;
}

void
refill (const struct gate_config *cfg, int k, int cap)
{
  char name[64], ip[64], dir[GATE_PATH_BUFLEN];
  pid_t pid;
  int slot;

  for (;;)
    {
      while (count_parked (cfg) < k && count_running (cfg) < cap)
	{
	  eph_name (name, sizeof name);
	  slot = claim_slot (cfg);
	  if (slot < 0)
	    break;
	  slot_ip (slot, ip, sizeof ip);
	  if (boot_eph (cfg, name, slot, ip, 1, -1, &pid) != 0)
	    {
	      char slotpath[64];
	      snprintf (dir, sizeof dir, "%s/%s", cfg->base_dir, name);
	      /* The failed boot may have created upper/work (and a
		 live mount if boot got that far): tear the overlay
		 down whole instead of leaking the store. */
	      overlay_teardown (cfg, name);
	      rm_rf (dir);
	      snprintf (slotpath, sizeof slotpath, "%s/.slots/%d", cfg->base_dir,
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
   recorded at fork time in a dotfile under cfg->base_dir (not a
   subhurd dir, so listing/slot logic never sees it).
   START_TIME (0 = sweep everything) bounds the ephemeral pass:
   main listens first, then sweeps, so ephemerals created after
   this gate started belong to live handlers and are skipped. */
/* Kill a previous gate's refill child (recorded pidfile) and wait
   for it to die.  Split from sweep() so main can reap before
   listening -- a live orphan holding the inherited listen socket
   makes our bind fail EADDRINUSE -- while the slow ephemeral
   teardown runs after listen. */
void
reap_old_refill (const struct gate_config *cfg)
{
  char refillpid_path[GATE_PATH_BUFLEN];
  char refill_val[64];
  snprintf (refillpid_path, sizeof refillpid_path, "%s/.gate-refill.pid",
	    cfg->base_dir);
  if (read_line (refillpid_path, refill_val, sizeof refill_val) == 0)
    {
      int rpid = atoi (refill_val);
      /* TERM, grace, KILL, grace: a refill blocked inside a boot
	 (boot_eph waitpid / ssh probe) may not act on SIGTERM
	 promptly, and it must be *dead* before we bind. */
      if (rpid > 1)
	{
	  kill (rpid, SIGTERM);
	  if (! gate_wait_pid_dead (rpid, 4000))
	    {
	      kill (rpid, SIGKILL);
	      gate_wait_pid_dead (rpid, 4000);
	    }
	}
      unlink (refillpid_path);
    }
}

void
sweep (const struct gate_config *cfg, time_t start_time)
{
  DIR *d = opendir (cfg->base_dir);
  struct dirent *e;
  int slots[MAX_SLOTS + 1];
  char path[GATE_PATH_BUFLEN], val[256];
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
      if (config_get (cfg->base_dir, e->d_name, "slot", val, sizeof val) == 0)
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
	  snprintf (path, sizeof path, "%s/%s", cfg->base_dir, e->d_name);
	  if (stat (path, &st) == 0 && st.st_mtime >= start_time)
	    continue;
	}
      snprintf (path, sizeof path, "%s/%s/pids/boot", cfg->base_dir, e->d_name);
      if (read_line (path, val, sizeof val) == 0)
	{
	  pid_t pid = atoi (val);
	  if (pid > 1)
	    kill (pid, SIGTERM);
	}
      /* Brief reap window so the child releases the overlay root
	 before goaway (same ordering as subhurd-del and teardown()). */
      sleep (2);
      overlay_teardown (cfg, e->d_name);
      snprintf (path, sizeof path, "%s/%s", cfg->base_dir, e->d_name);
      rm_rf (path);
    }
  closedir (d);
  for (i = FIRST_SLOT; i <= cfg->max_slots; i++)
    if (! slots[i])
      {
	/* A handler may have claimed this slot after the record
	   pass (main listens before sweeping): its marker dir is
	   younger than start_time.  Never free a live claim. */
	struct stat st;
	snprintf (path, sizeof path, "%s/.slots/%d", cfg->base_dir, i);
	if (start_time && stat (path, &st) == 0 && st.st_mtime >= start_time)
	  continue;
	rmdir (path);
      }
}
