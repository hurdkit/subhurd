/* subhurd-init: pid 1 wrapper for subhurds.

   subhurd.boot starts it as pid 1 via ext2fs's --boot-command (the only
   boot-command mechanism that exists in a Hurd tree), inheriting the
   ports /hurd/init would get.  On the first boot of a subhurd (marker
   file absent) it applies the identity and built-in mask list into
   the overlay, then any extra masks from an optional
   --mask-file=PATH argument (one absolute path per line; see
   apply_extra_masks), then starts /hurd/init in a fresh task the way
   the bootstrap starts the init program.  /hurd/init starts proc/auth
   and runs runsystem.hurd as usual.  Later boots of the same subhurd
   skip the masks, so a persistent subhurd keeps its identity, host
   keys and password state; ephemeral subhurds are fresh every time.

   The mask list is fork-free: fork needs the proc server, which
   /hurd/init has not started yet, and early boot has no pflocal either.
   So MD5 is computed in process, and the only child work, ssh-keygen
   -A, is deferred to an rcS.d script that runs after /hurd/init has
   started proc.  The start of /hurd/init itself cannot be a same-task
   execl either (it fails with EGRATUITOUS pre-proc); the fresh-task
   exec_exec path is the one the bootstrap itself uses and is therefore
   the only one exercised by every Hurd boot.  */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <ctype.h>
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
   hooks/runsystem.sh (see run_hook.h generation in the Makefile).
   Kept as a shell file so it can be linted with `sh -n` and read
   without C-string quoting; the Makefile regenerates run_hook.h
   whenever the shell file changes. */
#include "run_hook.h"  /* generated: build/gen/run_hook.h (-I build/gen) */

#define MARKER		"/etc/subhurd-id"

static void console (const char *fmt, ...);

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

static void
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
static void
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

static void
console (const char *fmt, ...)
{
  va_list ap;
  va_start (ap, fmt);
  vfprintf (stderr, fmt, ap);
  va_end (ap);
}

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
  MARKER, "/etc/hostname", "/etc/machine-id", "/etc/network/interfaces",
  "/etc/hosts", "/etc/fstab", "/etc/passwd", "/etc/shadow",
  "/etc/group", "/etc/gshadow", "/etc/passwd-", "/etc/shadow-",
  "/etc/group-", "/etc/gshadow-", "/home", "/etc/init.d/urandom",
  "/root/.ssh/authorized_keys",
};

/* True if CANON (a realpath() result) exactly names a refused file
   or lives under a refused prefix.  ssh_host_* keys get a directory
   + prefix test in the caller via the /etc/ssh/ prefix below.  */
static int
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

      lineno++;
      len = strlen (line);
      if (len == sizeof line - 1 && line[len - 1] != '\n')
	{
	  /* Overlong line: consume the rest so the continuation is
	     not mistaken for a fresh entry, and drop this entry.  */
	  int c;
	  oversize = 1;
	  while ((c = fgetc (f)) != EOF && c != '\n')
	    ;
	  console ("subhurd-init: extra-mask %s:%zu: line too long (skipped)\n",
		   path, lineno);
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
static int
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

/* RFC 1321 MD5, in process: the mask list runs before the proc server
   exists, so forking md5sum is not an option (machine-id was never
   written that way).  tests/test-init.c pins the output to md5sum's.  */

typedef unsigned int md5_u32;

struct md5_ctx
{
  md5_u32 a, b, c, d;
  size_t total;			/* bytes hashed, for the length trailer */
  size_t fill;			/* bytes buffered in buf */
  unsigned char buf[64];
};

static const md5_u32 md5_k[64] = {
  0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee,
  0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
  0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
  0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
  0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
  0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
  0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
  0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
  0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
  0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
  0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
  0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
  0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039,
  0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
  0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
  0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};

static const unsigned char md5_s[64] = {
  7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
  5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
  4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
  6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

static md5_u32
md5_rotl (md5_u32 x, unsigned char r)
{
  return (x << r) | (x >> (32 - r));
}

static void
md5_transform (struct md5_ctx *ctx, const unsigned char chunk[64])
{
  md5_u32 m[16], a = ctx->a, b = ctx->b, c = ctx->c, d = ctx->d;
  int i;
  for (i = 0; i < 16; i++)
    m[i] = ((md5_u32) chunk[4 * i]
	    | ((md5_u32) chunk[4 * i + 1] << 8)
	    | ((md5_u32) chunk[4 * i + 2] << 16)
	    | ((md5_u32) chunk[4 * i + 3] << 24));
  for (i = 0; i < 64; i++)
    {
      md5_u32 f, g;
      if (i < 16)
	{
	  f = (b & c) | (~b & d);
	  g = i;
	}
      else if (i < 32)
	{
	  f = (d & b) | (~d & c);
	  g = (5 * i + 1) % 16;
	}
      else if (i < 48)
	{
	  f = b ^ c ^ d;
	  g = (3 * i + 5) % 16;
	}
      else
	{
	  f = c ^ (b | ~d);
	  g = (7 * i) % 16;
	}
      f += a + md5_k[i] + m[g];
      a = d;
      d = c;
      c = b;
      b += md5_rotl (f, md5_s[i]);
    }
  ctx->a += a;
  ctx->b += b;
  ctx->c += c;
  ctx->d += d;
}

static void
md5_init (struct md5_ctx *ctx)
{
  ctx->a = 0x67452301;
  ctx->b = 0xefcdab89;
  ctx->c = 0x98badcfe;
  ctx->d = 0x10325476;
  ctx->total = 0;
  ctx->fill = 0;
}

static void
md5_update (struct md5_ctx *ctx, const void *data, size_t len)
{
  const unsigned char *p = data;
  ctx->total += len;
  while (len > 0)
    {
      size_t take = 64 - ctx->fill;
      if (take > len)
	take = len;
      memcpy (ctx->buf + ctx->fill, p, take);
      ctx->fill += take;
      p += take;
      len -= take;
      if (ctx->fill == 64)
	{
	  md5_transform (ctx, ctx->buf);
	  ctx->fill = 0;
	}
    }
}

static void
md5_final (struct md5_ctx *ctx, unsigned char digest[16])
{
  static const unsigned char one = 0x80;
  unsigned char zero = 0, lenb[8];
  size_t bits = ctx->total * 8;
  int i;
  md5_update (ctx, &one, 1);
  while (ctx->fill != 56)
    md5_update (ctx, &zero, 1);
  for (i = 0; i < 8; i++)
    lenb[i] = (unsigned char) (bits >> (8 * i));
  md5_update (ctx, lenb, 8);
  for (i = 0; i < 4; i++)
    {
      digest[i] = (unsigned char) (ctx->a >> (8 * i));
      digest[i + 4] = (unsigned char) (ctx->b >> (8 * i));
      digest[i + 8] = (unsigned char) (ctx->c >> (8 * i));
      digest[i + 12] = (unsigned char) (ctx->d >> (8 * i));
    }
}

/* md5 of S as 32 lowercase hex digits, byte-identical to what
   `md5sum` prints for the same bytes.  */
static int
md5_hex (const char *s, char out[33])
{
  struct md5_ctx ctx;
  unsigned char digest[16];
  int i;
  md5_init (&ctx);
  md5_update (&ctx, s, strlen (s));
  md5_final (&ctx, digest);
  for (i = 0; i < 16; i++)
    snprintf (out + 2 * i, 33 - 2 * i, "%02x", digest[i]);
  out[32] = '\0';
  return 0;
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
static void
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
static void
ensure_pfinet_hook (void)
{
  static const char anchor[] = "exec ${init} ${single} -a";
  /* Hook text lives in hooks/runsystem.sh, embedded via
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
     span is preserved verbatim.  Depth-1 only: a depth-2 child
     would need its own parent mux on a second fabric, which this
     hook does not provide. */
  static const char marker[] = "subhurd-init hook: parent mux";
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
static void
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
   in hooks/runsystem.sh, each in its own commit with smoke. */
static void
ensure_bash_as_sh (void)
{
  if (unlink ("/bin/sh") < 0 && errno != ENOENT)
    console ("subhurd-init: unlink /bin/sh: %s\n", strerror (errno));
  if (symlink ("/bin/bash", "/bin/sh") < 0 && errno != EEXIST)
    console ("subhurd-init: symlink /bin/sh: %s\n", strerror (errno));
}

static void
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

/* Apply the first-boot mask list, or confirm the subhurd was
   masked before and only top up idempotent hooks.  Split out
   of main so main stays: parse argv, switch roots, hand off.
   The already-masked path returns 1 (hooks topped up, tree
   synced); the fresh-mask path writes the marker last and
   returns 0.  Either way the caller falls through to the
   startup handoff. */
/* Default gateway for IP: the .2 host of its /24 (10.0.2.x ->
   10.0.2.2 top level; nested 10.0.3.x -> 10.0.3.2 parent).  An
   explicit --gateway= overrides (subhurd-boot passes it for
   nested children whose parent gateway is not .2 by convention). */
static void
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

static int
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
	      ensure_bash_as_sh ();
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
  ensure_bash_as_sh ();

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

int
main (int argc, char **argv)
{
  const char *name, *ip;
  const char *mask_file = NULL;
  const char *gateway = NULL;

  /* libdiskfs inserts its own --kernel-task=N as argv[1] of the
     --boot-command (boot-start.c argz_insert).  Remember the port
     name: the bootstrap inserts the kernel task port into the new
     task and passes --kernel-task=<name> to /hurd/startup, which
     likewise needs it (startup.c OPT_KERNEL_TASK).  A subhurd also
     needs -f (fake-boot): the kernel task already belongs to the
     host Hurd, so without it startup takes the "another Hurd" path
     and launches nothing.  */
  int argi = 1;
#ifdef __GNU__
  mach_port_t kern_name = MACH_PORT_NULL;
  /* Overlay root port from `boot --file-root' via libdiskfs argv
     forwarding: libdiskfs inserts the right into this task
     and passes --subhurd-root-port=<name> just like --kernel-task.
     MACH_PORT_NULL keeps the legacy no-overlay path (bootstrap root is
     the effective root, no switch). */
  mach_port_t subhurd_root_name = MACH_PORT_NULL;
  /* Overlay control port (fsys_init target for the cross-auth relay),
     forwarded by libdiskfs the same way; passed on to /hurd/startup
     so it can register the child's auth handle on the overlay. */
  mach_port_t subhurd_overlay_name = MACH_PORT_NULL;
  /* Bootstrap exec-server port, captured before the CRDIR switch
     (ordering is load-bearing): after the switch _SERVERS_EXEC would resolve
     through the overlay to the top level's exec server. */
  file_t boot_execsrv = MACH_PORT_NULL;
#endif
  /* libdiskfs inserts --kernel-task and --subhurd-root-port each as
     argv[1] (argz_insert after argv[0]), so the later insert lands
     first: order is [subhurd-root, kernel-task, ...] when both are
     present.  Scan the leading options in either order. */
  while (argc > argi)
    {
      if (strncmp (argv[argi], "--kernel-task=", 14) == 0)
	{
#ifdef __GNU__
	  kern_name = (mach_port_t) atoi (argv[argi] + 14);
#endif
	  argi++;
	}
      else if (strncmp (argv[argi], "--subhurd-root-port=", 20) == 0)
	{
#ifdef __GNU__
	  subhurd_root_name = (mach_port_t) atoi (argv[argi] + 20);
#endif
	  argi++;
	}
      else if (strncmp (argv[argi], "--subhurd-overlay-port=", 23) == 0)
	{
#ifdef __GNU__
	  subhurd_overlay_name = (mach_port_t) atoi (argv[argi] + 23);
#endif
	  argi++;
	}
      else
	break;
    }
  if (argc < argi + 2)
    {
      console ("usage: subhurd-init NAME IP [--mask-file=PATH] [--gateway=IP]\n");
      exit (100);
    }
  name = argv[argi];
  ip = argv[argi + 1];
  for (int i = argi + 2; i < argc; i++)
    if (! strncmp (argv[i], "--mask-file=", 12))
      mask_file = argv[i] + 12;
    else if (! strncmp (argv[i], "--gateway=", 10))
      gateway = argv[i] + 10;
    else
      console ("subhurd-init: ignoring unknown argument %s\n", argv[i]);

  console ("subhurd-init: name=%s ip=%s\n", name, ip);

#ifdef __GNU__
  /* Overlay switch, before any mask write so every mask
     resolves through the overlay and copies up into the upper.
     Order is load-bearing:
       1. capture the bootstrap exec-server port while CRDIR is
          still the bootstrap root;
       2. seal the overlay port with a NULL parent (shadow root:
          `..` at / stays at /, libnetfs file-reparent.c:75-76);
       3. install the sealed port as BOTH CRDIR and CWDIR (absolute
          lookups use CRDIR, relative use CWDIR; exec_exec passes
          non-NULL slots through untouched, flags=0).
     The alpha fallback /hurd/init path below is unreachable when
     this switch ran (the fresh-task handoff is the Hurd path). */
  if (subhurd_root_name != MACH_PORT_NULL)
    {
      file_t raw, sealed;
      error_t err;

      boot_execsrv = file_name_lookup (_SERVERS_EXEC, 0, 0);
      if (boot_execsrv == MACH_PORT_NULL)
	{
	  console ("subhurd-init: %s (bootstrap): %s\n", _SERVERS_EXEC,
		   strerror (errno));
	  exit (1);
	}
      mach_msg_type_name_t raw_type;
      err = mach_port_extract_right (mach_task_self (), subhurd_root_name,
				     MACH_MSG_TYPE_COPY_SEND, &raw,
				     &raw_type);
      if (err)
	{
	  /* The name may already be a usable send right (libdiskfs
	     inserted it with COPY_SEND); fall back to using it
	     directly, matching kern_name's handling. */
	  raw = subhurd_root_name;
	}
      err = file_reparent (raw, MACH_PORT_NULL, &sealed);
      if (err)
	{
	  console ("subhurd-init: seal overlay root: %s\n", strerror (err));
	  exit (1);
	}
      mach_port_deallocate (mach_task_self (), raw);
      _hurd_port_set (&_hurd_ports[INIT_PORT_CRDIR], sealed);
      _hurd_port_set (&_hurd_ports[INIT_PORT_CWDIR], sealed);
      /* One extra send right for the second slot; the cells took
	 ownership of `sealed' semantics via refcounted port cells.
	 Balance: add a ref so neither cell frees the other's port. */
      mach_port_mod_refs (mach_task_self (), sealed,
			  MACH_PORT_RIGHT_SEND, 1);
      console ("subhurd-init: overlay root installed as crdir/cwdir\n");
      /* Seal evidence: `..' from the sealed root must resolve to
	 the root itself, never escape to the top-level parent. */
      {
	struct stat st_root, st_parent;
	if (stat ("/", &st_root) == 0 && stat ("/..", &st_parent) == 0)
	  console ("subhurd-init: seal check: / ino=%llu, /.. ino=%llu (%s)\n",
		   (unsigned long long) st_root.st_ino,
		   (unsigned long long) st_parent.st_ino,
		   st_root.st_ino == st_parent.st_ino ? "same, sealed"
						     : "DIFFERENT, ESCAPE");
	else
	  console ("subhurd-init: seal check stat: %s\n", strerror (errno));
      }
    }
#endif


  apply_masks (name, ip, gateway, mask_file);

  /* Handoff: fresh-task exec of /hurd/startup (see below). */
#ifdef __GNU__
  /* Start /hurd/startup the way the bootstrap itself starts the init
     program: in a fresh task via exec_exec (libdiskfs boot-start.c
     does exactly this, and /hurd/startup is the default
     --boot-init-program).  /hurd/startup starts proc and auth pre-proc
     and then runs /libexec/runsystem; /hurd/init is the later
     sysv-style init and refuses to run before a proc server exists
     ("can only be run as PID 1").

     A same-task execl from this pre-proc task deterministically fails
     with EGRATUITOUS on Hurd 0.9 (observed for /hurd/init, /bin/sh and
     any other dynamic binary while the subhurd's ext2fs pager serves
     intact file data), so the fresh-task path is used.  It mirrors
     boot-start.c: the fresh task inherits the kernel special ports
     (host priv, device master) from this task, and the portarray
     carries the subhurd's root as crdir/cwdir plus THIS task's
     inherited bootstrap port (the subhurd ext2fs control port), which
     /hurd/startup needs for fsys_getpriv.  AUTH, PROC and CTTYID stay
     null (no auth/proc server yet); the exec server installs its own
     bootstrap port for the exec_startup handshake.  */
  {
    error_t err;
    file_t execsrv, inif;
    task_t newt = MACH_PORT_NULL;
    mach_port_t fdarray[3];
    mach_port_t portarray[INIT_PORT_MAX];
    char *argv = NULL, *env = NULL;
    char tail[128];
    size_t argvlen = 0, envlen = 0;

    /* Overlay path: use the bootstrap exec server captured before
       the CRDIR switch.  A fresh lookup now would resolve
       through the overlay to the top level's exec server.  Legacy
       legacy no-overlay path (no --subhurd-root-port): look it up as before.  */
    execsrv = boot_execsrv;
    if (execsrv == MACH_PORT_NULL)
      {
	execsrv = file_name_lookup (_SERVERS_EXEC, 0, 0);
	if (execsrv == MACH_PORT_NULL)
	  {
	    console ("subhurd-init: %s: %s\n", _SERVERS_EXEC, strerror (errno));
	    exit (1);
	  }
      }
    inif = file_name_lookup (_HURD_STARTUP, O_READ, 0);
    if (inif == MACH_PORT_NULL)
      {
	console ("subhurd-init: %s: %s\n", _HURD_STARTUP, strerror (errno));
	exit (1);
      }
    err = task_create (mach_task_self (), 0, &newt);
    if (err)
      {
	console ("subhurd-init: task_create: %s\n", strerror (err));
	exit (1);
      }

    /* Mirror the bootstrap handoff (boot-start.c): move the kernel
       task port into the new task under a free name and tell startup
       where it is, plus -f because the kernel task already belongs
       to the host Hurd.  Without the port insert startup cannot
       reach the kernel task; without -f it takes the "another Hurd"
       path and launches nothing.  */
    mach_port_t new_kern_name = MACH_PORT_NULL;
    if (kern_name != MACH_PORT_NULL)
      {
        do
          {
            new_kern_name += 1;
            err = mach_port_insert_right (newt, new_kern_name, kern_name,
                                          MACH_MSG_TYPE_MOVE_SEND);
          }
        while (err == KERN_NAME_EXISTS);
        if (err)
          {
            console ("subhurd-init: insert kernel task: %s\n",
                     strerror (err));
            exit (1);
          }
        kern_name = MACH_PORT_NULL; /* consumed by the insert */
      }

    /* The same arguments the bootstrap gives the init program: the
       program name and the multiboot command line (boot-start.c
       appends diskfs_boot_command_line, which subhurd.boot set to
       "root=pseudo-root subhurd.name=NAME subhurd.ip=IP").  The
       overlay control port rides along as --subhurd-overlay-port=
       (inserted into the new task under a free name first): startup
       registers its auth handle on it for the cross-auth relay. */
    char ktail[64];
    if (new_kern_name != MACH_PORT_NULL)
      snprintf (ktail, sizeof ktail, "--kernel-task=%u", new_kern_name);
    char otail[64];
    mach_port_t ovl_port = MACH_PORT_NULL;
    if (subhurd_overlay_name != MACH_PORT_NULL)
      {
	mach_port_t ovl_name = MACH_PORT_NULL;
	do
	  {
	    ovl_name += 1;
	    err = mach_port_insert_right (newt, ovl_name,
					  subhurd_overlay_name,
					  MACH_MSG_TYPE_COPY_SEND);
	  }
	while (err == KERN_NAME_EXISTS);
	if (!err)
	  {
	    ovl_port = ovl_name;
	    snprintf (otail, sizeof otail,
		      "--subhurd-overlay-port=%u", ovl_name);
	  }
	else
	  console ("subhurd-init: insert overlay port: %s (relay off)\n",
		   strerror (err));
      }
    snprintf (tail, sizeof tail,
	      "root=pseudo-root subhurd.name=%s subhurd.ip=%s", name, ip);
    if (argz_add (&argv, &argvlen, _HURD_STARTUP)
	|| argz_add (&argv, &argvlen, "-f")
	|| argz_add (&argv, &argvlen, "-v")
	|| (new_kern_name != MACH_PORT_NULL
	    && argz_add (&argv, &argvlen, ktail))
	|| (ovl_port != MACH_PORT_NULL
	    && argz_add (&argv, &argvlen, otail))
	|| argz_add_sep (&argv, &argvlen, tail, ' '))
      {
	console ("subhurd-init: argz: %s\n", strerror (errno));
	exit (1);
      }
    /* NOTE: argvlen is already the byte length argz_add maintained;
       do not replace it with argz_count (element count), which would
       truncate argv and kill the new program instantly.  */

    if (argz_create (environ, &env, &envlen))
      env = NULL, envlen = 0;

    fdarray[0] = getdport (0);
    fdarray[1] = getdport (1);
    fdarray[2] = getdport (2);

    memset (portarray, 0, sizeof portarray);
    portarray[INIT_PORT_CRDIR] = getcrdir ();
    portarray[INIT_PORT_CWDIR] = getcwdir ();
    /* The bootstrap filesystem control port inherited from our own
       exec_startup: /hurd/startup calls fsys_getpriv on it to fetch
       the subhurd's host-priv and device-master ports.  Fetch it via
       task_get_special_port (what libc's indexed getter does for
       BOOTSTRAP); the port-cell getter expects a non-NULL userlink
       and dereferences it.  The reference is deliberately not freed:
       this task exits right after.  */
    err = task_get_special_port (mach_task_self (), TASK_BOOTSTRAP_PORT,
				 &portarray[INIT_PORT_BOOTSTRAP]);
    if (err)
      {
	console ("subhurd-init: bootstrap port: %s\n", strerror (err));
	exit (1);
      }

    err = exec_exec (execsrv, inif, MACH_MSG_TYPE_COPY_SEND,
		     newt, 0,
		     argv, argvlen, env ? env : (char *) "",
		     env ? envlen : 0,
		     fdarray, MACH_MSG_TYPE_COPY_SEND, 3,
		     portarray, MACH_MSG_TYPE_COPY_SEND, INIT_PORT_MAX,
		     NULL, 0, NULL, 0, NULL, 0);
    if (err)
      {
	console ("subhurd-init: exec_exec %s: %s\n", _HURD_STARTUP,
		 strerror (err));
	exit (1);
      }
    /* The new task runs the bootstrap init independently; the ports it
       received are copies, so this task is done.  */
    _exit (0);
  }
#endif
  execl ("/hurd/init", "init", (char *) 0);
  console ("subhurd-init: exec /hurd/init: %s\n", strerror (errno));
  exit (1);
}
