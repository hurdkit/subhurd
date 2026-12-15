/* Host tests for subhurd-init's pure helpers: the extra-mask
   refusal predicate and the password-lock field rewrite.  Both run
   before any proc server exists in the guest, so a logic slip here
   silently unmasks credentials or refuses a boot-critical mask;
   pinning them on the host catches that without a VM run.
   Links the production masks/hook objects, like test-init.c.
   lock_passwords is exercised on temp files and compared
   byte-for-byte, so the rewrite cannot drift from its documented
   `*` locking. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../src/masks.h"

static int failures;

static void
check_refused (const char *canon, int want)
{
  int got = extra_mask_refused_name (canon);
  if (got != want)
    {
      printf ("FAIL: extra_mask_refused_name(%s) = %d, want %d\n",
              canon, got, want);
      failures++;
    }
}

static void
check_lock (int group, const char *src_text, const char *want_text)
{
  char srcpath[] = "/tmp/test-init-srcXXXXXX";
  char dstpath[] = "/tmp/test-init-dstXXXXXX";
  int sfd = mkstemp (srcpath);
  int dfd = mkstemp (dstpath);
  if (sfd < 0 || dfd < 0)
    {
      printf ("FAIL: mkstemp unavailable\n");
      failures++;
      return;
    }
  close (sfd);
  close (dfd);
  FILE *f = fopen (srcpath, "w");
  fputs (src_text, f);
  fclose (f);

  lock_passwords (srcpath, dstpath, group);

  f = fopen (dstpath, "r");
  char buf[4096];
  size_t n = f ? fread (buf, 1, sizeof buf - 1, f) : 0;
  if (f)
    fclose (f);
  buf[n] = '\0';
  if (strcmp (buf, want_text) != 0)
    {
      printf ("FAIL: lock_passwords(group=%d)\n  got:  %s  want: %s\n",
              group, buf, want_text);
      failures++;
    }
  unlink (srcpath);
  unlink (dstpath);
}

int
main (void)
{
  /* Refused: built-in destinations, backups, pseudo-fs prefixes,
     the marker, socket records, and fresh host keys. */
  check_refused ("/etc/hostname", 1);
  check_refused ("/etc/machine-id", 1);
  check_refused ("/etc/network/interfaces", 1);
  check_refused ("/etc/hosts", 1);
  check_refused ("/etc/fstab", 1);
  check_refused ("/etc/passwd", 1);
  check_refused ("/etc/shadow", 1);
  check_refused ("/etc/group", 1);
  check_refused ("/etc/gshadow", 1);
  check_refused ("/etc/passwd-", 1);
  check_refused ("/etc/shadow-", 1);
  check_refused ("/etc/group-", 1);
  check_refused ("/etc/gshadow-", 1);
  check_refused ("/home", 1);
  check_refused ("/etc/init.d/urandom", 1);
  check_refused ("/root/.ssh/authorized_keys", 1);
  check_refused (MARKER, 1);
  check_refused (FLAVOUR_MARKER, 1);
  check_refused ("/servers/socket/2", 1);
  check_refused ("/servers/socket/26", 1);
  /* Pseudo-fs refused prefixes carry a trailing slash ("/proc/"),
     so they match only paths strictly under them; the bare
     directories themselves are NOT refused by this predicate
     (realpath/truncation guards elsewhere keep them safe).  This
     pins that boundary so it cannot drift silently. */
  check_refused ("/proc/self/cmdline", 1);
  check_refused ("/sys/kernel/debug", 1);
  check_refused ("/dev/null", 1);
  check_refused ("/proc", 0);
  check_refused ("/dev", 0);
  check_refused ("/etc/ssh/ssh_host_ed25519_key", 1);
  check_refused ("/etc/ssh/ssh_host_rsa_key.pub", 1);

  /* Allowed: ordinary operator files and near-miss names that
     share a refused prefix but are not under it. */
  check_refused ("/etc/motd", 0);
  check_refused ("/etc/subhurd-extra", 0);
  check_refused ("/var/log/syslog", 0);
  check_refused ("/home/user/file", 0);
  check_refused ("/etc/ssh/sshd_config", 0);
  check_refused ("/servers/socket/2extra", 0);

  /* Proc flavour verdicts: token present (anywhere, including
     straddling the buffer end) is hkproc; a non-empty image
     without it is stock; empty is unknown (probe read nothing). */
  {
    static const char stock_img[] = "proc (GNU Hurd) 0.9\0binary-bytes";
    static const char hk_img[] = "proc (GNU Hurd) 0.9.local (hkproc)\0more";
    static const char tail_img[] = "prefix-bytes (hkpro";
    if (strcmp (proc_flavour_of (hk_img, sizeof hk_img - 1), "hkproc") != 0
	|| strcmp (proc_flavour_of (stock_img, sizeof stock_img - 1), "stock") != 0
	|| strcmp (proc_flavour_of (tail_img, sizeof tail_img - 1), "stock") != 0
	|| strcmp (proc_flavour_of ("", 0), "unknown") != 0
	|| strcmp (proc_flavour_of (NULL, 0), "unknown") != 0)
      {
	printf ("FAIL: proc_flavour_of verdicts\n");
	failures++;
      }
  }

  /* Password locking: the user field becomes `*'; the remainder
     is the fixed aging suffix (the source remainder is dropped
     entirely, only the pre-colon login name survives).  Lines
     without a colon produce no output (documented in code). */
  check_lock (0,
              "root:x:0:0:root:/root:/bin/bash\n"
              "daemon:x:1:1:daemon:/usr/sbin:/usr/sbin/nologin\n"
              "no-colon-line\n",
              "root:*:1:0:99999:7:::\n"
              "daemon:*:1:0:99999:7:::\n");
  /* Group rewrite: "%s:*" + ":" + "\n" (see lock_passwords). */
  check_lock (1,
              "root:x:0:\n"
              "sudo:x:27:\n",
              "root:*:\n"
              "sudo:*:\n");

  if (failures)
    {
      printf ("FAIL (%d checks)\n", failures);
      return 1;
    }
  printf ("PASS (mask refusal predicate + password locking)\n");
  return 0;
}
