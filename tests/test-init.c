/* Host test for subhurd-init's md5_hex plumbing (the mask list itself
   writes /etc, so it is exercised in the VM, not here).  Including the
   source with main renamed gives the test the production static
   function; the reference is md5sum itself, so the in-process RFC 1321
   implementation is pinned to coreutils on identical bytes.  */

#include <stdio.h>
#include <string.h>

#define main subhurd_init_main
#include "../src/subhurd-init.c"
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

  /* Gateway derivation: .2 of the IP's /24, fallback for malformed. */
  {
    char gw[64];
    struct { const char *ip, *want; } cases[] = {
      { "10.0.2.11", "10.0.2.2" },
      { "10.0.3.19", "10.0.3.2" },
      { "192.168.1.50", "192.168.1.2" },
      { "hostname", "10.0.2.2" },
      { "10.0.2", "10.0.2.2" },
      { "10.0.2.x", "10.0.2.2" },
      { ".weird", "10.0.2.2" },
      { "10.0.2.", "10.0.2.2" },
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++)
      {
	default_gateway (cases[i].ip, gw, sizeof gw);
	if (strcmp (gw, cases[i].want) != 0)
	  {
	    printf ("FAIL: default_gateway(%s)=%s want %s\n",
		    cases[i].ip, gw, cases[i].want);
	    return 1;
	  }
      }
    printf ("PASS (default_gateway derivation + fallbacks)\n");
  }
  return 0;
}
