#ifndef SUBHURD_MD5_H
#define SUBHURD_MD5_H

/* md5 of S as 32 lowercase hex digits, byte-identical to what
   `md5sum` prints for the same bytes.  OUT must hold 33 bytes.
   Returns 0 (kept from the inlined original, which never fails). */
int md5_hex (const char *s, char out[33]);

#endif
