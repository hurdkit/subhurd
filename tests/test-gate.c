/* Host tests for subhurd-gate's pure helpers: slot addressing,
   slot claiming (reserved-slot skip), and the live-boot counting
   behind cap enforcement.  A slip here mis-addresses a subhurd,
   hands out the top level's own slot, or miscounts cap and
   refuses/over-admits clients; pinning them on the host catches
   that without a VM run.  Including the source with main renamed
   gives the test the production statics (same trick as
   test-init.c); filesystem state lives in a temp base dir. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define main subhurd_gate_main
#include "../subhurd-gate.c"
#undef main

static int failures;

static void
check (int cond, const char *what)
{
  if (! cond)
    {
      printf ("FAIL: %s\n", what);
      failures++;
    }
}

static void
make_file (const char *path, const char *text)
{
  FILE *f = fopen (path, "w");
  if (! f)
    {
      printf ("FAIL: cannot create %s\n", path);
      failures++;
      return;
    }
  fputs (text, f);
  fclose (f);
}

static void
mkdirs (const char *path)
{
  char tmp[512];
  snprintf (tmp, sizeof tmp, "%s", path);
  for (char *p = tmp + 1; *p; p++)
    if (*p == '/')
      {
        *p = '\0';
        mkdir (tmp, 0755);
        *p = '/';
      }
  mkdir (tmp, 0755);
}

int
main (void)
{
  char ipbuf[32];

  /* Slot addressing: slot N -> 10.0.2.(N+10), ceiling stays valid. */
  slot_ip (1, ipbuf, sizeof ipbuf);
  check (! strcmp (ipbuf, "10.0.2.11"), "slot_ip(1) == 10.0.2.11");
  slot_ip (245, ipbuf, sizeof ipbuf);
  check (! strcmp (ipbuf, "10.0.2.255"), "slot_ip(245) == 10.0.2.255 (ceiling)");
  slot_ip (RESERVED_SLOT, ipbuf, sizeof ipbuf);
  check (! strcmp (ipbuf, "10.0.2.15"), "slot_ip(5) == 10.0.2.15 (top-level slot)");

  /* Temp base with a slots dir; claim must skip the reserved slot
     and hand out sequential distinct slots. */
  char base[] = "/tmp/test-gateXXXXXX";
  if (! mkdtemp (base))
    {
      printf ("FAIL: mkdtemp unavailable\n");
      return 1;
    }
  base_dir = base;
  max_slots = 8;
  char slotsdir[512];
  snprintf (slotsdir, sizeof slotsdir, "%s/.slots", base);
  mkdirs (slotsdir);

  int claimed[16];
  int n = 0;
  for (int i = 0; i < 16; i++)
    {
      int s = claim_slot ();
      if (s < 0)
        break;
      claimed[n++] = s;
    }
  /* Slots 1..8 minus reserved 5 => 7 claims, none equal to 5. */
  check (n == 7, "claim_slot yields 7 slots in 1..8 minus reserved");
  for (int i = 0; i < n; i++)
    {
      check (claimed[i] != RESERVED_SLOT, "claim_slot never returns reserved slot");
      check (claimed[i] >= FIRST_SLOT && claimed[i] <= 8, "claim_slot in range");
      for (int j = i + 1; j < n; j++)
        check (claimed[i] != claimed[j], "claim_slot distinct");
    }
  check (claim_slot () < 0, "claim_slot -1 when exhausted");

  /* count_running: only live boot pids count (leftover dirs with
     dead/missing/garbage pidfiles must not consume cap). */
  char ephdir[512], pidsdir[512], bootpath[600], parkedpath[600];
  char pidstr[32];
  snprintf (pidstr, sizeof pidstr, "%d\n", (int) getpid ());

  snprintf (ephdir, sizeof ephdir, "%s/eph-live", base);
  snprintf (pidsdir, sizeof pidsdir, "%s/pids", ephdir);
  mkdirs (pidsdir);
  snprintf (bootpath, sizeof bootpath, "%s/boot", pidsdir);
  make_file (bootpath, pidstr);
  snprintf (parkedpath, sizeof parkedpath, "%s/parked", pidsdir);
  make_file (parkedpath, "");

  snprintf (ephdir, sizeof ephdir, "%s/eph-dead", base);
  snprintf (pidsdir, sizeof pidsdir, "%s/pids", ephdir);
  mkdirs (pidsdir);
  snprintf (bootpath, sizeof bootpath, "%s/boot", pidsdir);
  make_file (bootpath, "999999\n");

  snprintf (ephdir, sizeof ephdir, "%s/eph-stale", base);
  snprintf (pidsdir, sizeof pidsdir, "%s/pids", ephdir);
  mkdirs (pidsdir);

  snprintf (ephdir, sizeof ephdir, "%s/eph-garbage", base);
  snprintf (pidsdir, sizeof pidsdir, "%s/pids", ephdir);
  mkdirs (pidsdir);
  snprintf (bootpath, sizeof bootpath, "%s/boot", pidsdir);
  make_file (bootpath, "notapid\n");

  snprintf (ephdir, sizeof ephdir, "%s/demo", base);
  mkdirs (ephdir);

  check (count_running () == 1, "count_running counts only live boot pids");
  check (count_parked () == 1, "count_parked counts parked markers");

  if (failures)
    {
      printf ("FAIL (%d checks)\n", failures);
      return 1;
    }
  printf ("PASS (gate slot addressing, claims, live counts)\n");
  return 0;
}
