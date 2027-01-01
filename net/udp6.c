/* ============================================================================
 * Scepter Kernel - UDP over IPv6 receive path
 * ========================================================================= */

#include "net/net.h"
#include "net/socket.h"
#include "lib/string.h"

void net_udp6_rx(net_iface_t *iface, const uint8_t src[16],
                 const uint8_t dst[16], const uint8_t *data, uint32_t len)
{
    if (!data || len < 8)
        return;
    uint16_t ulen = net_rd16(data + 4);
    if (ulen < 8 || ulen > len)
        return;
    /* Unlike IPv4, the UDP checksum is mandatory in IPv6. */
    if (net_checksum_pseudo6(src, dst, IPPROTO_UDP, data, ulen) != 0)
        return;
    uint16_t sport = net_rd16(data + 0);
    uint16_t dport = net_rd16(data + 2);
    if (dport == 546) {         /* kernel DHCPv6 client */
        net_dhcp6_rx(iface, src, data + 8, ulen - 8);
        return;
    }
    sock_udp6_deliver(iface, src, sport, dst, dport, data + 8, ulen - 8);
}
