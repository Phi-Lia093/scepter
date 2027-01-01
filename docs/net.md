# Networking

This chapter is the networking reference for Scepter.  It was split out of
[drivers.md](drivers.md).  The implementation is a single-CPU IPv4/IPv6
stack with a Linux i386 socket ABI, Ethernet/loopback interfaces, ARP, ICMP,
UDP, TCP, a kernel DHCPv4 client, userland DNS and BusyBox HTTPS.

## 1. Overview

```text
userspace:  ping, ping6, nslookup, wget (HTTP/HTTPS), ip, ifconfig, udhcpc
              | Linux i386 socket syscalls / socketcall / VFS read-write-poll
net/socket.c  AF_INET/AF_INET6 TCP, UDP, raw ICMP/ICMPv6/raw IPv4
              AF_PACKET (DGRAM/RAW), AF_NETLINK (NETLINK_ROUTE), AF_UNIX socketpair
net/tcp.c     TCP: handshake, data, FIN/RST, OOO reassembly, SACK/WS/MSS,
              NewReno-style congestion window, retransmission timers
net/udp.c     IPv4 UDP + DHCP port demux          net/udp6.c  IPv6 UDP
net/dhcp.c    DHCPv4 DISCOVER/OFFER/REQUEST/ACK + timer retry
net/icmp.c    IPv4 echo/raw ICMP                   net/icmp6.c ICMPv6 echo/raw ICMPv6
net/ipv4.c    IPv4 checksum, routing, fragmentation/reassembly, forwarding
net/ipv6.c    IPv6 header, checksum, routing and loopback transport
net/netlink.c rtnetlink link/address/route dumps
net/arp.c     ARP cache, request/reply, pending-frame queue
net/net.c     interface registry, checksums, timer dispatch
net/loopback.c  lo (127.0.0.1/8, ::1/128)
driver/net/rtl8139.c  RTL8139 PCI Ethernet, RX/TX DMA rings, IRQ
```

The old custom `SYS_NET_*` calls are not part of the ABI.  Linux i386 sockets
are the only userspace networking interface.

## 2. Interfaces and packet path

`net/net.c` keeps a static registry of up to eight `net_iface_t` records.  Each
record has a name, MAC, IPv4 address/netmask/gateway, DNS server learned from
DHCP, IPv6 address, MTU, flags, statistics, a driver transmit callback and a
raw-frame RX queue.  `lo` is registered first and is always up.  `rtl8139_init()`
registers `eth0` for a PCI 10EC:8139 device, enables I/O and bus mastering,
allocates the 8 KiB RX ring and four TX buffers, registers the PCI IRQ handler,
and starts the kernel DHCP client.  The driver skips devices with an invalid
I/O BAR or all-zero MAC instead of registering a phantom interface.

RX path:

1. The RTL8139 IRQ handler drains the DMA ring and calls `net_rx(iface, ...)`.
2. `net_rx()` updates statistics, taps every Ethernet frame into the
   `AF_PACKET` receive path, and passes the frame to protocol demux.
3. Ethernet frames addressed to this MAC, broadcast or multicast are
   dispatched: `0x0806` to ARP, `0x0800` to IPv4, `0x86DD` to IPv6.
4. IPv4 validates the header checksum and destination, handles fragments,
   then dispatches ICMP, UDP, TCP or raw IPv4 sockets.  Loopback transmits a
   raw IPv4 packet straight back into `net_rx()`.
5. IPv6 validates the 40-byte header, walks hop-by-hop/routing/destination
   extension headers and dispatches ICMPv6, UDP or TCP.  `::1` is delivered
   through loopback.

TX path: protocol code calls `net_ipv4_send_on()`/`net_ipv6_send_on()`.
IPv4 adds its 20-byte header and checksum.  Loopback transmits the IP packet
directly.  Ethernet resolves the next hop through ARP, or uses broadcast for
`255.255.255.255`, the subnet broadcast address and multicast.  The RTL8139
callback copies the frame into a TX descriptor and starts DMA.

The RTL8139 driver supports only the 10EC:8139/8139-compatible PCI function.
There are no NE2000, 3c90x or e1000 drivers.  There is no VLAN, bridge,
multicast-subscription or offload support.

## 3. ARP and IPv4 routing

`net/arp.c` has a 16-entry ARP cache with a 120-second TTL and a 16-entry
pending-frame queue.  It learns sender mappings from ARP requests and replies.
A request for the interface's IPv4 address receives an ARP reply.  When IPv4
needs a MAC not in the cache, the complete Ethernet frame is queued and an
ARP request is broadcast; the queue is flushed when the reply arrives.  Pending
frames expire after three seconds.  Broadcast frames bypass ARP.

`net_route()` selects a connected subnet first and then the gateway of the
first configured interface.  There is no policy routing, source routing or
multiple routing tables.

## 4. IPv4 fragmentation, reassembly and forwarding

`net/ipv4.c` supports IPv4 fragmentation and reassembly:

- non-fragmented packets go directly to protocol delivery;
- up to four fragmented datagrams can be in flight at once; entries are keyed
  by source, destination, ID and protocol, and expire after 30 seconds;
- a byte-validity bitmap accepts fragments in any order and overlapping
  fragments;
- IPv4 options in non-first fragments are ignored; reassembled packets use a
  standard 20-byte header with the first fragment's source, destination,
  protocol, ID and TTL;
- IPv4 options processing, multicast routing and ICMP redirect handling are
  not implemented.

Transmit-side fragmentation is not exposed to applications: TCP/UDP calls
that exceed the interface MTU receive `-EMSGSIZE`.

IPv4 forwarding is enabled by adding `ip_forward=1` to the kernel command
line (`g_boot_info->cmdline`).  It is off by default.  A packet whose
destination is not local is routed to the outbound interface, its TTL is
decremented, and it is re-transmitted with a new IPv4 header.  Packets with
TTL 0 are dropped (no ICMP Time Exceeded is generated).  Forwarded packets
larger than the outbound MTU are dropped rather than refragmented.  Actual
transit testing needs at least two interfaces or a second network peer; the
single-NIC QEMU user-net validation image exercises the compile/link path and
normal local delivery, not two-network forwarding.

## 5. IPv6

`net/ipv6.c` implements the 40-byte IPv6 header, the RFC 8200 pseudo-header
checksum (32-bit length, next-header and 16-byte addresses), source/destination
validation and loopback delivery for `::1`.  `lo` is configured with
`::1/128`; `eth0` receives an RFC 4291 modified-EUI-64 link-local address
`fe80::...` derived from its MAC address, and `ip addr`/rtnetlink reports it.

Implemented IPv6 transports:

- ICMPv6 echo request/reply (type 128/129) and raw ICMPv6 delivery for `ping6`;
  like Linux, raw ICMPv6 hardware receives the ICMPv6 message without the IPv6
  header, whereas raw IPv4 receives the IPv4 header;
- UDPv6 with mandatory checksums (port 546 DHCPv6 is not implemented);
- TCPv6 through the same state machine as IPv4, with pseudo-header checksums.

Current IPv6 limitations are important:

- transport is loopback-only (`::1`).  `net_route6()` has no Ethernet route
  and `net_ipv6_send_on()` returns `-ENETUNREACH` on Ethernet interfaces;
- NDP (Neighbor Discovery), SLAAC, router advertisements, DHCPv6, IPv6
  forwarding, IPv6 multicast membership and IPv6 fragmentation/reassembly are
  not implemented;
- extension headers for hop-by-hop, routing and destination options are
  skipped; a Fragment header causes the packet to be dropped;
- `ip -6 route`/`ip -6 addr add` configuration writes are not implemented.

The link-local address is visible for diagnostics, but ping6/wget do not use
it to reach external hosts; external DNS resolution prefers IPv4 because
BusyBox is built with `CONFIG_FEATURE_PREFER_IPV4_ADDRESS=y`.

## 6. ICMPv6, UDP and IPv4 raw sockets

`net/icmp6.c` answers ICMPv6 echo requests for local addresses and delivers
raw ICMPv6 messages.  ICMPv6 checksums are verified; a raw ICMPv6 send with a
zeroed checksum has it filled in by the kernel, which is what BusyBox `ping6`
expects.

`net/udp.c` validates IPv4 UDP length and optional checksum.  Destination port
68 is kept by the kernel DHCP client; all other datagrams are queued for a
matching UDP socket.  UDP sockets support `bind`, `connect`, `sendto`/`send`,
`recvfrom`/`recv`, a per-socket queue of eight datagrams (up to 1600 bytes
each), source address reporting and automatic ephemeral ports starting above
32768.  Binding port 0 gives an allocated ephemeral port immediately, as Linux
does.  `net/udp6.c` provides the equivalent IPv6 path with checksums required
by RFC 8200.

`SOCK_RAW` for IPv4 accepts generic protocol numbers in addition to ICMP.  Raw
IPv4 receive delivers the IPv4 header followed by the payload to sockets whose
protocol matches.  Raw IPv4 send prepends a kernel IPv4 header with the
socket's protocol; `IP_HDRINCL` is accepted as an option but does not turn on
Linux's caller-supplied-header mode.  This is sufficient for tools that use
raw sockets as a root capability and for ICMP/TCP/UDP observability; it is not
a complete Linux raw-packet API.

## 7. TCP and advanced TCP features

`net/tcp.c` implements the CLOSED, LISTEN, SYN_SENT, SYN_RCVD, ESTABLISHED,
FIN_WAIT_1/2, CLOSE_WAIT, CLOSING, LAST_ACK and TIME_WAIT states.  It supports
active and passive open, the three-way handshake, in-order and out-of-order
receive, retransmission, RST and FIN in both directions, and TIME_WAIT cleanup.

Advanced behavior added on top of the original subset:

- **Out-of-order reassembly:** each TCP socket has a 32 KiB OOO buffer with a
  byte-validity bitmap.  Duplicate bytes are trimmed, overlapping fragments are
  merged, and contiguous data is moved into the receive ring as gaps close.
- **SACK:** SYN/SYN-ACK advertises SACK-permitted.  Incoming SACK-permitted is
  parsed.  Pure ACKs from the receiver carry one SACK block describing the
  first contiguous out-of-order range when one exists.  Incoming SACK blocks
  are not yet used to drive selective retransmission; sender recovery uses
  cumulative ACKs and fast retransmit from duplicate ACKs.
- **Window scaling:** SYN/SYN-ACK advertises receive window scale 3; the
  peer's scale option is parsed and applied to the peer window.
- **MSS negotiation:** the peer MSS option is parsed and clamped to
  536..1460; SYN advertises 1460.
- **Congestion control:** a NewReno-style `snd_cwnd`/`snd_ssthresh` pair
  implements slow start and congestion avoidance, three-duplicate-ACK fast
  retransmit and timeout backoff reset.  It is deliberately simple: there is
  no SACK-based recovery, no CUBIC/BIC, no pacing, no ECN, no ABC, no RACK
  or TLP.
- **Window updates:** reading data frees receive space and sends an ACK with
  the updated window, so a peer that filled the 32 KiB window can resume.
- **Zero-window probing:** a blocked sender retries a one-byte probe from the
  retransmission timer when the peer window is zero.

TCP still has no timestamps/PAWS, keepalive probes, delayed-ACK policy beyond
one ACK per data segment, urgent data, receive SACK selective retransmit,
window coalescing, TOE/offload, or full Linux congestion-control selection.
The MSS is capped at 1460 and there is no path-MTU discovery.

## 8. Linux socket ABI

The i386 syscall surface is implemented in `net/socket.c` and dispatched from
`kernel/syscall.c`:

| Number(s) | Calls |
| --- | --- |
| 102 | legacy `socketcall` with the six-word argument vector |
| 337 | `recvmmsg` |
| 345 | `sendmmsg` |
| 359 | `socket` |
| 360 | `socketpair` (AF_UNIX SOCK_STREAM) |
| 361–364 | `bind`, `connect`, `listen`, `accept4` |
| 365–368 | `getsockopt`, `setsockopt`, `getsockname`, `getpeername` |
| 369–373 | `sendto`, `sendmsg`, `recvfrom`, `recvmsg`, `shutdown` |

`socketcall` numbers 1–20 map to the same handlers.  `sendmmsg` and
`recvmmsg` take Linux `mmsghdr` arrays (up to 1024 entries), return the number
of completed messages and write `msg_len`.  `recvmmsg` accepts a timeout
pointer for ABI compatibility but ignores the timeout; the first receive can
block and subsequent entries use nonblocking probing.  `recvmmsg_time64` is
not a separate handler.

Supported address families and types:

- `AF_INET`: `SOCK_STREAM` TCP, `SOCK_DGRAM` UDP, `SOCK_RAW` ICMP or generic
  IPv4 protocol (root required for raw).
- `AF_INET6`: `SOCK_STREAM` TCP, `SOCK_DGRAM` UDP, `SOCK_RAW` ICMPv6 (root
  required).  IPv6 transport is loopback-only as described above.
- `AF_PACKET`: `SOCK_DGRAM`/`SOCK_RAW`, root required; see section 9.
- `AF_NETLINK`: `SOCK_DGRAM`/`SOCK_RAW` with `NETLINK_ROUTE`; see section 10.
- `AF_UNIX`: only `socketpair(AF_UNIX, SOCK_STREAM, 0, sv)`; named filesystem
  bind/connect and SOCK_DGRAM socketpairs are not implemented.
- Other families return `-EAFNOSUPPORT`; unsupported type/protocol pairs
  return `-EPROTONOSUPPORT`.

The Linux i386 structures are 32-bit layouts: `sockaddr_in` is 16 bytes,
`sockaddr_in6` is 28 bytes, `ifreq` is 32 bytes, the `ifconf` pair is 8 bytes,
the `msghdr` has six fields ending in `msg_flags`, and `iovec` entries are
pointer/length pairs.  `socket()` honors `SOCK_CLOEXEC` and `SOCK_NONBLOCK`;
`accept4()` honors the same flags.  `fcntl(F_SETFL, O_NONBLOCK)` changes
blocking behavior.  `dup*` and fork share the socket object.

`socketpair` creates two connected AF_UNIX stream endpoints with 32 KiB
bidirectional rings.  Closing the last reference to one endpoint sets EOF on
the peer and wakes poll waiters.  It is the mechanism used by BusyBox internal
TLS to communicate between `wget` and its TLS child process.

Supported socket options include the `SOL_SOCKET` reuse/buffer/broadcast/no-op
flags, `IPPROTO_IP` TOS/TTL/multicast no-ops, `IPPROTO_TCP` `TCP_NODELAY` and
keepalive/MSS no-ops, `IPPROTO_IPV6`/`IPPROTO_ICMPV6` no-ops, and `SOL_PACKET`
no-ops.  Socket timeouts are accepted but not enforced in wait loops.

Network ioctls include `SIOCGIFCONF`, `SIOCGIFINDEX`, `SIOCGIFHWADDR`,
`SIOCGIFADDR`, `SIOCGIFNETMASK`, `SIOCGIFBRDADDR`, `SIOCGIFDSTADDR`,
`SIOCGIFFLAGS`, `SIOCGIFMTU`, `SIOCGIFTXQLEN`, the root-only setters
`SIOCSIFADDR`, `SIOCSIFNETMASK`, `SIOCSIFFLAGS`, `SIOCSIFMTU`,
`SIOCSIFTXQLEN`, and `SIOCGIFCONF`.  `ifconfig` and BusyBox `ip` use these.
Route/neighbor ioctls (`SIOCADDRT`/`SIOCDELRT`), ethtool and packet mmap
ioctls are not implemented.

## 9. AF_PACKET

`net/socket.c` and the `net_rx()` tap implement `AF_PACKET` with
`SOCK_DGRAM` and `SOCK_RAW`, root-only as on Linux:

- `socket(AF_PACKET, SOCK_DGRAM, htons(proto))` queues the payload after the
  14-byte Ethernet header; `SOCK_RAW` queues the complete Ethernet frame;
- a socket can bind a `sockaddr_ll` with `sll_ifindex` and `sll_protocol`;
  protocol 0 receives all EtherTypes, `ETH_P_ALL`/`htons(ETH_P_ALL)` matches
  all, and an Ethernet protocol filters the tap;
- received datagrams carry `sockaddr_ll` metadata: family, protocol, ifindex,
  hardware type, packet type, address length and source MAC; the receive queue
  has eight entries of up to 1600 bytes;
- `sendto` accepts `sockaddr_ll`; `SOCK_DGRAM` prepends the Ethernet header
  using the sender interface MAC and `sll_addr` (broadcast when no address),
  `SOCK_RAW` transmits the supplied frame unchanged;
- `SO_BROADCAST` and common `SOL_PACKET` option settings are accepted.

This is enough for BusyBox `udhcpc`: the validation boot ran
`udhcpc -i eth0 -q -n -t 3 -T 2 -s /bin/true` and obtained a lease from the
QEMU DHCP server through AF_PACKET.  The kernel DHCP client remains the
automatic boot-time configurator.

Not implemented: `PACKET_MMAP`/TPACKET rings, `PACKET_FANOUT`, `PACKET_RX_RING`,
packet TX vnet headers, BPF filters and Ethernet bonding.  Packet sockets see
incoming frames only; they do not tap outgoing frames.

## 10. AF_NETLINK / rtnetlink

`net/netlink.c` implements `AF_NETLINK` `SOCK_RAW`/`SOCK_DGRAM` for
`NETLINK_ROUTE`.  A process binds a `sockaddr_nl` (an explicit `nl_pid` or an
auto-assigned unique port ID), then sends `nlmsghdr` requests:

- `RTM_GETLINK` dumps `RTM_NEWLINK` messages with IFLA_IFNAME, IFLA_MTU,
  IFLA_ADDRESS, IFLA_BROADCAST, IFLA_TXQLEN, IFLA_OPERSTATE, IFLA_LINKMODE
  and IFLA_QDISC, followed by `NLMSG_DONE`;
- `RTM_GETADDR` dumps IPv4 addresses plus the configured IPv6 `::1` and
  link-local addresses, with IFA_ADDRESS/IFA_LOCAL/IFA_LABEL/IFA_BROADCAST;
- `RTM_GETROUTE` dumps connected routes and the default gateway route;
- `RTM_GETNEIGH` returns an empty dump (the ARP cache is not exported yet);
- unknown or write request types return `NLMSG_ERROR` with `-EOPNOTSUPP`.

The BusyBox `ip` applet validated this: `ip link`, `ip addr` and `ip route`
print the loopback and eth0 configuration, IPv4 addresses, IPv6 loopback and
link-local addresses and the connected/default IPv4 routes.  Netlink write
operations (`RTM_NEWADDR`, `RTM_NEWROUTE`, `RTM_SETLINK`, etc.), neighbor
dumps and non-route netlink families are not implemented.

## 11. DHCP and DNS

DHCPv4 is a kernel client for the first Ethernet interface.  `rtl8139_init()`
starts it immediately after registering the IRQ.  The client broadcasts a
BOOTREQUEST DHCPDISCOVER with a broadcast reply flag, records the offered
address, server ID, subnet mask, router and DNS server, then sends DHCPREQUEST
and applies the ACK.  Options 1 (netmask), 3 (router), 6 (DNS), 51 (lease) and
54 (server ID) are parsed.  NAK restarts discovery.  DISCOVER/REQUEST are
retried from the 100 Hz timer tick.  If no server answers after eight one-second
attempts, the client applies the deterministic QEMU SLIRP fallback
`10.0.2.15/24`, gateway `10.0.2.2`, DNS `10.0.2.3`.  Lease renewal/T1/T2 and
unicast server-ID routing are not implemented; a lease is used until the
interface is reset.

Because AF_PACKET and the raw IPv4 ioctl socket now exist, BusyBox `udhcpc`
can also operate; the validation boot used `udhcpc -q -n -s /bin/true` and it
obtained `10.0.2.15` from `10.0.2.2`.  The kernel client continues to own UDP
port 68 at boot.  There is no installed `/usr/share/udhcpc/default.script`,
so udhcpc is useful as a client test rather than a replacement for the seeded
configuration.

DNS itself is the normal Linux model: userspace uses libc's resolver over UDP
sockets.  The image seeds `/etc/resolv.conf` with `nameserver 10.0.2.3` (QEMU
SLIRP DNS) and `/etc/hosts` with localhost/Scepter entries, so BusyBox
`nslookup`, `wget` and `ping6` resolve names through the stack.  The address
learned from DHCP option 6 is stored on `net_iface_t.dns` for kernel
diagnostics; a generic userland DHCP client that rewrites `/etc/resolv.conf` is
not present.

## 12. BusyBox TLS / HTTPS

BusyBox is built with its built-in TLS implementation
(`CONFIG_TLS=y`, `CONFIG_FEATURE_WGET_HTTPS=y`).  The external `openssl`
command helper is deliberately disabled
(`# CONFIG_FEATURE_WGET_OPENSSL is not set`) so `wget https://...` uses the
internal TLS engine and the AF_UNIX socketpair transport, rather than requiring
an OpenSSL binary in the guest image.  No OpenSSL executable or CA bundle is
installed in the Scepter image.

Validation used a live external fetch:

```text
wget -T 15 -O- https://example.com
```

which connected to port 443, printed BusyBox's note

```text
wget: note: TLS certificate validation not implemented
```

and returned the complete example.com HTML body.  This is encryption without
certificate-chain or hostname verification: BusyBox's internal TLS implements
the TLS handshake and record layer, not certificate validation.  Users must
not treat HTTPS from this image as authenticated against a CA.  A local
self-signed HTTPS server can also be used for transport testing.  BusyBox's
`--no-check-certificate` option is accepted; internal TLS sets the same
non-validating behavior in `spawn_ssl_client()`.

## 13. Initialization and timer integration

`kernel_main()` calls `net_init()` before `rtl8139_init()`.  `net_init()`
initializes the packet pool, socket table and loopback interface.  The NIC
driver then registers `eth0` with its IPv4/IPv6 link-local state and calls
`net_dhcp_start()`.  CPU interrupts are still disabled at this point, so the
offered DHCP reply is processed after interrupts are enabled.

`kernel/timer.c` calls `net_timer_tick()` from every scheduler tick.  That
function drives DHCP retry, TCP retransmission/congestion/state timeouts,
TIME_WAIT expiry and orphaned socket cleanup.  Socket waiters are woken through
the existing VFS select/poll wait queue; blocking calls recheck and return
`-EINTR` when a signal is pending.

## 14. Validation

The networking build is exercised with the normal QEMU user-net device:

```sh
make image INITRAMFS=build/initramfs.cpio.gz CMDLINE=console=ttyS0
# or: make run HEADLESS=1 TIMEOUT=20 SERIAL_CONSOLE=1
```

Serial-console checks:

```text
ifconfig
ping -c 2 10.0.2.2
ping6 -c 2 ::1
nslookup example.com
ip link
ip addr
ip route
wget -qO- http://10.0.2.2:18080/hello.txt
wget -T 15 -O- https://example.com
udhcpc -i eth0 -q -n -t 3 -T 2 -s /bin/true
```

Observed on validation boots:

- DHCP kernel log: `eth0 bound ip=10.0.2.15 mask=255.255.255.0
  gw=10.0.2.2 dns=10.0.2.3`.
- `ifconfig`: eth0 and lo with the DHCP address and loopback configuration.
- `ping -c 2 10.0.2.2`: 2 transmitted, 2 received, 0% loss.
- `ping6 -c 2 ::1`: 2 transmitted, 2 received, 0% loss.
- `nslookup example.com`: IPv4 and IPv6 answers from 10.0.2.3.
- `ip link` / `ip addr`: loopback and eth0, IPv4 addresses, `::1/128` and
  `fe80::.../64` (qlen 1000, no ioctl warning).
- `ip route`: `10.0.2.0/24 dev eth0` and `default via 10.0.2.2 dev eth0`.
- `wget -qO- http://10.0.2.2:18080/hello.txt`: HTTP 200 and the complete body.
- `wget -T 15 -O- https://example.com`: TLS handshake and complete HTML body
  (with the certificate-validation note above).
- 60,000-byte HTTP body: `wc -c` = 60000 and guest `md5sum` matched the host
  MD5 `3e81f56c58e34fb79584488a1969c94a`; this exercises receive-window
  updates and out-of-order buffering state across a large transfer.
- `udhcpc -i eth0 -q -n -t 3 -T 2 -s /bin/true`: broadcast discover, select
  and lease of `10.0.2.15` from `10.0.2.2`, proving the AF_PACKET/raw-IP path.
- A temporary userland test (`nettest3`, not shipped) reported `ALL_OK` for:
  AF_UNIX socketpair read/write, three-message sendmmsg/recvmmsg over IPv4
  UDP loopback, IPv6 UDP loopback, IPv6 TCP accept/read/write, and AF_PACKET
  SOCK_DGRAM bind plus sendto on eth0.

The multi-CPU model matrix (`make matrix TIMEOUT=12`) is run separately; the
driver guard for an unbacked/invalid RTL8139 BAR keeps non-network matrix boots
from registering a phantom eth0.  IPv4 forwarding and reassembly are compiled
and linked but are not directly exercised by the single-NIC QEMU SLIRP test;
see section 4.

## 15. Source map

| File | Responsibility |
| --- | --- |
| `include/net/net.h` | interface model, IPv4/IPv6 core/checksum/routing declarations |
| `include/net/socket.h` | Linux i386 socket, sockaddr, netlink and packet ABI; socket state |
| `net/net.c` | interfaces, packet pool, timer dispatch, checksum helpers |
| `net/arp.c` | ARP cache, replies, pending frames |
| `net/ipv4.c` | routing, IPv4 RX/TX, fragmentation/reassembly, forwarding |
| `net/ipv6.c` | IPv6 header/checksum/routing and loopback transport |
| `net/icmp.c` | IPv4 echo responder, raw ICMP delivery |
| `net/icmp6.c` | ICMPv6 echo responder, raw ICMPv6 delivery |
| `net/udp.c` | IPv4 UDP RX, DHCP port interception |
| `net/udp6.c` | IPv6 UDP RX |
| `net/dhcp.c` | DHCPv4 client and retries |
| `net/tcp.c` | TCP state machine, timers, OOO/SACK/WS/MSS, congestion window |
| `net/socket.c` | sockets, syscalls, VFS bridge, AF_UNIX/AF_PACKET/AF_NETLINK, mmsg |
| `net/netlink.c` | NETLINK_ROUTE link/address/route dumps |
| `net/loopback.c` | loopback interface (`127.0.0.1`, `::1`) |
| `driver/net/rtl8139.c` | PCI RTL8139 NIC and IPv6 link-local address setup |
| `tools/build_busybox.sh` | BusyBox Clang pointer-init workaround in copied source |
| `tools/mkusers.sh` | `/etc/resolv.conf` and `/etc/hosts` seeds |
