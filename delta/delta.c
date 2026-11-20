/* Delta store: a read-only base store with a private, file-backed
   copy-on-write delta on top (stuff/design/03-delta-store.md).

   Store spec:  delta:base=<store-spec>:file=<path>[:ro]

   The base is any store spec libstore already understands; it is opened
   read-only by policy, so any number of subhurds can share one live base
   device without ever writing it.  The file is the per-subhurd delta:
   created and initialized at first open, reused afterwards.  Reads serve
   the delta block when its dirty bit is set, else the base block; writes
   land whole blocks in the delta file, block first then bitmap bit, so a
   crash between the two loses the write but never corrupts.  Size is
   fixed, equal to the base.

   Drop-in for libstore: this file is added to libstore's SRCS and the
   class registered in std.c (patches/0001-libstore-delta-store.patch)
   once upstreaming starts; until then it builds out of tree against the
   local 3p/hurd sources.  */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include "store.h"

extern const struct store_class store_delta_class;

/* On-disk format:

   offset 0:   magic "DELT", version u32, block_size u32,
               base_blocks u64, reserved u32   (24 bytes total)
   offset 24:  bitmap, ceil(base_blocks / 8) bytes; bit i set = dirty
   offset B:   block area; dirty block i at B + i * block_size (sparse)

   B is 24 + bitmap length; no alignment padding, the file is sparse and
   every offset is computed explicitly.  */

#define DELTA_MAGIC	"DELT"
#define DELTA_VERSION	1
#define DELTA_HDR_SIZE	24

#ifndef STORAGE_DELTA
/* patches/0001 adds STORAGE_DELTA to the enum in hurd/hurd_types.h; until
   it lands the id only appears in encodings, which the root-store use
   case never produces, so borrowing STORAGE_OTHER is harmless.  */
#define STORAGE_DELTA	STORAGE_OTHER
#endif

struct delta_store
{
  int fd;			/* the delta file */
  unsigned char *bitmap;	/* dirty bits, in-memory copy */
  size_t bitmap_len;
  store_offset_t base_blocks;
  store_offset_t base_start;	/* first base block (offset into base store) */
  size_t block_size;
  store_offset_t data_start;	/* file offset of the block area */
};

/* Defined below; delta_decode needs it.  */
static error_t delta_create (struct store *base, const char *path,
			     int flags, int ro, struct store **store);

static int
delta_test_dirty (const struct delta_store *d, store_offset_t block)
{
  return (d->bitmap[block >> 3] >> (block & 7)) & 1;
}

static error_t
delta_set_dirty (struct delta_store *d, store_offset_t block)
{
  size_t byte = block >> 3;
  unsigned char mask = 1u << (block & 7);

  if (d->bitmap[byte] & mask)
    return 0;
  d->bitmap[byte] |= mask;
  /* The block itself is already on disk (delta_write writes it before
     setting the bit); a crash between the two loses the write, never
     corrupts.  */
  if (pwrite (d->fd, &d->bitmap[byte], 1, DELTA_HDR_SIZE + byte) != 1)
    return errno ? errno : EIO;
  return 0;
}

static error_t
delta_read (struct store *store, store_offset_t addr, size_t index,
	    size_t amount, void **buf, size_t *len)
{
  struct delta_store *d = store->hook;
  size_t block_size = store->block_size;
  size_t nblocks, i;
  error_t err;

  (void) index;

  if (amount == 0)
    {
      *len = 0;
      return 0;
    }

  /* Clean blocks are served by the base; dirty ones are overlaid from
     the delta file afterwards.  Translate delta block addr to base
     block addr + base_start so remap stores (and other non-zero-start
     bases) work correctly.  */
  err = store_read (store->children[0], addr + d->base_start, amount, buf, len);
  if (err)
    return err;

  nblocks = *len / block_size;
  for (i = 0; i < nblocks; i++)
    if (delta_test_dirty (d, addr + i))
      {
	ssize_t r = pread (d->fd, (char *) *buf + i * block_size, block_size,
			   d->data_start + (addr + i) * block_size);
	if (r != (ssize_t) block_size)
	  return r < 0 ? errno : EIO;
      }

  return 0;
}

static error_t
delta_write (struct store *store, store_offset_t addr, size_t index,
	     const void *buf, size_t len, size_t *amount)
{
  struct delta_store *d = store->hook;
  size_t block_size = store->block_size;
  store_offset_t block;

  (void) index;

  for (block = addr; block < addr + (store_offset_t) (len / block_size);
       block++)
    {
      size_t off = (block - addr) * block_size;
      if (pwrite (d->fd, (const char *) buf + off, block_size,
		  d->data_start + block * block_size) != (ssize_t) block_size)
	return errno ? errno : EIO;
      /* No partial blocks and no in-place base writes: the whole block
	 is in the delta file before its bitmap bit follows.  */
      error_t err = delta_set_dirty (d, block);
      if (err)
	return err;
    }

  *amount = len;
  return 0;
}

static error_t
delta_set_size (struct store *store, size_t newsize)
{
  (void) store;
  (void) newsize;
  /* The overlay is fixed-size, equal to the base.  */
  return EOPNOTSUPP;
}

static error_t
delta_allocate_encoding (const struct store *store, struct store_enc *enc)
{
  enc->num_ints += 3;
  enc->num_offsets += store->num_runs * 2;
  if (store->name)
    enc->data_len += strlen (store->name) + 1;
  return store_allocate_child_encodings (store, enc);
}

static error_t
delta_encode (const struct store *store, struct store_enc *enc)
{
  size_t i;
  size_t name_len = store->name ? strlen (store->name) + 1 : 0;

  enc->ints[enc->cur_int++] = store->class->id;
  enc->ints[enc->cur_int++] = store->flags;
  enc->ints[enc->cur_int++] = store->num_runs;
  for (i = 0; i < store->num_runs; i++)
    {
      enc->offsets[enc->cur_offset++] = store->runs[i].start;
      enc->offsets[enc->cur_offset++] = store->runs[i].length;
    }
  if (name_len)
    {
      /* The delta path, so a decode can reopen the same delta; the
         bitmap itself is not encoded because it is in the file.  */
      memcpy (enc->data + enc->cur_data, store->name, name_len);
      enc->cur_data += name_len;
    }

  return store_encode_children (store, enc);
}

static error_t
delta_decode (struct store_enc *enc,
	      const struct store_class *const *classes,
	      struct store **store)
{
  int type __attribute__((unused)), flags, num_runs;
  struct store *base;
  char *path;
  size_t path_len;
  error_t err;

  if (enc->cur_int + 3 > enc->num_ints
      || enc->cur_offset + 2 > enc->num_offsets)
    return EINVAL;

  type = enc->ints[enc->cur_int++];
  flags = enc->ints[enc->cur_int++];
  num_runs = enc->ints[enc->cur_int++];
  if (num_runs != 1)
    return EINVAL;

  /* The run is always the whole base; skip start and length.  */
  enc->cur_offset += 2;

  if (enc->cur_data >= enc->data_len)
    return EINVAL;
  path_len = strlen (enc->data + enc->cur_data) + 1;
  if (enc->cur_data + path_len > enc->data_len)
    return EINVAL;
  path = strdup (enc->data + enc->cur_data);
  if (! path)
    return ENOMEM;
  enc->cur_data += path_len;

  err = store_decode_children (enc, 1, classes, &base);
  if (! err)
    {
      err = delta_create (base, path, flags,
			  (flags & STORE_READONLY) != 0, store);
      if (err)
	store_free (base);
    }

  free (path);
  return err;
}

/* NAME is `base=<store-spec>:file=<path>[:ro]'.  The base spec itself
   may contain `:file:' (e.g. `typed part:1:file:NAME'), so split on the
   LAST `:file=' key; the delta path must not itself contain `:file='.  */
static error_t
delta_parse_name (const char *name, char **base_spec, char **path, int *ro)
{
  const char *p, *file_key = 0, *q;
  size_t base_len, path_len;

  if (! name || strncmp (name, "base=", 5) != 0)
    return EINVAL;
  p = name + 5;

  for (q = p; (q = strstr (q, ":file=")); q++)
    file_key = q;
  if (! file_key)
    return EINVAL;

  base_len = file_key - p;
  path_len = strlen (file_key + 6);
  if (ro)
    *ro = 0;
  if (path_len >= 3 && strcmp (file_key + 6 + path_len - 3, ":ro") == 0)
    {
      if (ro)
	*ro = 1;
      path_len -= 3;
    }
  if (base_len == 0 || path_len == 0)
    return EINVAL;

  if (base_spec)
    {
      *base_spec = malloc (base_len + 1);
      *path = malloc (path_len + 1);
      if (! *base_spec || ! *path)
	{
	  free (*base_spec);
	  free (*path);
	  return ENOMEM;
	}
      memcpy (*base_spec, p, base_len);
      (*base_spec)[base_len] = '\0';
      memcpy (*path, file_key + 6, path_len);
      (*path)[path_len] = '\0';
    }

  return 0;
}

/* Open the base spec and the delta file, and return the delta store in
   STORE.  BASE is consumed.  */
static error_t
delta_create (struct store *base, const char *path, int flags, int ro,
	      struct store **store)
{
  struct delta_store *d;
  struct delta_hdr
  {
    char magic[4];
    uint32_t version, block_size;
    uint64_t base_blocks;
    uint32_t reserved;
  } __attribute__ ((packed)) hdr;
  struct stat st;
  struct store_run run;
  error_t err;
  int fd;

  if (base->num_runs != 1)
    /* The delta maps block i to base block i + base_start, which only
       holds for a single run.  Every realistic base (device, file,
       partition) is one.  */
    return EINVAL;
  if (base->block_size == 0)
    return EINVAL;

  fd = open (path, ro ? O_RDONLY : O_RDWR | O_CREAT, 0600);
  if (fd < 0)
    return errno;

  d = calloc (1, sizeof *d);
  if (! d)
    {
      close (fd);
      return ENOMEM;
    }
  d->fd = fd;

  if (fstat (fd, &st) != 0)
    {
      err = errno;
      goto fail;
    }

  d->block_size = base->block_size;
  d->base_blocks = base->blocks;
  d->base_start = base->runs[0].start;
  d->bitmap_len = (base->blocks + 7) / 8;

  if (st.st_size == 0)
    {
      /* First open: create and initialize the sparse delta file.  */
      if (ro)
	{
	  err = EROFS;
	  goto fail;
	}
      memset (&hdr, 0, sizeof hdr);
      memcpy (hdr.magic, DELTA_MAGIC, 4);
      hdr.version = DELTA_VERSION;
      hdr.block_size = base->block_size;
      hdr.base_blocks = base->blocks;
      if (pwrite (fd, &hdr, sizeof hdr, 0) != (ssize_t) sizeof hdr)
	{
	  err = errno;
	  goto fail;
	}
      if (ftruncate (fd, DELTA_HDR_SIZE + d->bitmap_len) != 0)
	{
	  err = errno;
	  goto fail;
	}
      d->bitmap = calloc (1, d->bitmap_len ? d->bitmap_len : 1);
      if (! d->bitmap)
	{
	  err = ENOMEM;
	  goto fail;
	}
    }
  else
    {
      if (pread (fd, &hdr, sizeof hdr, 0) != (ssize_t) sizeof hdr)
	{
	  err = errno;
	  goto fail;
	}
      if (memcmp (hdr.magic, DELTA_MAGIC, 4) != 0
	  || hdr.version != DELTA_VERSION
	  || hdr.block_size != base->block_size
	  || (store_offset_t) hdr.base_blocks != base->blocks)
	{
	  err = EINVAL;
	  goto fail;
	}
      d->bitmap = malloc (d->bitmap_len);
      if (! d->bitmap)
	{
	  err = ENOMEM;
	  goto fail;
	}
      if (pread (fd, d->bitmap, d->bitmap_len, DELTA_HDR_SIZE)
	  != (ssize_t) d->bitmap_len)
	{
	  err = errno;
	  goto fail;
	}
    }
  d->data_start = DELTA_HDR_SIZE + d->bitmap_len;

  run.start = 0;
  run.length = base->blocks;
  err = _store_create (&store_delta_class, MACH_PORT_NULL,
		       flags | (ro ? STORE_READONLY | STORE_HARD_READONLY : 0),
		       d->block_size, &run, 1, 0, store);
  if (err)
    goto fail;

  err = store_set_children (*store, &base, 1);
  if (err)
    {
      store_free (*store);
      goto fail;
    }

  (*store)->hook = d;
  store_set_name (*store, path);
  return 0;

 fail:
  free (d->bitmap);
  free (d);
  close (fd);
  return err;
}

static error_t
delta_open (const char *name, int flags,
	    const struct store_class *const *classes,
	    struct store **store)
{
  char *base_spec, *path;
  int ro;
  struct store *base;
  error_t err;

  err = delta_parse_name (name, &base_spec, &path, &ro);
  if (err)
    return err;

  /* Open the base without STORE_HARD_READONLY: some device stores
     (e.g. rumpdisk via device:@/dev/disk:wd0) fail when looked up
     with O_READ alone but succeed with O_READ|O_WRITE.  The delta
     store enforces read-only access to the base at its own level --
     all writes go to the delta file, never to the base -- so opening
     the base read-write is safe.  */
  err = store_typed_open (base_spec, flags, classes, &base);
  if (! err)
    {
      err = delta_create (base, path, flags, ro, store);
      if (err)
	store_free (base);
    }

  free (base_spec);
  free (path);
  return err;
}

static error_t
delta_validate_name (const char *name,
		     const struct store_class *const *classes)
{
  (void) classes;
  return delta_parse_name (name, 0, 0, 0);
}

static error_t
delta_set_flags (struct store *store, int flags)
{
  if ((flags & ~(STORE_INACTIVE | STORE_ENFORCED)) != 0)
    return EINVAL;
  store->flags |= flags;
  return 0;
}

static error_t
delta_clear_flags (struct store *store, int flags)
{
  error_t err = 0;
  if ((flags & ~(STORE_INACTIVE | STORE_ENFORCED)) != 0)
    err = EINVAL;
  if (! err)
    store->flags &= ~flags;
  return err;
}

static void
delta_cleanup (struct store *store)
{
  struct delta_store *d = store->hook;
  if (d)
    {
      /* fsync on close: a hard crash can still lose the tail of recent
	 writes, which is acceptable for test subhurds (03-delta-store).  */
      (void) fsync (d->fd);
      close (d->fd);
      free (d->bitmap);
      free (d);
    }
}

static error_t
delta_clone (const struct store *from, struct store *to)
{
  (void) from;
  (void) to;
  /* Cloning would need a second delta file; not used by boot.  */
  return EOPNOTSUPP;
}

static error_t
delta_map (const struct store *store, vm_prot_t prot, mach_port_t *memobj)
{
  (void) store;
  (void) prot;
  /* Mapping the overlay is not supported; readers use read/write.  */
  *memobj = MACH_PORT_NULL;
  return EOPNOTSUPP;
}

static error_t
delta_sync (struct store *store)
{
  struct delta_store *d = store->hook;
  return fsync (d->fd) ? errno : 0;
}

const struct store_class
store_delta_class =
{
  .id = STORAGE_DELTA,
  .name = "delta",
  .read = delta_read,
  .write = delta_write,
  .set_size = delta_set_size,
  .allocate_encoding = delta_allocate_encoding,
  .encode = delta_encode,
  .decode = delta_decode,
  .set_flags = delta_set_flags,
  .clear_flags = delta_clear_flags,
  .cleanup = delta_cleanup,
  .clone = delta_clone,
  .remap = 0,
  .open = delta_open,
  .validate_name = delta_validate_name,
  .map = delta_map,
  .sync = delta_sync,
};
STORE_STD_CLASS (delta);
