# Networking

This chapter is the networking reference for Scepter.  It was split out of
[drivers.md](drivers.md).  The implementation is a single-CPU IPv4 stack with
a Linux i386 socket ABI, Ethernet/loopback interfaces, ARP, ICMP, UDP, TCP, a
kernel DHCPv4 client and userland DNS resolution through musl/BusyBox.

## 1. Overview

```text
userspace:  ping, nslookup, wget, custom AF_INET programs
              | Linux i386 socket syscalls / socketcall / VFS read-write-poll
net/socket.c  AF_INET SOCK_STREAM, SOCK_DGRAM, SOCK_RAW(ICMP)
net/tcp.c     RFC 793 subset: connect/listen/accept, data, ACK, FIN, RST
net/udp.c     UDP receive demux + kernel DHCP port 68 interception
net/dhcp.c    DHCPv4 DISCOVER / OFFER / REQUEST / ACK + timer retry
net/icmp.c    echo responder and raw-ICMP delivery
net/ipv4.c    IPv4 checksums, routing, local/broadcast delivery, TX/RX demux
net/arp.c     ARP cache, request/reply, pending-frame queue
net/net.c     interface registry, checksums, timer dispatch
net/loopback.c  lo (127.0.0.1/8)
driver/net/rtl8139.c  RTL8139 PCI Ethernet, RX/TX DMA rings, IRQ
```

The old custom `SYS_NET_*` calls are not part of the ABI.  Linux i386 sockets
are the only userspace networking interface.

## 2. Interfaces and packet path

`net/net.c` keeps a static registry of up to eight `net_iface_t` records.  Each
record has a name, MAC, IPv4 address/netmask/gateway, DNS server learned from
DHCP, MTU, flags, statistics, a driver transmit callback and a raw-frame RX
queue.  `lo` is registered first and is always up.  `rtl8139_init()` registers
`eth0` for a PCI 10EC:8139 device, enables I/O and bus mastering, allocates the
8 KiB RX ring and four TX buffers, registers the PCI IRQ handler, and starts
the DHCP client.

RX path:

1. The RTL8139 IRQ handler drains the DMA ring and calls `net_rx(iface, ...)`.
2. `net_rx()` updates statistics and passes the frame to `net_proto_rx()`.
3. Ethernet frames addressed to this MAC, broadcast or multicast are
   dispatched: `0x0806` to ARP, `0x0800` to IPv4.  Unknown EtherTypes remain
   in the legacy raw-frame queue used for diagnostics.
4. IPv4 validates the header checksum and destination, then dispatches ICMP,
   UDP or TCP.  Loopback transmits a raw IPv4 packet straight back into
   `net_rx()`.

TX path: protocol code calls `net_ipv4_send_on()` (or `net_ipv4_send()` to
select an interface by route).  IPv4 adds its 20-byte header and checksum.
Loopback transmits the IP packet directly.  Ethernet resolves the next hop
through ARP, or uses broadcast for `255.255.255.255`, the subnet broadcast
address and multicast.  The RTL8139 callback copies the frame into a TX
descriptor and starts DMA.

The RTL8139 driver supports only the 10EC:8139/8139-compatible PCI function.
There are no NE2000, 3c90x or e1000 drivers.  There is no IPv6, forwarding,
NAT, bridge, VLAN, multicast-subscription or offload support.

## 3. ARP

`net/arp.c` has a 16-entry ARP cache with a 120-second TTL and a 16-entry
pending-frame queue.  It learns sender mappings from ARP requests and replies.
A request for the interface's IPv4 address receives an ARP reply.  When IPv4
needs a MAC not in the cache, the complete Ethernet frame is queued and an
ARP request is broadcast; the queue is flushed when the reply arrives.  Pending
frames expire after three seconds.  Broadcast frames bypass ARP.

## 4. IPv4, ICMP and UDP

IPv4 supports 4-byte-aligned IHL values from 20 to 60, verifies the header
checksum, accepts packets addressed to the interface, loopback network,
limited broadcast or subnet broadcast, and drops fragmented packets.  There is
no IP reassembly, IP options processing, source routing, forwarding, multicast
routing, PMTU discovery or DF/ICMP-fragmentation handling.  TCP/UDP payloads
are limited to the interface MTU; packets larger than the MTU must be
application-fragmented.

`net/icmp.c` answers echo requests for the receiving address and passes echo
replies and other ICMP messages to raw ICMP sockets.  A raw ICMP receive buffer
contains the IPv4 header followed by the ICMP message, matching Linux's
`raw(7)` behavior for `IPPROTO_ICMP`; userspace may send an ICMP message without
an IPv4 header and the kernel prepends it.

UDP validates the length and optional checksum.  Destination port 68 is kept
by the kernel DHCP client; all other datagrams are queued for a matching UDP
socket.  UDP sockets support `bind`, `connect`, `sendto`/`send`, `recvfrom`/
`recv`, a per-socket queue of eight datagrams (up to 1600 bytes each), source
address reporting and automatic ephemeral ports starting above 32768.

## 5. TCP

`net/tcp.c` implements a compact single-CPU RFC 793-style state machine:
CLOSED, LISTEN, SYN_SENT, SYN_RCVD, ESTABLISHED, FIN_WAIT_1/2, CLOSE_WAIT,
CLOSING, LAST_ACK and TIME_WAIT.  It supports active and passive open, the
three-way handshake, MSS advertisement (1460), in-order send/receive, receive
and peer-window flow control, cumulative ACK, RST handling, FIN shutdown in
both directions and TIME_WAIT cleanup.

Each TCP socket has a 32 KiB receive ring and a 32 KiB transmit buffer.  The
receive window is advertised as the available ring space (capped at 65535).
The retransmission timer starts at one second and doubles up to a bounded
backoff, with a maximum of eight retries.  The timer tick also drives FIN
retransmission, SYN retries and orphaned socket cleanup.

The implementation is deliberately a subset of Linux TCP:

- only in-order data is accepted; out-of-order segments are dropped and the
  peer must retransmit;
- no SACK, timestamps, window scaling, PAWS, keepalive probes, urgent data or
  congestion-control algorithm (no slow start/congestion avoidance/recovery);
- no zero-window probing; a zero peer window is waited out by later ACKs;
- no delayed-ACK timer beyond the ordinary ACK sent for each data segment;
- no full listen backlog accounting for half-open children beyond the
  eight-entry established-child accept queue.

`SOCK_STREAM` and `SOCK_DGRAM` share the Linux socket state and VFS open-file
bridge.  `accept()`/`accept4()` create a child socket and a new descriptor;
listeners remain open.  `shutdown(SHUT_WR)` sends FIN and still permits reads.

## 6. Linux socket ABI

The i386 syscall surface is implemented in `net/socket.c` and dispatched from
`kernel/syscall.c`:

| Number(s) | Calls |
| --- | --- |
| 102 | legacy `socketcall` with the six-word argument vector |
| 359 | `socket` |
| 360 | `socketpair` (returns `-EOPNOTSUPP`) |
| 361–364 | `bind`, `connect`, `listen`, `accept4` |
| 365–368 | `getsockopt`, `setsockopt`, `getsockname`, `getpeername` |
| 369–373 | `sendto`, `sendmsg`, `recvfrom`, `recvmsg`, `shutdown` |
| 337, 345 | `recvmmsg`, `sendmmsg` (dispatch to `-ENOSYS`) |

`socketcall` numbers 1–18 are mapped to the same handlers; `socketpair`,
`recvmmsg` and `sendmmsg` remain unimplemented in that path as well.

Address families and types:

- `AF_INET` is supported.
- `SOCK_STREAM` with protocol 0/`IPPROTO_TCP` is TCP.
- `SOCK_DGRAM` with protocol 0/`IPPROTO_UDP` is UDP.
- `SOCK_RAW` with `IPPROTO_ICMP` requires effective uid 0 (root/CAP_NET_RAW
  equivalent) and implements ping-style sockets.
- `AF_INET6`, `AF_UNIX`, `AF_PACKET` and other families return
  `-EAFNOSUPPORT` (or `-EPROTONOSUPPORT` for unsupported type/protocol pairs).

The Linux i386 structures are 32-bit layouts: `sockaddr_in` is 16 bytes,
`ifreq` is 32 bytes, the `ifconf` pair is 8 bytes, the `msghdr` has six fields
ending in `msg_flags`, and `iovec` entries are pointer/length pairs.
`socket()` honors `SOCK_CLOEXEC` and `SOCK_NONBLOCK`; `accept4()` honors the
same flags.  `fcntl(F_SETFL, O_NONBLOCK)` changes blocking behavior for
`socketcall` and direct syscalls through the shared open-file description.
`dup`/`dup2`/`dup3`/fork share the socket object.

Supported socket options are:

- `SOL_SOCKET`: `SO_REUSEADDR`/`SO_REUSEPORT` (recorded), `SO_BROADCAST`,
  `SO_RCVBUF`, `SO_SNDBUF`, `SO_KEEPALIVE`, `SO_DEBUG`, `SO_DONTROUTE`,
  `SO_OOBINLINE`, `SO_NO_CHECK`, `SO_LINGER`, `SO_RCVTIMEO`/`SO_SNDTIMEO`,
  `SO_BINDTODEVICE`, `SO_PRIORITY`; `SO_ERROR`, `SO_TYPE`, `SO_DOMAIN`,
  `SO_PROTOCOL` and the buffer/address flags are readable.  Timeouts are
  accepted but not enforced by the socket wait loops.
- `IPPROTO_IP`: `IP_TOS`, `IP_TTL`, `IP_OPTIONS`, `IP_HDRINCL` and multicast
  options are accepted as no-ops; TTL/TOS gets return 64/0.
- `IPPROTO_TCP`: `TCP_NODELAY` (recorded), `TCP_MAXSEG`, `TCP_KEEPIDLE`,
  `TCP_KEEPINTVL` and `TCP_KEEPCNT` (accepted as no-ops).
- `SOL_PACKET` options are accepted as no-ops although packet sockets are not
  available.

Message flags `MSG_DONTWAIT`, `MSG_PEEK`, `MSG_WAITALL` (accepted but not used
to extend a blocking read) and `MSG_TRUNC` reporting are handled where
applicable; ancillary control data is not transferred.

Network ioctls supported on an `AF_INET` socket are `SIOCGIFCONF`,
`SIOCGIFINDEX`, `SIOCGIFHWADDR`, `SIOCGIFADDR`, `SIOCGIFNETMASK`,
`SIOCGIFBRDADDR`, `SIOCGIFDSTADDR`, `SIOCGIFFLAGS`, `SIOCGIFMTU`, and the
root-only setters `SIOCSIFADDR`, `SIOCSIFNETMASK`, `SIOCSIFFLAGS`,
`SIOCSIFMTU`.  The `ifconfig` applet uses these and prints `eth0` and `lo`.
Netlink/rtnetlink (`ip`, route/neigh dump), `SIOCADDRT`/`SIOCDELRT`, packet
mmap and ethtool ioctls are not implemented.

Socket descriptors are ordinary VFS open files.  `read`/`write`, `recv`/`send`,
`poll`/`select` (through the timer-driven `select_wq`), `close`, `dup*`, `fork`,
`fcntl` status flags and `ioctl` all see the same socket object.  `lseek()` on
a socket returns `-ESPIPE`.  `fstat()` on a socket does not report a full
Linux `S_IFSOCK` inode yet.

## 7. DHCP and DNS

DHCPv4 is a kernel client for the first Ethernet interface.  `rtl8139_init()`
starts it immediately after registering the IRQ.  The client broadcasts a
BOOTREQUEST DHCPDISCOVER with a broadcast reply flag, records the offered
address, server ID, subnet mask, router and DNS server, then sends DHCPREQUEST
and applies the ACK.  Options 1 (netmask), 3 (router), 6 (DNS), 51 (lease) and
54 (server ID) are parsed.  NAK restarts discovery.  DISCOVER/REQUEST are
retried from the 100 Hz timer tick.  If no server answers after eight one-second
attempts, the client applies the deterministic QEMU SLIRP fallback
`10.0.2.15/24`, gateway `10.0.2.2`, DNS `10.0.2.3` so a QEMU user-net boot still
has a usable network.  Lease renewal/T1/T2 and unicast server-ID routing are
not implemented; a lease is used until the interface is reset.

DNS itself is the normal Linux model: userspace uses libc's resolver over UDP
sockets.  The image seeds `/etc/resolv.conf` with `nameserver 10.0.2.3` (the
QEMU SLIRP DNS forwarder) and `/etc/hosts` with localhost/Scepter entries, so
BusyBox `nslookup` and `wget` resolve names through the new UDP/TCP stack.
The address learned from DHCP option 6 is stored on `net_iface_t.dns` for
kernel diagnostics; a generic userland DHCP client that rewrites
`/etc/resolv.conf` is not present.  Change the seeded file if a non-QEMU DHCP
server supplies a different resolver.

The kernel DHCP client owns UDP port 68.  BusyBox `udhcpc`/`DHCPCD` are not
usable because `AF_PACKET` raw packet sockets and netdevice route ioctls are
not implemented; `ifconfig` is usable through the socket ioctls above.

## 8. Initialization and timer integration

`kernel_main()` calls `net_init()` before `rtl8139_init()`.  `net_init()`
initializes the packet pool, socket table and loopback interface.  The NIC
driver then registers `eth0` and calls `net_dhcp_start()`.  CPU interrupts are
still disabled at this point, so the offered DHCP reply is processed after the
scheduler enables interrupts.

`kernel/timer.c` calls `net_timer_tick()` from every scheduler tick.  That
function drives DHCP retry, TCP retransmission/state timeouts, TIME_WAIT expiry
and orphaned socket cleanup.  Socket waiters are woken through the existing
VFS select/poll wait queue; a blocking `recvfrom`, `connect` or `send` is
rechecked on every wakeup and returns `-EINTR` when a signal is pending.

## 9. Validation

The networking build is exercised with the normal QEMU user-net device:

```sh
make image INITRAMFS=build/initramfs.cpio.gz CMDLINE=console=ttyS0
# or simply: make run HEADLESS=1 TIMEOUT=20 SERIAL_CONSOLE=1
```

Useful serial-console checks (QEMU user networking defaults):

```text
ifconfig
ping -c 2 10.0.2.2
nslookup example.com
wget -O- http://10.0.2.2:18080/hello.txt
```

The last command needs an HTTP server on the WSL host listening on
`127.0.0.1:18080`; for example `python3 -m http.server 18080 --bind 127.0.0.1`.
QEMU exposes the host loopback through its `10.0.2.2` gateway.

Observed on the validation boot:

- DHCP: `eth0 bound ip=10.0.2.15 mask=255.255.255.0 gw=10.0.2.2 dns=10.0.2.3`.
- `ifconfig`: `eth0` and `lo` with the DHCP address and loopback configuration.
- `ping -c 1`/`ping -c 2 10.0.2.2`: echo replies from the QEMU gateway.
- `nslookup example.com`: authoritative-looking DNS answers from `10.0.2.3`.
- `wget -O- http://10.0.2.2:18080/hello.txt`: HTTP 200 and the complete body
  through the TCP client path.

Two implementation details found during these tests are worth knowing:

- Clang 22 can cache the old `ptr_to_globals` pointer across BusyBox's inline
  `SET_PTR_TO_GLOBALS(xzalloc(...))`.  The copied BusyBox build tree is patched
  by `tools/build_busybox.sh` to use `XZALLOC_CONST_PTR` for all affected
  applets, so `wget` and other large applets initialize their globals correctly.
- `sigreturn` must restore the saved `EAX` (including negative values such as
  `-EINTR`) without treating it as a restore error; the signal path now
  preserves it, which lets periodic ping work.

## 10. Source map

| File | Responsibility |
| --- | --- |
| `include/net/net.h` | interface model, core/checksum/routing declarations |
| `include/net/socket.h` | Linux i386 socket ABI structs, constants, socket state and syscall prototypes |
| `net/net.c` | interfaces, packet pool, timer dispatch, checksum helpers |
| `net/arp.c` | ARP cache, replies, pending frames |
| `net/ipv4.c` | routing, IPv4 RX/TX, protocol demux |
| `net/icmp.c` | echo responder, raw ICMP delivery |
| `net/udp.c` | UDP RX, DHCP-port interception |
| `net/dhcp.c` | DHCPv4 client and retries |
| `net/tcp.c` | TCP state machine, timers, ACK/FIN/RST handling |
| `net/socket.c` | socket objects, syscalls, VFS/read/write/poll/ioctl bridge |
| `net/loopback.c` | loopback interface |
| `driver/net/rtl8139.c` | PCI RTL8139 NIC |
| `tools/build_busybox.sh` | BusyBox Clang pointer-init workaround in copied source |
| `tools/mkusers.sh` | `/etc/resolv.conf` and `/etc/hosts` seeds |
