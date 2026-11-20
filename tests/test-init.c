/* Host test for subhurd-init's md5_hex plumbing (the mask list itself
   writes /etc, so it is exercised in the VM, not here).  Including the
   source with main renamed gives the test the production static
   function; the reference is md5sum itself, so the in-process RFC 1321
   implementation is pinned to coreutils on identical bytes.  */

#include <stdio.h>
#include <string.h>

#define main subhurd_init_main
#include "../subhurd-init.c"
#undef main

int
main (void)
{
  char out[33], want[64];
  FILE *f;

  if (md5_hex ("build1", out) != 0)
    {
      printf ("FAIL: md5_hex failed\n");
      return 1;
    }
  f = popen ("printf build1 | md5sum", "r");
  if (! f || fscanf (f, "%63s", want) != 1)
    {
      printf ("FAIL: md5sum reference unavailable\n");
      return 1;
    }
  pclose (f);
  if (strncmp (out, want, 32) != 0)
    {
      printf ("FAIL: %s != %s\n", out, want);
      return 1;
    }
  printf ("PASS (md5_hex matches md5sum: %s)\n", out);
  return 0;
}
