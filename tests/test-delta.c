/* Unit test for the delta store (stuff/design/03-delta-store.md, Tests).

   1. A delta store over a file base reproduces base semantics for a
      random read/write sequence; untouched blocks always read back the
      base contents.
   2. The base file itself is never written (checksum before/after).
   3. The bitmap persists across close/reopen: dirty blocks still serve
      delta content, clean ones base content.
   4. store_copy over the base and over the delta store agree with the
      stores they were made from.

   Builds and runs on the Hurd (it needs libstore); running it is a
   Phase 1 gate and happens inside the VM, not on this host.  */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#include <sys/mman.h>

#include "store.h"

extern const struct store_class store_delta_class;

#define NBLOCKS		64
#define NOPS		200

static const struct store_class *const classes[] =
  { &store_file_class, &store_delta_class, 0 };

static unsigned int seed = 1;

static unsigned int
xrand (void)
{
  seed = seed * 1103515245 + 12345;
  return (seed >> 16) & 0x7fff;
}

static void
fill_block (char *buf, size_t len, unsigned int tag)
{
  size_t i;
  for (i = 0; i < len; i++)
    buf[i] = (tag >> ((i % 4) * 8)) ^ (i * 7 + tag);
}

static int
read_block (struct store *st, store_offset_t block, void *buf, size_t bsize)
{
  void *p = 0;
  size_t len = 0;
  /* store_read's AMOUNT is in bytes and must be a block multiple.  */
  error_t err = store_read (st, block, bsize, &p, &len);
  if (err)
    {
      fprintf (stderr, "read block %lld: %s\n", (long long) block,
	       strerror (err));
      return -1;
    }
  memcpy (buf, p, bsize);
  munmap (p, len);
  return 0;
}

static int
write_block (struct store *st, store_offset_t block, const void *buf,
	     size_t bsize)
{
  size_t amount;
  error_t err = store_write (st, block, buf, bsize, &amount);
  if (err || amount != bsize)
    {
      fprintf (stderr, "write block %lld: %s\n", (long long) block,
	       strerror (err));
      return -1;
    }
  return 0;
}

static unsigned long
checksum_store (struct store *st, size_t bsize)
{
  unsigned long sum = 0;
  store_offset_t i;
  char *buf = malloc (bsize);
  for (i = 0; i < st->blocks; i++)
    {
      if (read_block (st, i, buf, bsize) != 0)
	exit (1);
      sum += buf[0] + buf[bsize / 2] + buf[bsize - 1];
    }
  free (buf);
  return sum;
}

int
main (void)
{
  const char *base_path = "/tmp/delta-test-base";
  const char *delta_path = "/tmp/delta-test.delta";
  char *spec;
  struct store *base = 0, *ds = 0, *base_copy = 0, *delta_copy = 0;
  char *expected;			/* per-block expected delta content */
  char *orig;				/* pristine base content */
  char buf[4096], check[4096];
  int fd, i, failed = 0;
  unsigned long base_sum;
  size_t bsize;

  if (asprintf (&spec, "delta:base=file:%s:file=%s", base_path, delta_path) < 0)
    return 1;

  /* Build a deterministic base file.  */
  unlink (base_path);
  unlink (delta_path);
  fd = open (base_path, O_RDWR | O_CREAT, 0600);
  if (fd < 0)
    {
      perror ("open base");
      return 1;
    }
  for (i = 0; i < NBLOCKS; i++)
    {
      fill_block (buf, sizeof buf, i + 1);
      if (write (fd, buf, sizeof buf) != (ssize_t) sizeof buf)
	{
	  perror ("write base");
	  return 1;
	}
    }
  close (fd);

  if (store_typed_open ("file:/tmp/delta-test-base", 0, classes, &base) != 0)
    {
      fprintf (stderr, "cannot open base\n");
      return 1;
    }
  bsize = base->block_size;
  if (bsize > sizeof buf)
    {
      fprintf (stderr, "block size %zu too large for test buffer\n", bsize);
      return 1;
    }

  if (store_typed_open (spec, 0, classes, &ds) != 0)
    {
      fprintf (stderr, "cannot open %s\n", spec);
      return 1;
    }

  if (ds->size != base->size || ds->blocks != base->blocks
      || ds->block_size != base->block_size)
    {
      fprintf (stderr, "delta size %lld blocks %lld, base size %lld blocks %lld\n",
	       (long long) ds->size, (long long) ds->blocks,
	       (long long) base->size, (long long) base->blocks);
      failed = 1;
    }

  expected = malloc (bsize * NBLOCKS);
  orig = malloc (bsize * NBLOCKS);
  if (! expected || ! orig)
    return 1;
  for (i = 0; i < NBLOCKS; i++)
    if (read_block (base, i, expected + i * bsize, bsize) != 0)
      return 1;
  memcpy (orig, expected, bsize * NBLOCKS);

  base_sum = checksum_store (base, bsize);

  /* Random read/write sequence against the delta store.  */
  for (i = 0; i < NOPS; i++)
    {
      store_offset_t block = xrand () % NBLOCKS;
      if (xrand () & 1)
	{
	  /* Read: dirty blocks return what was written, clean ones the
	     base contents.  */
	  if (read_block (ds, block, buf, bsize) != 0)
	    {
	      failed = 1;
	      continue;
	    }
	  if (memcmp (buf, expected + block * bsize, bsize) != 0)
	    {
	      fprintf (stderr, "read mismatch at block %lld\n",
		       (long long) block);
	      failed = 1;
	    }
	}
      else
	{
	  fill_block (buf, bsize, 0x1000 + i);
	  if (write_block (ds, block, buf, bsize) != 0)
	    {
	      failed = 1;
	      continue;
	    }
	  memcpy (expected + block * bsize, buf, bsize);
	  if (read_block (ds, block, check, bsize) != 0
	      || memcmp (buf, check, bsize) != 0)
	    {
	      fprintf (stderr, "write/readback mismatch at block %lld\n",
		       (long long) block);
	      failed = 1;
	    }
	}
/* The base block must never have changed.  */
if (read_block (base, block, check, bsize) != 0
	|| memcmp (check, orig + block * bsize, bsize) != 0)
	{
	fprintf (stderr, "base block %lld was modified!\n",
			(long long) block);
	failed = 1;
	}
}

  /* store_copy over base and delta must match their sources.  */
  if (store_copy_create (base, 0, &base_copy) != 0
      || store_copy_create (ds, 0, &delta_copy) != 0)
    {
      fprintf (stderr, "store_copy_create failed\n");
      return 1;
    }
  for (i = 0; i < NBLOCKS; i++)
    {
      if (read_block (base_copy, i, buf, bsize) != 0
	  || read_block (base, i, check, bsize) != 0
	  || memcmp (buf, check, bsize) != 0)
	{
	  fprintf (stderr, "base copy mismatch at block %d\n", i);
	  failed = 1;
	}
      if (read_block (delta_copy, i, buf, bsize) != 0
	  || read_block (ds, i, check, bsize) != 0
	  || memcmp (buf, check, bsize) != 0)
	{
	  fprintf (stderr, "delta copy mismatch at block %d\n", i);
	  failed = 1;
	}
    }

  /* Close and reopen: the bitmap must persist.  */
  store_free (ds);
  store_free (base_copy);
  store_free (delta_copy);
  if (store_typed_open (spec, 0, classes, &ds) != 0)
    {
      fprintf (stderr, "cannot reopen delta store\n");
      return 1;
    }
  for (i = 0; i < NBLOCKS; i++)
    {
      if (read_block (ds, i, buf, bsize) != 0
	  || memcmp (buf, expected + i * bsize, bsize) != 0)
	{
	  fprintf (stderr, "bitmap did not persist at block %d\n", i);
	  failed = 1;
	  break;
	}
    }

  if (checksum_store (base, bsize) != base_sum)
    {
      fprintf (stderr, "base file changed!\n");
      failed = 1;
    }

  store_free (ds);
  store_free (base);
  free (expected);
  free (orig);
  unlink (base_path);
  unlink (delta_path);

  if (failed)
    {
      printf ("FAIL\n");
      return 1;
    }
  printf ("PASS\n");
  return 0;
}
