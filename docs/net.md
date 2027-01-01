# Networking

This chapter is the networking reference for Scepter.  It was split out of
[drivers.md](drivers.md).  The implementation is a single-CPU IPv4/IPv6 host
stack with a Linux i386 socket ABI, Ethernet/loopback interfaces, ARP/NDP,
ICMP/ICMPv6, UDP, TCP, DHCPv4/DHCPv6, SLAAC, AF_PACKET, NETLINK_ROUTE, named
AF_UNIX sockets and BusyBox HTTPS.

## 1. Overview

```text
userspace:  ping, ping6, nslookup, wget (HTTP/HTTPS), ip, ifconfig, udhcpc
              | Linux i386 socket syscalls / socketcall / VFS read-write-poll
net/socket.c  AF_INET/AF_INET6 TCP, UDP, raw ICMP/ICMPv6/raw IPv4
              AF_PACKET DGRAM/RAW + RX/TX rings + classic BPF + fanout
              AF_NETLINK NETLINK_ROUTE dumps and basic setters
              AF_UNIX socketpair and named filesystem-path stream sockets
net/tcp.c     TCP: handshake, data, FIN/RST, OOO reassembly, SACK/WS/MSS,
              timestamps/PAWS, keepalive, delayed ACK, selective retransmit,
              RACK timer, CUBIC-style congestion control and pacing
net/udp.c     IPv4 UDP + DHCP port demux          net/udp6.c  IPv6 UDP/DHCPv6
net/dhcp.c    DHCPv4 DISCOVER/OFFER/REQUEST/ACK + timer retry
net/dhcp6.c   DHCPv6 IA_NA Solicit/Advertise/Request/Reply client
net/ndp.c     NDP NS/NA, RS/RA, router discovery and SLAAC
net/icmp.c    IPv4 echo/raw ICMP                   net/icmp6.c ICMPv6 echo/raw ICMPv6
net/ipv4.c    IPv4 checksum, routing, fragmentation/reassembly, forwarding
net/ipv6.c    IPv6 header, routing, checksum and Ethernet/loopback transport
net/netlink.c rtnetlink link/address/route/neighbor messages
net/arp.c     ARP cache, request/reply, pending-frame queue
net/net.c     interface registry, checksums, timer dispatch
net/loopback.c  lo (127.0.0.1/8, ::1/128)
driver/net/rtl8139.c  RTL8139 PCI Ethernet, RX/TX DMA rings, IRQ
```

The old custom `SYS_NET_*` calls are not part of the ABI.  Linux i386 sockets
are the only userspace networking interface.

## 2. Interfaces and packet path

`net/net.c` keeps up to eight `net_iface_t` records.  Each has name, MAC,
IPv4 address/netmask/gateway, DNS server, IPv6 link-local/global addresses,
IPv6 gateway/DNS, MTU, flags, statistics, a transmit callback and a raw RX
queue.  `lo` has `127.0.0.1/8` and `::1/128`.  `rtl8139_init()` registers
`eth0` for a 10EC:8139 device, sets up the 8 KiB RX ring, four TX buffers and
PCI IRQ, derives the modified-EUI-64 link-local address `fe80::...`, starts
DHCPv4, sends a Router Solicitation and starts DHCPv6.  Devices with an invalid
I/O BAR or all-zero MAC are skipped.

RX path: the RTL8139 IRQ drains frames and calls `net_rx()`.  `net_rx()`
updates statistics, taps every Ethernet frame into AF_PACKET, and passes it to
protocol demux: ARP (`0x0806`), IPv4 (`0x0800`), IPv6 (`0x86DD`).  IPv4
validates the header, reassembles fragments and dispatches ICMP, UDP, TCP or
generic raw IPv4 sockets.  IPv6 validates its 40-byte header, walks
hop-by-hop/routing/destination extension headers and dispatches ICMPv6
(including NDP echo and control messages), UDP or TCP.  Loopback feeds raw
IPv4/IPv6 packets back into `net_rx()`.

Only RTL8139, loopback and a single host interface are supported.  There are
no NE2000/3c90x/e1000, VLAN, bridge, bonding, multicast-snooping or offload
drivers.

## 3. ARP and IPv4

`net/arp.c` has a 16-entry ARP cache (120 s TTL) and 16 pending frames.  It
learns from ARP requests/replies, answers requests for the interface address,
and queues frames until a reply arrives.  `ip neigh` uses the cache through
rtnetlink.  `net_route()` chooses a connected subnet, then the default gateway.
IPv4 supports fragmentation/reassembly (four slots, 30 s timeout, byte-validity
bitmap, out-of-order and overlapping fragments; options are stripped on
reassembly).  Transmission does not fragment larger packets.  Forwarding is
enabled only by `ip_forward=1` on the kernel command line; it decrements TTL,
drops TTL-0 and over-MTU packets, and does not generate ICMP errors or
refragment.  The single-NIC SLIRP test does not exercise two-network transit.

## 4. IPv6, NDP, SLAAC and DHCPv6

`net/ipv6.c` implements the 40-byte IPv6 header, RFC 8200 pseudo-header
checksum, loopback delivery and Ethernet IPv6 routing.  Source selection uses
the link-local address for link-local/multicast destinations and the configured
global address for global traffic.  Routing uses on-link prefixes and the
learned IPv6 default router.

`net/ndp.c` implements host-side RFC 4861 discovery:

- Neighbor Solicitation/Advertisement (types 135/136) with source/target
  link-layer options and a 16-entry neighbor cache;
- Router Solicitation (133) and Router Advertisement (134) parsing, including
  source link-layer option and Router Lifetime for the default router;
- SLAAC from Prefix Information options (type 3): a /64 prefix is combined
  with the interface's EUI-64 identifier to form `ip6_global`, and RDNSS
  (type 25) is stored as the IPv6 DNS server;
- a periodic RS retry timer, and NS/NA answers for local addresses.

Ethernet IPv6 send uses the multicast mapping `33:33:xx:xx:xx:xx` for
multicast, or the NDP cache for unicast next hops.  An unresolved unicast
neighbor causes an NS to be sent and the packet to be dropped with
`-EHOSTUNREACH` (there is no pending IPv6 neighbor queue yet).

`net/dhcp6.c` is a stateful IA_NA client.  It sends Solicit to
`ff02::1:2` with a DUID-LL client ID, IA_NA, ORO and Rapid Commit; parses
Advertise into a server ID/offered address; sends Request; and on Reply
installs the IAADDR as `ip6_global` (/64) and stores the first DHCPv6 DNS
server.  Solicit/Request retry five times.  It does not implement T1/T2 renewal,
multiple IA_NA/IA_PD, address lifetime expiry or binding to multiple interfaces.

Remaining IPv6 limits are explicit: no DAD, no IPv6 forwarding, no IPv6
fragment reassembly, no DHCPv6 prefix delegation, no RFC-complete RA option
processing, no MLD/multicast routing and no policy routing.  QEMU SLIRP in the
validation environment provides no IPv6 router/DHCPv6 server, so NDP/SLAAC/
DHCPv6 compile and boot paths were checked, while live IPv6 validation uses
`::1` loopback and the link-local/global address reporting paths.

## 5. ICMPv6, UDP, raw sockets

`net/icmp6.c` answers echo requests and delivers raw ICMPv6.  It verifies
ICMPv6 checksums and fills a zeroed checksum on raw ICMPv6 sends (needed by
BusyBox ping6).  NDP control messages are passed to `net_ndp_rx()` before
ordinary echo/raw handling.

`net/udp.c` validates IPv4 UDP length/checksum; port 68 is owned by the kernel
DHCPv4 client.  UDP sockets have eight-entry queues of up to 1600-byte
datagrams, optional checksum, ephemeral ports and immediate allocation when
binding port 0.  `net/udp6.c` provides IPv6 UDP with mandatory checksums; port
546 is handed to the kernel DHCPv6 client.  Raw IPv4 sockets accept generic
protocol numbers, receive the IPv4 header plus payload and send payload with a
kernel header (`IP_HDRINCL` is accepted but not implemented as caller-header
mode).  This is not a complete Linux raw-packet API.

## 6. TCP features

`net/tcp.c` has the usual CLOSED/LISTEN/SYN_SENT/SYN_RCVD/ESTABLISHED/
FIN_WAIT_1/2/CLOSE_WAIT/TIME_WAIT/LAST_ACK/CLOSING state machine, three-way
handshake, FIN/RST, retransmission, OOO reassembly, SACK-permitted negotiation
and one-block SACK emission, receive window scaling, MSS negotiation and a
32 KiB receive/transmit ring.

Added features:

- **Timestamps/PAWS:** SYN/SYN-ACK and data/ACK segments carry the 32-bit
  timestamp option when negotiated; `ts_recent` is updated from incoming
  timestamps and older-timestamp segments are dropped by a PAWS check.
  Timestamp values use the 100 Hz kernel tick, not a wall-clock millisecond
  clock, so this is a compact RFC 7323 approximation rather than bit-exact
  Linux behavior.
- **Keepalive:** `SO_KEEPALIVE` enables probes after `TCP_KEEPIDLE` seconds;
  `TCP_KEEPINTVL` and `TCP_KEEPCNT` are stored and used.  Probes are one-byte-
  before-sequence ACKs from the retransmission timer; failure aborts with
  `ETIMEDOUT`.
- **Delayed ACK policy:** one in-order short segment schedules an ACK after
  40 ms; a second segment, out-of-order data, full-MSS data, FIN or a receive
  window update sends an immediate ACK.
- **SACK selective retransmission:** SACK blocks in incoming ACKs are parsed
  and stored.  Three duplicate ACKs trigger retransmission of only the holes
  not covered by SACK blocks, rather than always retransmitting from `snd_una`.
- **RACK-style loss detection:** the last newly sent segment end and its send
  tick are recorded; an advancing ACK that does not cover it starts a short
  RACK timer, on expiry holes are selectively retransmitted.  This is a
  single-timer RACK approximation, not the full Linux RACK scoreboard.
- **CUBIC/BIC-style congestion control:** the default is CUBIC (`cc_algo=1`);
  `TCP_CONGESTION` accepts `cubic`, `bic` (same implementation) and `reno`.
  CUBIC keeps a congestion epoch, Wmax and integer K from
  `cbrt(Wmax*(1-beta)/C)` and grows `cwnd` from the cubic curve after the
  epoch; slow start, 0.7 reduction, three-duplicate-ACK fast retransmit and
  timeout reset are implemented with integer arithmetic.
- **Pacing:** a per-socket pacing gate permits at most four new segments per
  10 ms tick and resumes from the timer.  This is coarse burst pacing, not
  Linux FQ/packet scheduler pacing.

Limits: no ECN, TLP, full RACK/PRR, SACK scoreboard recovery, accurate RTT
sampling, FIN retransmit variants, window probing beyond the one-byte fallback
or TCP-AO; delayed ACK and keepalive are simplified.  The design remains
single-CPU and fixed-buffer.

## 7. Linux socket ABI

Implemented in `net/socket.c`, dispatched by `kernel/syscall.c`:

| Number(s) | Calls |
| --- | --- |
| 102 | legacy `socketcall` |
| 337 | `recvmmsg` |
| 345 | `sendmmsg` |
| 359 | `socket` |
| 360 | `socketpair` |
| 361–364 | `bind`, `connect`, `listen`, `accept4` |
| 365–368 | `getsockopt`, `setsockopt`, `getsockname`, `getpeername` |
| 369–373 | `sendto`, `sendmsg`, `recvfrom`, `recvmsg`, `shutdown` |

`socketcall` 1–20 map to the same handlers.  Families/types:

- `AF_INET`: TCP stream, UDP datagram, raw ICMP or generic IPv4 raw;
- `AF_INET6`: TCP stream, UDP datagram, raw ICMPv6;
- `AF_PACKET`: DGRAM/RAW, root-only;
- `AF_NETLINK`: DGRAM/RAW `NETLINK_ROUTE`;
- `AF_UNIX`: `SOCK_STREAM` socketpair and named path bind/connect/listen/accept;
  named datagrams and filesystem inode semantics are not implemented.

The i386 struct layouts and CLOEXEC/NONBLOCK semantics are as documented in
the header.  `socketpair` uses 32 KiB bidirectional rings.  Named AF_UNIX uses
a fixed 32-entry kernel registry keyed by `sockaddr_un.sun_path`; binding a path
does not create a filesystem inode, so permissions, `stat`, `unlink` and
abstract names are absent.  `sendmmsg`/`recvmmsg` accept arrays up to 1024;
`recvmmsg` accepts but ignores its timeout.

Options include SOL_SOCKET reuse/buffer/broadcast/keepalive/filter options,
SOL_PACKET rings/fanout/version, IPPROTO_IP/IPv6/ICMPv6 no-ops, IPPROTO_TCP
`TCP_NODELAY`, `TCP_MAXSEG`, keepalive values, `TCP_CONGESTION`, and
`SO_ATTACH_FILTER`/`SO_DETACH_FILTER`.  Network ioctls include the
`SIOCGIF*`/setters used by ifconfig, TXQLEN, route/neighbor ioctls are absent;
ethtool is absent.

## 8. AF_PACKET, BPF, fanout and packet rings

`net/socket.c` implements AF_PACKET DGRAM/RAW bind, sendto and receive.  The
RX tap sees every incoming Ethernet frame; DGRAM strips the 14-byte header,
RAW keeps it; `sockaddr_ll` carries protocol/ifindex/pkttype/source MAC.
`sendto` uses `sll_addr`/`sll_protocol` and prepends the Ethernet header for
DGRAM.

Additional packet features:

- **classic BPF filters:** `SO_ATTACH_FILTER` copies a `sock_fprog` of up to
  64 `sock_filter` instructions; delivery runs a classic-BPF interpreter
  covering common absolute/indirect loads, ALU K/X operations, jumps and
  `RET K`/`RET A`.  Unsupported opcodes drop the frame.  This is a practical
  socket-filter subset, not all eBPF or all classic opcodes.
- **fanout:** `PACKET_FANOUT` stores a group ID/mode.  Frames are delivered to
  one socket of the group chosen by a tick-based round-robin; modes are
  accepted but not differentiated (no queue-to-CPU hashing).
- **RX/TX rings and mmap:** `PACKET_RX_RING`/`PACKET_TX_RING` allocate a
  physically contiguous ring up to 1 MiB with `tpacket_req`; `mmap()` on the
  packet socket maps it through the new `fs_mmap` socket hook.  The RX ring
  fills `tpacket_hdr` TPACKET_V1-style slots with a 32-byte metadata header
  and frame bytes, and TX-RING `send()` flushes slots marked
  `TP_STATUS_SEND_REQUEST` through the interface.  This is a single-version
  V1 subset: no TPACKET_V3 block timeouts, no ring retirement, no
  `PACKET_AUXDATA`, no checksum/offload metadata, no TPACKET_V2/V3, and no
  outgoing-frame tap.

## 9. AF_NETLINK / rtnetlink

`net/netlink.c` implements `NETLINK_ROUTE` socket bind/auto port IDs, dumps
and basic setters:

- `RTM_GETLINK` -> `RTM_NEWLINK` (name, type, index, flags, MTU, MAC,
  broadcast, TXQLEN, operstate/linkmode/qdisc) + `NLMSG_DONE`;
- `RTM_GETADDR` -> IPv4 addresses, `::1` and link-local/global IPv6 addresses;
- `RTM_GETROUTE` -> connected IPv4 routes and default gateway;
- `RTM_GETNEIGH` -> ARP cache entries with `ndmsg`/NDA_DST/NDA_LLADDR;
- `RTM_NEWADDR`/`RTM_DELADDR` set/clear a primary IPv4 or IPv6 address;
- `RTM_SETLINK` sets up/down flags and MTU;
- `RTM_NEWROUTE`/`RTM_DELROUTE` add/remove the default IPv4 gateway.

`ip link`, `ip addr`, `ip route` and `ip neigh` all work.  Not implemented:
secondary/multiple addresses per interface, non-default static routes, policy
routing tables, multipath, nexthop objects, traffic control, ethtool, address
labels/lifetimes, neighbor add/delete and other netlink families.

## 10. DHCPv4, DNS and TLS

Kernel DHCPv4 (DISCOVER/OFFER/REQUEST/ACK with retries and QEMU SLIRP
fallback) starts in `rtl8139_init()`.  `udhcpc` can also use AF_PACKET/raw-IP;
the validation boot obtained `10.0.2.15` from `10.0.2.2`.  No default udhcpc
script is installed.

`/etc/resolv.conf` is seeded with `nameserver 10.0.2.3` and `/etc/hosts` has
localhost/Scepter entries.  DNS uses libc resolver over UDP.  The kernel stores
DHCPv4/IPv6 DNS addresses for diagnostics; a generic DHCP client rewriting
`/etc/resolv.conf` is absent.

BusyBox builds with internal TLS (`CONFIG_TLS=y`,
`CONFIG_FEATURE_WGET_HTTPS=y`) and the external OpenSSL helper disabled.
`wget https://...` uses internal TLS over the AF_UNIX socketpair.  BusyBox
prints `TLS certificate validation not implemented`: the internal TLS provides
encryption/session framing but no CA-chain or hostname verification.  No CA
bundle or OpenSSL binary is installed.  Users should not treat this HTTPS
implementation as authenticated.

## 11. Initialization/timers and validation

`net_init()` initializes packet pool/sockets/loopback before `rtl8139_init()`.
The timer tick drives DHCPv4, RS/NDP, DHCPv6, TCP retransmit/pacing/RACK/
keepalive/delayed-ACK, TIME_WAIT and socket cleanup.

Validation commands and observed results:

```text
ifconfig
ping -c 2 10.0.2.2
ping6 -c 2 ::1
nslookup example.com
ip link / ip addr / ip route / ip neigh
wget -qO- http://10.0.2.2:18080/hello.txt
wget -T 15 -O- https://example.com
udhcpc -i eth0 -q -n -t 3 -T 2 -s /bin/true
```

Observed: IPv4 ping 2/2, IPv6 ping6 2/2, DNS answers, `ip addr` showing
IPv4/::1/link-local, `ip route` showing 10.0.2.0/24 + default, `ip neigh`
showing 10.0.2.2 REACHABLE, HTTP body and HTTPS example.com HTML, DHCPv4 lease,
and a 60,000-byte HTTP file whose guest MD5 matched the host
`3e81f56c58e34fb79584488a1969c94a`.

A temporary `nettest6` (not shipped) reported `ALL_OK` for named AF_UNIX
bind/listen/connect/accept/read/write, AF_PACKET fanout setsockopt, classic
BPF attach, RX_RING and TX_RING setsockopt and mmap, TX ring flush/send, and
TCP keepalive/CUBIC setsockopt values.  The CPU model matrix (`make matrix
TIMEOUT=12`) is run separately.  NDP/SLAAC/DHCPv6 are compile/boot validated;
live IPv6 router/DHCPv6 exchange needs a network with an IPv6 RA/DHCPv6 server
(QEMU user-net SLIRP does not provide one here).

## 12. Source map

| File | Responsibility |
| --- | --- |
| `include/net/net.h` | interfaces, IPv4/IPv6 core/routing/NDP declarations |
| `include/net/socket.h` | Linux i386 ABI, packet/netlink/unix structs and socket state |
| `net/net.c` | interfaces, packet pool, timer dispatch, checksums |
| `net/arp.c` | ARP cache/replies/pending queue, neighbor enumeration |
| `net/ipv4.c` | IPv4 RX/TX, fragmentation/reassembly, forwarding |
| `net/ipv6.c` | IPv6 header/checksum/routing and Ethernet/loopback TX |
| `net/ndp.c` | NDP NS/NA, RS/RA, neighbor cache, SLAAC |
| `net/icmp.c`, `net/icmp6.c` | echo responders and raw ICMP delivery |
| `net/udp.c`, `net/udp6.c` | UDP RX, DHCPv4/v6 port interception |
| `net/dhcp.c`, `net/dhcp6.c` | DHCPv4 and DHCPv6 clients |
| `net/tcp.c` | TCP state machine, advanced recovery/timing/congestion |
| `net/socket.c` | sockets, syscalls, VFS bridge, AF_UNIX/PACKET/NETLINK, BPF/rings |
| `net/netlink.c` | rtnetlink dumps and setters |
| `net/loopback.c` | loopback (`127.0.0.1`, `::1`) |
| `driver/net/rtl8139.c` | PCI RTL8139, IPv6 link-local setup |
| `fs/vfs.c` | socket mmap hook |
| `tools/build_busybox.sh`, `tools/mkusers.sh` | BusyBox pointer workaround, DNS seeds |
