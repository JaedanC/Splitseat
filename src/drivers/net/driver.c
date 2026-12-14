/* MultiseatNet: each seat's sockets on the seat's own network address (design notes, milestone 9).
 *
 * The WFP callout that replaces ForceBindIP: no DLL is injected into games. The driver registers
 * bind-redirect and connect-redirect callouts for IPv4 and IPv6 and keeps per-seat counters; which
 * sockets belong to which seat, and the seat's address, come from the filters the Multiseat
 * service adds (one per seat and layer, matched by the seat account's SID, with the address in
 * the filter's provider context). See multiseat/net_ioctl.h for the rules.
 *
 * Without filters the callouts are never called, so the driver is inert while Multiseat is off.
 * It is a non-PnP kernel service (demand start; the service starts it). */
#include <ntddk.h>
#include <wdf.h>
#include <wdmsec.h>

#pragma warning(push)
#pragma warning(disable : 4201) /* nameless struct/union in the NDIS / WFP headers */
#define NDIS630 1
#include <ndis.h>
#include <fwpsk.h>
#pragma warning(pop)
#include <fwpmk.h>
#include <ws2ipdef.h>

#include <initguid.h>
#include <multiseat/net_ioctl.h>

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_UNLOAD MsnetEvtUnload;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL MsnetEvtIoctl;

#define MSNET_CALLOUTS 6

static WDFDEVICE g_Control;
static UINT32 g_CalloutIds[MSNET_CALLOUTS];
static BOOLEAN g_Registered[MSNET_CALLOUTS];
static MSNET_SEAT_STATS g_Stats[MSNET_MAX_SEATS];

/* Ports seats' servers were moved onto (localhost per seat, see net_ioctl.h). Counted, since
 * several sockets may share a port (SO_REUSEADDR). Under g_PortLock (any IRQL <= DISPATCH). */
#define MSNET_MAX_PORTS 1024
typedef struct _MSNET_PORT {
    LONG Count;   /* 0 = free slot */
    UCHAR Seat;
    UCHAR Proto;  /* IPPROTO_TCP / IPPROTO_UDP */
    USHORT Port;  /* host order */
    UINT64 Pid;   /* the server's process (Windows wants it for a redirect to a local server) */
} MSNET_PORT;
static MSNET_PORT g_Ports[MSNET_MAX_PORTS];
static KSPIN_LOCK g_PortLock;

static MSNET_PORT* PortFindLocked(ULONG seat, UCHAR proto, USHORT port)
{
    int i;
    for (i = 0; i < MSNET_MAX_PORTS; ++i)
        if (g_Ports[i].Count && g_Ports[i].Seat == seat && g_Ports[i].Proto == proto && g_Ports[i].Port == port) return &g_Ports[i];
    return NULL;
}
static VOID PortAdd(ULONG seat, UCHAR proto, USHORT port, UINT64 pid)
{
    KIRQL irql;
    MSNET_PORT* p;
    int i;
    if (!port) return;
    KeAcquireSpinLock(&g_PortLock, &irql);
    p = PortFindLocked(seat, proto, port);
    for (i = 0; !p && i < MSNET_MAX_PORTS; ++i)
        if (!g_Ports[i].Count) { p = &g_Ports[i]; p->Seat = (UCHAR)seat; p->Proto = proto; p->Port = port; InterlockedIncrement(&g_Stats[seat].Ports); }
    if (p) { ++p->Count; p->Pid = pid; } /* table full: that port just has no localhost */
    KeReleaseSpinLock(&g_PortLock, irql);
}
static VOID PortRemove(ULONG seat, UCHAR proto, USHORT port)
{
    KIRQL irql;
    MSNET_PORT* p;
    KeAcquireSpinLock(&g_PortLock, &irql);
    p = PortFindLocked(seat, proto, port);
    if (p && --p->Count == 0) InterlockedDecrement(&g_Stats[seat].Ports);
    KeReleaseSpinLock(&g_PortLock, irql);
}
/* The seat's server process on that port, 0 = the seat has no server there. */
static UINT64 PortServer(ULONG seat, UCHAR proto, USHORT port)
{
    KIRQL irql;
    MSNET_PORT* p;
    UINT64 pid = 0;
    KeAcquireSpinLock(&g_PortLock, &irql);
    p = PortFindLocked(seat, proto, port);
    if (p) pid = p->Pid ? p->Pid : (UINT64)-1;
    KeReleaseSpinLock(&g_PortLock, irql);
    return pid;
}

/* Our redirect handle: marks connections we redirected, so a reclassify is recognised. */
static HANDLE g_RedirectHandle;

static UINT64 MetaPid(_In_ const FWPS_INCOMING_METADATA_VALUES0* meta)
{
    return FWPS_IS_METADATA_FIELD_PRESENT(meta, FWPS_METADATA_FIELD_PROCESS_ID) ? meta->processId : 0;
}

/* ------------------------------------------------------------------ helpers */

/* The seat's settings from the filter that matched (NULL if it has none or a bad one). */
static const MSNET_SEAT_CONTEXT* MsnetSeat(_In_ const FWPS_FILTER2* filter)
{
    const FWPM_PROVIDER_CONTEXT2* pc = filter->providerContext;
    const MSNET_SEAT_CONTEXT* ctx;
    if (!pc || pc->type != FWPM_GENERAL_CONTEXT || !pc->dataBuffer || !pc->dataBuffer->data ||
        pc->dataBuffer->size < sizeof(MSNET_SEAT_CONTEXT))
        return NULL;
    ctx = (const MSNET_SEAT_CONTEXT*)pc->dataBuffer->data;
    if (ctx->Magic != MSNET_CONTEXT_MAGIC || ctx->Seat >= MSNET_MAX_SEATS || ctx->Ipv4 == 0) return NULL;
    return ctx;
}

/* Network-order IPv4 helpers. */
static BOOLEAN IsLoopback4(ULONG net) { return ((const UCHAR*)&net)[0] == 127; }
static BOOLEAN InSeatSubnet(ULONG net, _In_ const MSNET_SEAT_CONTEXT* seat)
{
    return (net & seat->Mask) == (seat->Ipv4 & seat->Mask);
}
/* The local IPv4 address of a bind or connect Windows has (net order) is one to move: none yet,
 * or another address in the seat's subnet. */
static BOOLEAN ShouldMove4(ULONG local, _In_ const MSNET_SEAT_CONTEXT* seat)
{
    if (local == seat->Ipv4 || IsLoopback4(local)) return FALSE;
    return local == 0 || InSeatSubnet(local, seat);
}

/* IPv6 address bytes: unspecified (::), v4-mapped (::ffff:a.b.c.d). */
static BOOLEAN IsUnspecified6(_In_reads_(16) const UINT8* a)
{
    int i;
    for (i = 0; i < 16; ++i)
        if (a[i]) return FALSE;
    return TRUE;
}
static BOOLEAN IsMapped6(_In_reads_(16) const UINT8* a, _Out_ ULONG* v4)
{
    int i;
    *v4 = 0;
    for (i = 0; i < 10; ++i)
        if (a[i]) return FALSE;
    if (a[10] != 0xff || a[11] != 0xff) return FALSE;
    RtlCopyMemory(v4, a + 12, 4);
    return TRUE;
}

/* A TCP bind to "any address, any port": how client sockets start, and what Windows does itself on
 * a socket's first connect (WFP shows both the same way: no flag marks the implicit one). The
 * destination is not known yet (it may be 127.0.0.1, which needs a loopback source), so these are
 * left to the connect callout, which moves the connection once it knows where it goes.
 * UDP is moved here anyway: Windows picks a UDP socket's source per datagram, and the connect
 * callout cannot change it (VM-tested), so a UDP client only sends from the seat's address if it
 * is bound to it. The cost: such a socket cannot send to 127.0.0.1. */
static BOOLEAN IsTcpClientBind(_In_ const FWPS_INCOMING_VALUES0* in, UINT32 portField, UINT32 protocolField, BOOLEAN unspecified)
{
    const FWP_VALUE0* port = &in->incomingValue[portField].value;
    const FWP_VALUE0* proto = &in->incomingValue[protocolField].value;
    return unspecified && port->type == FWP_UINT16 && port->uint16 == 0 && proto->type == FWP_UINT8 && proto->uint8 == 6;
}

/* A connection to one of this PC's own addresses (another seat's server included) stays inside
 * Windows: its source cannot be changed (connect fails with WSAEACCES; WFP does not flag it as
 * loopback at this layer), so it keeps the PC's. The service lists the PC's addresses. */
static BOOLEAN IsOwnAddress(ULONG net, _In_ const MSNET_SEAT_CONTEXT* seat)
{
    ULONG i;
    if (IsLoopback4(net)) return TRUE;
    for (i = 0; i < seat->LocalCount && i < MSNET_MAX_LOCAL; ++i)
        if (seat->Local[i] == net) return TRUE;
    return FALSE;
}

static UCHAR FixedU8(_In_ const FWPS_INCOMING_VALUES0* in, UINT32 field)
{
    const FWP_VALUE0* v = &in->incomingValue[field].value;
    return v->type == FWP_UINT8 ? v->uint8 : 0;
}
static USHORT FixedU16(_In_ const FWPS_INCOMING_VALUES0* in, UINT32 field)
{
    const FWP_VALUE0* v = &in->incomingValue[field].value;
    return v->type == FWP_UINT16 ? v->uint16 : 0;
}

static ULONG FixedU32(_In_ const FWPS_INCOMING_VALUES0* in, UINT32 field, _Out_ BOOLEAN* ok)
{
    const FWP_VALUE0* v = &in->incomingValue[field].value;
    *ok = v->type == FWP_UINT32;
    return *ok ? RtlUlongByteSwap(v->uint32) : 0; /* WFP gives host order; we compare in net order */
}
static const UINT8* FixedV6(_In_ const FWPS_INCOMING_VALUES0* in, UINT32 field)
{
    const FWP_VALUE0* v = &in->incomingValue[field].value;
    return v->type == FWP_BYTE_ARRAY16_TYPE && v->byteArray16 ? v->byteArray16->byteArray16 : NULL;
}

/* addr := the seat's address (IPv6: as ::ffff:a.b.c.d), keeping the port. */
static NTSTATUS SetSeatAddress(_Inout_ SOCKADDR_STORAGE* addr, _In_ const MSNET_SEAT_CONTEXT* seat, BOOLEAN v6)
{
    if (!v6 && addr->ss_family == AF_INET) {
        ((SOCKADDR_IN*)addr)->sin_addr.s_addr = seat->Ipv4;
    } else if (v6 && addr->ss_family == AF_INET6) {
        UINT8* b = ((SOCKADDR_IN6*)addr)->sin6_addr.u.Byte;
        RtlZeroMemory(b, 10);
        b[10] = 0xff;
        b[11] = 0xff;
        RtlCopyMemory(b + 12, &seat->Ipv4, 4);
    } else {
        return STATUS_NOT_SUPPORTED;
    }
    return STATUS_SUCCESS;
}

/* Puts the seat's address in the request's local address, keeping the port. toSeat (connect
 * only): the remote address too, so a connection to 127.x reaches the seat's own server. */
static BOOLEAN MsnetMove(_In_opt_ const void* classifyContext, _In_ const FWPS_FILTER2* filter,
                         _Inout_ FWPS_CLASSIFY_OUT0* classifyOut, _In_ const MSNET_SEAT_CONTEXT* seat,
                         BOOLEAN connect, BOOLEAN v6, BOOLEAN toSeat, UINT64 serverPid)
{
    UINT64 handle = 0;
    PVOID data = NULL;
    SOCKADDR_STORAGE* local;
    NTSTATUS status;

    if (!classifyContext) return FALSE;
    status = FwpsAcquireClassifyHandle0((void*)classifyContext, 0, &handle);
    if (NT_SUCCESS(status)) {
        status = FwpsAcquireWritableLayerDataPointer0(handle, filter->filterId, 0, &data, classifyOut);
        if (NT_SUCCESS(status)) {
            local = connect ? &((FWPS_CONNECT_REQUEST0*)data)->localAddressAndPort
                            : &((FWPS_BIND_REQUEST0*)data)->localAddressAndPort;
            if (toSeat) {
                /* A redirect to a server on this PC: Windows wants it marked as ours and told which
                 * process will accept it; it picks the source itself (changing it fails). */
                FWPS_CONNECT_REQUEST0* req = (FWPS_CONNECT_REQUEST0*)data;
                status = SetSeatAddress(&req->remoteAddressAndPort, seat, v6);
                req->localRedirectHandle = g_RedirectHandle;
                req->localRedirectTargetPID = (DWORD)(serverPid == (UINT64)-1 ? 0 : serverPid);
            } else {
                status = SetSeatAddress(local, seat, v6);
            }
            /* Applying is what releases the writable copy, changed or not. */
            FwpsApplyModifiedLayerData0(handle, data, 0);
            if (NT_SUCCESS(status)) {
                InterlockedIncrement(connect ? &g_Stats[seat->Seat].Connects : &g_Stats[seat->Seat].Binds);
                if (toSeat) InterlockedIncrement(&g_Stats[seat->Seat].Localhost);
                if (filter->flags & FWPS_FILTER_FLAG_CLEAR_ACTION_RIGHT)
                    classifyOut->rights &= ~FWPS_RIGHT_ACTION_WRITE;
            }
        }
        FwpsReleaseClassifyHandle0(handle);
    }
    if (!NT_SUCCESS(status)) {
        InterlockedIncrement(&g_Stats[seat->Seat].Errors);
        InterlockedExchange(&g_Stats[seat->Seat].LastStatus, status);
        return FALSE;
    }
    return TRUE;
}

/* This connection was already redirected by us (it is classified again after a redirect). */
static BOOLEAN RedirectedByUs(_In_ const FWPS_INCOMING_METADATA_VALUES0* meta)
{
    if (!g_RedirectHandle || !FWPS_IS_METADATA_FIELD_PRESENT(meta, FWPS_METADATA_FIELD_REDIRECT_RECORD_HANDLE)) return FALSE;
    return FwpsQueryConnectionRedirectState0(meta->redirectRecords, g_RedirectHandle, NULL) == FWPS_CONNECTION_REDIRECTED_BY_SELF;
}

/* ------------------------------------------------------------------ callouts
 * All four are inspection callouts: they change where the socket is, never whether it may
 * connect, so the action stays FWP_ACTION_CONTINUE. A seat whose filters match but whose driver
 * is missing therefore keeps the PC's address instead of losing the network. */

static VOID NTAPI MsnetClassifyBindV4(_In_ const FWPS_INCOMING_VALUES0* in, _In_ const FWPS_INCOMING_METADATA_VALUES0* meta,
                                      _Inout_opt_ void* layerData, _In_opt_ const void* classifyContext,
                                      _In_ const FWPS_FILTER2* filter, _In_ UINT64 flowContext, _Inout_ FWPS_CLASSIFY_OUT0* out)
{
    const MSNET_SEAT_CONTEXT* seat = MsnetSeat(filter);
    BOOLEAN ok;
    ULONG local;
    UNREFERENCED_PARAMETER(layerData); UNREFERENCED_PARAMETER(flowContext);
    out->actionType = FWP_ACTION_CONTINUE;
    if (!seat || !(out->rights & FWPS_RIGHT_ACTION_WRITE)) return;
    local = FixedU32(in, FWPS_FIELD_ALE_BIND_REDIRECT_V4_IP_LOCAL_ADDRESS, &ok);
    if (!ok || IsTcpClientBind(in, FWPS_FIELD_ALE_BIND_REDIRECT_V4_IP_LOCAL_PORT, FWPS_FIELD_ALE_BIND_REDIRECT_V4_IP_PROTOCOL, local == 0)) return;
    if (ShouldMove4(local, seat) && MsnetMove(classifyContext, filter, out, seat, FALSE, FALSE, FALSE, 0))
        PortAdd(seat->Seat, FixedU8(in, FWPS_FIELD_ALE_BIND_REDIRECT_V4_IP_PROTOCOL), FixedU16(in, FWPS_FIELD_ALE_BIND_REDIRECT_V4_IP_LOCAL_PORT), MetaPid(meta));
}

static VOID NTAPI MsnetClassifyBindV6(_In_ const FWPS_INCOMING_VALUES0* in, _In_ const FWPS_INCOMING_METADATA_VALUES0* meta,
                                      _Inout_opt_ void* layerData, _In_opt_ const void* classifyContext,
                                      _In_ const FWPS_FILTER2* filter, _In_ UINT64 flowContext, _Inout_ FWPS_CLASSIFY_OUT0* out)
{
    const MSNET_SEAT_CONTEXT* seat = MsnetSeat(filter);
    const UINT8* local;
    ULONG v4;
    UNREFERENCED_PARAMETER(layerData); UNREFERENCED_PARAMETER(flowContext);
    out->actionType = FWP_ACTION_CONTINUE;
    if (!seat || !(seat->Flags & MSNET_FLAG_DUAL_STACK) || !(out->rights & FWPS_RIGHT_ACTION_WRITE)) return;
    local = FixedV6(in, FWPS_FIELD_ALE_BIND_REDIRECT_V6_IP_LOCAL_ADDRESS);
    if (!local || IsTcpClientBind(in, FWPS_FIELD_ALE_BIND_REDIRECT_V6_IP_LOCAL_PORT, FWPS_FIELD_ALE_BIND_REDIRECT_V6_IP_PROTOCOL, IsUnspecified6(local))) return;
    if ((IsUnspecified6(local) || (IsMapped6(local, &v4) && ShouldMove4(v4, seat))) &&
        MsnetMove(classifyContext, filter, out, seat, FALSE, TRUE, FALSE, 0))
        PortAdd(seat->Seat, FixedU8(in, FWPS_FIELD_ALE_BIND_REDIRECT_V6_IP_PROTOCOL), FixedU16(in, FWPS_FIELD_ALE_BIND_REDIRECT_V6_IP_LOCAL_PORT), MetaPid(meta));
}

static VOID NTAPI MsnetClassifyConnectV4(_In_ const FWPS_INCOMING_VALUES0* in, _In_ const FWPS_INCOMING_METADATA_VALUES0* meta,
                                         _Inout_opt_ void* layerData, _In_opt_ const void* classifyContext,
                                         _In_ const FWPS_FILTER2* filter, _In_ UINT64 flowContext, _Inout_ FWPS_CLASSIFY_OUT0* out)
{
    const MSNET_SEAT_CONTEXT* seat = MsnetSeat(filter);
    BOOLEAN ok1, ok2;
    ULONG local, remote;
    UNREFERENCED_PARAMETER(layerData); UNREFERENCED_PARAMETER(flowContext);
    out->actionType = FWP_ACTION_CONTINUE;
    if (!seat || !(out->rights & FWPS_RIGHT_ACTION_WRITE)) return;
    local = FixedU32(in, FWPS_FIELD_ALE_CONNECT_REDIRECT_V4_IP_LOCAL_ADDRESS, &ok1);
    remote = FixedU32(in, FWPS_FIELD_ALE_CONNECT_REDIRECT_V4_IP_REMOTE_ADDRESS, &ok2);
    if (!ok1 || !ok2) return;
    if (IsLoopback4(remote)) {
        /* localhost: to the seat's own server on that port, if the seat has one there. */
        const UINT64 server = PortServer(seat->Seat, FixedU8(in, FWPS_FIELD_ALE_CONNECT_REDIRECT_V4_IP_PROTOCOL),
                                         FixedU16(in, FWPS_FIELD_ALE_CONNECT_REDIRECT_V4_IP_REMOTE_PORT));
        if (server && !RedirectedByUs(meta)) MsnetMove(classifyContext, filter, out, seat, TRUE, FALSE, TRUE, server);
        return;
    }
    if (!IsOwnAddress(remote, seat) && ShouldMove4(local, seat))
        MsnetMove(classifyContext, filter, out, seat, TRUE, FALSE, FALSE, 0);
}

static VOID NTAPI MsnetClassifyConnectV6(_In_ const FWPS_INCOMING_VALUES0* in, _In_ const FWPS_INCOMING_METADATA_VALUES0* meta,
                                         _Inout_opt_ void* layerData, _In_opt_ const void* classifyContext,
                                         _In_ const FWPS_FILTER2* filter, _In_ UINT64 flowContext, _Inout_ FWPS_CLASSIFY_OUT0* out)
{
    const MSNET_SEAT_CONTEXT* seat = MsnetSeat(filter);
    const UINT8* local;
    const UINT8* remote;
    ULONG l4, r4;
    UNREFERENCED_PARAMETER(layerData); UNREFERENCED_PARAMETER(flowContext);
    out->actionType = FWP_ACTION_CONTINUE;
    if (!seat || !(out->rights & FWPS_RIGHT_ACTION_WRITE)) return;
    local = FixedV6(in, FWPS_FIELD_ALE_CONNECT_REDIRECT_V6_IP_LOCAL_ADDRESS);
    remote = FixedV6(in, FWPS_FIELD_ALE_CONNECT_REDIRECT_V6_IP_REMOTE_ADDRESS);
    /* Only IPv4 traffic of a dual-stack socket; real IPv6 keeps the PC's IPv6 address. */
    if (!local || !remote || !IsMapped6(remote, &r4)) return;
    if (IsLoopback4(r4)) { /* ::ffff:127.0.0.1: as IPv4 localhost */
        const UINT64 server = PortServer(seat->Seat, FixedU8(in, FWPS_FIELD_ALE_CONNECT_REDIRECT_V6_IP_PROTOCOL),
                                         FixedU16(in, FWPS_FIELD_ALE_CONNECT_REDIRECT_V6_IP_REMOTE_PORT));
        if (server && !RedirectedByUs(meta)) MsnetMove(classifyContext, filter, out, seat, TRUE, TRUE, TRUE, server);
        return;
    }
    if (IsOwnAddress(r4, seat)) return;
    if (IsUnspecified6(local) || (IsMapped6(local, &l4) && ShouldMove4(l4, seat)))
        MsnetMove(classifyContext, filter, out, seat, TRUE, TRUE, FALSE, 0);
}

/* A socket of the seat closes: forget its port if it was one of the seat's servers. */
static VOID NTAPI MsnetClassifyReleaseV4(_In_ const FWPS_INCOMING_VALUES0* in, _In_ const FWPS_INCOMING_METADATA_VALUES0* meta,
                                         _Inout_opt_ void* layerData, _In_opt_ const void* classifyContext,
                                         _In_ const FWPS_FILTER2* filter, _In_ UINT64 flowContext, _Inout_ FWPS_CLASSIFY_OUT0* out)
{
    const MSNET_SEAT_CONTEXT* seat = MsnetSeat(filter);
    BOOLEAN ok;
    UNREFERENCED_PARAMETER(meta); UNREFERENCED_PARAMETER(layerData); UNREFERENCED_PARAMETER(classifyContext); UNREFERENCED_PARAMETER(flowContext);
    out->actionType = FWP_ACTION_CONTINUE;
    if (seat && FixedU32(in, FWPS_FIELD_ALE_RESOURCE_RELEASE_V4_IP_LOCAL_ADDRESS, &ok) == seat->Ipv4 && ok)
        PortRemove(seat->Seat, FixedU8(in, FWPS_FIELD_ALE_RESOURCE_RELEASE_V4_IP_PROTOCOL),
                   FixedU16(in, FWPS_FIELD_ALE_RESOURCE_RELEASE_V4_IP_LOCAL_PORT));
}

static VOID NTAPI MsnetClassifyReleaseV6(_In_ const FWPS_INCOMING_VALUES0* in, _In_ const FWPS_INCOMING_METADATA_VALUES0* meta,
                                         _Inout_opt_ void* layerData, _In_opt_ const void* classifyContext,
                                         _In_ const FWPS_FILTER2* filter, _In_ UINT64 flowContext, _Inout_ FWPS_CLASSIFY_OUT0* out)
{
    const MSNET_SEAT_CONTEXT* seat = MsnetSeat(filter);
    const UINT8* local;
    ULONG v4;
    UNREFERENCED_PARAMETER(meta); UNREFERENCED_PARAMETER(layerData); UNREFERENCED_PARAMETER(classifyContext); UNREFERENCED_PARAMETER(flowContext);
    out->actionType = FWP_ACTION_CONTINUE;
    local = FixedV6(in, FWPS_FIELD_ALE_RESOURCE_RELEASE_V6_IP_LOCAL_ADDRESS);
    if (seat && local && IsMapped6(local, &v4) && v4 == seat->Ipv4)
        PortRemove(seat->Seat, FixedU8(in, FWPS_FIELD_ALE_RESOURCE_RELEASE_V6_IP_PROTOCOL),
                   FixedU16(in, FWPS_FIELD_ALE_RESOURCE_RELEASE_V6_IP_LOCAL_PORT));
}

/* The service removed a seat's rules (Off, or the seat's address changed): its remembered
 * server ports go too, since no release callout will report their sockets closing now. */
static NTSTATUS NTAPI MsnetNotify(_In_ FWPS_CALLOUT_NOTIFY_TYPE type, _In_ const GUID* filterKey, _Inout_ FWPS_FILTER2* filter)
{
    const MSNET_SEAT_CONTEXT* seat;
    KIRQL irql;
    int i;
    UNREFERENCED_PARAMETER(filterKey);
    if (type != FWPS_CALLOUT_NOTIFY_DELETE_FILTER || !filter || !(seat = MsnetSeat(filter))) return STATUS_SUCCESS;
    KeAcquireSpinLock(&g_PortLock, &irql);
    for (i = 0; i < MSNET_MAX_PORTS; ++i)
        if (g_Ports[i].Count && g_Ports[i].Seat == seat->Seat) g_Ports[i].Count = 0;
    InterlockedExchange(&g_Stats[seat->Seat].Ports, 0);
    KeReleaseSpinLock(&g_PortLock, irql);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ control device */

VOID MsnetEvtIoctl(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, _In_ size_t OutputBufferLength,
                   _In_ size_t InputBufferLength, _In_ ULONG IoControlCode)
{
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR information = 0;
    MSNET_STATS* stats;
    int i;
    UNREFERENCED_PARAMETER(Queue); UNREFERENCED_PARAMETER(OutputBufferLength); UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_MSNET_GET_STATS:
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(MSNET_STATS), (PVOID*)&stats, NULL);
        if (NT_SUCCESS(status)) {
            stats->Version = MSNET_VERSION;
            for (i = 0; i < MSNET_MAX_SEATS; ++i) {
                stats->Seats[i].Binds = InterlockedCompareExchange(&g_Stats[i].Binds, 0, 0);
                stats->Seats[i].Connects = InterlockedCompareExchange(&g_Stats[i].Connects, 0, 0);
                stats->Seats[i].Errors = InterlockedCompareExchange(&g_Stats[i].Errors, 0, 0);
                stats->Seats[i].LastStatus = InterlockedCompareExchange(&g_Stats[i].LastStatus, 0, 0);
                stats->Seats[i].Localhost = InterlockedCompareExchange(&g_Stats[i].Localhost, 0, 0);
                stats->Seats[i].Ports = InterlockedCompareExchange(&g_Stats[i].Ports, 0, 0);
            }
            information = sizeof(MSNET_STATS);
        }
        break;
    case IOCTL_MSNET_RESET_STATS:
        for (i = 0; i < MSNET_MAX_SEATS; ++i) {
            InterlockedExchange(&g_Stats[i].Binds, 0);
            InterlockedExchange(&g_Stats[i].Connects, 0);
            InterlockedExchange(&g_Stats[i].Errors, 0);
            InterlockedExchange(&g_Stats[i].LastStatus, 0);
            InterlockedExchange(&g_Stats[i].Localhost, 0); /* Ports: live, kept */
        }
        status = STATUS_SUCCESS;
        break;
    }
    WdfRequestCompleteWithInformation(Request, status, information);
}

static NTSTATUS MsnetCreateControlDevice(_In_ WDFDRIVER driver)
{
    PWDFDEVICE_INIT init;
    WDF_IO_QUEUE_CONFIG queueConfig;
    NTSTATUS status;
    DECLARE_CONST_UNICODE_STRING(ntName, MSNET_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(dosName, MSNET_DOS_NAME);

    init = WdfControlDeviceInitAllocate(driver, &SDDL_DEVOBJ_SYS_ALL_ADM_ALL);
    if (!init) return STATUS_INSUFFICIENT_RESOURCES;
    status = WdfDeviceInitAssignName(init, &ntName);
    if (!NT_SUCCESS(status)) { WdfDeviceInitFree(init); return status; }
    status = WdfDeviceCreate(&init, WDF_NO_OBJECT_ATTRIBUTES, &g_Control);
    if (!NT_SUCCESS(status)) { if (init) WdfDeviceInitFree(init); return status; }
    status = WdfDeviceCreateSymbolicLink(g_Control, &dosName);
    if (NT_SUCCESS(status)) {
        WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchSequential);
        queueConfig.EvtIoDeviceControl = MsnetEvtIoctl;
        status = WdfIoQueueCreate(g_Control, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    }
    if (!NT_SUCCESS(status)) { WdfObjectDelete(g_Control); g_Control = NULL; return status; }
    WdfControlFinishInitializing(g_Control);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ load / unload */

static VOID MsnetUnregister(VOID)
{
    int i, tries;
    for (i = 0; i < MSNET_CALLOUTS; ++i) {
        if (!g_Registered[i]) continue;
        /* Busy while a classify is running or the service's filters still exist (it stops
         * first, and its WFP session is dynamic, so they go with it). */
        for (tries = 0; tries < 50; ++tries) {
            if (FwpsCalloutUnregisterById0(g_CalloutIds[i]) != STATUS_DEVICE_BUSY) break;
            {
                LARGE_INTEGER delay;
                delay.QuadPart = -100 * 10000LL; /* 100 ms */
                KeDelayExecutionThread(KernelMode, FALSE, &delay);
            }
        }
        g_Registered[i] = FALSE;
    }
}

VOID MsnetEvtUnload(_In_ WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    MsnetUnregister();
    if (g_RedirectHandle) FwpsRedirectHandleDestroy0(g_RedirectHandle);
    g_RedirectHandle = NULL;
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDFDRIVER driver;
    NTSTATUS status;
    FWPS_CALLOUT2 callout;
    int i;
    const GUID* keys[MSNET_CALLOUTS] = { &MSNET_CALLOUT_BIND_V4, &MSNET_CALLOUT_BIND_V6, &MSNET_CALLOUT_CONNECT_V4,
                                         &MSNET_CALLOUT_CONNECT_V6, &MSNET_CALLOUT_RELEASE_V4, &MSNET_CALLOUT_RELEASE_V6 };
    FWPS_CALLOUT_CLASSIFY_FN2 fns[MSNET_CALLOUTS] = { MsnetClassifyBindV4, MsnetClassifyBindV6, MsnetClassifyConnectV4,
                                                      MsnetClassifyConnectV6, MsnetClassifyReleaseV4, MsnetClassifyReleaseV6 };

    RtlZeroMemory(g_Stats, sizeof(g_Stats));
    RtlZeroMemory(g_Ports, sizeof(g_Ports));
    KeInitializeSpinLock(&g_PortLock);
    WDF_DRIVER_CONFIG_INIT(&config, WDF_NO_EVENT_CALLBACK);
    config.DriverInitFlags |= WdfDriverInitNonPnpDriver;
    config.EvtDriverUnload = MsnetEvtUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, &driver);
    if (!NT_SUCCESS(status)) return status;

    status = MsnetCreateControlDevice(driver);
    if (!NT_SUCCESS(status)) return status;
    /* Without it localhost per seat is off; everything else works. */
    if (!NT_SUCCESS(FwpsRedirectHandleCreate0(&MSNET_PROVIDER, 0, &g_RedirectHandle))) g_RedirectHandle = NULL;

    for (i = 0; i < MSNET_CALLOUTS; ++i) {
        RtlZeroMemory(&callout, sizeof(callout));
        callout.calloutKey = *keys[i];
        callout.classifyFn = fns[i];
        callout.notifyFn = MsnetNotify;
        status = FwpsCalloutRegister2(WdfDeviceWdmGetDeviceObject(g_Control), &callout, &g_CalloutIds[i]);
        if (!NT_SUCCESS(status)) {
            MsnetUnregister();
            WdfObjectDelete(g_Control);
            g_Control = NULL;
            return status;
        }
        g_Registered[i] = TRUE;
    }
    return STATUS_SUCCESS;
}
