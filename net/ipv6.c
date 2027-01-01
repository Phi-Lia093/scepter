/* ============================================================================
 * Scepter Kernel - IPv6 core (loopback transport, ICMPv6/UDP/TCP dispatch)
 *
 * IPv6 has a full 40-byte header, RFC 8200 pseudo-header checksums and
 * loopback delivery for ::1.  Ethernet link-local addresses are configured,
 * but NDP/SLAAC and IPv6 fragmentation are not implemented; non-loopback
 * destinations therefore return -ENETUNREACH.
 * ========================================================================= */

#include "net/net.h"
#include "lib/string.h"
#include "errno.h"

#define ETH_HDR_LEN    14
#define ETH_TYPE_IPV6  0x86DD
#define IPV6_HDR_LEN   40
#define IPV6_PROTO_ICMPV6 58
#define IPV6_PROTO_TCP    6
#define IPV6_PROTO_UDP    17

static uint32_t csum6_add(uint32_t sum, const uint8_t *p, uint32_t len)
{
    while (len > 1) {
        sum += net_rd16(p);
        p += 2;
        len -= 2;
    }
    if (len)
        sum += (uint16_t)((uint16_t)p[0] << 8);
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return sum;
}

uint16_t net_checksum_pseudo6(const uint8_t src[16], const uint8_t dst[16],
                              uint8_t proto, const void *data, uint32_t len)
{
    uint32_t sum = 0;
    sum = csum6_add(sum, src, 16);
    sum = csum6_add(sum, dst, 16);
    sum += (len >> 16) & 0xffff;
    sum += len & 0xffff;
    sum += proto;
    sum = csum6_add(sum, (const uint8_t *)data, len);
    return (uint16_t)~sum;
}

static int is_unspecified6(const uint8_t a[16])
{
    for (int i = 0; i < 16; i++)
        if (a[i])
            return 0;
    return 1;
}

int net_route6(const uint8_t dst[16], net_iface_t **out)
{
    if (!dst || !out)
        return -EINVAL;
    if (dst[0] == 0 && dst[1] == 0 && dst[2] == 0 && dst[3] == 0 &&
        dst[4] == 0 && dst[5] == 0 && dst[6] == 0 && dst[7] == 0 &&
        dst[8] == 0 && dst[9] == 0 && dst[10] == 0 && dst[11] == 0 &&
        dst[12] == 0 && dst[13] == 0 && dst[14] == 0 && dst[15] == 1) {
        net_iface_t *lo = net_find_iface("lo");
        if (!lo || !(lo->flags & NET_IF_UP))
            return -ENETUNREACH;
        *out = lo;
        return 0;
    }
    return -ENETUNREACH;
}

int net_ipv6_send_on(net_iface_t *iface, const uint8_t src[16],
                     const uint8_t dst[16], uint8_t nexthdr,
                     const void *payload, uint32_t len)
{
    if (!iface || !dst || (!payload && len))
        return -EINVAL;
    if (!(iface->flags & NET_IF_UP))
        return -ENETDOWN;
    if (iface->type != NET_IFACE_LOOPBACK)
        return -ENETUNREACH;
    if (len > 0xffffu || IPV6_HDR_LEN + len > iface->mtu ||
        IPV6_HDR_LEN + len > NET_MAX_FRAME)
        return -EMSGSIZE;
    uint8_t frame[NET_MAX_FRAME];
    uint8_t *ip = frame;
    uint32_t total = IPV6_HDR_LEN + len;
    memset(ip, 0, total);
    ip[0] = 0x60;
    net_wr16(ip + 4, (uint16_t)len);
    ip[6] = nexthdr;
    ip[7] = 64;
    if (src && !is_unspecified6(src))
        memcpy(ip + 8, src, 16);
    else
        memcpy(ip + 8, iface->ip6, 16);
    memcpy(ip + 24, dst, 16);
    if (len)
        memcpy(ip + 40, payload, len);
    return net_transmit(iface, frame, total);
}

void net_ipv6_rx(net_iface_t *iface, const uint8_t *ip, uint32_t len)
{
    if (!iface || !ip || len < IPV6_HDR_LEN)
        return;
    if ((ip[0] >> 4) != 6)
        return;
    uint32_t plen = net_rd16(ip + 4);
    if (IPV6_HDR_LEN + plen > len)
        return;
    uint32_t total = IPV6_HDR_LEN + plen;
    const uint8_t *src = ip + 8;
    const uint8_t *dst = ip + 24;
    uint8_t nh = ip[6];
    uint32_t off = IPV6_HDR_LEN;

    /* Minimal extension-header walk.  A fragment header is dropped because
     * IPv6 reassembly is not implemented. */
    for (int depth = 0; depth < 4; depth++) {
        if (nh == 0 || nh == 43 || nh == 60) {
            if (off + 8 > total)
                return;
            uint32_t elen = ((uint32_t)ip[off + 1] + 1u) * 8u;
            if (off + elen > total)
                return;
            nh = ip[off];
            off += elen;
        } else if (nh == 44) {
            return;              /* IPv6 fragment header: unsupported */
        } else {
            break;
        }
    }

    int for_us = (memcmp(dst, iface->ip6, 16) == 0);
    if (iface->type == NET_IFACE_LOOPBACK && dst[15] == 1 &&
        is_unspecified6(dst + 1) && dst[0] == 0)
        for_us = 1;
    if (!for_us)
        return;
    const uint8_t *payload = ip + off;
    uint32_t plen2 = total - off;
    switch (nh) {
    case IPV6_PROTO_ICMPV6:
        net_icmp6_rx(iface, src, dst, payload, plen2);
        break;
    case IPV6_PROTO_UDP:
        net_udp6_rx(iface, src, dst, payload, plen2);
        break;
    case IPV6_PROTO_TCP:
        net_tcp6_rx(iface, src, dst, payload, plen2);
        break;
    default:
        break;
    }
}
