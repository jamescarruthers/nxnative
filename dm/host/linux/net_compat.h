// Linux / Android compat (dm/host/linux) for the host's networking: hle_net_backend.c and hle_ldn.c include it under #ifndef __APPLE__. Each helper stands for a Darwin
// socket facility those files use, with the Linux mechanism that gives the same result, and says where the two differ. Apple builds never see this file.
#pragma once
#ifdef __APPLE__
#error "dm/host/linux is for Linux and Android builds only"
#endif
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// The loopback interface: Darwin's lo0 is Linux's lo
#define DM_NET_LOOPBACK_IF "lo"

// Darwin's IP_BOUND_IF (an interface index for the socket's traffic; 0 clears it). Linux has three candidates:
//   - IP_UNICAST_IF (Linux 3.4, no privilege; the index in network byte order, as Windows defines it): unicast egress of UDP (and of TCP and raw sockets from Linux 6.0)
//     leaves by that interface. It does not filter what arrives; hle_net_backend.c and hle_ldn.c already admit inbound datagrams by IP_PKTINFO's arrival interface and
//     accepted connections by their endpoints, so LAN isolation holds without the kernel's inbound filter. Before 6.0 a TCP connect is not pinned, but its destination is
//     an on-link peer of that interface (net_peer_interface), so the connected route takes it there anyway, and IP_TTL=1 keeps it on the link.
//   - SO_BINDTODEVICE / SO_BINDTOIFINDEX: Darwin's exact semantics (inbound and outbound), but an unprivileged process may only bind a socket that is not bound yet, and only
//     from Linux 5.7: a socket's scope changes (bind, connect, a disconnect) would fail with EPERM in an Android app.
//   - IP_PKTINFO on each sendmsg: already used for UDP output (net_udp_output, ldn_send_udp); it cannot pin TCP.
// So IP_UNICAST_IF first. A kernel or emulator without it (ENOPROTOOPT: qemu-user 8.2 does not translate the option) gets SO_BINDTODEVICE, which needs CAP_NET_RAW to change
// or clear a binding: with it the socket has Darwin's full IP_BOUND_IF semantics. A socket already bound to that interface is left as it is: a connection accept() returns
// inherits its listener's binding, and binding it again, even to the same interface, is EPERM without CAP_NET_RAW (the listener's binding is read back with
// SO_BINDTOIFINDEX, which qemu-user passes through; its SO_BINDTODEVICE read is EINVAL)
#ifndef SO_BINDTOIFINDEX
#define SO_BINDTOIFINDEX 62
#endif
static inline int dm_net_bind_interface(int fd, unsigned index) {
    uint32_t value = htonl(index);
    if (!setsockopt(fd, IPPROTO_IP, IP_UNICAST_IF, &value, sizeof value)) return 0;
    if (errno != ENOPROTOOPT) return -1;
    int bound = -1; socklen_t bl = sizeof bound;
    if (!getsockopt(fd, SOL_SOCKET, SO_BINDTOIFINDEX, &bound, &bl) && bl == sizeof bound && bound == (int)index) return 0;
    char name[IF_NAMESIZE] = {0};
    if (index && !if_indextoname(index, name)) return -1;
    return setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, name, index ? (socklen_t)strlen(name) + 1 : 0);
}

// Interfaces that are no LAN, by name, beside the flags check (up, running, broadcast, not loopback or point-to-point) the callers make: Darwin's cellular (pdp_ip),
// tunnels (utun, ipsec) and peer-to-peer links (awdl, llw) on Apple; on Linux / Android the cellular data links (rmnet*, rmnet_data*, ccmni* on MediaTek, v4-* for 464xlat's
// CLAT, seth_lte* on Unisoc), tunnels and VPNs (tun*, tap*, wg*, ipsec*, ip6tnl*, sit*, gre*), and container / virtual bridges (docker*, veth*, virbr*, dummy*). Wi-Fi Direct
// (p2p-*) is a link of its own, as awdl is on Apple, and is left out too
static inline int dm_net_linux_lan_name(const char *name) {
    static const char *const no[] = {"rmnet", "ccmni", "v4-", "seth_lte", "tun", "tap", "wg", "ipsec", "ip6tnl", "sit", "gre", "docker", "veth", "virbr", "dummy", "p2p"};
    if (!name) return 0;
    for (size_t i = 0; i < sizeof no / sizeof no[0]; i++) if (!strncmp(name, no[i], strlen(no[i]))) return 0;
    return 1;
}

// Darwin's disconnectx(fd, SAE_ASSOCID_ANY, SAE_CONNID_ANY) on a UDP socket: drop the peer, keep the local port, clear the source address. Linux's disconnect is connect()
// with AF_UNSPEC; it clears the source too, but also gives the port back when the socket's port came from an implicit bind (a connect or send on an unbound socket), so the
// port is taken again here, on the wildcard address. -1 with errno set on failure.
static inline int dm_net_udp_disconnect(int fd) {
    struct sockaddr_in before = {0};
    socklen_t n = sizeof before;
    if (getsockname(fd, (struct sockaddr *)&before, &n) < 0) return -1;
    struct sockaddr unspec = {.sa_family = AF_UNSPEC};
    if (connect(fd, &unspec, sizeof unspec) < 0) return -1;
    struct sockaddr_in after = {0};
    n = sizeof after;
    if (getsockname(fd, (struct sockaddr *)&after, &n) < 0) return -1;
    if (after.sin_port || !before.sin_port) return 0;
    struct sockaddr_in again = {.sin_family = AF_INET, .sin_port = before.sin_port, .sin_addr.s_addr = htonl(INADDR_ANY)};
    return bind(fd, (const struct sockaddr *)&again, sizeof again);
}

// Darwin's TCP_CONNECTION_INFO state for a connecting socket, from Linux's TCP_INFO. The states differ in number: Darwin's (BSD's) TCPS_CLOSED 0, SYN_SENT 2, SYN_RECEIVED 3;
// Linux's TCP_ESTABLISHED 1, TCP_SYN_SENT 2, TCP_SYN_RECV 3, TCP_CLOSE 7. Returns 0 (closed), 2 (SYN sent), 3 (SYN received) or 4 (any other: connected or closing), as BSD
// numbers, or -1 with errno set
static inline int dm_net_tcp_bsd_state(int fd) {
    struct tcp_info info;
    socklen_t n = sizeof info;
    if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &n) < 0) return -1;
    switch (info.tcpi_state) {
        case 7: return 0;    // TCP_CLOSE
        case 2: return 2;    // TCP_SYN_SENT
        case 3: return 3;    // TCP_SYN_RECV
        default: return 4;
    }
}
