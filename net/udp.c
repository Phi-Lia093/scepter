/* ============================================================================
 * Scepter Kernel - UDP receive path
 * ========================================================================= */

#include "net/net.h"
#include "net/socket.h"
#include "lib/string.h"

#define UDP_HDR_LEN 8

void net_udp_rx(net_iface_t *iface, const uint8_t src_ip[4],
                const uint8_t dst_ip[4], const uint8_t *data, uint32_t len)
{
    if (len < UDP_HDR_LEN)
        return;
    uint16_t sport = net_rd16(data + 0);
    uint16_t dport = net_rd16(data + 2);
    uint16_t ulen = net_rd16(data + 4);
    uint16_t csum = net_rd16(data + 6);
    if (ulen < UDP_HDR_LEN || ulen > len)
        return;
    if (csum && net_checksum_pseudo(src_ip, dst_ip, IPPROTO_UDP, data, ulen) != 0)
        return;

    /* The kernel DHCP client owns port 68; there is no userspace socket for
     * it, so consume the datagram here. */
    if (dport == 68) {
        net_dhcp_rx(iface, data + UDP_HDR_LEN, ulen - UDP_HDR_LEN);
        return;
    }
    sock_udp_deliver(iface, src_ip, sport, dst_ip, dport,
                     data + UDP_HDR_LEN, ulen - UDP_HDR_LEN);
}
