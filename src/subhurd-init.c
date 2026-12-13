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
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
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

#include "hooks.h"
#include "masks.h"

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
	 the root itself, never escape to the top-level parent.  A
	 failed check is FATAL: booting on past an escape would run
	 the whole subhurd with the top-level root reachable as its
	 parent, silently voiding the isolation the seal exists for
	 (masks and identity would still write through the overlay,
	 but `..' traversal and any absolute-parent lookups would
	 leak).  Fail closed: no boot is better than an unsealed one. */
      {
	struct stat st_root, st_parent;
	if (stat ("/", &st_root) == 0 && stat ("/..", &st_parent) == 0)
	  {
	    /* Compare st_dev as well as st_ino: inode numbers are
	       per-filesystem, so an escape to a parent on another
	       device with a coincidentally equal inode (both roots
	       are commonly inode 2) would otherwise read sealed. */
	    if (st_root.st_ino != st_parent.st_ino
		|| st_root.st_dev != st_parent.st_dev)
	      {
		console ("subhurd-init: seal check: / ino=%llu, /.. ino=%llu"
			 " DIFFERENT, ESCAPE; refusing to boot unsealed\n",
			 (unsigned long long) st_root.st_ino,
			 (unsigned long long) st_parent.st_ino);
		exit (1);
	      }
	    console ("subhurd-init: seal check: / ino=%llu, /.. same, sealed\n",
		     (unsigned long long) st_root.st_ino);
	  }
	else
	  {
	    console ("subhurd-init: seal check stat: %s; refusing to boot\n",
		     strerror (errno));
	    exit (1);
	  }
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
