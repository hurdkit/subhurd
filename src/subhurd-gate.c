/* subhurd-gate: ephemeral subhurd ssh gatekeeper.

   Listens on 127.0.0.1:2222 by default; each connection gets a fresh,
   masked subhurd over an overlay root (the top-level overlayfs mount
   started by subhurd-boot), destroyed on disconnect.  An
   optional -m/SUBHURD_MASK_FILE list adds operator-chosen paths to
   truncate in every ephemeral subhurd on first boot (see
   masks.c's apply_extra_masks).  Keeps K
   subhurds parked (booted, sshd up, no client) to hide boot latency;
   a parked subhurd is claimed by the atomic rename pids/parked ->
   pids/busy, so two connections can never get the same one.  State is
   the per-subhurd directory itself; there is no registry and no lock.

   Runs as root (subhurd-boot starts the overlay mount and `boot`
   needs root to open its stores); the subhurds it creates stay
   unprivileged (`boot` is called without --privileged).  */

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
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <dirent.h>

#include "gate-boot.h"
#include "gate-config.h"
#include "gate-util.h"

/* Drain state: SIGTERM/SIGINT set draining; the accept loop stops
   accepting (closes the listen socket) and exits once no handler
   children remain.  Refill is killed first (it would keep parking
   fresh ephemerals nobody claims).  Without this, SIGTERM orphaned
   handlers + refill, each holding ephemerals until idle timeout. */
static volatile sig_atomic_t draining;

/* Fork the tcpsplice child splicing CLIENTFD to IP:22.  Returns the
   child pid, or -1 on fork failure.  Shared by the initial splice
   and the instant-death re-splice in handle_client (the child
   dup2s the client socket onto stdin/stdout, so the parent keeps
   its fd and the handshake is unaffected by a re-splice). */
static pid_t
fork_splice (const struct gate_config *cfg, int clientfd, const char *ip)
{
  char ip_port[80];
  pid_t pid = fork ();

  if (pid != 0)
    return pid;
  dup2 (clientfd, 0);
  dup2 (clientfd, 1);
  close (clientfd);
  snprintf (ip_port, sizeof ip_port, "%s:22", ip);
  execl (cfg->tcpsplice, "tcpsplice", ip_port, (char *) 0);
  _exit (127);
}

static void
handle_client (const struct gate_config *cfg, int clientfd, int idle_timeout, int cap)
{
  char name[256], ip[64];
  char path[GATE_PATH_BUFLEN], buf[1024];
  pid_t boot_pid = 0, splice_pid;
  int slot = -1, started = (int) time (0);

  if (claim_parked (cfg, name, sizeof name, ip, sizeof ip, &boot_pid, &slot) != 0)
    {
      slot = claim_slot (cfg);
      if (slot < 0 || count_running (cfg) >= cap)
	{
	  /* Slot exhaustion: refuse; ssh clients will retry.  */
	  if (slot >= 0)
	    {
	      snprintf (path, sizeof path, "%s/.slots/%d", cfg->base_dir, slot);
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
	  if (boot_eph (cfg, name, slot, ip, 0, clientfd, &boot_pid) == 0)
	    break;
	  teardown (cfg, name, slot, boot_pid, 0);
	  if (attempt == 0)
	    {
	      slot = claim_slot (cfg);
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
	splice_pid = fork_splice (cfg, clientfd, ip);
	if (splice_pid < 0)
	  continue;
	break;
      }
  }
  if (splice_pid < 0)
    {
      teardown (cfg, name, slot, boot_pid, 0);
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
	      pid_t np = fork_splice (cfg, clientfd, ip);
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

  teardown (cfg, name, slot, boot_pid, splice_pid);
  syslog (LOG_INFO, "subhurd %s torn down", name);
}

/* Status dump (admin surface): one line per ephemeral subhurd
   plus gate totals, written to $BASE/.gate-status (mode 0644) and
   mirrored to syslog.  Operators read the file instead of guessing
   from pidfiles; handlers refresh it on claim/teardown, refill on
   park.  Best-effort: a failed write never fails a session. */
static void
dump_status (const struct gate_config *cfg, int cap, int pool)
{
  char path[GATE_PATH_BUFLEN], line[GATE_LINE_BUFLEN];
  FILE *f;
  DIR *d;
  struct dirent *e;

  snprintf (path, sizeof path, "%s/.gate-status", cfg->base_dir);
  f = fopen (path, "w");
  if (! f)
    return;
  fprintf (f, "gate %d cap %d pool %d draining %d\n",
	   (int) getpid (), cap, pool, draining ? 1 : 0);
  fprintf (f, "running %d parked %d\n", count_running (cfg), count_parked (cfg));
  d = opendir (cfg->base_dir);
  if (d)
    {
      while ((e = readdir (d)) != 0)
	{
	  char val[256], ipbuf[64], slotbuf[32];
	  if (strncmp (e->d_name, "eph-", 4) != 0)
	    continue;
	  /* Totals above come from count_running/count_parked. */
	  if (config_get (cfg->base_dir, e->d_name, "slot", slotbuf, sizeof slotbuf) != 0)
	    snprintf (slotbuf, sizeof slotbuf, "?");
	  if (config_get (cfg->base_dir, e->d_name, "ip", ipbuf, sizeof ipbuf) != 0)
	    snprintf (ipbuf, sizeof ipbuf, "?");
	  {
	    char bp[GATE_PATH_BUFLEN];
	    const char *st = "stale";
	    snprintf (bp, sizeof bp, "%s/%s/pids/boot", cfg->base_dir, e->d_name);
	    if (read_line (bp, val, sizeof val) == 0)
	      {
		int pid = atoi (val);
		char pp[GATE_PATH_BUFLEN];
		snprintf (pp, sizeof pp, "%s/%s/pids/parked", cfg->base_dir, e->d_name);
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

  /* Defaults first; argv and the environment override below. */
  struct gate_config cfg = {
    .max_slots = DEF_MAXSLOTS,
    .boot_timeout = 60,
    .parked_mem_kb = 256 * 1024,
    .hello_timeout = DEF_HELLO,
    .ratelimit_permin = DEF_RATELIMIT,
  };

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
	cfg.base_dir = optarg;
	break;
      case 'b':
	cfg.boot_wrapper = optarg;
	break;
      case 'S':
	cfg.tcpsplice = optarg;
	break;
      case 'm':
	cfg.mask_file = optarg;
	break;
      case 'A':
	cfg.allowlist = optarg;
	break;
      case 'r':
	cfg.ratelimit_permin = atoi (optarg);
	break;
      case 'e':
	cfg.hello_timeout = atoi (optarg);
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
      pool = kb / cfg.parked_mem_kb;
      if (pool > cap)
	pool = cap;
    }

  if (! cfg.base_dir)
    cfg.base_dir = getenv ("SUBHURD_BASE") ?: "/var/lib/subhurds";
  {
    const char *st = getenv ("SUBHURD_UPPER_STORE");
    const char *mn = getenv ("SUBHURD_OVERLAY_MNT");
    char *def;
    /* Initialize DEF so a failed asprintf never leaves cfg pointing
       at an uninitialized (or, on glibc, freed-on-error) pointer. */
    def = NULL;
    if (st && *st)
      cfg.store_dir = strdup (st);
    else if (asprintf (&def, "%s/upper-store", cfg.base_dir) >= 0)
      cfg.store_dir = def;
    if (mn && *mn)
      cfg.mnt_root = strdup (mn);
    else if (asprintf (&def, "%s/mnt", cfg.base_dir) >= 0)
      cfg.mnt_root = def;
    if (! cfg.store_dir || ! cfg.mnt_root)
      {
	syslog (LOG_ERR, "cannot allocate overlay store/mnt paths");
	free ((void *) cfg.store_dir);
	free ((void *) cfg.mnt_root);
	return 1;
      }
  }
  if (! cfg.boot_wrapper)
    cfg.boot_wrapper = getenv ("SUBHURD_BOOT") ?: "/var/lib/subhurds/bin/subhurd-boot";
  if (! cfg.tcpsplice)
    cfg.tcpsplice = getenv ("SUBHURD_TCPSPLICE") ?: "/var/lib/subhurds/bin/tcpsplice";
  if (! cfg.mask_file)
    cfg.mask_file = getenv ("SUBHURD_MASK_FILE");
  if (! cfg.allowlist)
    cfg.allowlist = getenv ("SUBHURD_GATE_ALLOWLIST");
  {
    const char *rl = getenv ("SUBHURD_GATE_RATELIMIT");
    if (rl && *rl && cfg.ratelimit_permin == DEF_RATELIMIT)
      cfg.ratelimit_permin = atoi (rl);
    const char *ht = getenv ("SUBHURD_GATE_HELLO_TIMEOUT");
    if (ht && *ht && cfg.hello_timeout == DEF_HELLO)
      cfg.hello_timeout = atoi (ht);
    if (cfg.hello_timeout < 0)
      cfg.hello_timeout = 0;
    const char *ms = getenv ("SUBHURD_MAXSLOTS");
    if (ms && *ms)
      {
	int v = atoi (ms);
	if (v >= FIRST_SLOT && v <= MAX_SLOTS)
	  cfg.max_slots = v;
      }
  }
  {
    const char *bt = getenv ("SUBHURD_BOOT_TIMEOUT");
    if (bt && *bt)
      {
	int v = atoi (bt);
	if (v > 0)
	  cfg.boot_timeout = v;
      }
    const char *pm = getenv ("SUBHURD_PARKED_MEM_MB");
    if (pm && *pm)
      {
	int v = atoi (pm);
	if (v > 0)
	  cfg.parked_mem_kb = (long) v * 1024;
      }
  }

  openlog ("subhurd-gate", LOG_PID, LOG_DAEMON);
  {
    char slots[GATE_PATH_BUFLEN];
    snprintf (slots, sizeof slots, "%s/.slots", cfg.base_dir);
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
    reap_old_refill (&cfg);
    lfd = listen_on (addr, port);
    if (lfd < 0)
      {
	syslog (LOG_ERR, "cannot listen on %s:%d: %s", addr, port,
		strerror (errno));
	free ((void *) cfg.store_dir);
	free ((void *) cfg.mnt_root);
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
      char ready_path[GATE_PATH_BUFLEN];
      snprintf (ready_path, sizeof ready_path, "%s/.gate-ready.%d",
		cfg.base_dir, port);
      write_line (ready_path, "%d\n", (int) getpid ());
    }
    sweep (&cfg, start_time);
  }

  if (pool > 0)
    {
      pid_t pid = fork ();
      if (pid == 0)
	{
	  close (lfd);	/* refill never accepts; don't hold the socket */
	  signal (SIGTERM, SIG_DFL);
	  signal (SIGINT, SIG_DFL);
	  refill (&cfg, pool, cap);
	}
      else if (pid > 0)
	{
	  refill_pid = pid;
	  /* Record for the next gate's sweep (see there): if this
	     gate is killed, the refill child orphans and keeps
	     parking ephemerals unless the successor reaps it. */
	  char refillpid_path[GATE_PATH_BUFLEN];
	  snprintf (refillpid_path, sizeof refillpid_path,
		    "%s/.gate-refill.pid", cfg.base_dir);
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

  dump_status (&cfg, cap, pool);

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
      if (! ip_allowed (peeraddr, cfg.allowlist))
	{
	  syslog (LOG_WARNING, "subhurd-gate: refused %s (allowlist)", peeraddr);
	  close (clientfd);
	  continue;
	}
      if (! rate_check (peeraddr, cfg.ratelimit_permin))
	{
	  syslog (LOG_WARNING, "subhurd-gate: refused %s (rate limit %d/min)",
		  peeraddr, cfg.ratelimit_permin);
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
      if (cfg.hello_timeout > 0)
	{
	  struct pollfd hpfd = { clientfd, POLLIN, 0 };
	  int hr = poll (&hpfd, 1, cfg.hello_timeout * 1000);
	  if (hr <= 0)
	    {
	      syslog (LOG_INFO, "subhurd-gate: dropped silent %s (hello timeout %ds)",
		      peeraddr, cfg.hello_timeout);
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
	  handle_client (&cfg, clientfd, idle, cap);
	  dump_status (&cfg, cap, pool);
	  close (clientfd);
	  _exit (0);
	}
      close (clientfd);
      dump_status (&cfg, cap, pool);
    }

  if (draining)
    {
      syslog (LOG_INFO, "subhurd-gate: draining (SIGTERM)...");
      close (lfd);
      if (refill_pid > 0)
	{
	  char refillpid_path[GATE_PATH_BUFLEN];
	  kill (refill_pid, SIGTERM);
	  /* Refill may be blocked in a boot; give it a grace window,
	     then KILL.  (Its parked ephemerals are swept by the next
	     gate startup, which already handles orphans.) */
	  if (! gate_wait_pid_dead (refill_pid, 5000))
	    kill (refill_pid, SIGKILL);
	  snprintf (refillpid_path, sizeof refillpid_path,
		    "%s/.gate-refill.pid", cfg.base_dir);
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
	    if (count_running (&cfg) <= count_parked (&cfg))
	      break;
	    usleep (500000);
	  }
      }
      dump_status (&cfg, cap, pool);
      syslog (LOG_INFO, "subhurd-gate: drained, exiting");
    }
  /* cfg.store_dir/mnt_root are heap-owned (strdup/asprintf above);
     free them so exit paths do not leak (the parent frees its copy;
     forked handlers/refill exit via _exit and never free theirs,
     which is correct: their copies die with the process). */
  free ((void *) cfg.store_dir);
  free ((void *) cfg.mnt_root);
  return 0;
}
