/* First-boot identity masks for subhurd-init: the built-in mask
   list (hostname, machine-id, interfaces, locked passwords, socket
   translator records via hooks.c), the operator extra-mask list
   with its refusal predicate, and the password-lock rewrite.
   Split from subhurd-init.c so the host tests can link the pure
   helpers (extra_mask_refused_name, lock_passwords,
   default_gateway) without the Hurd handoff in main. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <ctype.h>
#include <sys/stat.h>

#include "hooks.h"
#include "masks.h"
#include "md5.h"

static int
write_file (const char *path, const char *data, size_t len, mode_t mode)
{
  int fd = open (path, O_WRONLY | O_CREAT | O_TRUNC, mode);
  int failed = 0;
  if (fd < 0)
    {
      console ("subhurd-init: open %s: %s\n", path, strerror (errno));
      return -1;
    }
  if (write (fd, data, len) != (ssize_t) len)
    {
      console ("subhurd-init: write %s: %s\n", path, strerror (errno));
      failed = 1;
    }
  /* fsync before close: the subhurd ext2fs is a pager-backed fs over
     the upper store, and without it the data blocks can reach the
     upper while the inode/directory metadata stays only in the
     pager cache of this soon-to-exit task.  Observed on the demo
     subhurd: file contents present in free blocks, inodes and
     directory entries still pointing at the base image, so the
     subhurd booted with the host's hostname/interfaces/host keys.
     fsync forces file_update(wait) in libdiskfs (file-sync.c),
     which writes the inode and, for a journaled fs, commits the
     transaction.  The parent directory entry is covered by the
     same transaction commit on a journaled fs; on a journal-less
     fs the caller syncs the tree before handing off (see main).  */
  if (fsync (fd) < 0)
    {
      console ("subhurd-init: fsync %s: %s\n", path, strerror (errno));
      failed = 1;
    }
  close (fd);
  return failed ? -1 : 0;
}

/* Apply user-supplied extra masks from PATH (inside the subhurd, so
   through the overlay; subhurd-boot passes a per-subhurd copy
   under $BASE/<name>/extra-mask).  Format: one absolute path per
   line; blank lines and lines starting with '#' are ignored, leading
   and trailing whitespace/CR is stripped.  Each listed path is
   truncated to zero length in the upper (the base image's copy stays
   untouched), so the subhurd sees an empty file where the top level
   has content.  Truncation is O_TRUNC + fsync before close -- the
   same pager-cache durability rule as write_file: without the fsync
   the truncated inode can stay only in this exiting task's cache and
   the subhurd would see the base contents.

   The whole list is read into memory before any truncation, so a
   list that (incautiously) names itself cannot corrupt its own
   remaining entries (and the list file itself is refused below).

   Safety: extras are operator-supplied while the built-in list is
   compiled-in and boot-critical, so refuse anything that could
   break the subhurd's own boot or undo a built-in mask:
     - paths under /proc, /sys, /dev (pseudo-filesystems);
     - the marker, /etc/init.d/urandom (hostkey hook carrier);
     - every built-in destination: hostname, machine-id, network
       interfaces, hosts, fstab, passwd/shadow/group/gshadow,
       authorized_keys, /servers/socket/{2,26} accounting (regular
       files only are truncated anyway, but be explicit), and
       /etc/ssh/ssh_host_* (regenerated host keys).
   Checks are made on the canonical path (realpath resolves
   symlinks, //, and ./..) AND by inode against the sensitive files,
   so hardlinks and symlinks cannot bypass them.  Only regular
   files are truncated, opened O_NONBLOCK so a FIFO can never wedge
   boot waiting for a reader.  A refused or missing path is logged
   and skipped, never fatal: a typo must not brick the subhurd.  */
#define EXTRA_MASK_MAX_LINE 1024
#define EXTRA_MASK_MAX_ENTRIES 4096

struct extra_mask_entry
{
  char *path;			/* validated, canonicalized copy */
  size_t lineno;
};

static const char *const extra_mask_refused_prefixes[] = {
  "/proc/", "/sys/", "/dev/", "/servers/socket/2", "/servers/socket/26",
};

static const char *const extra_mask_refused_files[] = {
  MARKER, FLAVOUR_MARKER, "/etc/hostname", "/etc/machine-id",
  "/etc/network/interfaces",
  "/etc/hosts", "/etc/fstab", "/etc/passwd", "/etc/shadow",
  "/etc/group", "/etc/gshadow", "/etc/passwd-", "/etc/shadow-",
  "/etc/group-", "/etc/gshadow-", "/home", "/etc/init.d/urandom",
  "/root/.ssh/authorized_keys",
};

/* True if CANON (a realpath() result) exactly names a refused file
   or lives under a refused prefix.  ssh_host_* keys get a directory
   + prefix test in the caller via the /etc/ssh/ prefix below.  */
int
extra_mask_refused_name (const char *canon)
{
  size_t i;
  for (i = 0; i < sizeof extra_mask_refused_files
       / sizeof extra_mask_refused_files[0]; i++)
    if (! strcmp (canon, extra_mask_refused_files[i]))
      return 1;
  for (i = 0; i < sizeof extra_mask_refused_prefixes
       / sizeof extra_mask_refused_prefixes[0]; i++)
    {
      /* Trailing-slash prefixes ("/proc/") already encode the
	 boundary: a match means CANON is strictly under them.
	 Bare prefixes ("/servers/socket/2") need the explicit
	 end-or-slash check so "/servers/socket/2extra" passes.
	 (The boundary check on a slashed prefix tested the char
	 after the slash, which is never '/' or NUL, silently
	 admitting every /proc/, /sys/, /dev/ mask.) */
      const char *pfx = extra_mask_refused_prefixes[i];
      size_t n = strlen (pfx);
      if (! strncmp (canon, pfx, n)
	  && (pfx[n - 1] == '/' || canon[n] == '\0' || canon[n] == '/'))
	return 1;
    }
  /* Fresh host keys are built-in state; never truncate them.  */
  if (! strncmp (canon, "/etc/ssh/ssh_host_", 18))
    return 1;
  return 0;
}

static void
apply_extra_masks (const char *path)
{
  static struct extra_mask_entry entries[EXTRA_MASK_MAX_ENTRIES];
  size_t n_entries = 0, i;
  char *list_canon = realpath (path, NULL);
  FILE *f = fopen (path, "r");
  char line[EXTRA_MASK_MAX_LINE];
  size_t lineno = 0;
  int oversize = 0;

  if (! f)
    {
      console ("subhurd-init: extra-mask file %s: %s (skipped)\n",
	       path, strerror (errno));
      free (list_canon);
      return;
    }
  /* Pass 1: parse the whole list into memory.  Entries keep their
     raw (validated-absolute) spelling for logging; canonicalization
     and refusal checks happen in pass 2, after the file is closed,
     so truncating the list file itself cannot occur mid-parse.  */
  while (fgets (line, sizeof line, f))
    {
      char *p = line, *copy;
      size_t len;
      int overlong_eof = 0;

      lineno++;
      len = strlen (line);
      if (len == sizeof line - 1 && line[len - 1] != '\n')
	{
	  /* Overlong line: consume the rest so the continuation is
	     not mistaken for a fresh entry, and drop this entry.
	     Hitting EOF while consuming ends the parse: looping back
	     into fgets on an EOF/error stream is undefined, so break
	     out instead (the overlong entry is already dropped). */
	  int c;
	  oversize = 1;
	  while ((c = fgetc (f)) != EOF && c != '\n')
	    ;
	  if (c == EOF)
	    overlong_eof = 1;
	  console ("subhurd-init: extra-mask %s:%zu: line too long (skipped)\n",
		   path, lineno);
	  if (overlong_eof)
	    break;
	  continue;
	}
      while (isspace ((unsigned char) *p))
	p++;
      if (! *p || *p == '#')
	continue;
      len = strlen (p);
      while (len > 0 && isspace ((unsigned char) p[len - 1]))
	p[--len] = '\0';
      if (n_entries >= EXTRA_MASK_MAX_ENTRIES)
	{
	  console ("subhurd-init: extra-mask %s: too many entries (max %d, rest skipped)\n",
		   path, EXTRA_MASK_MAX_ENTRIES);
	  break;
	}
      copy = strdup (p);
      if (! copy)
	{
	  console ("subhurd-init: extra-mask %s:%zu: out of memory (skipped)\n",
		   path, lineno);
	  continue;
	}
      entries[n_entries].path = copy;
      entries[n_entries].lineno = lineno;
      n_entries++;
    }
  fclose (f);
  (void) oversize;

  /* Sensitive-file identities for the inode check: stat the refused
     files once; a candidate whose (dev,ino) matches any of them is
     refused even under an innocent name (hardlink).  The list file
     itself is added so self-masking is refused by identity too.  */
  struct { dev_t dev; ino_t ino; int valid; } sensitive[
      sizeof extra_mask_refused_files / sizeof extra_mask_refused_files[0] + 1];
  size_t n_sensitive = 0;
  for (i = 0; i < sizeof extra_mask_refused_files
       / sizeof extra_mask_refused_files[0]; i++)
    {
      struct stat st;
      if (stat (extra_mask_refused_files[i], &st) == 0)
	{
	  sensitive[n_sensitive].dev = st.st_dev;
	  sensitive[n_sensitive].ino = st.st_ino;
	  sensitive[n_sensitive].valid = 1;
	  n_sensitive++;
	}
    }
  if (list_canon)
    {
      struct stat st;
      if (stat (list_canon, &st) == 0)
	{
	  sensitive[n_sensitive].dev = st.st_dev;
	  sensitive[n_sensitive].ino = st.st_ino;
	  sensitive[n_sensitive].valid = 1;
	  n_sensitive++;
	}
    }

  /* Pass 2: validate and truncate. */
  for (i = 0; i < n_entries; i++)
    {
      const char *raw = entries[i].path;
      size_t ln = entries[i].lineno;
      char *canon = realpath (raw, NULL);
      struct stat st;
      int fd;

      if (raw[0] != '/')
	{
	  console ("subhurd-init: extra-mask %s:%zu: not absolute: %s\n",
		   path, ln, raw);
	  free (canon);
	  continue;
	}
      if (! canon)
	{
	  /* realpath fails for missing paths (the common ENOENT case)
	     and for unresolved components; log the raw spelling.  */
	  console ("subhurd-init: extra-mask %s:%zu: %s: %s\n",
		   path, ln, raw, strerror (errno));
	  continue;
	}
      if (extra_mask_refused_name (canon)
	  || (list_canon && ! strcmp (canon, list_canon)))
	{
	  console ("subhurd-init: extra-mask %s:%zu: refused: %s\n",
		   path, ln, raw);
	  free (canon);
	  continue;
	}
      /* O_NONBLOCK first so a FIFO cannot block the open; fstat then
	 proves a regular file.  Truncation below uses THIS fd
	 (ftruncate), never a reopen by path: a symlink/FIFO swap
	 between validate and reopen cannot redirect the truncate. */
      fd = open (canon, O_WRONLY | O_NONBLOCK);
      if (fd < 0)
	{
	  console ("subhurd-init: extra-mask %s:%zu: %s: %s\n",
		   path, ln, raw, strerror (errno));
	  free (canon);
	  continue;
	}
      if (fstat (fd, &st) < 0 || ! S_ISREG (st.st_mode))
	{
	  console ("subhurd-init: extra-mask %s:%zu: not a regular file: %s\n",
		   path, ln, raw);
	  close (fd);
	  free (canon);
	  continue;
	}
      {
	size_t s;
	int refused_inode = 0;
	for (s = 0; s < n_sensitive; s++)
	  if (sensitive[s].valid && sensitive[s].dev == st.st_dev
	      && sensitive[s].ino == st.st_ino)
	    { refused_inode = 1; break; }
	if (refused_inode)
	  {
	    console ("subhurd-init: extra-mask %s:%zu: refused (sensitive inode): %s\n",
		     path, ln, raw);
	    close (fd);
	    free (canon);
	    continue;
	  }
      }
      if (ftruncate (fd, 0) < 0)
	{
	  console ("subhurd-init: extra-mask %s:%zu: %s: %s\n",
		   path, ln, raw, strerror (errno));
	  close (fd);
	  free (canon);
	  continue;
	}
      if (fsync (fd) < 0)
	console ("subhurd-init: extra-mask fsync %s: %s\n",
		 raw, strerror (errno));
      close (fd);
      free (canon);
    }
  for (i = 0; i < n_entries; i++)
    free (entries[i].path);
  free (list_canon);
}

/* Rewrite the shadow-style file DST from the passwd-style file SRC,
   locking every password field (`*'): no top-level credential survives
   into a subhurd.  */
int
lock_passwords (const char *src, const char *dst, int group)
{
  FILE *in = fopen (src, "r");
  FILE *out = fopen (dst, "w");
  char line[1024];
  int failed = 0;
  if (! in || ! out)
    {
      console ("subhurd-init: %s: %s\n", src, strerror (errno));
      if (in)
	fclose (in);
      if (out)
	fclose (out);
      return -1;
    }
  while (fgets (line, sizeof line, in))
    {
      char *colon = strchr (line, ':');
      if (colon)
	fprintf (out, "%.*s:*%s\n", (int) (colon - line), line,
		 group ? ":" : ":1:0:99999:7:::");
    }
  /* fflush pushes stdio buffers into the kernel; fsync then forces
     the same inode writeback as write_file (see there).  fclose
     alone does not fsync on this pager-backed fs.  */
  fflush (out);
  if (fsync (fileno (out)) < 0)
    {
      console ("subhurd-init: fsync %s: %s\n", dst, strerror (errno));
      failed = 1;
    }
  fclose (in);
  fclose (out);
  return failed ? -1 : 0;
}

/* Default gateway for IP: the .2 host of its /24 (10.0.2.x ->
   10.0.2.2 top level; nested 10.0.3.x -> 10.0.3.2 parent).  An
   explicit --gateway= overrides (subhurd-boot passes it for
   nested children whose parent gateway is not .2 by convention). */
void
default_gateway (const char *ip, char *buf, size_t len)
{
  const char *last = strrchr (ip, '.');
  /* Require a dotted-quad shape: at least three dots, digits after
     the last dot.  Anything else (short hostnames, truncated argv)
     falls back to the top-level gateway instead of deriving a
     nonsense prefix like ".2" from ".hostname". */
  if (last && last != ip && strchr (ip, '.') && strchr (strchr (ip, '.') + 1, '.')
      && strchr (strchr (strchr (ip, '.') + 1, '.') + 1, '.') == last)
    {
      int ok = 1;
      const char *p;
      for (p = last + 1; *p; p++)
	if (*p < '0' || *p > '9') ok = 0;
      if (ok && last[1])
	{
	  snprintf (buf, len, "%.*s.2", (int) (last - ip), ip);
	  return;
	}
    }
  snprintf (buf, len, "10.0.2.2");
}

/* Raise sshd's pre-auth connection slots for this subhurd.
   Nested children wedge sshd-session children in the privsep
   fork's auth rendezvous (through overlay relays, worst at
   depth 2 from inside a parent); each wedged child holds a
   MaxStartups slot, and the default 10:30:100 exhausts within
   a few failed logins, after which new connections hang before
   the banner (measured live: banner timeouts with a healthy
   listener, fixed by this raise + restart).  Appended once,
   idempotent via the marker comment.  Implemented as
   read-whole + write_file (not an r+ append): on a fresh upper
   sshd_config is lower-only, and write_file's create/truncate
   is what reliably copies it up (an r+ append through the
   overlay silently went nowhere -- measured live).  Missing
   sshd_config (non-Debian image) is fine. */
static void
ensure_sshd_maxstartups (void)
{
  static const char tuning[] =
    "\n# subhurd-init: raise pre-auth slots (nested sshd-session\n"
    "# children can wedge in the privsep rendezvous and exhaust\n"
    "# the default 10:30:100).\n"
    "MaxStartups 100:30:200\n";
  static const char marker[] = "subhurd-init: raise pre-auth slots";
  const char *path = "/etc/ssh/sshd_config";
  FILE *f = fopen (path, "r");
  char *contents, *grown;
  struct stat st;
  long len;
  size_t tlen = strlen (tuning);

  if (! f)
    {
      if (errno != ENOENT)
	console ("subhurd-init: open %s: %s\n", path, strerror (errno));
      return;
    }
  if (fstat (fileno (f), &st) < 0 || st.st_size < 0
      || ! (contents = malloc ((size_t) st.st_size + 1)))
    {
      console ("subhurd-init: size %s: %s\n", path, strerror (errno));
      fclose (f);
      return;
    }
  len = (long) st.st_size;
  if (fread (contents, 1, len, f) != (size_t) len)
    {
      console ("subhurd-init: read %s: %s\n", path, strerror (errno));
      free (contents);
      fclose (f);
      return;
    }
  fclose (f);
  contents[len] = '\0';
  if (memmem (contents, len, marker, sizeof marker - 1))
    {
      free (contents);
      return;
    }
  grown = malloc (len + tlen + 1);
  if (! grown)
    {
      console ("subhurd-init: grow %s: %s\n", path, strerror (errno));
      free (contents);
      return;
    }
  memcpy (grown, contents, len);
  memcpy (grown + len, tuning, tlen + 1);
  free (contents);
  if (write_file (path, grown, len + tlen, 0644) < 0)
    console ("subhurd-init: MaxStartups append failed (next boot retries)\n");
  free (grown);
}

/* Classify a proc binary image by its version token.  The token
   is the (hkproc) suffix hkproc appends to argp_program_version;
   a non-empty image without it is some stock build.  Empty means
   the probe read nothing (missing/unreadable/special file). */
const char *
proc_flavour_of (const char *buf, size_t len)
{
  static const char token[] = "(hkproc)";
  if (len == 0)
    return "unknown";
  if (memmem (buf, len, token, sizeof token - 1))
    return "hkproc";
  return "stock";
}

/* Record which proc build this subhurd booted: file-probe
   /hurd/proc for the hkproc version token (never execute it: a
   wedged binary must not stall boot).  Written every boot on
   both mask paths, like the ensure_* hooks, because the binary
   can change between boots.  Probe failure is non-fatal.
   The read is bounded and non-blocking by construction: this
   runs in pid 1 before any proc server exists, so an unbounded
   fread of a FIFO/special file (e.g. /hurd/proc replaced by a
   translator record) would wedge boot behind a read that never
   returns, with no timeout machinery available pre-proc.  Cap
   the bytes (the token sits in the version string, early in the
   image), open O_NONBLOCK so a FIFO open cannot wait for a
   writer, and treat short reads as unknown rather than spinning. */
#define PROC_FLAVOUR_PROBE_MAX (1 << 20)

static void
record_proc_flavour (void)
{
  char *contents = NULL;
  size_t len = 0;
  const char *flavour = "unknown";

  int fd = open ("/hurd/proc", O_RDONLY | O_NONBLOCK);
  if (fd >= 0)
    {
      char *buf = malloc (PROC_FLAVOUR_PROBE_MAX);
      if (buf)
	{
	  ssize_t nread;
	  while (len < PROC_FLAVOUR_PROBE_MAX
		 && (nread = read (fd, buf + len,
				   PROC_FLAVOUR_PROBE_MAX - len)) > 0)
	    len += (size_t) nread;
	  contents = buf;
	}
      close (fd);
    }
  if (contents)
    {
      flavour = proc_flavour_of (contents, len);
      free (contents);
    }
  {
    char line[32];
    snprintf (line, sizeof line, "%s\n", flavour);
    if (write_file (FLAVOUR_MARKER, line, strlen (line), 0644) < 0)
      console ("subhurd-init: proc flavour record failed (continuing)\n");
  }
}

/* Apply the first-boot mask list, or confirm the subhurd was
   masked before and only top up idempotent hooks.  Split out
   of main so main stays: parse argv, switch roots, hand off.
   The already-masked path returns 1 (hooks topped up, tree
   synced); the fresh-mask path writes the marker last and
   returns 0.  Either way the caller falls through to the
   startup handoff. */
int
apply_masks (const char *name, const char *ip, const char *gateway,
             const char *mask_file)
{
  char machine_id[33], buf[1024];
  FILE *f;
  int mask_failed = 0;

  /* Idempotence: this subhurd has been masked before, keep its identity.  */
  f = fopen (MARKER, "r");
  if (f)
    {
      char marker[256] = "";
      if (fgets (marker, sizeof marker, f))
	{
	  size_t len = strlen (marker);
	  while (len > 0 && (marker[len - 1] == '\n' || marker[len - 1] == '\r'))
	    marker[--len] = '\0';
	  if (strcmp (marker, name) == 0)
	    {
	      fclose (f);
	      /* A subhurd masked by an older subhurd-init may lack the
		 hostkey and pfinet hooks (they need no identity reset
		 to gain, and both are idempotent, so this is safe on
		 every boot).  Ensure them, then hand off.  */
	      ensure_hostkey_hook ();
	      ensure_pfinet_hook ();
	      ensure_ssh_probe_removed ();
	      ensure_sshd_maxstartups ();
	      ensure_bash_as_sh ();
	      record_proc_flavour ();
	      /* Older masked uppers may still carry the inherited
		 eth0m record: strip it for non-hosts on every boot. */
	      if (access ("/etc/subhurd-parent-mux", F_OK) != 0)
		strip_eth0m_record ();
	      sync ();
	      return 1;
	    }
	}
      fclose (f);
    }

  /* The mask list; all writes go through the overlay, so identity is
     private to the upper and vanishes with it in ephemeral mode.
     The MARKER write itself is last (see the end of this sequence):
     a crash mid-mask must leave the marker absent so the next boot
     re-applies the whole list -- every step below is idempotent.  */
  snprintf (buf, sizeof buf, "%s\n", name);
  if (write_file ("/etc/hostname", buf, strlen (buf), 0644) < 0)
    mask_failed = 1;

  if (md5_hex (name, machine_id) == 0)
    {
      snprintf (buf, sizeof buf, "%s\n", machine_id);
      if (write_file ("/etc/machine-id", buf, strlen (buf), 0644) < 0)
	mask_failed = 1;
    }

  /* The interface name is the bare device name, matching the
     --interface=eth0 record set_socket_translators() installs:
     pfinet reports the record's interface string verbatim, and ifup
     passes this name to ifconfig, which compares it against the
     reported options exactly.  The boot -f mapping exposes the host
     mux port to the subhurd device master as "eth0" (see
     set_socket_translators for why the bare name must not resolve
     as a file).  */
  {
    char gw[64];
    if (gateway && *gateway)
      snprintf (gw, sizeof gw, "%s", gateway);
    else
      default_gateway (ip, gw, sizeof gw);
    snprintf (buf, sizeof buf,
	      "auto eth0\n"
	      "iface eth0 inet static\n"
	      "\taddress %s\n"
	      "\tnetmask 255.255.255.0\n"
	      "\tgateway %s\n", ip, gw);
  }
  if (write_file ("/etc/network/interfaces", buf, strlen (buf), 0644) < 0)
    mask_failed = 1;

  /* Remove the if-up ntpdate hook: it runs ntpdate against public
     pool servers on every interface-up, synchronously inside ifup,
     and in a subhurd those servers are unreachable (slirp NAT to
     the host's addresses only), so ifup -- and with it runlevel
     S's networking, then runlevel 2 -- stalls for minutes per
     boot, and killing the stuck ntpdate wedges the Hurd startpar
     that parents it (observed live: rc2 never reaches login).
     A subhurd has no business stepping the clock against public
     NTP at boot anyway; the top level owns time.  Unlink (not
     chmod): ifup's run-parts would still exec a non-executable
     file's... no, run-parts skips non-executables, but unlink is
     unambiguous and the sync below persists it.  Missing file is
     fine (ENOENT), for base images without the hook.  */
  if (unlink ("/etc/network/if-up.d/ntpdate") < 0 && errno != ENOENT)
    console ("subhurd-init: unlink ntpdate hook: %s\n",
	     strerror (errno));

  snprintf (buf, sizeof buf, "127.0.0.1 localhost\n%s %s\n", ip, name);
  if (write_file ("/etc/hosts", buf, strlen (buf), 0644) < 0)
    mask_failed = 1;

  /* Empty fstab: root is already mounted by boot over the overlay, and
     the host's /dev/wd0s2 entry does not exist inside the subhurd
     (no devnode mapping for it), so rcS fsck would fail and drop to
     maintenance.  An empty fstab skips that cleanly.  */
  if (write_file ("/etc/fstab", "", 0, 0644) < 0)
    mask_failed = 1;

  /* Locked shadow/gshadow: password auth is refused, the harness key
     is the only way in.  */
  if (lock_passwords ("/etc/passwd", "/etc/shadow", 0) < 0
      || lock_passwords ("/etc/group", "/etc/gshadow", 1) < 0)
    mask_failed = 1;

  /* Truncate passwd/shadow backup files when the image carries
     them: they hold pre-lock hashes and would otherwise remain
     readable through the lower.  write_file truncates through
     the overlay (copy-up) when the file exists; a missing backup
     must not be created just to truncate it, so gate on access. */
  {
    static const char *const backups[] = {
      "/etc/passwd-", "/etc/shadow-", "/etc/group-", "/etc/gshadow-"
    };
    size_t bi;
    for (bi = 0; bi < sizeof backups / sizeof backups[0]; bi++)
      if (access (backups[bi], F_OK) == 0)
	if (write_file (backups[bi], "", 0, 0600) < 0)
	  mask_failed = 1;
  }

  /* Replace the inherited pfinet translator records: the base fs
     ships /servers/socket/2 (and 26) bound to the host's pfinet with
     --interface=/dev/eth0m/0, which would make the subhurd's ifup
     start a second host pfinet on the host mux port and block.
     Point both nodes at a subhurd pfinet on /dev/eth0 (the boot -f
     mapping to eth0m/<slot>); writes go to the upper.
     file_set_translator needs no fork (none available yet).  */
  set_socket_translators ();

  /* Non-mux-host children (no parent-mux marker: depth>=2 or
     parent-local) must not inherit the top-level eth0m mux record
     through their lower: autostarting it inside the child hangs
     on a nonexistent device and wedges pfinet startup (TCP dead,
     ICMP answering via promiscuous eth0).  Strip it here, fork-free,
     before the hook runs.  Hosts keep it: their hook replaces it
     active-only. */
  if (access ("/etc/subhurd-parent-mux", F_OK) != 0)
    strip_eth0m_record ();

  /* Pre-install the /proc procfs passive record: rcS's `mount -t proc
     none /proc -ocompatible` forks /hurd/procfs through the child
     exec server, and that fork+exec reauthenticates through the
     overlay against the child's auth (that cross-auth
     rendezvous never completes), wedging rcS before networking.  With the passive record
     already on the underlying /proc node, rcS's mount lookup finds
     /proc/stat present and skips the mount entirely.  The record
     copies up into the upper like the socket records; the translator
     itself (/hurd/procfs --compatible none) is started by the fs on
     first lookup, still fork-free.  A missing /proc dir (ENOENT) is
     fine: rcS then mounts as before. */
  install_procfs_record ();

  /* Remove any stale /eth0 link from older subhurd-inits: a bare
     "eth0" interface lookup must NOT resolve as a file (see
     set_socket_translators), or pfinet takes the devnode file path
     and bypasses the boot -f mapping.  Missing is fine. */
  if (unlink ("/eth0") < 0 && errno != ENOENT)
    console ("subhurd-init: unlink /eth0: %s\n", strerror (errno));

  mkdir ("/root/.ssh", 0700);
  /* No copy here: authorized_keys is read through the overlay,
     so the base file is already the subhurd's own copy-on-write view.
     (An earlier version "copied" the file onto itself with O_TRUNC,
     which emptied it; never copy a file onto itself.)  Just enforce
     0600 on it; chmod is a metadata write that the sync below forces
     to the upper.  A missing file is fine -- password auth is locked
     anyway, and a subhurd created without a harness key simply stays
     console-only.  */
  if (chmod ("/root/.ssh/authorized_keys", 0600) < 0 && errno != ENOENT)
    console ("subhurd-init: chmod authorized_keys: %s\n",
	     strerror (errno));

  mkdir ("/run/sshd", 0755);
  /* Pre-create /run/dbus in the upper: through the overlay, a socket
     bind in a lower-only directory (top's /run/dbus) collides with
     the top level's dbus socket (EADDRINUSE, observed in child rc2);
     an upper directory makes the child's bind private. */
  mkdir ("/run/dbus", 0755);

  /* ssh-keygen -A keeps existing keys, so the mirror's are removed
     first; otherwise every subhurd would share the top level's host
     keys.  Generation itself cannot run here (no proc server to fork
     against), so it is deferred into the rcS boot sequence, which
     runs after /hurd/init has started proc and before sshd starts
     in rc2; the appended command is a no-op once keys exist.

     The hook cannot be a new /etc/rcS.d/S<script>: Debian boots
     runlevel S with startpar in makefile mode (see /lib/init/rc),
     which runs only the services named in
     /etc/init.d/.depend.boot (generated by insserv from LSB
     headers).  A headerless new script is silently skipped, and
     regenerating the depend file here would need insserv.  Instead
     the keygen command is appended to /etc/init.d/urandom's upper
     copy: urandom is already a .depend.boot target, it runs in
     rcS after its seed load (so /dev/urandom is seeded for
     keygen), and appending one guarded command to its tail --
     after the esac, behind `case "$1" in start|"") ...` semantics
     preserved by an explicit arg check -- reuses the existing
     directory entry, so no new-entry visibility is needed either.
     The marker line makes the append idempotent across re-masks
     of a persistent subhurd.  */
  rm_ssh_host_keys ();
  ensure_hostkey_hook ();
  ensure_pfinet_hook ();
  ensure_ssh_probe_removed ();
  ensure_sshd_maxstartups ();
  ensure_bash_as_sh ();
  record_proc_flavour ();

  /* Operator-supplied extra masks run last, after the built-in list
     (a mask here may therefore undo nothing built-in by accident:
     truncating /etc/shadow after lock_passwords would only empty
     the already-locked file).  Refused paths are documented in
     apply_extra_masks.  Each truncation fsyncs its own file; the
     whole-tree sync below covers the rest.  */
  if (mask_file)
    apply_extra_masks (mask_file);

  /* Marker LAST, and only on a clean sequence: its presence means
     "fully masked".  Written here, after every other mask step, so
     an interrupted or failed first boot (crash, fsync error) before
     this point re-runs the whole (idempotent) list next time
     instead of skipping the remainder forever with a half-masked
     identity baked in.  On failure the marker is deliberately NOT
     written; the subhurd still boots (best effort) but the next
     boot re-applies the list.  The sync() below still forces what
     did land to the upper before handoff.  */
  if (mask_failed)
    console ("subhurd-init: MASK FAILURES above; marker NOT written "
             "(next boot will re-apply the mask list)\n");
  else
    {
      snprintf (buf, sizeof buf, "%s\n", name);
      if (write_file (MARKER, buf, strlen (buf), 0644) < 0)
	console ("subhurd-init: marker write failed (next boot re-masks)\n");
    }

  /* Force out every mask write (inodes, directory entries, xattr
     translator records) before the exec handoff.  Each write_file /
     lock_passwords already fsyncs its own file, which
     commits its transaction on this journaled fs and thereby the
     parent directory entry too; this whole-tree sync is the belt
     for the remaining metadata (unlinks from rm_ssh_host_keys, the
     /eth0 symlink, mkdirs, and the socket translator records set
     with file_set_translator, which has no file to fsync).  Without
     it the pager cache of this exiting task can carry dirty
     metadata that never reaches the upper store: observed live,
     the subhurd then boots with the host's hostname, interfaces
     and (shared) host keys while the mask contents sit orphaned
     in free blocks.  sync() is the honest subset of pre-proc
     syscalls available here (no proc server to fork sync(8)).  */
  sync ();
  return 0;
}
