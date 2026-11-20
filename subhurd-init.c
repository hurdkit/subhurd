/* subhurd-init: pid 1 wrapper for subhurds (stuff/design/05-scripts.md).

   subhurd.boot starts it as pid 1 via ext2fs's --boot-command (the only
   boot-command mechanism that exists in a Hurd tree), inheriting the
   ports /hurd/init would get.  On the first boot of a delta (marker
   file absent) it applies the identity and mask list into the overlay,
   then starts /hurd/init in a fresh task the way the bootstrap starts
   the init program.  /hurd/init starts proc/auth and runs
   runsystem.hurd as usual.  Later boots of the same delta skip the
   masks, so a persistent subhurd keeps its identity, host keys and
   password state; ephemeral deltas are fresh every time.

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
  close (fd);
}

/* Copy SRC to DST; both are read through the overlay, so a copy of a
   mirror file lands in the delta.  */
static void
copy_file (const char *src, const char *dst, mode_t mode)
{
  char buf[4096];
  ssize_t n;
  int in = open (src, O_RDONLY);
  int out;
  if (in < 0)
    {
      console ("subhurd-init: %s: %s (not copied)\n", src, strerror (errno));
      return;
    }
  out = open (dst, O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (out < 0)
    {
      console ("subhurd-init: %s: %s\n", dst, strerror (errno));
      close (in);
      return;
    }
  while ((n = read (in, buf, sizeof buf)) > 0)
    if (write (out, buf, n) != n)
      {
	console ("subhurd-init: write %s: %s\n", dst, strerror (errno));
	break;
      }
  close (in);
  close (out);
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
  char machine_id[33], buf[1024];
  FILE *f;

  if (argc < 3)
    {
      console ("usage: subhurd-init NAME IP\n");
      exit (100);
    }
  name = argv[1];
  ip = argv[2];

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
	      goto start;
	    }
	}
      fclose (f);
    }

  /* The mask list; all writes go through the overlay, so identity is
     private to the delta and vanishes with it in ephemeral mode.  */
  snprintf (buf, sizeof buf, "%s\n", name);
  write_file (MARKER, buf, strlen (buf), 0644);
  write_file ("/etc/hostname", buf, strlen (buf), 0644);

  if (md5_hex (name, machine_id) == 0)
    {
      snprintf (buf, sizeof buf, "%s\n", machine_id);
      write_file ("/etc/machine-id", buf, strlen (buf), 0644);
    }

  snprintf (buf, sizeof buf,
	    "auto eth0\n"
	    "iface eth0 inet static\n"
	    "\taddress %s\n"
	    "\tnetmask 255.255.255.0\n"
	    "\tgateway 10.0.2.2\n", ip);
  write_file ("/etc/network/interfaces", buf, strlen (buf), 0644);

  snprintf (buf, sizeof buf, "127.0.0.1 localhost\n%s %s\n", ip, name);
  write_file ("/etc/hosts", buf, strlen (buf), 0644);

  /* Locked shadow/gshadow: password auth is refused, the harness key
     is the only way in.  */
  lock_passwords ("/etc/passwd", "/etc/shadow", 0);
  lock_passwords ("/etc/group", "/etc/gshadow", 1);

  mkdir ("/root/.ssh", 0700);
  copy_file ("/root/.ssh/authorized_keys", "/root/.ssh/authorized_keys", 0600);

  mkdir ("/run/sshd", 0755);

  /* ssh-keygen -A keeps existing keys, so the mirror's are removed
     first; otherwise every subhurd would share the top level's host
     keys.  Generation itself cannot run here (no proc server to fork
     against), so it is deferred to an rcS.d script: those run after
     /hurd/init has started proc and before sshd starts in rc2, and the
     script is a no-op once keys exist.  */
  rm_ssh_host_keys ();
  mkdir ("/etc/rcS.d", 0755);
  {
    static const char keygen_script[] =
      "#!/bin/sh\n"
      "# Written by subhurd-init: host keys are generated here rather\n"
      "# than at mask time, because forks fail before /hurd/init starts\n"
      "# the proc server.  ssh-keygen -A keeps existing keys, so on\n"
      "# persistent deltas this regenerates nothing.\n"
      "/usr/bin/ssh-keygen -A\n";
    write_file ("/etc/rcS.d/S01subhurd-hostkeys", keygen_script,
		sizeof keygen_script - 1, 0755);
  }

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

    /* The same arguments the bootstrap gives the init program: the
       program name and the multiboot command line (boot-start.c
       appends diskfs_boot_command_line, which subhurd.boot set to
       "root=pseudo-root subhurd.name=NAME subhurd.ip=IP").  */
    snprintf (tail, sizeof tail,
	      "root=pseudo-root subhurd.name=%s subhurd.ip=%s", name, ip);
    if (argz_add (&argv, &argvlen, _HURD_STARTUP)
	|| argz_add_sep (&argv, &argvlen, tail, ' '))
      {
	console ("subhurd-init: argz: %s\n", strerror (errno));
	exit (1);
      }
    argvlen = argz_count (argv, argvlen);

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
       the subhurd's host-priv and device-master ports.  The reference
       is deliberately not freed: this task exits right after.  */
    portarray[INIT_PORT_BOOTSTRAP] =
      _hurd_port_get (&_hurd_ports[INIT_PORT_BOOTSTRAP], 0);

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
