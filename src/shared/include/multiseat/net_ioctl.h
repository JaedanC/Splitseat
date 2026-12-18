/* MultiseatNet: per-seat network addresses (a WFP callout driver), shared by the driver and the
 * service. C, so the driver can include it.
 *
 * The driver registers four callouts (bind and connect redirect, IPv4 and IPv6) and nothing else.
 * The service adds, in a dynamic WFP session that ends with it, one provider context per seat
 * (MSNET_SEAT_CONTEXT: the seat's IPv4 address) and per seat one filter per callout layer whose
 * condition is the seat account's SID (FWPM_CONDITION_ALE_USER_ID). Windows matches the account;
 * the callout only reads the filter's context and moves the socket onto that address:
 *   - bind to 0.0.0.0 (any address), or to another address in the seat's subnet (a game that
 *     picks "the PC's LAN address" itself) -> the seat's address, so servers of two seats can use
 *     the same port, and UDP is sent from it;
 *   - TCP connections whose source Windows picked in that subnet (or none yet) -> from the seat's
 *     address. A TCP client socket (bound to "any address, any port", or not at all) is left
 *     unbound until it connects, so it can still reach 127.0.0.1.
 * Not moved: loopback (127.x, ::1), connections to the PC's own addresses (other seats' servers;
 * they stay inside Windows and keep the PC's address), and addresses in other subnets (VPNs such
 * as ZeroTier or Hamachi).
 *
 * localhost per seat: a server moved onto the seat's address is no longer on 127.0.0.1. The driver
 * remembers each port it moved a server onto (per seat and protocol, until the socket closes:
 * the resource-release callouts), and a connection or datagram from the same seat to 127.x on
 * such a port goes to the seat's address instead. So in every seat "localhost" reaches that
 * seat's own servers; other loopback ports (local services, Steam's, ...) are left alone.
 * Windows wants such a redirect marked with our redirect handle and the server's process ID, and
 * picks its source itself. Not covered: unconnected UDP sendto to 127.x, which Windows refuses
 * before WFP sees it (the socket is on the seat's address); and ::1.
 *
 * IPv6: IPv4 connections of dual-stack sockets (to ::ffff:a.b.c.d) are always sent from the
 * seat's address (as ::ffff:<seat>); real IPv6 keeps the PC's IPv6 address. With
 * MSNET_FLAG_DUAL_STACK, IPv6 sockets bound to "any" ([::]) are also bound to ::ffff:<seat>, so
 * dual-stack servers (Java, .NET DualMode, Godot) of two seats can share a port. That is opt-in:
 * WFP cannot tell a dual-stack socket from an IPv6-only one, and an IPv6-only socket cannot bind
 * an IPv4-mapped address (WSAEADDRNOTAVAIL; VM-tested 2026-12-14).
 *
 * The control device (admin only) reports how many sockets were moved per seat. */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#include <windows.h>
#include <winioctl.h>
#endif
#include <guiddef.h>

#define MSNET_SERVICE_NAME L"MultiseatNet"
#define MSNET_DEVICE_NAME L"\\Device\\MultiseatNet"
#define MSNET_DOS_NAME L"\\DosDevices\\MultiseatNet"
#define MSNET_USER_PATH L"\\\\.\\MultiseatNet"

#define MSNET_MAX_SEATS 33 /* = kMaxSeats */
#define MSNET_MAX_LOCAL 32 /* the PC's own IPv4 addresses passed to the driver */

/* Callouts (FwpsCalloutRegister in the driver, FwpmCalloutAdd in the service). */
/* {6B0F4C1E-2A8D-4C55-9E1B-5D3A7F20C101} */
DEFINE_GUID(MSNET_CALLOUT_BIND_V4, 0x6b0f4c1e, 0x2a8d, 0x4c55, 0x9e, 0x1b, 0x5d, 0x3a, 0x7f, 0x20, 0xc1, 0x01);
/* {6B0F4C1E-2A8D-4C55-9E1B-5D3A7F20C102} */
DEFINE_GUID(MSNET_CALLOUT_BIND_V6, 0x6b0f4c1e, 0x2a8d, 0x4c55, 0x9e, 0x1b, 0x5d, 0x3a, 0x7f, 0x20, 0xc1, 0x02);
/* {6B0F4C1E-2A8D-4C55-9E1B-5D3A7F20C103} */
DEFINE_GUID(MSNET_CALLOUT_CONNECT_V4, 0x6b0f4c1e, 0x2a8d, 0x4c55, 0x9e, 0x1b, 0x5d, 0x3a, 0x7f, 0x20, 0xc1, 0x03);
/* {6B0F4C1E-2A8D-4C55-9E1B-5D3A7F20C104} */
DEFINE_GUID(MSNET_CALLOUT_CONNECT_V6, 0x6b0f4c1e, 0x2a8d, 0x4c55, 0x9e, 0x1b, 0x5d, 0x3a, 0x7f, 0x20, 0xc1, 0x04);
/* Sockets closing (their ports are forgotten). */
/* {6B0F4C1E-2A8D-4C55-9E1B-5D3A7F20C105} */
DEFINE_GUID(MSNET_CALLOUT_RELEASE_V4, 0x6b0f4c1e, 0x2a8d, 0x4c55, 0x9e, 0x1b, 0x5d, 0x3a, 0x7f, 0x20, 0xc1, 0x05);
/* {6B0F4C1E-2A8D-4C55-9E1B-5D3A7F20C106} */
DEFINE_GUID(MSNET_CALLOUT_RELEASE_V6, 0x6b0f4c1e, 0x2a8d, 0x4c55, 0x9e, 0x1b, 0x5d, 0x3a, 0x7f, 0x20, 0xc1, 0x06);
/* The service's provider and sublayer. */
/* {6B0F4C1E-2A8D-4C55-9E1B-5D3A7F20C1F0} */
DEFINE_GUID(MSNET_PROVIDER, 0x6b0f4c1e, 0x2a8d, 0x4c55, 0x9e, 0x1b, 0x5d, 0x3a, 0x7f, 0x20, 0xc1, 0xf0);
/* {6B0F4C1E-2A8D-4C55-9E1B-5D3A7F20C1F1} */
DEFINE_GUID(MSNET_SUBLAYER, 0x6b0f4c1e, 0x2a8d, 0x4c55, 0x9e, 0x1b, 0x5d, 0x3a, 0x7f, 0x20, 0xc1, 0xf1);

#define MSNET_CONTEXT_MAGIC 0x544E534Du /* 'MSNT' */
#define MSNET_FLAG_DUAL_STACK 0x1u       /* also move IPv6 "any" binds onto ::ffff:<seat IPv4> (opt-in) */

/* A filter's provider context (FWPM_GENERAL_CONTEXT data). */
typedef struct _MSNET_SEAT_CONTEXT {
    ULONG Magic;
    ULONG Seat;  /* 0-based seat index (counters) */
    ULONG Ipv4;  /* the seat's address, network byte order */
    ULONG Mask;  /* its subnet mask, network byte order */
    ULONG Flags; /* MSNET_FLAG_* */
    ULONG LocalCount;             /* the PC's own IPv4 addresses (net order): connections to them */
    ULONG Local[MSNET_MAX_LOCAL]; /* stay inside Windows and keep their source */
} MSNET_SEAT_CONTEXT;

typedef struct _MSNET_SEAT_STATS {
    LONG Binds;      /* binds moved onto the seat's address */
    LONG Connects;   /* connections / first datagrams sent from it */
    LONG Errors;     /* could not change one */
    LONG LastStatus; /* NTSTATUS of the last error */
    LONG Localhost;  /* connections to 127.x sent to the seat's own server (also in Connects) */
    LONG Ports;      /* the seat's server ports the driver remembers now */
} MSNET_SEAT_STATS;

typedef struct _MSNET_STATS {
    ULONG Version; /* MSNET_VERSION */
    MSNET_SEAT_STATS Seats[MSNET_MAX_SEATS];
} MSNET_STATS;

#define MSNET_VERSION 3

#define MSNET_IOCTL(fn) CTL_CODE(FILE_DEVICE_NETWORK, 0x900 + (fn), METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_MSNET_GET_STATS   MSNET_IOCTL(1) /* out: MSNET_STATS */
#define IOCTL_MSNET_RESET_STATS MSNET_IOCTL(2)
