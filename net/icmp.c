/* ============================================================================
 * Scepter Kernel - ICMP echo responder and raw ICMP delivery
 * ========================================================================= */

#include "net/net.h"
#include "net/socket.h"
#include "lib/string.h"

#define ICMP_ECHO_REPLY   0
#define ICMP_ECHO_REQUEST 8

void net_icmp_rx(net_iface_t *iface, const uint8_t src_ip[4],
                 const uint8_t dst_ip[4], const uint8_t *ip_packet,
                 uint32_t ip_len, uint32_t ihl)
{
    (void)dst_ip;
    if (ip_len < ihl + 8)
        return;
    const uint8_t *icmp = ip_packet + ihl;
    uint32_t icmp_len = ip_len - ihl;
    if (net_checksum(icmp, icmp_len) != 0)
        return;

    if (icmp[0] == ICMP_ECHO_REQUEST) {
        uint8_t reply[1500];
        if (icmp_len > sizeof(reply))
            return;
        memcpy(reply, icmp, icmp_len);
        reply[0] = ICMP_ECHO_REPLY;
        reply[2] = reply[3] = 0;
        net_wr16(reply + 2, net_checksum(reply, icmp_len));
        /* Reply from the address that received the request. */
        net_ipv4_send_on(iface, dst_ip, src_ip, IPPROTO_ICMP,
                         reply, icmp_len);
    }
    /* Echo replies and errors are delivered to AF_INET/SOCK_RAW/ICMP sockets
     * with the IPv4 header included, matching Linux raw(7). */
    sock_raw_deliver(iface, src_ip, dst_ip, ip_packet, ip_len, IPPROTO_ICMP);
}
