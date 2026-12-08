/* Probe: read block 0 through the device base and through a delta
   store over it; print store parameters and the first bytes.  */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/mman.h>

#include "store.h"

extern const struct store_class store_delta_class;

static const struct store_class *const classes[] =
  { &store_file_class, &store_device_class, &store_delta_class, 0 };

static void
dump (const char *what, struct store *st)
{
  void *p = 0;
  size_t len = 0;
  /* Block 2 = file bytes 1024..1535; ext2 magic sits at byte 56 of it.  */
  error_t err = store_read (st, 2, st->block_size, &p, &len);
  printf ("%s: blocks=%llu block_size=%zu size=%llu runs=%zu start=%llu err=%s len=%zu\n",
	  what, (unsigned long long) st->blocks, st->block_size,
	  (unsigned long long) st->size, (size_t) st->num_runs,
	  (unsigned long long) st->runs[0].start,
	  err ? strerror (err) : "ok", len);
  if (! err && len >= 64)
    {
      unsigned char *b = p;
      printf ("  bytes 40..63 of block 2: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
	      b[40], b[41], b[42], b[43], b[44], b[45], b[46], b[47],
	      b[48], b[49], b[50], b[51], b[52], b[53], b[54], b[55],
	      b[56], b[57], b[58], b[59], b[60], b[61], b[62], b[63]);
    }
  if (! err)
    munmap (p, len);
}

int
main (void)
{
  struct store *dev = 0, *dl = 0;
  error_t err;

  unlink ("/tmp/probe.delta");

  err = store_typed_open ("file:/dev/wd0s2", 0, classes, &dev);
  if (err)
    printf ("part open: %s\n", strerror (err));
  else
    dump ("wd0s2", dev);

  err = store_typed_open
    ("delta:base=file:/dev/wd0s2:file=/tmp/probe.delta",
     0, classes, &dl);
  if (err)
    printf ("delta open: %s\n", strerror (err));
  else
    dump ("delta(wd0s2)", dl);

  return 0;
}
