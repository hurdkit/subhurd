/* delta-seed: prepare a subhurd delta so its ext2fs.static mounts
   writable (05-scripts.md).

   The delta base is the top level's LIVE root filesystem, whose
   superblock carries no EXT2_VALID_FS bit while it is mounted.  A
   subhurd's ext2fs.static sees that dirty superblock, forces itself
   read-only (ext2fs/hyper.c) and ignores --writable, so the first-boot
   mask cannot be written.  The fix is data-side: before boot runs, open
   the delta store (creating the file exactly as boot would) and write
   block 2 -- the one holding the superblock at byte offset 1024 -- back
   into the delta with EXT2_VALID_FS set.  The subhurd then reads a
   clean superblock from the delta and mounts writable; the top level's
   base superblock is never touched.  */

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

/* ext2 superblock: first 1024 bytes of the fs.  With 512-byte store
   blocks the superblock starts at block 2, offset 0.  s_state (le16,
   offset 58) must claim EXT2_VALID_FS or ext2fs forces a read-only
   mount; the HAS_JOURNAL compat bit (le32, offset 92) must be clear or
   the subhurd replays the top level's live journal into the delta and
   stalls on the ever-inflight transactions of the running host.  */
#define SB_BLOCK	2
#define SB_STATE_OFF	58
#define SB_FEAT_COMPAT_OFF	92
#define EXT2_VALID_FS	0x0001
#define EXT3_HAS_JOURNAL	0x00000004

int
main (int argc, char **argv)
{
  struct store *st;
  void *buf = 0;
  size_t len = 0;
  error_t err;
  char *spec;

  if (argc != 2)
    {
      fprintf (stderr, "usage: delta-seed DELTA-STORE-NAME\n"
	       "  NAME is the full delta spec: base=<store>:file=<path>\n");
      return 2;
    }

  /* store_typed_open takes the class from the text before the first
     colon; subhurd-boot passes the -T-style name without the `delta:'
     prefix, so add it here.  */
  if (strncmp (argv[1], "delta:", 6) == 0)
    spec = argv[1];
  else if (asprintf (&spec, "delta:%s", argv[1]) < 0)
    {
      perror ("delta-seed: asprintf");
      return 1;
    }

  err = store_typed_open (spec, 0, classes, &st);
  if (err)
    {
      fprintf (stderr, "delta-seed: %s: %s\n", spec, strerror (err));
      return 1;
    }

  if (st->block_size < SB_STATE_OFF + 2 || SB_BLOCK >= st->blocks)
    {
      fprintf (stderr, "delta-seed: block size %zu too small for an ext2"
	       " superblock\n", st->block_size);
      store_free (st);
      return 1;
    }

  err = store_read (st, SB_BLOCK, st->block_size, &buf, &len);
  if (err)
    {
      fprintf (stderr, "delta-seed: read block %d: %s\n", SB_BLOCK,
	       strerror (err));
      store_free (st);
      return 1;
    }

  {
    unsigned char *b = buf;
    unsigned state = b[SB_STATE_OFF] | (b[SB_STATE_OFF + 1] << 8);
    unsigned compat = b[SB_FEAT_COMPAT_OFF]
      | (b[SB_FEAT_COMPAT_OFF + 1] << 8)
      | (b[SB_FEAT_COMPAT_OFF + 2] << 16)
      | (b[SB_FEAT_COMPAT_OFF + 3] << 24);
    if ((state & EXT2_VALID_FS) && !(compat & EXT3_HAS_JOURNAL))
      {
	/* Already seeded (clean, journalless view); nothing to do.  */
	munmap (buf, len);
	store_free (st);
	return 0;
      }
    b[SB_STATE_OFF] = (unsigned char) (state | EXT2_VALID_FS);
    b[SB_STATE_OFF + 1] = (unsigned char) ((state | EXT2_VALID_FS) >> 8);
    compat &= ~EXT3_HAS_JOURNAL;
    b[SB_FEAT_COMPAT_OFF] = (unsigned char) compat;
    b[SB_FEAT_COMPAT_OFF + 1] = (unsigned char) (compat >> 8);
    b[SB_FEAT_COMPAT_OFF + 2] = (unsigned char) (compat >> 16);
    b[SB_FEAT_COMPAT_OFF + 3] = (unsigned char) (compat >> 24);
  }

  err = store_write (st, SB_BLOCK, buf, st->block_size, &len);
  munmap (buf, len);
  if (err || len != st->block_size)
    {
      fprintf (stderr, "delta-seed: write block %d: %s\n", SB_BLOCK,
	       err ? strerror (err) : "short write");
      store_free (st);
      return 1;
    }

  store_free (st);
  return 0;
}
