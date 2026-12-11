#ifndef SUBHURD_INIT_MASKS_H
#define SUBHURD_INIT_MASKS_H

#include <stddef.h>

/* Marker file inside the subhurd: presence (matching NAME) means
   "fully masked"; written last by apply_masks. */
#define MARKER		"/etc/subhurd-id"

/* Apply the first-boot mask list, or confirm the subhurd was masked
   before and only top up idempotent hooks.  Returns 1 when the
   subhurd was already masked, 0 after a fresh mask. */
int apply_masks (const char *name, const char *ip, const char *gateway,
		 const char *mask_file);

/* Default gateway for IP: the .2 host of its /24, with the
   top-level gateway as fallback for malformed input. */
void default_gateway (const char *ip, char *buf, size_t len);

/* True if CANON (a realpath() result) exactly names a refused file
   or lives under a refused prefix for operator extra masks. */
int extra_mask_refused_name (const char *canon);

/* Rewrite DST from the passwd-style SRC locking every password
   field (`*'); GROUP selects the shadow vs group suffix. */
int lock_passwords (const char *src, const char *dst, int group);

#endif
