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
              AF_NETLINK NETLINK_ROUTE + usersock/generic/uevent pass-through
              AF_UNIX socketpair, filesystem/abstract names, stream/dgram
net/tcp.c     TCP: handshake, data, FIN/RST, OOO/SACK/WS/MSS,
              ms timestamps/PAWS, keepalive, delayed/quick ACK, RACK
              scoreboard, PRR, TLP, ECN, CUBIC/BIC/reno/htcp and pacing
net/udp.c     IPv4 UDP + DHCP port demux          net/udp6.c  IPv6 UDP/DHCPv6
net/dhcp.c    per-interface DHCPv4 DISCOVER/OFFER/REQUEST/ACK + retry
net/dhcp6.c   DHCPv6 IA_NA/IA_PD Solicit/Advertise/Request/Reply client
net/ndp.c     NDP NS/NA, RS/RA, DAD, router discovery, SLAAC and RA options
net/icmp.c    IPv4 echo/raw ICMP                   net/icmp6.c ICMPv6 echo/raw ICMPv6
net/ipv4.c    IPv4 checksum, routing, fragmentation/reassembly, forwarding
net/ipv6.c    IPv6 header, routing, checksum, fragmentation, forwarding
net/route.c   per-ns address table, route tables and policy rules
net/netlink.c rtnetlink links/addresses/routes/rules/neighbors/qdisc/tc
net/arp.c     per-ns ARP cache, request/reply, pending-frame queue
net/net.c     per-ns interface registry, checksums, timer dispatch
net/loopback.c  per-ns lo (127.0.0.1/8, ::1/128)
driver/net/rtl8139.c  RTL8139 PCI Ethernet, RX/TX DMA rings, IRQ
```

The old custom `SYS_NET_*` calls are not part of the ABI.  Linux i386 sockets
are the only userspace networking interface.

## 2. Interfaces and packet path

`net/net.c` keeps up to eight `net_iface_t` records.  Each has name, MAC,
IPv4 address/netmask/gateway, DNS server, IPv6 link-local/global addresses,
IPv6 gateway/DNS, MTU, flags, statistics, a transmit callback and a raw RX
queue.  Every interface carries its owning `net_ns`; `lo` has `127.0.0.1/8`
and `::1/128`.  `rtl8139_init()` registers `eth0` for a 10EC:8139 device, sets
up the 8 KiB RX ring, four TX buffers and PCI IRQ, derives the modified-EUI-64
link-local address `fe80::...`, starts DHCPv4, sends a Router Solicitation and
starts DHCPv6.  Devices with an invalid I/O BAR or all-zero MAC are skipped.

rtnetlink can create `dummy` and paired `veth` interfaces (with seeded link-local
IPv6 addresses), change MTU/name/up state, and move an interface to the network
namespace of a target PID via `IFLA_NET_NS_PID`.  Routes, rules, addresses,
neighbor caches, DHCP clients and netlink socket port IDs are keyed by namespace
and follow the interfaces; each network namespace starts with its own loopback.

RX path: the RTL8139 IRQ drains frames and calls `net_rx()`.  `net_rx()`
updates statistics, taps every Ethernet frame into AF_PACKET, and passes it to
protocol demux: ARP (`0x0806`), IPv4 (`0x0800`), IPv6 (`0x86DD`).  IPv4
validates the header, reassembles fragments and dispatches ICMP, UDP, TCP or
generic raw IPv4 sockets.  IPv6 validates its 40-byte header, walks
hop-by-hop/routing/destination/AH extension headers, reassembles fragments,
forwards transit packets when enabled and dispatches ICMPv6 (including NDP
control messages), UDP or TCP.  Loopback feeds raw IPv4/IPv6 packets back into
`net_rx()`.

Physical interfaces are limited to RTL8139 plus loopback, dummy and veth.
There are no NE2000/3c90x/e1000, VLAN, bridge, bonding, multicast-snooping or
offload drivers.

## 3. ARP and IPv4

`net/arp.c` has a 16-entry ARP cache (120 s TTL) and 16 pending frames per
network namespace.  It learns from ARP requests/replies, answers requests for
the interface address, and queues frames until a reply arrives.  `ip neigh`
uses the cache through rtnetlink; neighbor add/delete is supported.  The
routing/address layer (`net/route.c`) keeps primary and secondary addresses,
connected prefixes, static/default routes, policy rules and per-table
longest-prefix lookups.  IPv4 supports fragmentation/reassembly (four slots,
30 s timeout, byte-validity bitmap, out-of-order and overlapping fragments;
options are stripped on reassembly).  Forwarding is enabled by
`ip_forward=1` on the kernel command line; it decrements TTL and drops TTL-0
and over-MTU packets.

## 4. IPv6, NDP, SLAAC and DHCPv6

`net/ipv6.c` implements the 40-byte IPv6 header, RFC 8200 pseudo-header
checksum, loopback/Ethernet/veth delivery, source selection, extension-header
walking, fragmentation and reassembly (four slots, 30 s timeout), forwarding
when `ip_forward=1` (hop-limit decrement) and ICMPv6/UDP/TCP dispatch.  Source
selection uses the link-local address for link-local/multicast destinations and
the configured global address for global traffic.  Routing uses the per-ns
route table, on-link prefixes and the learned IPv6 default router.  Unresolved
unicast next hops queue the frame (eight pending frames) and send a Neighbor
Solicitation instead of dropping it; Neighbor Advertisements flush the queue.

`net/ndp.c` implements host-side RFC 4861 discovery per interface and per
network namespace:

- Neighbor Solicitation/Advertisement (135/136) with source/target link-layer
  options and a 16-entry neighbor cache;
- Router Solicitation (133) and Router Advertisement (134) parsing: source
  link-layer option, Router Lifetime, Prefix Information (type 3, on-link and
  autonomous flags), MTU (type 5), Route Information (type 24), RDNSS (type 25)
  and DNSSL (type 31) options with correct option-length skipping;
- SLAAC from autonomous /64 prefixes combined with the interface's EUI-64
  identifier, RDNSS storage and per-interface periodic RS retry timers;
- Duplicate Address Detection: tentative global addresses send three
  unspecified-source NS probes (100 ms spacing); an unspecified-source NS or
  NA for the tentative target clears the address as a conflict;
- NS/NA answers for local addresses, including on veth.

`net/dhcp6.c` is a stateful IA_NA + IA_PD client.  It sends Solicit to
`ff02::1:2` with a DUID-LL client ID, IA_NA, IA_PD, ORO and Rapid Commit;
parses Advertise into a server ID/offered address; sends Request; and on Reply
installs the IAADDR as `ip6_global` (/64, starting DAD) and stores the first
DHCPv6 DNS server and delegated prefix/length/valid lifetime.  Solicit/Request
retry five times.  T1/T2 renewal and binding to multiple interfaces remain
outside this compact client.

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
and multi-block SACK emission, receive window scaling, MSS negotiation and a
32 KiB receive/transmit ring.

Added features:

- **Timestamps/PAWS:** SYN/SYN-ACK and data/ACK segments carry the 32-bit
  timestamp option when negotiated; `ts_recent` is updated from incoming
  timestamps and older-timestamp segments are dropped by a PAWS check.
  Timestamp values use the millisecond clock (`net_now_ticks() * 10`) as in
  RFC 7323/Linux.
- **Keepalive:** `SO_KEEPALIVE` enables probes after `TCP_KEEPIDLE` seconds;
  `TCP_KEEPINTVL` and `TCP_KEEPCNT` are stored and used.  Probes are one-byte-
  before-sequence ACKs from the retransmission timer; failure aborts with
  `ETIMEDOUT`.
- **Delayed ACK policy:** one in-order short segment schedules an ACK after
  40 ms; a second segment, out-of-order data, full-MSS data, FIN or a receive
  window update sends an immediate ACK.
- **SACK recovery:** up to four SACK blocks are emitted for discontiguous
  out-of-order ranges and parsed from incoming ACKs; three duplicate ACKs
  retransmit only holes not covered by SACK blocks.
- **RACK scoreboard:** up to 16 recent transmissions record start/end sequence
  and send tick; ACK processing retires covered entries and updates minimum RTT,
  while the RACK timer selectively retransmits holes.
- **PRR and TLP:** congestion events enter recovery with PRR proportional-rate
  cwnd reduction driven by delivered bytes; tail-loss probes are scheduled
  from the RACK RTT (minimum RTT + 10 ms) and send one byte at `snd_una`.
- **ECN:** setting an ECT codepoint through `IP_TOS` requests ECN in SYN
  (ECE+CWR); a peer ECE negotiates ECN; incoming ECE triggers one congestion
  response per episode and CWR, while CWR clears the echo state.  The `IP_TOS`
  value is also returned by `getsockopt`.
- **Congestion-control framework:** `TCP_CONGESTION` accepts `cubic`, `bic`,
  `reno`, `newreno` and `htcp` (cubic/bic share the CUBIC implementation,
  reno/newreno classic; htcp uses CUBIC growth with the same recovery hooks);
  CUBIC keeps epoch/Wmax/integer-K and uses cubic curve growth with slow start,
  0.7 reduction and timeout reset.
- **Pacing:** a per-socket pacing gate permits at most four new segments per
  10 ms tick and resumes from the timer.
- **Quick ACK:** `TCP_QUICKACK` forces the next in-order acknowledgement to be
  sent immediately; the delayed ACK timer otherwise uses the 40 ms policy.

The design remains single-CPU with fixed per-socket buffers.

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
- `AF_NETLINK`: DGRAM/RAW `NETLINK_ROUTE`, `NETLINK_USERSOCK`,
  `NETLINK_GENERIC` and `NETLINK_KOBJECT_UEVENT` pass-through;
- `AF_UNIX`: `SOCK_STREAM` and `SOCK_DGRAM` socketpairs, filesystem path
  sockets (real socket inode with mode/permission checks, unlink/rename) and
  length-delimited abstract names.

The i386 struct layouts and CLOEXEC/NONBLOCK semantics are as documented in
the header.  `socketpair` uses 32 KiB bidirectional rings.  Named AF_UNIX
sockets use a 32-entry kernel registry keyed by `(abstract, length, name)`;
binding a filesystem path creates a `DT_SOCK` inode through tmpfs (`S_IFSOCK`,
mode honoring umask), connect validates the socket inode and write permission,
and VFS unlink/rename mirror to the registry and bound socket.  `getsockname`/
`getpeername` report path and abstract addresses, and datagrams carry the
sender's address for `recvfrom`.  `sendmmsg`/`recvmmsg` accept arrays up to
1024; `recvmmsg` accepts but ignores its timeout.

Options include SOL_SOCKET reuse/buffer/broadcast/keepalive/filter options,
SOL_PACKET rings/fanout/version, IPPROTO_IP/IPv6/ICMPv6 no-ops, IPPROTO_TCP
`TCP_NODELAY`, `TCP_MAXSEG`, keepalive values, `TCP_CONGESTION`, and
`SO_ATTACH_FILTER`/`SO_DETACH_FILTER`.  Network ioctls include the
`SIOCGIF*`/setters used by ifconfig, TXQLEN, route/neighbor ioctls are absent;
ethtool is absent.

## 8. AF_PACKET, BPF, fanout and packet rings

`net/socket.c` implements AF_PACKET DGRAM/RAW bind, sendto and receive on
Ethernet and veth interfaces.  The RX tap sees every incoming Ethernet frame
and the TX path taps outgoing frames (with `PACKET_IGNORE_OUTGOING` support);
DGRAM strips the 14-byte header, RAW keeps it; `sockaddr_ll` carries
protocol/ifindex/pkttype/source MAC.  `sendto` uses `sll_addr`/`sll_protocol`
and prepends the Ethernet header for DGRAM.

Additional packet features:

- **classic BPF filters:** `SO_ATTACH_FILTER` copies up to 4096 `sock_filter`
  instructions; delivery runs a classic-BPF interpreter covering IMM/ABS/IND/
  MEM/LEN/MSH loads, all ALU K/X operations (including MOD/XOR/NEG), jumps
  (`JA`, `JEQ`, `JGT`, `JGE`, `JSET`, X variants), `ST`/`STX`/`TAX`/`TXA` and
  `RET K`/`RET A`.  Out-of-range loads and unsupported ancillary opcodes reject
  the frame.
- **fanout:** `PACKET_FANOUT` groups sockets by ID; HASH, LB/CPU, ROLLOVER and
  RND modes choose a member (HASH/RND mix frame bytes and tick, ROLLOVER
  rotates, LB/CPU single-CPU member 0).
- **RX/TX rings and mmap:** `PACKET_RX_RING`/`PACKET_TX_RING` allocate a
  physically contiguous ring up to 1 MiB with `tpacket_req`; `mmap()` on the
  packet socket maps it through the `fs_mmap` socket hook.  TPACKET_V1 (`struct
  tpacket_hdr`, 32 bytes), TPACKET_V2 (nsec timestamp) and TPACKET_V3 (48-byte
  `tpacket3_hdr`) metadata are supported; RX fills slots up to `TP_STATUS_USER`
  and TX flushes `TP_STATUS_SEND_REQUEST` slots with the selected header
  layout.  `PACKET_VERSION`, `PACKET_AUXDATA`, `PACKET_IGNORE_OUTGOING` and
  related options are implemented.
- **auxdata:** `recvmsg` with `PACKET_AUXDATA` returns a `SOL_PACKET`/
  `PACKET_AUXDATA` control message carrying length, snaplen, MAC/net offsets
  and VLAN fields.

## 9. AF_NETLINK / rtnetlink

`net/netlink.c` and `net/route.c` implement `NETLINK_ROUTE` socket bind/auto
port IDs, dumps and setters for the per-namespace networking state:

- `RTM_GETLINK` -> `RTM_NEWLINK` (name, type, index, flags, MTU, MAC,
  broadcast, TXQLEN, operstate/linkmode/qdisc) + `NLMSG_DONE`;
- `RTM_NEWLINK`/`RTM_DELLINK`: create/delete dynamic `dummy` and paired `veth`
  links (nested `IFLA_LINKINFO`/`IFLA_INFO_KIND`/`VETH_INFO_PEER`), rename,
  set up/down, MTU, and move an interface to another network namespace via
  `IFLA_NET_NS_PID`;
- `RTM_GETADDR` -> primary and secondary IPv4/IPv6 addresses; `RTM_NEWADDR`/
  `RTM_DELADDR` add/remove primary or secondary addresses (with `IFA_LOCAL`/
  `IFA_ADDRESS`/`IFA_LABEL`/`IFA_BROADCAST`) and trigger IPv6 DAD;
- `RTM_GETROUTE` -> explicit static/default routes, connected routes derived
  from all addresses, and legacy default gateways; `RTM_NEWROUTE`/
  `RTM_DELROUTE` handle connected/static/default, gateway and on-link routes,
  tables, metric and IPv4/IPv6;
- `RTM_GETRULE`/`RTM_NEWRULE`/`RTM_DELRULE` -> policy rules with table,
  priority, destination/source selectors and actions; default local/main/
  default rules are always reported; lookups walk rules by priority and then
  longest-prefix table match;
- `RTM_GETNEIGH`/`RTM_NEWNEIGH`/`RTM_DELNEIGH` -> ARP and NDP neighbor cache
  dumps plus add/delete;
- `RTM_NEWQDISC`/`RTM_DELQDISC`/`RTM_GETQDISC` and
  `RTM_NEWTCLASS`/`RTM_DELTCLASS`/`RTM_GETTCLASS`/
  `RTM_NEWTFILTER`/`RTM_DELTFILTER`/`RTM_GETTFILTER` operate on a per-ns
  qdisc/class/filter object registry with kind/handle/parent attributes; the
  data path remains FIFO/noqueue (no rate-shaping engine);
- `NETLINK_USERSOCK`, `NETLINK_GENERIC` and `NETLINK_KOBJECT_UEVENT` are
  accepted as datagram families and support unicast delivery by `nl_pid` with
  source-pid reporting; `NETLINK_ROUTE` continues to deliver kernel dumps.

`ip link`, `ip addr`, `ip route`, `ip rule`, `ip neigh` and qdisc dumps work
against this surface.

## 10. DHCPv4, DNS and TLS

Kernel DHCPv4 (DISCOVER/OFFER/REQUEST/ACK with retries and QEMU SLIRP
fallback) starts in `rtl8139_init()` and maintains per-interface client state,
so each namespace's Ethernet/veth interface has an independent lease attempt;
`net_dhcp_start(iface)` can start another interface.  `udhcpc` can also use
AF_PACKET/raw-IP; the validation boot obtained `10.0.2.15` from `10.0.2.2`.
No default udhcpc script is installed.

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

`tests/user/net_test.c` (run with `/bin/net_test` from the initramfs) passed
32/32 checks: AF_UNIX path inode/permission/unlink/abstract/dgram, rtnetlink
link dump, dummy/veth creation, primary+secondary addresses, static route,
policy rule add/dump/del, neighbor add/dump/del, qdisc add/dump/del,
usersock unicast, AF_PACKET V2 + cBPF + veth send/receive, IPv6 NDP +
fragmentation/reassembly over veth, cross-namespace interface move, TCP
CUBIC/reno/quickack/IP_TOS/ECN loopback transfer and IPv6 UDP loopback.
`tests/user/netns_test.c` also passed (`NET NS OK`), confirming per-namespace
socket/port isolation.  NDP/SLAAC/DHCPv6 were exercised on veth for NDP and
fragment reassembly; a live IPv6 router/DHCPv6 server is still needed for
RA/DHCPv6 exchange (QEMU user-net SLIRP does not provide one here).

## 12. Source map

| File | Responsibility |
| --- | --- |
| `include/net/net.h` | interfaces, IPv4/IPv6 core/routing/NDP declarations |
| `include/net/socket.h` | Linux i386 ABI, packet/netlink/unix structs and socket state |
| `net/net.c` | interfaces, packet pool, timer dispatch, checksums |
| `net/arp.c` | ARP cache/replies/pending queue, neighbor enumeration |
| `net/ipv4.c` | IPv4 RX/TX, fragmentation/reassembly, forwarding |
| `net/ipv6.c` | IPv6 header/checksum/routing, fragmentation, forwarding, TX/RX |
| `net/route.c` | per-ns address table, route tables, policy rules, lookup |
| `net/ndp.c` | NDP NS/NA, RS/RA, DAD, neighbor cache, SLAAC, pending queue |
| `net/icmp.c`, `net/icmp6.c` | echo responders and raw ICMP delivery |
| `net/udp.c`, `net/udp6.c` | UDP RX, DHCPv4/v6 port interception |
| `net/dhcp.c`, `net/dhcp6.c` | per-interface DHCPv4 and DHCPv6 IA_NA/IA_PD clients |
| `net/tcp.c` | TCP state machine, advanced recovery/timing/congestion |
| `net/socket.c` | sockets, syscalls, VFS bridge, AF_UNIX/PACKET/NETLINK, BPF/rings |
| `net/netlink.c` | rtnetlink dumps/setters, link/TC/rule/neigh objects |
| `net/loopback.c` | loopback (`127.0.0.1`, `::1`) |
| `driver/net/rtl8139.c` | PCI RTL8139, IPv6 link-local setup |
| `fs/vfs.c` | socket mmap hook |
| `tools/build_busybox.sh`, `tools/mkusers.sh` | BusyBox pointer workaround, DNS seeds |
