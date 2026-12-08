/* subhurd-init: pid 1 wrapper for subhurds (stuff/design/05-scripts.md).

   subhurd.boot starts it as pid 1 via ext2fs's --boot-command (the only
   boot-command mechanism that exists in a Hurd tree), inheriting the
   ports /hurd/init would get.  On the first boot of a delta (marker
   file absent) it applies the identity and built-in mask list into
   the overlay, then any extra masks from an optional
   --mask-file=PATH argument (one absolute path per line; see
   apply_extra_masks), then starts /hurd/init in a fresh task the way
   the bootstrap starts the init program.  /hurd/init starts proc/auth
   and runs runsystem.hurd as usual.  Later boots of the same delta
   skip the masks, so a persistent subhurd keeps its identity, host
   keys and password state; ephemeral deltas are fresh every time.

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
#include <hurd/paths.h>
#include <hurd/fd.h>
#include <hurd/port.h>
#include <mach.h>
#include <argz.h>
#endif

#define MARKER		"/etc/subhurd-id"

static void console (const char *fmt, ...);

/* Point /servers/socket/{2,26} at a subhurd pfinet on the boot -f
   eth0 mapping (to the host mux port for this slot).  The base image's
   records name the host's eth0m/0 pfinet (see the call site); both
   records must name the same server pair the Debian default uses
   (-6 binds IPv6, translator slot serves IPv4).  Uses
   file_set_translator directly because no proc server exists yet to
   fork settrans against.  Failures are logged, not fatal: ifup will
   surface a broken record as a network failure.

   The --interface value is a full path (/dev/eth0), not the bare
   Mach device name (eth0), on purpose.  pfinet's ethernet_open()
   takes two different paths depending on whether file_name_lookup()
   of the interface name succeeds: a path that resolves to a file
   opens the file as a device master and installs the BPF receive
   filter, while a bare name that only resolves through the device
   master (proc_getprivports) installs the legacy pushlit filter
   instead.  Userspace device servers (eth-multiplexer, virtio-net)
   implement net_set_filter() for BPF filters only and reject the
   legacy filter, so the bare-name path dies at open in a subhurd.
   The full path also keeps the device name pfinet reports back to
   ifconfig in sync with the /etc/network/interfaces entry, so
   ifup's addr/netmask/gateway fsys_set_options call targets the
   existing device instead of trying to create a second one.  */
static void
set_socket_translators (void)
{
#ifdef __GNU__
  static const struct { const char *node; const char *other; } socks[] =
    {
      { "/servers/socket/2", "/servers/socket/26" },
      { "/servers/socket/26", "/servers/socket/2" },
    };
  for (size_t i = 0; i < sizeof socks / sizeof socks[0]; i++)
    {
      /* O_NOTRANS: get the underlying node without autostarting the
	 host pfinet record we are about to replace.  */
      file_t node = file_name_lookup (socks[i].node, O_RDWR | O_NOTRANS, 0);
      if (node == MACH_PORT_NULL)
	{
	  console ("subhurd-init: lookup %s: %s\n", socks[i].node,
		   strerror (errno));
	  continue;
	}
      /* Remove the inherited record first: replacing a long host
	 record in the shared xattr block can ERANGE through the delta
	 (subhurd ext2fs), while remove-then-create fits.  The record
	 itself stays short (Debian default shape): ifup/ifconfig sets
	 address/netmask/gateway on the running pfinet, so they do not
	 belong in the passive record.  */
      (void) file_set_translator (node, FS_TRANS_SET, 0, 0, NULL, 0,
				  MACH_PORT_NULL, MACH_MSG_TYPE_COPY_SEND);
      char *argv = NULL;
      size_t argvlen = 0;
      if (argz_add (&argv, &argvlen, "/hurd/pfinet")
	  || argz_add (&argv, &argvlen, "-6")
	  || argz_add (&argv, &argvlen, (char *) socks[i].other)
	  || argz_add (&argv, &argvlen, "--interface=/dev/eth0"))
	{
	  console ("subhurd-init: argz for %s: %s\n", socks[i].node,
		   strerror (errno));
	}
      else
	{
	  error_t err =
	    file_set_translator (node, FS_TRANS_SET, 0, 0, argv, argvlen,
				 MACH_PORT_NULL, MACH_MSG_TYPE_COPY_SEND);
	  if (err)
	    console ("subhurd-init: set translator %s: %s\n", socks[i].node,
		     strerror (err));
	}
      free (argv);
      mach_port_deallocate (mach_task_self (), node);
    }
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

static void
write_file (const char *path, const char *data, size_t len, mode_t mode)
{
  int fd = open (path, O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (fd < 0)
    {
      console ("subhurd-init: open %s: %s\n", path, strerror (errno));
      return;
    }
  if (write (fd, data, len) != (ssize_t) len)
    console ("subhurd-init: write %s: %s\n", path, strerror (errno));
  /* fsync before close: the subhurd ext2fs is a pager-backed fs over
     the delta store, and without it the data blocks can reach the
     delta while the inode/directory metadata stays only in the
     pager cache of this soon-to-exit task.  Observed on the demo
     delta: file contents present in free blocks, inodes and
     directory entries still pointing at the base image, so the
     subhurd booted with the host's hostname/interfaces/host keys.
     fsync forces file_update(wait) in libdiskfs (file-sync.c),
     which writes the inode and, for a journaled fs, commits the
     transaction.  The parent directory entry is covered by the
     same transaction commit on a journaled fs; on a journal-less
     fs the caller syncs the tree before handing off (see main).  */
  if (fsync (fd) < 0)
    console ("subhurd-init: fsync %s: %s\n", path, strerror (errno));
  close (fd);
}


/* Apply user-supplied extra masks from PATH (inside the subhurd, so
   through the delta overlay; subhurd-boot passes a per-subhurd copy
   under $BASE/<name>/extra-mask).  Format: one absolute path per
   line; blank lines and lines starting with '#' are ignored, leading
   and trailing whitespace/CR is stripped.  Each listed path is
   truncated to zero length in the delta (the base image's copy stays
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
  "/etc/group", "/etc/gshadow", "/etc/init.d/urandom",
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
      size_t n = strlen (extra_mask_refused_prefixes[i]);
      if (! strncmp (canon, extra_mask_refused_prefixes[i], n)
	  && (canon[n] == '\0' || canon[n] == '/'))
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
	 proves a regular file before the truncating reopen.  */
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
      close (fd);
      fd = open (canon, O_WRONLY | O_TRUNC);
      if (fd < 0)
	{
	  console ("subhurd-init: extra-mask %s:%zu: %s: %s\n",
		   path, ln, raw, strerror (errno));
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
static void
lock_passwords (const char *src, const char *dst, int group)
{
  FILE *in = fopen (src, "r");
  FILE *out = fopen (dst, "w");
  char line[1024];
  if (! in || ! out)
    {
      console ("subhurd-init: %s: %s\n", src, strerror (errno));
      if (in)
	fclose (in);
      if (out)
	fclose (out);
      return;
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
    console ("subhurd-init: fsync %s: %s\n", dst, strerror (errno));
  fclose (in);
  fclose (out);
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
    sprintf (out + 2 * i, "%02x", digest[i]);
  out[32] = '\0';
  return 0;
}

/* Append the SSH host-key generation hook to /etc/init.d/urandom's
   delta copy (see the call site in main for why urandom, and why not
   a new rcS.d script).  Split out of main so the marker-hit path can
   also ensure it: a delta masked by an older subhurd-init without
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
  FILE *u = fopen ("/etc/init.d/urandom", "r+");
  char scan[4096];
  size_t got;
  int already = 0;

  if (! u)
    {
      console ("subhurd-init: open urandom hook: %s\n",
	       strerror (errno));
      return;
    }
  while ((got = fread (scan, 1, sizeof scan, u)) > 0)
    if (memmem (scan, got, "subhurd-init hook", 17))
      { already = 1; break; }
  if (! already)
    {
      fseek (u, 0, SEEK_END);
      fputs (keygen_hook, u);
      fflush (u);
      if (fsync (fileno (u)) < 0)
	console ("subhurd-init: fsync urandom hook: %s\n",
		 strerror (errno));
    }
  fclose (u);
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

int
main (int argc, char **argv)
{
  const char *name, *ip;
  const char *mask_file = NULL;
  char machine_id[33], buf[1024];
  FILE *f;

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
#endif
  if (argc > 1 && strncmp (argv[1], "--kernel-task=", 14) == 0)
    {
#ifdef __GNU__
      kern_name = (mach_port_t) atoi (argv[1] + 14);
#endif
      argi = 2;
    }
  if (argc < argi + 2)
    {
      console ("usage: subhurd-init NAME IP [--mask-file=PATH]\n");
      exit (100);
    }
  name = argv[argi];
  ip = argv[argi + 1];
  for (int i = argi + 2; i < argc; i++)
    if (! strncmp (argv[i], "--mask-file=", 12))
      mask_file = argv[i] + 12;
    else
      console ("subhurd-init: ignoring unknown argument %s\n", argv[i]);

  console ("subhurd-init: name=%s ip=%s\n", name, ip);

  /* Idempotence: this delta has been masked before, keep its identity.  */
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
	      /* A delta masked by an older subhurd-init may lack the
		 hostkey hook (it needs no identity reset to gain one,
		 and ssh-keygen -A is a no-op once keys exist, so this
		 is safe on every boot).  Ensure it, then hand off.  */
	      ensure_hostkey_hook ();
	      sync ();
	      goto start;
	    }
	}
      fclose (f);
    }

  /* The mask list; all writes go through the overlay, so identity is
     private to the delta and vanishes with it in ephemeral mode.
     The MARKER write itself is last (see the end of this sequence):
     a crash mid-mask must leave the marker absent so the next boot
     re-applies the whole list -- every step below is idempotent.  */
  snprintf (buf, sizeof buf, "%s\n", name);
  write_file ("/etc/hostname", buf, strlen (buf), 0644);

  if (md5_hex (name, machine_id) == 0)
    {
      snprintf (buf, sizeof buf, "%s\n", machine_id);
      write_file ("/etc/machine-id", buf, strlen (buf), 0644);
    }

  /* The interface name is the full device path, matching the
     --interface=/dev/eth0 record set_socket_translators() installs:
     pfinet reports the record's interface string verbatim, and ifup
     passes this name to ifconfig, which compares it against the
     reported options exactly.  A bare "eth0" here would make
     ifconfig try to create a second device (see
     set_socket_translators).  The boot -f mapping exposes the host
     mux port to the subhurd device master as "eth0", which the
     /dev/eth0 devnode in the base image resolves to.  */
  snprintf (buf, sizeof buf,
	    "auto /dev/eth0\n"
	    "iface /dev/eth0 inet static\n"
	    "\taddress %s\n"
	    "\tnetmask 255.255.255.0\n"
	    "\tgateway 10.0.2.2\n", ip);
  write_file ("/etc/network/interfaces", buf, strlen (buf), 0644);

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
  write_file ("/etc/hosts", buf, strlen (buf), 0644);

  /* Empty fstab: root is already mounted by boot over the delta, and
     the host's /dev/wd0s2 entry does not exist inside the subhurd
     (no devnode mapping for it), so rcS fsck would fail and drop to
     maintenance.  An empty fstab skips that cleanly.  */
  write_file ("/etc/fstab", "", 0, 0644);

  /* Locked shadow/gshadow: password auth is refused, the harness key
     is the only way in.  */
  lock_passwords ("/etc/passwd", "/etc/shadow", 0);
  lock_passwords ("/etc/group", "/etc/gshadow", 1);

  /* Replace the inherited pfinet translator records: the base fs
     ships /servers/socket/2 (and 26) bound to the host's pfinet with
     --interface=/dev/eth0m/0, which would make the subhurd's ifup
     start a second host pfinet on the host mux port and block.
     Point both nodes at a subhurd pfinet on /dev/eth0 (the boot -f
     mapping to eth0m/<slot>); writes go to the delta.
     file_set_translator needs no fork (none available yet).  */
  set_socket_translators ();

  /* pfinet resolves its --interface=/dev/eth0 by file_name_lookup()
     from its current directory, and a translator started by ifup
     inherits the init script's cwd (typically "/").  The base image
     has no /dev/eth0 devnode visible from there in a subhurd (the
     device master only sees the -f mapped "eth0"), so link the
     devnode name at the root: lookup of /dev/eth0 then still goes
     to the devnode, and lookup of a relative "eth0" (e.g. from a
     shell in /) reaches the same device master entry.  Idempotent:
     a persistent delta already has the link.  */
  if (symlink ("/dev/eth0", "/eth0") < 0 && errno != EEXIST)
    console ("subhurd-init: symlink /eth0: %s\n", strerror (errno));

  mkdir ("/root/.ssh", 0700);
  /* No copy here: authorized_keys is read through the delta overlay,
     so the base file is already the subhurd's own copy-on-write view.
     (An earlier version "copied" the file onto itself with O_TRUNC,
     which emptied it; never copy a file onto itself.)  Just enforce
     0600 on it; chmod is a metadata write that the sync below forces
     to the delta.  A missing file is fine -- password auth is locked
     anyway, and a delta created without a harness key simply stays
     console-only.  */
  if (chmod ("/root/.ssh/authorized_keys", 0600) < 0 && errno != ENOENT)
    console ("subhurd-init: chmod authorized_keys: %s\n",
	     strerror (errno));

  mkdir ("/run/sshd", 0755);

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
     the keygen command is appended to /etc/init.d/urandom's delta
     copy: urandom is already a .depend.boot target, it runs in
     rcS after its seed load (so /dev/urandom is seeded for
     keygen), and appending one guarded command to its tail --
     after the esac, behind `case "$1" in start|"") ...` semantics
     preserved by an explicit arg check -- reuses the existing
     directory entry, so no new-entry visibility is needed either.
     The marker line makes the append idempotent across re-masks
     of a persistent delta.  */
  rm_ssh_host_keys ();
  ensure_hostkey_hook ();

  /* Operator-supplied extra masks run last, after the built-in list
     (a mask here may therefore undo nothing built-in by accident:
     truncating /etc/shadow after lock_passwords would only empty
     the already-locked file).  Refused paths are documented in
     apply_extra_masks.  Each truncation fsyncs its own file; the
     whole-tree sync below covers the rest.  */
  if (mask_file)
    apply_extra_masks (mask_file);

  /* Marker LAST: its presence means "fully masked".  Written here,
     after every other mask step, so an interrupted first boot (crash
     before this point) re-runs the whole (idempotent) list next
     time instead of skipping the remainder forever.  The sync()
     below still forces it to the delta before handoff.  */
  snprintf (buf, sizeof buf, "%s\n", name);
  write_file (MARKER, buf, strlen (buf), 0644);

  /* Force out every mask write (inodes, directory entries, xattr
     translator records) before the exec handoff.  Each write_file /
     lock_passwords already fsyncs its own file, which
     commits its transaction on this journaled fs and thereby the
     parent directory entry too; this whole-tree sync is the belt
     for the remaining metadata (unlinks from rm_ssh_host_keys, the
     /eth0 symlink, mkdirs, and the socket translator records set
     with file_set_translator, which has no file to fsync).  Without
     it the pager cache of this exiting task can carry dirty
     metadata that never reaches the delta store: observed live,
     the subhurd then boots with the host's hostname, interfaces
     and (shared) host keys while the mask contents sit orphaned
     in free blocks.  sync() is the honest subset of pre-proc
     syscalls available here (no proc server to fork sync(8)).  */
  sync ();

 start:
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

    execsrv = file_name_lookup (_SERVERS_EXEC, 0, 0);
    if (execsrv == MACH_PORT_NULL)
      {
	console ("subhurd-init: %s: %s\n", _SERVERS_EXEC, strerror (errno));
	exit (1);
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
       "root=pseudo-root subhurd.name=NAME subhurd.ip=IP").  */
    char ktail[64];
    if (new_kern_name != MACH_PORT_NULL)
      snprintf (ktail, sizeof ktail, "--kernel-task=%u", new_kern_name);
    snprintf (tail, sizeof tail,
	      "root=pseudo-root subhurd.name=%s subhurd.ip=%s", name, ip);
    if (argz_add (&argv, &argvlen, _HURD_STARTUP)
	|| argz_add (&argv, &argvlen, "-f")
	|| argz_add (&argv, &argvlen, "-v")
	|| (new_kern_name != MACH_PORT_NULL
	    && argz_add (&argv, &argvlen, ktail))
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
