#ifndef SUBHURD_INIT_MASKS_H
#define SUBHURD_INIT_MASKS_H

#include <stddef.h>

/* Marker file inside the subhurd: presence (matching NAME) means
   "fully masked"; written last by apply_masks. */
#define MARKER		"/etc/subhurd-id"

/* Flavour marker inside the subhurd: one line (hkproc/stock/
   unknown), rewritten every boot by apply_masks; subhurd-top
   gates relay inspection on it. */
#define FLAVOUR_MARKER	"/etc/subhurd-proc"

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

/* Classify a proc binary image by its version token: return
   "hkproc" if BUF[0..LEN) contains the (hkproc) token, "stock"
   if it is non-empty without the token, "unknown" if empty.
   Pure helper over caller-supplied bytes (record_proc_flavour
   does the bounded file read), so host tests pin the verdict
   without a guest or a real /hurd/proc. */
const char *proc_flavour_of (const char *buf, size_t len);

#endif
