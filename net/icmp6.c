/* ============================================================================
 * Scepter Kernel - ICMPv6 echo responder and raw-ICMPv6 delivery
 * ========================================================================= */

#include "net/net.h"
#include "net/socket.h"
#include "lib/string.h"
#include "lib/printk.h"

#define ICMP6_ECHO_REQUEST 128
#define ICMP6_ECHO_REPLY   129

void net_icmp6_rx(net_iface_t *iface, const uint8_t src[16],
                  const uint8_t dst[16], const uint8_t *data, uint32_t len)
{
    if (!data || len < 4)
        return;
    if (net_checksum_pseudo6(src, dst, IPPROTO_ICMPV6, data, len) != 0)
        return;
    if (data[0] >= 133 && data[0] <= 136)
        net_ndp_rx(iface, src, dst, data, len);
    if (data[0] == ICMP6_ECHO_REQUEST && len <= 2048 - 40) {
        uint8_t reply[2048];
        memcpy(reply, data, len);
        reply[0] = ICMP6_ECHO_REPLY;
        net_wr16(reply + 2, 0);
        net_wr16(reply + 2, net_checksum_pseudo6(dst, src, IPPROTO_ICMPV6,
                                                 reply, len));
        net_ipv6_send_on(iface, dst, src, IPPROTO_ICMPV6, reply, len);
    }
    /* Linux raw(7) IPv6 sockets receive the ICMPv6 message without the IPv6
     * header; raw IPv4 delivery above includes its IP header. */
    sock_raw6_deliver(iface, src, dst, data, len);
}
