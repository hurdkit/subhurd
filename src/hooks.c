/* Boot-time file and passive-translator editing for subhurd-init:
   the rc-script hook editors (host keys, pfinet span replacement,
   ssh probe removal, bash-as-sh) and the fork-free translator
   records.  Everything here runs before any proc server exists, so
   no fork/exec: file edits are seek/write/fsync in process and
   translator records go through file_set_translator directly.
   console() lives here because every init module logs through it
   and host tests link these objects without subhurd-init's main. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

#ifdef __GNU__
#include <hurd.h>
#include <hurd/exec.h>
#include <hurd/fs.h>
#include <hurd/paths.h>
#include <hurd/fd.h>
#include <hurd/port.h>
#include <mach.h>
#include <argz.h>
#endif

/* Runsystem hook text, embedded at build time from
   lib/runsystem.sh (see run_hook.h generation in the Makefile).
   Kept as a shell file so it can be linted with `sh -n` and read
   without C-string quoting; the Makefile regenerates run_hook.h
   whenever the shell file changes. */
#include "run_hook.h"  /* generated: gen/run_hook.h (-I gen) */

#include "hooks.h"

/* Set the passive translator record on NODE_PATH to ARGV (argz).
   Shared by the socket records and the /proc record: remove any
   inherited record first (replacing a long host record in the
   shared xattr block can ERANGE through the overlay), then create.
   NODE_PATH is looked up O_NOTRANS so installing a record never
   autostarts the translator it replaces.  MODE is the lookup mode
   (O_RDWR for the socket nodes, O_RDONLY for /proc: an RDWR lookup
   of a directory fails EISDIR through the overlay).  Lookup
   failures are logged and skipped by the caller-visible contract
   here: the boot must never die over a record. */
static void
set_translator_record (const char *node_path, int mode,
		       char *const *argv_words, size_t nwords)
{
#ifdef __GNU__
  file_t node = file_name_lookup (node_path, mode | O_NOTRANS, 0);
  char *argv = NULL;
  size_t argvlen = 0, i;
  int argz_failed = 0;

  if (node == MACH_PORT_NULL)
    {
      console ("subhurd-init: lookup %s: %s\n", node_path,
	       strerror (errno));
      return;
    }
  (void) file_set_translator (node, FS_TRANS_SET, 0, 0, NULL, 0,
			      MACH_PORT_NULL, MACH_MSG_TYPE_COPY_SEND);
  for (i = 0; i < nwords; i++)
    if (argz_add (&argv, &argvlen, argv_words[i]))
      { argz_failed = 1; break; }
  if (argz_failed)
    console ("subhurd-init: argz for %s: %s\n", node_path,
	     strerror (errno));
  else
    {
      error_t err =
	file_set_translator (node, FS_TRANS_SET, 0, 0, argv, argvlen,
			     MACH_PORT_NULL, MACH_MSG_TYPE_COPY_SEND);
      if (err)
	console ("subhurd-init: set translator %s: %s\n", node_path,
		 strerror (err));
    }
  free (argv);
  mach_port_deallocate (mach_task_self (), node);
#endif
}

/* Point /servers/socket/{2,26} at a subhurd pfinet on the boot -f
   eth0 mapping (to the host mux port for this slot).  The base image's
   records name the host's eth0m/0 pfinet (see the call site); both
   records must name the same server pair the Debian default uses
   (mirrored from the base image: socket/2 carries -6 with
   --interface, socket/26 carries -4).  Uses
   file_set_translator directly because no proc server exists yet to
   fork settrans against.  Failures are logged, not fatal: ifup will
   surface a broken record as a network failure.

   The --interface value is the bare Mach device name (eth0), not a
   path, on purpose.  pfinet's ethernet_open() takes two paths
   depending on whether file_name_lookup() of the interface name
   succeeds: a path that resolves to a file opens the file as a
   device master (device_open(file, "eth")), while a bare name that
   does not resolve as a file falls back to the privileged device
   master (proc_getprivports) and opens the device by name.  In a
   subhurd only the second path reaches the boot -f mapping
   (eth0 -> the host mux port for this slot): the file path lands on
   /dev/eth0's devnode translator, whose master file is /dev/net
   (netdde on the REAL kernel master, registered through the
   overlay's top-level proc), bypassing the slot fabric entirely.
   The bare name must therefore NOT resolve as a file from pfinet's
   cwd (the socket directory when autostarted): no /eth0 symlink is
   installed any more, and an autostarted pfinet's cwd is the socket
   node's directory, which has no "eth0" entry.  The bare-name
   branch installs the BPF receive filter first (patched pfinet,
   falling back to the legacy pushlit filter only if BPF is
   refused), because userspace device servers (eth-multiplexer)
   implement net_set_filter() for BPF only.  The bare name also
   keeps the device name pfinet reports to ifconfig in sync with
   the /etc/network/interfaces entry, so ifup's fsys_set_options
   call targets the existing device instead of creating a second
   one.  */
void
set_socket_translators (void)
{
#ifdef __GNU__
  /* The Debian default pair, mirrored from the base image's top-level
     records (only the interface differs): socket/2 carries
     "-6 <other> --interface=eth0", socket/26 carries "-4 <other>".
     Either stub, autostarted, becomes the main server: it binds its
     family active-only on the other node and serves the bootstrap
     port.  (An earlier subhurd-init swapped the families and gave
     both stubs --interface; that was wrong but not the networking
     blocker -- the blocker was autostart parentage, see
     ensure_pfinet_hook.)  The -4 stub carries no --interface, as at
     top level. */
  static const struct { const char *node; const char *other; const char *fam; bool iface; } socks[] =
    {
      { "/servers/socket/2", "/servers/socket/26", "-6", true },
      { "/servers/socket/26", "/servers/socket/2", "-4", false },
    };
  /* The records stay short (Debian default shape): ifup/ifconfig
     sets address/netmask/gateway on the running pfinet, so they do
     not belong in the passive record.  --interface appears only on
     the -6 stub, as at top level. */
  for (size_t i = 0; i < sizeof socks / sizeof socks[0]; i++)
    {
      char *words[] = { "/hurd/pfinet", (char *) socks[i].fam,
			(char *) socks[i].other,
			socks[i].iface ? "--interface=eth0" : NULL };
      set_translator_record (socks[i].node, O_RDWR, words,
			     socks[i].iface ? 4 : 3);
    }
#endif
}

/* Install the passive procfs record on /proc (see the call site for
   why: rcS's mount fork through the child exec hangs on the
   cross-auth reauth).  The record is the same one `mount -t proc
   none /proc -ocompatible` would write: /hurd/procfs --compatible
   none.  Fork-free (file_set_translator, like the socket records);
   the fs starts the translator on first lookup.  A missing /proc
   directory is logged and skipped (rcS mounts as before). */
void
install_procfs_record (void)
{
#ifdef __GNU__
  /* O_RDONLY, not O_RDWR: /proc is a directory, and an RDWR lookup
     fails EISDIR through the overlay (observed live).  The node
     needs no write mode for file_set_translator. */
  char *words[] = { "/hurd/procfs", "--compatible", "none" };
  set_translator_record ("/proc", O_RDONLY, words, 3);
#endif
}

/* Strip the inherited passive translator record on /dev/eth0m for
   non-mux-host children.  The base image ships eth0m bound to the
   top-level mux (--interface=/dev/vnet0); through a nested lower
   that record reaches depth-2+ merged views, and any lookup of
   /dev/eth0m there autostarts a mux on a device that does not
   exist in that namespace, hanging until timeout (observed live:
   depth-2 pfinet startup wedged on the eth0m lookup, TCP dead
   while ICMP answered via promiscuous eth0).  Mux hosts
   (marker present) keep the record: their hook
   replaces it active-only with --interface=/dev/eth0.  Non-hosts
   never legitimately traverse /dev/eth0m (their eth0 is the
   boot -f slot mapping), so clearing the record is safe.
   O_RDONLY + O_NOTRANS so the strip never autostarts the record
   it removes; failures log and skip (boot must not die here). */
void
strip_eth0m_record (void)
{
#ifdef __GNU__
  file_t node = file_name_lookup ("/dev/eth0m", O_RDONLY | O_NOTRANS, 0);
  if (node == MACH_PORT_NULL)
    {
      if (errno != ENOENT)
	console ("subhurd-init: lookup /dev/eth0m: %s\n", strerror (errno));
      return;
    }
  {
    error_t err = file_set_translator (node, FS_TRANS_SET, 0, 0, NULL, 0,
				       MACH_PORT_NULL,
				       MACH_MSG_TYPE_COPY_SEND);
    if (err)
      console ("subhurd-init: strip /dev/eth0m record: %s\n",
	       strerror (err));
  }
  mach_port_deallocate (mach_task_self (), node);
#endif
}

void
console (const char *fmt, ...)
{
  va_list ap;
  va_start (ap, fmt);
  vfprintf (stderr, fmt, ap);
  va_end (ap);
}

/* Slurp PATH ("r+") whole into memory.  Returns the buffer (caller
   frees) and its length, or NULL with a console diagnostic.  The
   three hook editors below all need the whole file at once: the
   marker search in particular must not miss a marker straddling a
   read-chunk boundary, which the old chunked scan could. */
static char *
slurp_rw (const char *path, FILE **out_u, long *out_len)
{
  FILE *u = fopen (path, "r+");
  char *contents;
  long len;

  if (! u)
    {
      console ("subhurd-init: open %s: %s\n", path, strerror (errno));
      return NULL;
    }
  if (fseek (u, 0, SEEK_END) != 0 || (len = ftell (u)) < 0
      || fseek (u, 0, SEEK_SET) != 0
      || ! (contents = malloc (len + 1)))
    {
      console ("subhurd-init: size %s: %s\n", path, strerror (errno));
      fclose (u);
      return NULL;
    }
  if (fread (contents, 1, len, u) != (size_t) len)
    {
      console ("subhurd-init: read %s: %s\n", path, strerror (errno));
      free (contents);
      fclose (u);
      return NULL;
    }
  contents[len] = '\0';
  *out_u = u;
  *out_len = len;
  return contents;
}

/* Seek to OFF in U, write DATA[0..LEN), flush and fsync.  Shared by
   the hook editors: the tail-rewrite after an insertion must reach
   the pager-backed upper, and fclose alone does not fsync there
   (see write_file). */
/* Returns 0 on success (flushed + fsynced), -1 on failure with a
   console diagnostic.  Callers that write in pieces (the pfinet
   hook insertion) must treat a piece failure as fatal to the
   edit and roll back, or a marker-present but tail-corrupt
   script survives to boot. */
static int
write_at (FILE *u, long off, const char *data, size_t len,
	  const char *what, const char *path)
{
  if (fseek (u, off, SEEK_SET) != 0
      || fwrite (data, 1, len, u) != len
      || fflush (u) != 0)
    {
      console ("subhurd-init: write %s hook (%s): %s\n", what, path,
	       strerror (errno));
      return -1;
    }
  if (fsync (fileno (u)) < 0)
    {
      console ("subhurd-init: fsync %s hook (%s): %s\n", what, path,
	       strerror (errno));
      return -1;
    }
  return 0;
}

/* Truncate U to LEN bytes and fsync: rollback for a failed
   multi-piece hook edit (the file held LEN bytes before us). */
static int
truncate_at (FILE *u, long len, const char *what, const char *path)
{
  if (fseek (u, len, SEEK_SET) != 0
      || fflush (u) != 0
      || ftruncate (fileno (u), len) != 0
      || fsync (fileno (u)) < 0)
    {
      console ("subhurd-init: rollback %s hook (%s): %s\n", what, path,
	       strerror (errno));
      return -1;
    }
  return 0;
}

/* Append the SSH host-key generation hook to /etc/init.d/urandom's
   upper copy (see the call site in main for why urandom, and why not
   a new rcS.d script).  Split out of main so the marker-hit path can
   also ensure it: a subhurd masked by an older subhurd-init without
   the hook must gain it on the next boot, while the marker check
   otherwise skips the whole mask list.  Idempotent via the marker
   comment; ssh-keygen -A itself is a no-op once keys exist.  */
void
ensure_hostkey_hook (void)
{
  static const char keygen_hook[] =
    "\n# subhurd-init hook: generate SSH host keys once (see\n"
    "# subhurd-init.c).  No-op once keys exist (ssh-keygen -A\n"
    "# keeps them); running it on every boot is harmless.\n"
    "if [ \"$1\" = start ] || [ -z \"$1\" ]; then\n"
    "  /usr/bin/ssh-keygen -A\n"
    "fi\n";
  static const char marker[] = "subhurd-init hook";
  FILE *u;
  char *contents;
  long len;

  contents = slurp_rw ("/etc/init.d/urandom", &u, &len);
  if (! contents)
    return;
  if (! memmem (contents, len, marker, sizeof marker - 1))
    write_at (u, len, keygen_hook, strlen (keygen_hook),
	      "urandom", "/etc/init.d/urandom");
  free (contents);
  fclose (u);
}

/* Start the subhurd's pfinet from runsystem, before init/rcS.
   Autostarting it through the overlay (the passive record on
   /servers/socket/2) parents the new task under the overlay's
   top-level proc server: the overlay task is unknown to the
   child's proc server, so proc_task2proc there fails ESRCH (the
   child's host-priv is boot's pseudo port, whose pset enumeration
   cannot discover a task created by a top-level task), and even
   the top-parented fallback inherits the REAL kernel device
   master, so device_open("eth0") never reaches the boot -f slot
   fabric.  A pfinet started by the runsystem shell -- a proper
   child-proc citizen -- gets the child's privileged ports (the
   pseudo master) and opens eth0 through the -f mapping.  Insert
   the settrans just before runsystem execs init, so it is
   guaranteed to precede rcS networking (which a depend.boot edge
   could not promise against startpar parallelism).  settrans -a
   waits for the startup handshake: if pfinet cannot open eth0 it
   exits, settrans fails, and boot continues (ifup will report the
   network failure as before).  Idempotent via the marker comment,
   like the hostkey hook.  The insertion rewrites the small tail
   of runsystem.gnu in the upper copy. */
void
ensure_pfinet_hook (void)
{
  static const char anchor[] = "exec ${init} ${single} -a";
  /* Hook text lives in lib/runsystem.sh, embedded via
     run_hook.h as RUNSYSTEM_HOOK (see top of file). */
  /* No poke loop: SIGINTs to scripts blocked in RPCs corrupt their
     interruptible-RPC state (replies land on destroyed reply ports
     and the client waits forever), which wedges more than the
     lost-SIGCHLD wakeup it was meant to cure.  Shell waitforjob
     wedges, when they occur, are poked by hand.
     DEPRECATED (proc relay fix, 3p/hurd 61f7e5b2): the lost wakeup
     itself is fixed upstream by deferring parent alerts for
     unlinked records; this note and the bash-as-sh / pre-run /
     watchdog workarounds below are retained until that proc is
     shipped in the deb/image payload and A/B-verified, then they
     should be deleted (see ensure_bash_as_sh). */
  /* The hook is a SPAN: from the first line of RUNSYSTEM_HOOK to the
     anchor line.  On a marker bump (hook text changed materially),
     REPLACE that span with the new text instead of appending a
     second block: runsystem executes top to bottom, so a stale
     single-interface pfinet line above the anchor would boot first
     and EBUSY the dual-interface replacement (the pre-full-B
     upgrade bug this replaces).  The span start is the hook's first
     line text; the span end is the anchor.  Anything outside the
     span is preserved verbatim.  The mux lines inside the span
     are gated on /etc/subhurd-parent-mux (written by
     subhurd-boot for mux-host boots only), so one hook text
     serves every depth. */
  static const char marker[] = "subhurd-init hook retry: start pfinet as a child-proc citizen, mux gated";
  static const char span_start[] =
    "# subhurd-init hook: start pfinet as a child-proc citizen";
  FILE *u;
  char *contents, *at, *ss;
  long len;
  int already;

  contents = slurp_rw ("/etc/hurd/runsystem.gnu", &u, &len);
  if (! contents)
    return;
  already = memmem (contents, len, marker, sizeof marker - 1) != NULL;
  at = strstr (contents, anchor);
  ss = strstr (contents, span_start);
  if (! at)
    console ("subhurd-init: runsystem anchor not found (pfinet hook skipped)\n");
  else if (! already)
    {
      /* Replace [start, anchor) with RUNSYSTEM_HOOK when a stale
	 span exists (ss before at); otherwise insert at the anchor.
	 Build the new file image in memory first (prefix + hook +
	 tail from the anchor), then write it in ONE write_at from
	 offset 0 and truncate: no piece can observe a half-spliced
	 file, and a failed write rolls back by truncating to the
	 original length (the next boot re-attempts the edit). */
      long start = (ss && ss < at) ? (long) (ss - contents) : (long) (at - contents);
      long anchor_off = (long) (at - contents);
      long hook_len = (long) strlen (RUNSYSTEM_HOOK);
      long tail_len = len - anchor_off;
      long new_len = start + hook_len + tail_len;
      char *img = malloc (new_len > 0 ? new_len : 1);
      if (! img)
	{
	  console ("subhurd-init: runsystem splice: out of memory\n");
	  free (contents);
	  fclose (u);
	  return;
	}
      memcpy (img, contents, start);
      memcpy (img + start, RUNSYSTEM_HOOK, hook_len);
      memcpy (img + start + hook_len, contents + anchor_off, tail_len);
      if (write_at (u, 0, img, new_len, "runsystem", "/etc/hurd/runsystem.gnu") < 0
	  || truncate_at (u, new_len, "runsystem", "/etc/hurd/runsystem.gnu") < 0)
	truncate_at (u, len, "runsystem", "/etc/hurd/runsystem.gnu");
      free (img);
    }
  free (contents);
  fclose (u);
}

/* Remove the /etc/init.d/ssh version probe line.  The probe
   `( /usr/sbin/sshd -\? 2>&1 | grep -q OpenSSH ) || exit 0` wedges
   indefinitely when run under the child's auth/proc (observed:
   the probe process alive for minutes, sshd service never
   starting, while the same probe exits instantly at top level
   and in a file-view chroot under top auth/proc).  The probe only
   guards against a missing sshd binary, which test -x already
   covers; deleting the line (commenting it out in the upper copy)
   lets the real daemon start.  Idempotent via marker substring. */
void
ensure_ssh_probe_removed (void)
{
  static const char probe[] =
    "( /usr/sbin/sshd -\\? 2>&1 | grep -q OpenSSH ) 2>/dev/null || exit 0";
  FILE *u;
  char *contents, *at;
  long len;

  contents = slurp_rw ("/etc/init.d/ssh", &u, &len);
  if (! contents)
    return;
  at = strstr (contents, probe);
  if (at)
    {
      long off = at - contents;
      contents[off] = '#';
      write_at (u, off, contents + off, len - off, "ssh",
		"/etc/init.d/ssh");
    }
  free (contents);
  fclose (u);
}

/* Point /bin/sh at bash in the upper.  Dash's waitforjob loses
   SIGCHLD wakeups under the child's proc server (traced: dash
   reaps a child via proc_wait, gets ECHILD, then sigsuspends in
   gsync_wait for a SIGCHLD that was already delivered and never
   comes again), wedging every rc service script at its first
   external command until SIGINT pokes it awake.  Bash-as-sh waits
   with a different loop that does not strand.  Init scripts are
   POSIX sh; bash in sh mode runs them (the few dashisms in Debian
   rc scripts are also bash-compatible).  The unlink+symlink goes
   through the overlay, so the top level's /bin/sh is untouched.

   DEPRECATED (proc relay fix, 3p/hurd 61f7e5b2): proc now defers
   parent alerts for unlinked records until S_proc_child links
   them, so dash no longer loses the wakeup.  Retire this once the
   fixed proc ships in the deb/image payload (today it is only
   deployed loose by smoke) and a dash A/B boot passes; delete
   together with the rcS pre-run and the procfs watchdog/warmup
   in lib/runsystem.sh, each in its own commit with smoke. */
void
ensure_bash_as_sh (void)
{
  if (unlink ("/bin/sh") < 0 && errno != ENOENT)
    console ("subhurd-init: unlink /bin/sh: %s\n", strerror (errno));
  if (symlink ("/bin/bash", "/bin/sh") < 0 && errno != EEXIST)
    console ("subhurd-init: symlink /bin/sh: %s\n", strerror (errno));
}

void
rm_ssh_host_keys (void)
{
  DIR *d = opendir ("/etc/ssh");
  struct dirent *e;
  if (! d)
    {
      console ("subhurd-init: opendir /etc/ssh: %s\n", strerror (errno));
      return;
    }
  while ((e = readdir (d)) != 0)
    if (strncmp (e->d_name, "ssh_host_", 9) == 0)
      {
	char path[256];
	snprintf (path, sizeof path, "/etc/ssh/%s", e->d_name);
	unlink (path);
      }
  closedir (d);
}
