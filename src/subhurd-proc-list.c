/* subhurd-proc-list: sample a subhurd's task table from the TOP
   level, driven by subhurd-top.
 *
 * Why a helper binary: the shell cannot issue Mach RPCs, and
 * stock `ps` always contexts on our own proc server
 * (getproc()), which does not know subhurd tasks ("No applicable
 * processes").  The task2proc relay already exists in stock
 * proc (S_proc_task2proc forwards subprocess-namespace tasks to
 * their home proc server), so: pid2task(anchor) -> task2proc ->
 * foreign proc handle -> ps_context_create(handle) ->
 * proc_stat_list_add_all() enumerates the SUBHURD namespace
 * natively.  No Hurd patch needed for same-namespace
 * anchors: enumeration rides the existing task2proc relay.
 * CAVEAT (verified live 2026-12-11): subhurd `boot` creates
 * its own task namespace (boot.c
 * proc_make_task_namespace), so boot/splice tasks are
 * unknown to the top proc server and pid2task(anchor)
 * ESRCHs -- that path proves the mechanism on
 * same-namespace anchors only.  (A getallpids relay branch
 * keyed on the caller handle was prototyped and retired:
 * top-side callers are never in the subhurd namespace, so
 * that branch is unreachable from the top level.)
 *
 * The live subhurd path is --ns (patch 0003): boot's
 * listener thread hands a COPY_SEND of its
 * task_notification_port over $SUBHURD_PROC_NS_SOCK; that
 * right, used as the libps context server, enumerates the
 * subhurd namespace with zero ssh -- including when the
 * subhurd's sshd is down (the degraded-autopsy case).
 * Boot forwards Process RPCs on that port to the inner
 * proc (boot_demuxer), so pids are namespace-local
 * verbatim and no pid translation applies.
 *
 * Output is the stock `ps -F hurd-long` shape (same libps fmt),
 * so top-side and inside samples are interchangeable.  Anchor
 * is the subhurd's boot pid (pids/boot): any child-citizen task
 * works, boot is the one pidfile guaranteed present while up.
 * Exit: 0 sampled, 1 anchor dead/unknown, 2 usage. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <error.h>
#include <limits.h>

#ifdef __GNU__
#include <hurd.h>
#include <hurd/fd.h>
#include <hurd/process.h>
#include <hurd/socket.h>
#include <mach.h>
#include <ps.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#endif

static const char hurd_long_fmt[] =
  "%pid %th %uid %ppid %pgrp %sess %nth %{vsize:Vmem} %rss %cpu "
  "%{utime:User} %{stime:System} %args";

#ifndef __GNU__
#define NS_RETRIES 10
#define NS_RETRY_USEC 200000
#else
/* Bounded retry budgets (total ~2 s each, inside top's timeout 10):
   boot binds its listener shortly after namespace creation, and the
   inner proc registers shortly after that; a sample run immediately
   after boot must not silently degrade to ssh on the first miss. */
#define NS_RETRIES 10
#define NS_RETRY_USEC 200000

/* Connect to boot's namespace socket, retrying briefly while the
   listener comes up.  Returns the fd, or -1 (caller falls back). */
static int
ns_connect (const char *path)
{
  struct sockaddr_un addr;
  int fd, tries;

  if (strlen (path) >= sizeof addr.sun_path)
    {
      errno = ENAMETOOLONG;
      return -1;
    }
  memset (&addr, 0, sizeof addr);
  addr.sun_family = AF_UNIX;
  strcpy (addr.sun_path, path);

  for (tries = 0; tries <= NS_RETRIES; tries++)
    {
      fd = socket (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
      if (fd < 0)
	return -1;
      {
	/* Bound every socket wait: a bound-but-silent endpoint
	   must fail fast to the caller's fallback, never hang the
	   helper when invoked directly (top also wraps timeout 10).
	   pflocal may ignore timeval options; the connect retry
	   budget still bounds the common cases, and top's timeout
	   is the backstop -- documented, not assumed. */
	struct timeval tv = { 2, 0 };
	setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	setsockopt (fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
      }
      if (connect (fd, (struct sockaddr *) &addr, sizeof addr) == 0)
	return fd;
      {
	/* Fail fast on a refusal: the listener exists but is not
	   accepting (boot died, or the socket is reached through an
	   overlay that refuses the connection).  Retrying cannot
	   distinguish "not bound yet" (ENOENT) from "bound but dead"
	   and cost ~2.1 s of the 10 s top budget on every inside-
	   parent fallthrough sample.  Other errors keep retrying. */
	int saved = errno;
	close (fd);
	if (saved == ECONNREFUSED)
	  {
	    errno = saved;
	    return -1;
	  }
      }
      if (tries < NS_RETRIES)
	usleep (NS_RETRY_USEC);
    }
  return -1;
}

/* Receive boot's COPY_SEND of task_notification_port over the
   accepted connection.  pflocal dereferences *num_ports and
   *control_len unconditionally (pipe path), so both are mandatory
   non-NULL -- verified live in the portprobe; NULL faults the
   server and the reply never arrives. */
static error_t
ns_recv_right (int fd, mach_port_t *right)
{
  mach_port_t *ports = NULL;
  mach_msg_type_number_t nports = 0, datalen = 0;
  data_t data = NULL, control = NULL;
  mach_msg_type_number_t controllen = 0;
  mach_port_t addr = MACH_PORT_NULL;
  int outflags = 0;
  error_t err = HURD_DPORT_USE (fd,
    ({
      __socket_recv (port, &addr, 0, &data, &datalen, &ports, &nports,
		     &control, &controllen, &outflags, 4096);
    }));
  if (MACH_PORT_VALID (addr))
    mach_port_deallocate (mach_task_self (), addr);
  if (data)
    vm_deallocate (mach_task_self (), (vm_address_t) data, datalen);
  if (control)
    vm_deallocate (mach_task_self (), (vm_address_t) control, controllen);
  if (!err && nports == 1 && ports && MACH_PORT_VALID (ports[0]))
    {
      *right = ports[0];
      vm_deallocate (mach_task_self (), (vm_address_t) ports,
		     nports * sizeof (mach_port_t));
      return 0;
    }
  if (ports)
    {
      unsigned i;
      for (i = 0; i < nports; i++)
	mach_port_deallocate (mach_task_self (), ports[i]);
      vm_deallocate (mach_task_self (), (vm_address_t) ports,
		     nports * sizeof (mach_port_t));
    }
  return err ? err : EINVAL;
}
#endif

#ifndef __GNU__
int
main (int argc, char **argv)
{
  (void) argc; (void) argv;
  fprintf (stderr, "subhurd-proc-list: Hurd only\n");
  return 2;
}
#else
int
main (int argc, char **argv)
{
  struct ps_context *context;
  struct proc_stat_list *procset;
  struct ps_fmt *fmt;
  struct ps_stream *stream;
  struct ps_fmt_specs specs;
  process_t anchor_proc;
  task_t anchor_task;
  error_t err;
  pid_t anchor_pid;
  unsigned i;

  if (argc == 3 && !strcmp (argv[1], "--ns"))
    {
      /* Namespace-socket path (patch 0003): the received right is
	 boot's task_notification_port send right; used as the libps
	 context server it enumerates the subhurd namespace directly.
	 Caller (subhurd-top) has already gated on socket existence;
	 every failure here is rc 1 (fallback), never a hard error. */
      int fd = ns_connect (argv[2]);
      if (fd < 0)
	{
	  fprintf (stderr, "subhurd-proc-list: ns connect %s: %s\n",
		   argv[2], strerror (errno));
	  return 1;
	}
      err = ns_recv_right (fd, &anchor_proc);
      close (fd);
      if (err)
	{
	  fprintf (stderr, "subhurd-proc-list: ns recv: %s\n", strerror (err));
	  return 1;
	}
    }
  else if (argc == 2)
    {
      char *end = NULL;
      long v = strtol (argv[1], &end, 10);
      /* Reject trailing junk, overflow, and non-positive pids:
	 atoi silently truncated all three (helpers are also
	 invoked directly, not only via subhurd-top's validation). */
      if (! end || *end != '\0' || v <= 1 || v > INT_MAX)
	{
	  fprintf (stderr, "subhurd-proc-list: bad anchor pid %s\n", argv[1]);
	  return 2;
	}
      anchor_pid = (pid_t) v;

      /* Top proc server -> anchor task -> (relay) subhurd proc handle.
	 task2proc on a subprocess-namespace task returns a MOVE_SEND
	 right to the subhurd proc object (S_proc_task2proc relay). */
      anchor_task = pid2task (anchor_pid);
      if (anchor_task == MACH_PORT_NULL)
	{
	  /* pid2task failure arrives as MIG error, not errno (reads
	     "Success"): report both so logs stay truthful.  ESRCH
	     here is the expected shape for a namespace-creating
	     boot (its tasks are citizens of the subhurd proc
	     server, unknown top-side): caller falls back to the
	     ns socket / splice-ssh sampling. */
	  fprintf (stderr, "subhurd-proc-list: pid2task(%d): %s (errno %d)\n",
		   (int) anchor_pid, strerror (errno), errno);
	  return 1;
	}
      err = proc_task2proc (getproc (), anchor_task, &anchor_proc);
      mach_port_deallocate (mach_task_self (), anchor_task);
      if (err)
	{
	  fprintf (stderr, "subhurd-proc-list: task2proc: %s\n", strerror (err));
	  return 1;
	}
    }
  else
    {
      fprintf (stderr, "usage: subhurd-proc-list BOOT_PID | --ns SOCKET_PATH\n");
      return 2;
    }

  /* The context stores the port name without retaining it and
     ps_context_free never deallocates it (libps/context.c), so the
     caller owns the right for the context's whole lifetime. */
  context = NULL;
  procset = NULL;
  fmt = NULL;
  stream = NULL;
  err = ps_context_create (anchor_proc, &context);
  if (err)
    {
      fprintf (stderr, "subhurd-proc-list: ps_context_create: %s\n", strerror (err));
      goto out_fail;
    }
  err = proc_stat_list_create (context, &procset);
  if (err)
    {
      fprintf (stderr, "subhurd-proc-list: proc_stat_list_create: %s\n", strerror (err));
      goto out_fail;
    }
  /* Before the inner proc registers, boot's demuxer rejects
     Process RPCs with MIG_BAD_ID (new_task_notification still
     invalid).  Retry briefly on that exact error -- a wedged or
     dead inner proc must still fail fast to the ssh fallback.
     Retry-safety precondition: in current libps,
     proc_stat_list_add_fn_pids returns on fetch error before
     mutating the list (proclist.c fetch-then-add), so a failed
     MIG_BAD_ID attempt leaves procset untouched.  If libps ever
     gains partial-add semantics, this retry must be removed. */
  err = proc_stat_list_add_all (procset, NULL, NULL);
  if (err == MIG_BAD_ID)
    {
      int tries;
      for (tries = 0; tries < NS_RETRIES; tries++)
	{
	  usleep (NS_RETRY_USEC);
	  err = proc_stat_list_add_all (procset, NULL, NULL);
	  if (!err || err != MIG_BAD_ID)
	    break;
	}
    }
  if (err)
    {
      fprintf (stderr, "subhurd-proc-list: Can't get process list: %s\n", strerror (err));
      goto out_fail;
    }

  /* Stock hurd-long format (utils/ps.c), incl. the abbreviating
     specs, so columns match inside-`ps` byte for byte. */
  static const struct ps_fmt_spec abbrevs[] = {
    { "TT=tty" }, { "SC=susp" }, { "Stat=state" }, { "Command=args" },
    { "SL=sleep" }, { "NTH=nth", "TH" }, { "NI=bpri" }, { "SZ=vsize" },
    { "RSS=rsize" }, { "MsgI=msgin" }, { "MsgO=msgout" }, { 0 }
  };
  specs.specs = abbrevs;
  specs.parent = &ps_std_fmt_specs;
  specs.expansions = NULL;
  err = ps_fmt_create ((char *) hurd_long_fmt, 0, &specs, &fmt);
  if (err)
    {
      char *msg = NULL;
      ps_fmt_creation_error ((char *) hurd_long_fmt, 0, &specs, &msg);
      fprintf (stderr, "subhurd-proc-list: ps_fmt_create: %s (%s)\n",
	       msg ? msg : "?", strerror (err));
      goto out_fail;
    }
  /* Fetch every field the format needs (procinfo/args/etc.):
     psout does this via proc_stat_list_fmt's internal flag
     setting in stock ps; without it rows print '?' fields. */
  err = proc_stat_list_set_flags (procset, ps_fmt_needs (fmt));
  if (err)
    {
      fprintf (stderr, "subhurd-proc-list: proc_stat_list_set_flags: %s\n", strerror (err));
      goto out_fail;
    }

  err = ps_stream_create (stdout, &stream);
  if (err)
    {
      fprintf (stderr, "subhurd-proc-list: ps_stream_create: %s\n", strerror (err));
      goto out_fail;
    }

  err = ps_fmt_write_titles (fmt, stream);
  if (err)
    {
      fprintf (stderr, "subhurd-proc-list: ps_fmt_write_titles: %s\n", strerror (err));
      goto out_fail;
    }
  putchar ('\n');
  {
    unsigned written = 0;
    for (i = 0; i < procset->num_procs; i++)
      {
	err = ps_fmt_write_proc_stat (fmt, procset->proc_stats[i], stream);
	if (! err)
	  {
	    putchar ('\n');
	    written++;
	  }
      }
    /* Teardown (one-shot process, but free explicitly so a
       future loop/driver reusing this shape does not leak the
       anchor right or libps allocations per round). */
    goto out_done;
    out_fail:
      written = 0;
    out_done:
    if (stream)
      ps_stream_free (stream);
    if (fmt)
      ps_fmt_free (fmt);
    if (procset)
      proc_stat_list_free (procset);
    if (context)
      ps_context_free (context);
    mach_port_deallocate (mach_task_self (), anchor_proc);

    /* Zero written rows (empty enumeration, or every row
       faulted mid-walk against a wedged subhurd proc) is
       failure: callers must not print an empty table as
       success. */
    return written > 0 ? 0 : 1;
  }
}
#endif
