#ifndef LIB_GZIP_H
#define LIB_GZIP_H

#include <stdint.h>
#include <stddef.h>

/* Minimal gzip (RFC 1952) + DEFLATE (RFC 1951) decompressor for kernel use.
 * Supports stored, fixed-Huffman and dynamic-Huffman blocks.  Callers must
 * provide an output buffer large enough for the decompressed image. */

/* Decompress a gzip stream into out[0..out_cap).  Returns 0 on success and
 * sets *out_len to the number of bytes produced, or a negative error:
 *   -1 bad header/magic, -2 unsupported method/format, -3 corrupt stream,
 *   -4 output buffer too small, -5 truncated input. */
int gzip_decompress(const uint8_t *in, size_t in_len,
                    uint8_t *out, size_t out_cap, size_t *out_len);

/* Return 1 if the buffer starts with the gzip magic 1f 8b. */
int gzip_is_gzip(const uint8_t *in, size_t in_len);

/* Upper bound on the decompressed size derived from the gzip trailer (ISIZE
 * plus allowance for stored/dynamic frames).  Returns 0 if unknown. */
uint64_t gzip_decompressed_size(const uint8_t *in, size_t in_len);

#endif /* LIB_GZIP_H */
