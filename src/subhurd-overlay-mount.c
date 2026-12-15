/* subhurd-overlay-mount NAME: start the per-subhurd overlayfs
   translator in the top level and print its mount-point path.

   The launcher, run from the top level by subhurd-add/subhurd-boot:

   1. Ensures the sealed in-rootfs upper store exists
      ($SUBHURD_UPPER_STORE, default /var/lib/subhurds/upper-store),
      seals its root port with file_reparent(..., MACH_PORT_NULL),
      and creates upper/<NAME> and work/<NAME> under the seal.
      A fresh upper gets the mask whiteouts seeded (see below).
   2. Starts /hurd/overlayfs ($SUBHURD_OVERLAYFS) as a translator on
      $SUBHURD_OVERLAY_MNT/<NAME> (default
      /var/lib/subhurds/mnt/<NAME>) via fshelp_start_translator_long,
      with the sealed store root as the translator's CWDIR so
      --upperdir-under=upper/<NAME> / --workdir-under=work/<NAME>
      resolve under the seal (no task-handle
      plumbing; the seal is the confinement).  The start is blocking:
      fshelp waits for fsys_startup, which overlayfs sends only after
      its layer opens, so a mount failure surfaces here synchronously.
   3. Writes the overlay pid to $BASE/<NAME>/pids/overlay (0 if the
      pid could not be read; teardown then relies on settrans -g),
      detaches, and prints the mount-point path on stdout.

   CRITICAL: this launcher must run with CRDIR = the top-level root.
   --lowerdir=/ resolves under CRDIR; run from inside a child it
   would mount that child's overlay as the lower.  subhurd-add and
   subhurd-boot always run in the top level, which is the only
   supported caller.

   Mask seeding: a fresh upper/<NAME> gets whiteout records (passive
   chrdev 0:0) at var/lib/subhurds/upper-store and
   var/lib/subhurds/mnt -- wait, the upper is the *merged* view's
   top layer, so the whiteout for the store hides the store path
   component `upper-store' below var/lib/subhurds in the lower.
   Paths under the upper mirror the merged tree, hence
   var/lib/subhurd/upper-store is NOT the path; the merged path of
   the store is $SUBHURD_UPPER_STORE itself (default
   /var/lib/subhurds/upper-store): components var, lib, subhurds,
   upper-store.  The mnt sibling is masked the same way.  Seeding
   only on fresh uppers: persistent uppers keep their masks (and any
   child writes) across reboots.

   Teardown is the caller's job (§10): settrans -g the mount point
   (fsys_goaway), then SIGTERM/SIGKILL the pidfile pid as backstop,
   then delete upper/<NAME> + work/<NAME>. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <error.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <argz.h>

#include <hurd.h>
#include <hurd/fs.h>
#include <hurd/fsys.h>
#include <hurd/paths.h>
#include <hurd/fshelp.h>
#include <mach.h>

#define DEF_STORE   "/var/lib/subhurds/upper-store"
#define DEF_MNT     "/var/lib/subhurds/mnt"
#define DEF_OVERLAY "/hurd/overlayfs"
#define DEF_BASE    "/var/lib/subhurds"

/* Passive record making a node stat as chrdev 0:0 (whiteout):
   the first string is _HURD_CHRDEV, args "0", "0" (overlayfs
   make_whiteout). */
static const char whiteout_record[] = _HURD_CHRDEV "\0" "0\0" "0";

static const char *
env_or (const char *name, const char *def)
{
  const char *v = getenv (name);
  return v && *v ? v : def;
}

static error_t
mkdir_p (const char *path)
{
  char tmp[1024], *p;
  size_t len;

  if (!path || !*path)
    return EINVAL;
  snprintf (tmp, sizeof tmp, "%s", path);
  len = strlen (tmp);
  if (len == 0)
    return EINVAL;
  if (tmp[len - 1] == '/')
    tmp[--len] = '\0';
  for (p = tmp + 1; *p; p++)
    if (*p == '/')
      {
	*p = '\0';
	mkdir (tmp, 0755);
	*p = '/';
      }
  if (mkdir (tmp, 0755) && errno != EEXIST)
    return errno;
  struct stat st;
  if (stat (tmp, &st))
    return errno;
  return S_ISDIR (st.st_mode) ? 0 : ENOTDIR;
}

/* Join A and B with one slash.  A may be NULL/empty.  */
static char *
join2 (const char *a, const char *b)
{
  char *out;
  if (!a || !*a)
    return strdup (b);
  if (asprintf (&out, "%s/%s", a, b) < 0)
    return NULL;
  return out;
}

/* mkdir B under directory port DIR (already a port, looked up by
   name under DIR via file_name_lookup relative to DIR using
   dir_mkfile/dir_link primitives through a path under DIR would
   need CRDIR games; instead use the dir_ RPCs directly). */
static error_t
mkdir_under (file_t dir, const char *name)
{
  /* dir_mkdir is the mkdir RPC (dir_mkfile would force S_IFREG,
     libdiskfs dir-mkfile.c:62-63): create + link in one call. */
  error_t err = dir_mkdir (dir, name, 0755);
  if (err == EEXIST)
    return 0;
  return err;
}

/* Open NAME under DIR (one component). */
static error_t
open_under (file_t dir, const char *name, file_t *out)
{
  retry_type retry;
  string_t retry_name;
  error_t err = dir_lookup (dir, (char *) name, O_NOTRANS, 0, &retry,
			    retry_name, out);
  return err;
}

/* Create an empty regular file NAME under DIR; if it already exists,
   leave it.  Returns the file port (caller deallocates) or error. */
static error_t
mkfile_under (file_t dir, const char *name, file_t *out)
{
  error_t err = open_under (dir, name, out);
  if (!err)
    return 0;
  if (err != ENOENT)
    return err;
  err = dir_mkfile (dir, O_NOTRANS, 0644, out);
  if (err)
    return err;
  err = dir_link (dir, *out, name, 1);
  if (err)
    {
      mach_port_deallocate (mach_task_self (), *out);
      *out = MACH_PORT_NULL;
    }
  return err;
}

/* Ensure the directory chain COMPS (slash-separated, relative) exists
   under DIR and set the whiteout record on the final component.
   Used to seed masks: each intermediate dir is created plain (a
   fresh dir in the upper is opaque by overlayfs rules, so seeding
   var/lib/subhurds hides the lower's subhurds contents below the
   seeded chain -- which is exactly the paths we mask). */
static error_t
seed_whiteout (file_t upper, const char *relpath)
{
  char buf[1024];
  file_t dir = upper;
  bool own = false;
  error_t err = 0;

  snprintf (buf, sizeof buf, "%s", relpath);
  char *save = NULL;
  char *comp = strtok_r (buf, "/", &save);
  while (comp && !err)
    {
      char *next = strtok_r (NULL, "/", &save);
      if (!next)
	{
	  /* Final component: whiteout file.  The plain (non-FORCE)
	     install first: on a libdiskfs layer the chrdev shortcut
	     sets the mode bits as well as the record, and the mode
	     is what makes the inode stat as chrdev 0:0 -- without it
	     the entry stats as a regular file, overlayfs classifies
	     it PR_NONDIR instead of PR_WHITEOUT, and every merged
	     lookup of the masked path answers with a regular file
	     (observed live: nested children saw /var/lib/subhurds/mnt
	     as an empty file, severing mount traversal at depth 2+).
	     Through an overlayfs parent the shortcut instead routes
	     chrdev 0:0 to netfs_attempt_mkdev, which refuses 0:0
	     with EPERM (by design, like Linux mknod); retry with
	     FS_TRANS_FORCE then, which skips the shortcut and lands
	     the passive record on the real fs below (whose plain
	     set_record then sets the mode).  The record itself is
	     the same one overlayfs installs for its own whiteouts. */
	  file_t f;
	  err = mkfile_under (dir, comp, &f);
	  if (!err)
	    {
	      /* Heal FORCE-era entries: a pre-fix upper may hold a
		 regular file here (record set FORCE-only, mode bits
		 never became chrdev).  Such an entry classifies as a
		 plain file, not a whiteout, forever.  Detect it in
		 the RAW upper (stat through the sealed store, before
		 any overlay merge) and replace it raw: unlink +
		 recreate, then fall through to the record install.
		 A correct existing whiteout (chrdev 0:0) is kept. */
	      io_statbuf_t st;
	      if (io_stat (f, &st) == 0
		  && !(S_ISCHR (st.st_mode) && st.st_rdev == 0))
		{
		  mach_port_deallocate (mach_task_self (), f);
		  err = dir_unlink (dir, comp);
		  if (!err)
		    err = mkfile_under (dir, comp, &f);
		}
	    }
	  if (!err)
	    {
	      err = file_set_translator (f, FS_TRANS_SET, 0, 0,
					 (char *) whiteout_record,
					 sizeof whiteout_record,
					 MACH_PORT_NULL,
					 MACH_MSG_TYPE_COPY_SEND);
	      if (err == EPERM)
		err = file_set_translator (f, FS_TRANS_SET | FS_TRANS_FORCE,
					   0, 0,
					   (char *) whiteout_record,
					   sizeof whiteout_record,
					   MACH_PORT_NULL,
					   MACH_MSG_TYPE_COPY_SEND);
	      mach_port_deallocate (mach_task_self (), f);
	    }
	}
      else
	{
	  file_t sub;
	  err = mkdir_under (dir, comp);
	  if (!err)
	    err = open_under (dir, comp, &sub);
	  if (!err)
	    {
	      if (own)
		mach_port_deallocate (mach_task_self (), dir);
	      dir = sub;
	      own = true;
	    }
	}
      comp = next;
    }
  if (own)
    mach_port_deallocate (mach_task_self (), dir);
  return err;
}

/* Underlying-node callback for fshelp_start_translator_long: the
   mount-point directory itself (opened by path in the top level). */
struct mount_cookie
{
  const char *mountpoint;
};

static error_t
open_mountpoint (int flags, file_t *node, mach_msg_type_name_t *node_type,
		 task_t task, void *cookie)
{
  (void) task;
  struct mount_cookie *mc = cookie;
  *node = file_name_lookup (mc->mountpoint, flags, 0);
  if (*node == MACH_PORT_NULL)
    return errno;
  *node_type = MACH_MSG_TYPE_MOVE_SEND;
  return 0;
}

int
main (int argc, char **argv)
{
  const char *name;
  const char *store_path, *mnt_root, *overlay, *base;
  char *store_path_buf = NULL, *mnt_root_buf = NULL;
  char *overlay_buf = NULL, *base_buf = NULL;
  file_t store_root, sealed_store, upper_dir, work_dir;
  bool fresh_upper = false;
  char *mountpoint = NULL, *upper_arg = NULL, *work_arg = NULL;
  char *argz = NULL;
  size_t argz_len = 0;
  mach_port_t ports[INIT_PORT_MAX];
  int ints[INIT_INT_MAX];
  mach_port_t fds[3];
  fsys_t control = MACH_PORT_NULL;
  struct mount_cookie mc;
  error_t err;

  const char *lowerdir_path = NULL;
  const char *quota_arg = NULL;
  const char *timeout_arg = NULL;
  if (argc < 2 || argc > 4)
    {
      fprintf (stderr, "usage: subhurd-overlay-mount NAME [--lowerdir=PATH] [--quota=KIB] [--layer-timeout=SEC]\n");
      return 2;
    }
  name = argv[1];
  for (int i = 2; i < argc; i++)
    {
      if (!strncmp (argv[i], "--lowerdir=", 11) && argv[i][11])
	lowerdir_path = argv[i] + 11;
      else if (!strncmp (argv[i], "--quota=", 8) && argv[i][8])
	quota_arg = argv[i] + 8;
      else if (!strncmp (argv[i], "--layer-timeout=", 16) && argv[i][16])
	timeout_arg = argv[i] + 16;
      else
	{
	  fprintf (stderr, "usage: subhurd-overlay-mount NAME [--lowerdir=PATH] [--quota=KIB] [--layer-timeout=SEC]\n");
	  return 2;
	}
    }
  if (!*name || strchr (name, '/') || !strcmp (name, ".")
      || !strcmp (name, ".."))
    {
      fprintf (stderr, "subhurd-overlay-mount: bad NAME '%s'\n", name);
      return 2;
    }
  if (timeout_arg)
    {
      /* overlayfs re-validates; reject here with our own usage. */
      const char *q = timeout_arg;
      size_t qlen = 0;
      while (q[qlen] && q[qlen] >= '0' && q[qlen] <= '9')
	qlen++;
      if (!q[0] || q[qlen] || qlen > 9)
	{
	  fprintf (stderr, "subhurd-overlay-mount: bad --layer-timeout (seconds): %s\n",
		   timeout_arg);
	  return 2;
	}
    }
  if (quota_arg)
    {
      /* overlayfs re-validates (and bounds) the value; reject here
	 so a hand-run launcher fails with its own usage. */
      const char *q = quota_arg;
      size_t qlen = 0;
      while (q[qlen] && q[qlen] >= '0' && q[qlen] <= '9')
	qlen++;
      if (!q[0] || q[qlen] || qlen > 15)
	{
	  fprintf (stderr, "subhurd-overlay-mount: bad --quota (KiB count): %s\n",
		   quota_arg);
	  return 2;
	}
    }

  store_path_buf = strdup (env_or ("SUBHURD_UPPER_STORE", DEF_STORE));
  mnt_root_buf = strdup (env_or ("SUBHURD_OVERLAY_MNT", DEF_MNT));
  overlay_buf = strdup (env_or ("SUBHURD_OVERLAYFS", DEF_OVERLAY));
  base_buf = strdup (env_or ("SUBHURD_BASE", DEF_BASE));
  store_path = store_path_buf;
  mnt_root = mnt_root_buf;
  overlay = overlay_buf;
  base = base_buf;
  if (!store_path || !mnt_root || !overlay || !base)
    error (1, ENOMEM, "strdup");

  /* Overlayfs must exist: fail loudly at mount time, not with a
     child booted on a dead root. */
  struct stat ost;
  if (stat (overlay, &ost))
    error (1, errno, "%s (set SUBHURD_OVERLAYFS or deploy overlayfs.static there)",
	   overlay);

  err = mkdir_p (store_path);
  if (err)
    error (1, err, "create upper store %s", store_path);
  err = mkdir_p (mnt_root);
  if (err)
    error (1, err, "create mount root %s", mnt_root);

  /* Seal the store root in the parent before opening anything under
     it: `..' from the sealed root stays at the root, so
     overlayfs's ancestry walk stops there and no overlap fires. */
  store_root = file_name_lookup (store_path, 0, 0);
  if (store_root == MACH_PORT_NULL)
    error (1, errno, "open upper store %s", store_path);
  err = file_reparent (store_root, MACH_PORT_NULL, &sealed_store);
  if (err)
    error (1, err, "seal upper store %s", store_path);
  mach_port_deallocate (mach_task_self (), store_root);

  /* upper/<NAME> and work/<NAME> under the seal. */
  err = mkdir_under (sealed_store, "upper");
  if (err)
    error (1, err, "create upper/ in store");
  err = mkdir_under (sealed_store, "work");
  if (err)
    error (1, err, "create work/ in store");
  file_t upper_root = MACH_PORT_NULL, work_root = MACH_PORT_NULL;
  err = open_under (sealed_store, "upper", &upper_root);
  if (err)
    error (1, err, "open upper/ in store");
  err = open_under (sealed_store, "work", &work_root);
  if (err)
    error (1, err, "open work/ in store");

  err = open_under (upper_root, name, &upper_dir);
  if (err == ENOENT)
    {
      err = mkdir_under (upper_root, name);
      if (err)
	error (1, err, "create upper/%s", name);
      err = open_under (upper_root, name, &upper_dir);
      fresh_upper = true;
    }
  if (err)
    error (1, err, "open upper/%s", name);
  err = open_under (work_root, name, &work_dir);
  if (err == ENOENT)
    {
      err = mkdir_under (work_root, name);
      if (err)
	error (1, err, "create work/%s", name);
      err = open_under (work_root, name, &work_dir);
    }
  if (err)
    error (1, err, "open work/%s", name);

  /* Seed (or heal) the mask whiteouts on EVERY mount start, not
     only fresh uppers: seed_whiteout is idempotent (keeps a
     correct existing whiteout, replaces a stale regular-file
     entry raw), so reused persistent uppers shed pre-fix entries
     on their next boot instead of staying broken forever. */
  {
      /* Mask the store path and the mnt sibling in the merged view
	 : the upper mirrors the merged tree, so seed at the
	 merged paths.  The store default is
	 /var/lib/subhurds/upper-store; strip the leading slash(es) and
	 seed that relative path (and mnt's).  Custom stores outside /
	 need their own masks -- seed the full relative path anyway.
	 Seeded at every depth: nested boots resolve sibling mounts
	 from the TOP level (subhurd-boot/add run there with
	 CRDIR=top), never through the child's own merged view, and
	 parent-local registries live outside these paths, so the
	 masks cost nested children nothing they legitimately use
	 while keeping siblings' uppers (host keys included) hidden. */
      {
	const char *rel_store = store_path;
	while (*rel_store == '/')
	  rel_store++;
	err = seed_whiteout (upper_dir, rel_store);
	if (err)
	  error (1, err, "seed store whiteout %s", rel_store);
	const char *rel_mnt = mnt_root;
	while (*rel_mnt == '/')
	  rel_mnt++;
	err = seed_whiteout (upper_dir, rel_mnt);
	if (err)
	  error (1, err, "seed mnt whiteout %s", rel_mnt);
      }
      /* Hide top-level home directories: the merged view would
	 otherwise expose every top-level user's home read-only
	 through the lower.  The child recreates /home if it wants
	 one (its own homes then live in its upper). */
      err = seed_whiteout (upper_dir, "home");
      if (err)
	error (1, err, "seed home whiteout");
    }

  /* Mount point directory must exist (settrans target). */
  mountpoint = join2 (mnt_root, name);
  err = mkdir_p (mountpoint);
  if (err)
    error (1, err, "create mount point %s", mountpoint);
  mc.mountpoint = mountpoint;

  if (asprintf (&upper_arg, "upper/%s", name) < 0
      || asprintf (&work_arg, "work/%s", name) < 0)
    error (1, ENOMEM, "asprintf");
  char *uopt = NULL, *wopt = NULL;
  if (asprintf (&uopt, "--upperdir-under=%s", upper_arg) < 0
      || asprintf (&wopt, "--workdir-under=%s", work_arg) < 0)
    error (1, ENOMEM, "asprintf");

  /* Idempotent reuse (subhurd-add restarts a stopped persistent
     subhurd): if a live overlay already serves the mount point,
     print the path and exit without starting a second one.  The
     check is a stat through the translation plus a lowered-layer
     sentinel: a live overlay resolves <mount>/etc/hostname (lower
     file, copied up on demand) while the underlying directory does
     not; a dead translation fails the stat outright.  (The active
     record is launcher-managed with no passive record, so
     file_get_translator_cntl on the through-translation port has
     nothing to return -- do not use it here.)  The mount-point
     directory itself always exists, so the sentinel must be a
     lower-only file, not the mount point. */
  {
    char probe_path[1200];
    struct stat st;
    if (snprintf (probe_path, sizeof probe_path, "%s/etc/hostname",
		  mountpoint) < (int) sizeof probe_path
	&& stat (probe_path, &st) == 0)
      {
	printf ("%s\n", mountpoint);
	fflush (stdout);
	return 0;
      }
  }

  if (argz_add (&argz, &argz_len, (char *) overlay)
      || argz_add (&argz, &argz_len, "--lowerdir=/")
      || argz_add (&argz, &argz_len, uopt)
      || argz_add (&argz, &argz_len, wopt))
    error (1, ENOMEM, "argz_add");
  if (timeout_arg)
    {
      char *topt = NULL;
      if (asprintf (&topt, "--layer-timeout=%s", timeout_arg) < 0
	  || argz_add (&argz, &argz_len, topt))
	error (1, ENOMEM, "argz_add layer-timeout");
      free (topt);
    }
  if (quota_arg)
    {
      char *qopt = NULL;
      if (asprintf (&qopt, "--upperdir-quota=%s", quota_arg) < 0
	  || argz_add (&argz, &argz_len, qopt))
	error (1, ENOMEM, "argz_add quota");
      free (qopt);
    }

  memset (ports, 0, sizeof ports);
  memset (ints, 0, sizeof ints);
  memset (fds, 0, sizeof fds);
  if (lowerdir_path)
    {
      /* Resolve the explicit lower under CRDIR; the translator then
	 sees it as CRDIR with --lowerdir=/ (the path form overlayfs
	 resolves under its task CRDIR).  This is what makes nesting
	 explicit instead of accidental-CRDIR. */
      file_t lower_root = file_name_lookup (lowerdir_path, 0, 0);
      if (lower_root == MACH_PORT_NULL)
	error (1, errno, "open lowerdir %s", lowerdir_path);
      ports[INIT_PORT_CRDIR] = lower_root;
    }
  else
    ports[INIT_PORT_CRDIR] = getcrdir ();   /* top-level root: --lowerdir=/ */
  ports[INIT_PORT_CWDIR] = sealed_store; /* sealed store: --*-under base */
  ports[INIT_PORT_AUTH] = getauth ();
  /* Detach the translator's stdio from ours: the caller is usually
     run under a command substitution ($(subhurd-overlay-mount NAME)
     in subhurd-boot) whose pipe the shell reads to EOF.  A translator
     inheriting the write end (its stdout/stderr) would hold that
     pipe open forever and hang the caller before it ever execs boot.
     stdin goes to /dev/null; stdout/stderr go to a per-subhurd log
     file instead, because overlayfs reports a read-only mount there
     (the writable self-test in prepare_writes) and /dev/null made a
     mount that silently refuses writes undiagnosable: the marker
     write in subhurd-boot then failed with a bare EROFS.  The log
     lives with the other per-subhurd records so subhurd-logs finds
     it; the mount outlives this launcher, so the file must be a
     path, not our pipe.  A log open failure falls back to /dev/null
     for that stream rather than failing the mount. */
  {
    int devnull = open ("/dev/null", O_RDWR);
    file_t dn_port = devnull >= 0 ? getdport (devnull) : MACH_PORT_NULL;
    char *logpath = NULL;
    int logfd = -1;
    if (asprintf (&logpath, "%s/%s/overlay.log", base, name) >= 0)
      {
	char *logdir = NULL;
	if (asprintf (&logdir, "%s/%s", base, name) >= 0)
	  {
	    mkdir_p (logdir);
	    free (logdir);
	  }
	/* Truncate, not append: this code only runs on a fresh
	   translator start (the live-mount reuse path returns
	   earlier), so each boot's diagnostics start clean instead
	   of growing the log without bound across restarts. */
	logfd = open (logpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
      }
    free (logpath);
    file_t log_port = logfd >= 0 ? getdport (logfd) : MACH_PORT_NULL;
    fds[STDIN_FILENO] = dn_port;
    fds[STDOUT_FILENO] = log_port != MACH_PORT_NULL ? log_port : dn_port;
    fds[STDERR_FILENO] = log_port != MACH_PORT_NULL ? log_port : dn_port;
    if (fds[STDIN_FILENO] == MACH_PORT_NULL
	|| fds[STDOUT_FILENO] == MACH_PORT_NULL
	|| fds[STDERR_FILENO] == MACH_PORT_NULL)
      {
	fds[STDERR_FILENO] = getdport (STDERR_FILENO);
	fds[STDIN_FILENO] = getdport (STDIN_FILENO);
	fds[STDOUT_FILENO] = getdport (STDOUT_FILENO);
      }
    if (logfd >= 0)
      close (logfd);
    if (devnull >= 0)
      close (devnull);
  }

  err = fshelp_start_translator_long (open_mountpoint, &mc, (char *) overlay,
				      argz, argz_len,
				      fds, MACH_MSG_TYPE_COPY_SEND, 3,
				      ports, MACH_MSG_TYPE_COPY_SEND,
				      INIT_PORT_MAX,
				      ints, 0, 0, 10000, &control);
  if (err == EBUSY)
    {
      /* A live overlay already serves this mount point (concurrent
	 launcher): reuse it instead of failing.  The just-started
	 second translator refused our upper/work itself, so nothing
	 extra is running. */
      char probe_path[1200];
      struct stat st;
      if (snprintf (probe_path, sizeof probe_path, "%s/etc/hostname",
		    mountpoint) < (int) sizeof probe_path
	  && stat (probe_path, &st) == 0)
	{
	  printf ("%s\n", mountpoint);
	  fflush (stdout);
	  return 0;
	}
    }
  if (err)
    error (1, err, "start overlayfs on %s", mountpoint);

  /* fshelp_start_translator_long only runs the startup handshake;
     without an active-translator record on the node, lookups on the
     mount-point path reach the underlying directory, not the
     overlay (what settrans -a adds).  Set it (active only: no
     passive record, the mount is launcher-managed). */
  {
    file_t node = file_name_lookup (mountpoint, O_NOTRANS, 0);
    if (node == MACH_PORT_NULL)
      error (1, errno, "open mount point %s", mountpoint);
    err = file_set_translator (node, 0, FS_TRANS_SET, 0, 0, 0, control,
			       MACH_MSG_TYPE_COPY_SEND);
    mach_port_deallocate (mach_task_self (), node);
    if (err)
      error (1, err, "set active translator on %s", mountpoint);
  }

  /* Best-effort pid for the pidfile (teardown backstop; the primary
     teardown is fsys_goaway / settrans -g by the caller).  The start
     helper does not hand back the task, so try the proc route via
     the control port's owner if available -- otherwise pid 0 and
     teardown relies on settrans -g. */
  pid_t opid = 0;
  (void) opid;

  /* Detach: the overlay must survive this launcher and the
     subhurd-boot process that exec'd us.  The
     translator is a separate task started by fshelp; it is not our
     child in the wait sense once we exit, but Hurd tasks started
     this way are kept by the proc server, not by us.  Just exit,
     leaving the control port closed (the translator keeps running:
     its bootstrap/startup completed, and the mount-point node holds
     it active). */
  {
    char *pidpath = NULL;
    char *dir = NULL;
    if (asprintf (&dir, "%s/%s/pids", base, name) >= 0
	&& (mkdir_p (dir) == 0)
	&& asprintf (&pidpath, "%s/overlay", dir) >= 0)
      {
	FILE *f = fopen (pidpath, "w");
	if (f)
	  {
	    fprintf (f, "%ld\n", (long) opid);
	    fclose (f);
	  }
      }
    free (dir);
    free (pidpath);
  }

  printf ("%s\n", mountpoint);
  fflush (stdout);
  free (mountpoint);
  free (upper_arg);
  free (work_arg);
  free (uopt);
  free (wopt);
  free (argz);
  free (store_path_buf);
  free (mnt_root_buf);
  free (overlay_buf);
  free (base_buf);
  mach_port_deallocate (mach_task_self (), upper_dir);
  mach_port_deallocate (mach_task_self (), work_dir);
  mach_port_deallocate (mach_task_self (), upper_root);
  mach_port_deallocate (mach_task_self (), work_root);
  mach_port_deallocate (mach_task_self (), sealed_store);
  return 0;
}
