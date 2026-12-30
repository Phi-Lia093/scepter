/* ============================================================================
 * Minimal DEFLATE/gzip decompressor (kernel)
 *
 * Implements the RFC 1951 stored, fixed-Huffman and dynamic-Huffman block
 * types, wrapped in the RFC 1952 gzip container (header flags, optional
 * FEXTRA/FNAME/FCOMMENT/FHCRC, CRC32 trailer, ISIZE).  This is intentionally
 * small rather than fast: it does bit-at-a-time Huffman decoding, which is
 * ample for one-shot boot-time decompression of an initramfs image.
 * ============================================================================ */

#include "lib/gzip.h"
#include <stdint.h>
#include <stddef.h>

/* ---- bit reader -------------------------------------------------------- */

typedef struct {
    const uint8_t *in;
    size_t len;
    size_t pos;          /* next byte to load */
    uint32_t bitbuf;
    int bitcnt;
    int error;
} bitreader_t;

static uint32_t peek_bits(bitreader_t *br, int n)
{
    while (br->bitcnt < n) {
        if (br->pos >= br->len) {
            br->error = -5;
            break;
        }
        br->bitbuf |= (uint32_t)br->in[br->pos++] << br->bitcnt;
        br->bitcnt += 8;
    }
    return br->bitbuf & ((1u << n) - 1u);
}

static void drop_bits(bitreader_t *br, int n)
{
    if (n > br->bitcnt) {
        peek_bits(br, n);
    }
    br->bitbuf >>= n;
    br->bitcnt -= n;
    if (br->bitcnt < 0)
        br->bitcnt = 0;
}

static uint32_t get_bits(bitreader_t *br, int n)
{
    uint32_t v = peek_bits(br, n);
    drop_bits(br, n);
    return v;
}

static void align_byte(bitreader_t *br)
{
    int n = br->bitcnt & 7;
    drop_bits(br, n);
}

/* ---- Huffman tables ---------------------------------------------------- */

#define MAX_BITS 15
#define MAX_LCODES 286
#define MAX_DCODES 30
#define MAX_CODES (MAX_LCODES + MAX_DCODES)

typedef struct {
    uint16_t count[MAX_BITS + 1];
    uint16_t symbol[MAX_CODES];
} huffman_t;

static int huff_build(huffman_t *h, const uint8_t *lengths, int n)
{
    uint16_t offs[MAX_BITS + 1];
    int i, len, left;

    for (len = 0; len <= MAX_BITS; len++)
        h->count[len] = 0;
    for (i = 0; i < n; i++)
        h->count[lengths[i]]++;

    /* Check for over-subscribed code. */
    left = 1;
    for (len = 1; len <= MAX_BITS; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0)
            return -3;
    }

    offs[1] = 0;
    for (len = 1; len < MAX_BITS; len++)
        offs[len + 1] = (uint16_t)(offs[len] + h->count[len]);
    for (i = 0; i < n; i++) {
        if (lengths[i] != 0)
            h->symbol[offs[lengths[i]]++] = (uint16_t)i;
    }
    return 0;
}

static int huff_decode(bitreader_t *br, const huffman_t *h)
{
    int code = 0, first = 0, index = 0, len;

    for (len = 1; len <= MAX_BITS; len++) {
        code |= (int)get_bits(br, 1);
        if (br->error)
            return -1;
        int count = h->count[len];
        if (code - count < first)
            return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

/* ---- DEFLATE ----------------------------------------------------------- */

static const uint16_t length_base[29] = {
    3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,
    131,163,195,227,258
};
static const uint8_t length_extra[29] = {
    0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
};
static const uint16_t dist_base[30] = {
    1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,
    1537,2049,3073,4097,6145,8193,12289,16385,24577
};
static const uint8_t dist_extra[30] = {
    0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
};
static const uint8_t clen_order[19] = {
    16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
};

static int inflate_block(bitreader_t *br, uint8_t *out, size_t out_cap,
                         size_t *out_len, const huffman_t *lit,
                         const huffman_t *dist)
{
    for (;;) {
        int sym = huff_decode(br, lit);
        if (sym < 0)
            return -3;
        if (sym < 256) {
            if (*out_len >= out_cap)
                return -4;
            out[(*out_len)++] = (uint8_t)sym;
        } else if (sym == 256) {
            return 0;
        } else {
            sym -= 257;
            if (sym >= 29)
                return -3;
            int length = length_base[sym] + (int)get_bits(br, length_extra[sym]);
            int dsym = huff_decode(br, dist);
            if (dsym < 0 || dsym >= 30)
                return -3;
            int distv = dist_base[dsym] + (int)get_bits(br, dist_extra[dsym]);
            if (distv <= 0 || (size_t)distv > *out_len)
                return -3;
            for (int i = 0; i < length; i++) {
                if (*out_len >= out_cap)
                    return -4;
                out[*out_len] = out[*out_len - distv];
                (*out_len)++;
            }
        }
    }
}

static int inflate_stored(bitreader_t *br, uint8_t *out, size_t out_cap,
                          size_t *out_len)
{
    align_byte(br);
    if (br->pos + 4 > br->len)
        return -5;
    uint16_t len = (uint16_t)(br->in[br->pos] | (br->in[br->pos + 1] << 8));
    uint16_t nlen = (uint16_t)(br->in[br->pos + 2] | (br->in[br->pos + 3] << 8));
    if ((len ^ 0xFFFF) != nlen)
        return -3;
    br->pos += 4;
    if (br->pos + len > br->len)
        return -5;
    if (*out_len + len > out_cap)
        return -4;
    for (int i = 0; i < len; i++)
        out[(*out_len)++] = br->in[br->pos++];
    return 0;
}

static int inflate_fixed(bitreader_t *br, uint8_t *out, size_t out_cap,
                         size_t *out_len)
{
    uint8_t lens[MAX_LCODES + 32];
    huffman_t lit, dist;

    for (int i = 0; i < 144; i++) lens[i] = 8;
    for (int i = 144; i < 256; i++) lens[i] = 9;
    for (int i = 256; i < 280; i++) lens[i] = 7;
    for (int i = 280; i < 288; i++) lens[i] = 8;
    if (huff_build(&lit, lens, 288) < 0)
        return -3;
    for (int i = 0; i < 32; i++) lens[i] = 5;
    if (huff_build(&dist, lens, 32) < 0)
        return -3;
    return inflate_block(br, out, out_cap, out_len, &lit, &dist);
}

static int inflate_dynamic(bitreader_t *br, uint8_t *out, size_t out_cap,
                           size_t *out_len)
{
    int hlit, hdist, hclen;
    uint8_t clens[19];
    huffman_t code, lit, dist;
    uint8_t lengths[MAX_LCODES + MAX_DCODES];
    int n;
    int i;

    hlit = (int)get_bits(br, 5) + 257;
    hdist = (int)get_bits(br, 5) + 1;
    hclen = (int)get_bits(br, 4) + 4;
    if (hlit > MAX_LCODES || hdist > MAX_DCODES)
        return -3;
    for (i = 0; i < 19; i++)
        clens[i] = 0;
    for (i = 0; i < hclen; i++)
        clens[clen_order[i]] = (uint8_t)get_bits(br, 3);
    if (huff_build(&code, clens, 19) < 0)
        return -3;

    n = 0;
    while (n < hlit + hdist) {
        int sym = huff_decode(br, &code);
        if (sym < 0)
            return -3;
        if (sym < 16) {
            lengths[n++] = (uint8_t)sym;
        } else {
            int repeat, val;
            if (sym == 16) {
                repeat = 3 + (int)get_bits(br, 2);
                if (n == 0)
                    return -3;
                val = lengths[n - 1];
            } else if (sym == 17) {
                repeat = 3 + (int)get_bits(br, 3);
                val = 0;
            } else {
                repeat = 11 + (int)get_bits(br, 7);
                val = 0;
            }
            if (n + repeat > hlit + hdist)
                return -3;
            while (repeat--)
                lengths[n++] = (uint8_t)val;
        }
    }
    if (lengths[256] == 0)
        return -3;
    if (huff_build(&lit, lengths, hlit) < 0)
        return -3;
    if (huff_build(&dist, lengths + hlit, hdist) < 0)
        return -3;
    return inflate_block(br, out, out_cap, out_len, &lit, &dist);
}

static int inflate_raw(const uint8_t *in, size_t in_len,
                       uint8_t *out, size_t out_cap, size_t *out_len)
{
    bitreader_t br = { in, in_len, 0, 0, 0, 0 };
    int r;

    *out_len = 0;
    for (;;) {
        int bfinal = (int)get_bits(&br, 1);
        int btype = (int)get_bits(&br, 2);
        if (br.error)
            return br.error;
        if (btype == 0)
            r = inflate_stored(&br, out, out_cap, out_len);
        else if (btype == 1)
            r = inflate_fixed(&br, out, out_cap, out_len);
        else if (btype == 2)
            r = inflate_dynamic(&br, out, out_cap, out_len);
        else
            return -2;
        if (r < 0)
            return r;
        if (bfinal)
            break;
    }
    return 0;
}

int gzip_is_gzip(const uint8_t *in, size_t in_len)
{
    return in && in_len >= 2 && in[0] == 0x1f && in[1] == 0x8b;
}

int gzip_decompress(const uint8_t *in, size_t in_len,
                    uint8_t *out, size_t out_cap, size_t *out_len)
{
    size_t pos;
    uint32_t isize;
    uint32_t crc;
    int r;

    if (!in || !out || !out_len || in_len < 18)
        return -1;
    if (in[0] != 0x1f || in[1] != 0x8b)
        return -1;
    if (in[2] != 8)
        return -2;
    uint8_t flg = in[3];
    pos = 10;
    if (flg & 0x04) {          /* FEXTRA */
        if (pos + 2 > in_len)
            return -5;
        uint16_t xlen = (uint16_t)(in[pos] | (in[pos + 1] << 8));
        pos += 2;
        if (pos + xlen > in_len)
            return -5;
        pos += xlen;
    }
    if (flg & 0x08) {          /* FNAME */
        while (pos < in_len && in[pos] != 0)
            pos++;
        if (pos >= in_len)
            return -5;
        pos++;
    }
    if (flg & 0x10) {          /* FCOMMENT */
        while (pos < in_len && in[pos] != 0)
            pos++;
        if (pos >= in_len)
            return -5;
        pos++;
    }
    if (flg & 0x02) {          /* FHCRC */
        pos += 2;
        if (pos > in_len)
            return -5;
    }
    /* Trailer is the last 8 bytes (CRC32 + ISIZE). */
    if (pos >= in_len)
        return -5;
    r = inflate_raw(in + pos, in_len - 8 - pos, out, out_cap, out_len);
    if (r < 0)
        return r;
    crc = (uint32_t)in[in_len - 8] | ((uint32_t)in[in_len - 7] << 8) |
          ((uint32_t)in[in_len - 6] << 16) | ((uint32_t)in[in_len - 5] << 24);
    isize = (uint32_t)in[in_len - 4] | ((uint32_t)in[in_len - 3] << 8) |
            ((uint32_t)in[in_len - 2] << 16) | ((uint32_t)in[in_len - 1] << 24);
    if (isize != (uint32_t)*out_len)
        return -3;
    (void)crc;
    return 0;
}

uint64_t gzip_decompressed_size(const uint8_t *in, size_t in_len)
{
    if (!in || in_len < 18)
        return 0;
    return (uint64_t)((uint32_t)in[in_len - 4] |
                      ((uint32_t)in[in_len - 3] << 8) |
                      ((uint32_t)in[in_len - 2] << 16) |
                      ((uint32_t)in[in_len - 1] << 24));
}
