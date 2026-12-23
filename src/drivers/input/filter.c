/* MultiseatInput: input filter and in-kernel router (design notes milestone 2).
 *
 * Class upper filter for Keyboard and Mouse, listed *before* kbdclass /
 * mouclass so it sits between the port driver (kbdhid, mouhid, i8042prt...)
 * and the class driver: the kbfiltr / moufiltr position. When the class
 * driver connects (IOCTL_INTERNAL_KEYBOARD/MOUSE_CONNECT) we keep its service
 * callback and substitute ours, so every input packet passes through
 * MsinRoute() tagged with the device that produced it. Per device, a route
 * passes it on, drops it, or redirects it into another filtered device's
 * class callback (the input then appears to come from that device).
 *
 * Attaches only to devices whose hardware IDs contain MSIN_ATTACH_MATCH and to
 * the physical devices the service lists (attach_list.h).
 *
 * Service callbacks run at DISPATCH_LEVEL: everything they touch is
 * non-paged, IDs are compared with wcscmp on upper-cased strings, and one spin
 * lock guards the device and route tables. The class callback is invoked while
 * holding it (it never calls back into us); fine for v1's handful of devices. */
#include <ntddk.h>
#include <wdf.h>
#include <wdmsec.h>
#include <ntstrsafe.h>
#include <kbdmou.h>
#include <ntddkbd.h>
#include <ntddmou.h>
#include <initguid.h> /* instantiate DEVPKEY_Device_InstanceId */
#include <devpkey.h>

#include <multiseat/input_ioctl.h>
#include <multiseat/attach_list.h>

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD MsinEvtDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP MsinEvtFilterCleanup;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL MsinEvtInternalIoctl;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL MsinEvtControlIoctl;

typedef struct _MSIN_FILTER_CONTEXT {
    WCHAR InstanceId[MSIN_MAX_ID];   /* upper-cased */
    ULONG Kind;                      /* MSIN_KIND_* (set when the class driver connects) */
    CONNECT_DATA UpperConnect;       /* the class driver's device object and service callback */
    BOOLEAN Connected;
    /* Hotkey state (keyboards; only touched under g_Lock) */
    UCHAR Modifiers;                 /* MSIN_MOD_* held down */
    UCHAR DownSlot;                  /* slot + 1 whose key is down and being swallowed; 0 = none */
    UCHAR DownKey;                   /* its scan code */
    volatile LONG Packets, Passed, Dropped, Redirected, RedirectFailed;
} MSIN_FILTER_CONTEXT, *PMSIN_FILTER_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MSIN_FILTER_CONTEXT, MsinGetContext)

typedef struct _MSIN_ROUTE_SLOT {
    BOOLEAN Used;
    MSIN_ROUTE Route;                /* IDs upper-cased */
} MSIN_ROUTE_SLOT;

static KSPIN_LOCK g_Lock;                                /* g_Devices, g_Routes */
static PMSIN_FILTER_CONTEXT g_Devices[MSIN_MAX_DEVICES];
static MSIN_ROUTE_SLOT g_Routes[MSIN_MAX_ROUTES];

#define MSIN_MOD_LCTRL 0x01
#define MSIN_MOD_RCTRL 0x02
#define MSIN_MOD_LALT  0x04
#define MSIN_MOD_RALT  0x08
#define MSIN_MOD_LSHIFT 0x10
#define MSIN_MOD_RSHIFT 0x20
#define MSIN_MOD_LWIN  0x40
#define MSIN_MOD_RWIN  0x80

static MSIN_HOTKEY g_Hotkeys[MSIN_MAX_HOTKEYS];          /* under g_Lock */
static MSIN_HOTKEY_STATUS g_HotkeyStatus;                /* under g_Lock */

static WDFWAITLOCK g_ControlLock;                        /* g_ControlDevice, g_AttachedCount */
static WDFDEVICE g_ControlDevice;
static ULONG g_AttachedCount;

/* ------------------------------------------------------------------ helpers */

static VOID MsinUpcase(_Inout_updates_z_(cch) PWCHAR s, _In_ size_t cch)
{
    size_t i;
    for (i = 0; i < cch && s[i]; ++i) s[i] = RtlUpcaseUnicodeChar(s[i]);
}

static BOOLEAN MsinMultiSzMatches(_In_reads_bytes_(bytes) const WCHAR* multiSz, _In_ size_t bytes)
{
    WCHAR buf[MSIN_MAX_ID];
    const WCHAR* p = multiSz;
    const WCHAR* end = multiSz + bytes / sizeof(WCHAR);
    while (p < end && *p) {
        size_t len = 0;
        while (p + len < end && p[len]) ++len;
        if (NT_SUCCESS(RtlStringCchCopyNW(buf, MSIN_MAX_ID, p, len))) {
            MsinUpcase(buf, MSIN_MAX_ID);
            if (wcsstr(buf, MSIN_ATTACH_MATCH)) return TRUE;
        }
        p += len + 1;
    }
    return FALSE;
}

/* The device's own route (not a copy). Caller holds g_Lock. */
static const MSIN_ROUTE* MsinFindRouteLocked(_In_z_ const WCHAR* instanceId)
{
    ULONG i;
    for (i = 0; i < MSIN_MAX_ROUTES; ++i)
        if (g_Routes[i].Used && g_Routes[i].Route.Mode != MSIN_MODE_COPY && wcscmp(g_Routes[i].Route.InstanceId, instanceId) == 0)
            return &g_Routes[i].Route;
    return NULL;
}

/* Caller holds g_Lock. */
static PMSIN_FILTER_CONTEXT MsinFindDeviceLocked(_In_z_ const WCHAR* instanceId)
{
    ULONG i;
    for (i = 0; i < MSIN_MAX_DEVICES; ++i)
        if (g_Devices[i] && wcscmp(g_Devices[i]->InstanceId, instanceId) == 0) return g_Devices[i];
    return NULL;
}

static VOID MsinCallClass(_In_ const CONNECT_DATA* cd, _In_ PVOID start, _In_ PVOID end, _Inout_ PULONG consumed)
{
    (*(PSERVICE_CALLBACK_ROUTINE)(ULONG_PTR)cd->ClassService)(cd->ClassDeviceObject, start, end, consumed);
}

/* Held modifiers as MSIN_HOTKEY_MOD_* (either side). */
static ULONG MsinModifierGroups(_In_ UCHAR m)
{
    return ((m & (MSIN_MOD_LCTRL | MSIN_MOD_RCTRL)) ? MSIN_HOTKEY_MOD_CTRL : 0) | ((m & (MSIN_MOD_LALT | MSIN_MOD_RALT)) ? MSIN_HOTKEY_MOD_ALT : 0) |
           ((m & (MSIN_MOD_LSHIFT | MSIN_MOD_RSHIFT)) ? MSIN_HOTKEY_MOD_SHIFT : 0) | ((m & (MSIN_MOD_LWIN | MSIN_MOD_RWIN)) ? MSIN_HOTKEY_MOD_WIN : 0);
}

/* Hotkeys (see input_ioctl.h). TRUE = swallow this packet. *fired: the shortcut went off with
 * this press (it fires on the press, like Alt+Tab: keep the modifiers held and press the key
 * again to fire again). Caller holds g_Lock. */
static BOOLEAN MsinHotkeyFilter(_Inout_ PMSIN_FILTER_CONTEXT src, _In_ const KEYBOARD_INPUT_DATA* k, _Out_ PBOOLEAN fired)
{
    *fired = FALSE;
    const BOOLEAN up = (k->Flags & KEY_BREAK) != 0, e0 = (k->Flags & KEY_E0) != 0;
    BOOLEAN swallow = FALSE;
    UCHAR bit = 0;
    ULONG i;

    if (k->Flags & KEY_E1) return FALSE; /* Pause: E1 1D 45, not Ctrl */
    if (k->MakeCode == 0x1D) bit = e0 ? MSIN_MOD_RCTRL : MSIN_MOD_LCTRL;
    else if (k->MakeCode == 0x38) bit = e0 ? MSIN_MOD_RALT : MSIN_MOD_LALT;
    else if (k->MakeCode == 0x2A && !e0) bit = MSIN_MOD_LSHIFT; /* E0 2A is a "fake shift" around navigation keys */
    else if (k->MakeCode == 0x36 && !e0) bit = MSIN_MOD_RSHIFT;
    else if (k->MakeCode == 0x5B && e0) bit = MSIN_MOD_LWIN;
    else if (k->MakeCode == 0x5C && e0) bit = MSIN_MOD_RWIN;
    if (bit) {
        if (up) src->Modifiers &= (UCHAR)~bit;
        else src->Modifiers |= bit;
    } else if (!up) {
        if (src->DownSlot && k->MakeCode == src->DownKey) {
            swallow = TRUE; /* auto-repeat */
        } else if (!src->DownSlot) {
            const ULONG held = MsinModifierGroups(src->Modifiers);
            for (i = 0; i < MSIN_MAX_HOTKEYS; ++i)
                if (g_Hotkeys[i].Enabled && g_Hotkeys[i].MakeCode == k->MakeCode && g_Hotkeys[i].Modifiers == held) {
                    src->DownSlot = (UCHAR)(i + 1);
                    src->DownKey = (UCHAR)k->MakeCode;
                    swallow = TRUE;
                    *fired = TRUE;
                    ++g_HotkeyStatus.Count[i];
                    RtlCopyMemory(g_HotkeyStatus.LastInstanceId[i], src->InstanceId, sizeof(g_HotkeyStatus.LastInstanceId[i]));
                    break;
                }
        }
    } else if (src->DownSlot && k->MakeCode == src->DownKey) {
        src->DownSlot = 0;
        swallow = TRUE;
    }
    return swallow;
}

/* Releases of the modifiers 'src' holds, for whoever got their presses: sent when a shortcut
 * fires, before the keyboard may move elsewhere, so no key stays stuck down there. The real
 * releases later go wherever the keyboard types by then (a release of a key that is not down
 * is ignored). Returns the number of packets written to 'out' (at most 8). */
static ULONG MsinModifierReleases(_In_ const MSIN_FILTER_CONTEXT* src, _In_ USHORT unitId, _Out_writes_(8) KEYBOARD_INPUT_DATA* out)
{
    static const struct { UCHAR bit; USHORT make; USHORT flags; } kMods[] = {
        { MSIN_MOD_LCTRL, 0x1D, 0 },      { MSIN_MOD_RCTRL, 0x1D, KEY_E0 }, { MSIN_MOD_LALT, 0x38, 0 },      { MSIN_MOD_RALT, 0x38, KEY_E0 },
        { MSIN_MOD_LSHIFT, 0x2A, 0 },     { MSIN_MOD_RSHIFT, 0x36, 0 },     { MSIN_MOD_LWIN, 0x5B, KEY_E0 }, { MSIN_MOD_RWIN, 0x5C, KEY_E0 },
    };
    ULONG i, n = 0;
    for (i = 0; i < ARRAYSIZE(kMods); ++i) {
        if (!(src->Modifiers & kMods[i].bit)) continue;
        RtlZeroMemory(&out[n], sizeof(out[n]));
        out[n].UnitId = unitId;
        out[n].MakeCode = kMods[i].make;
        out[n].Flags = (USHORT)(KEY_BREAK | kMods[i].flags);
        ++n;
    }
    return n;
}

#define MSIN_MAX_DESTS 40 /* the route's target plus every seat a Broadcast copy can feed */

/* Every class callback 'src' feeds: the route's ('primary', may be NULL) first, then each COPY
 * target that is connected and of the same kind, each at most once. Caller holds g_Lock. */
static ULONG MsinDestsLocked(_In_ PMSIN_FILTER_CONTEXT src, _In_opt_ const CONNECT_DATA* primary,
                             _Out_writes_(MSIN_MAX_DESTS) const CONNECT_DATA** dests)
{
    ULONG n = 0, i, j;
    if (primary) dests[n++] = primary;
    for (i = 0; i < MSIN_MAX_ROUTES && n < MSIN_MAX_DESTS; ++i) {
        const MSIN_ROUTE* r = &g_Routes[i].Route;
        PMSIN_FILTER_CONTEXT target;
        const CONNECT_DATA* cd;
        BOOLEAN dup = FALSE;
        if (!g_Routes[i].Used || r->Mode != MSIN_MODE_COPY || wcscmp(r->InstanceId, src->InstanceId) != 0) continue;
        target = wcscmp(r->TargetInstanceId, src->InstanceId) == 0 ? src : MsinFindDeviceLocked(r->TargetInstanceId);
        if (!target || !target->Connected || target->Kind != src->Kind) continue;
        cd = &target->UpperConnect;
        for (j = 0; j < n; ++j)
            if (dests[j] == cd) dup = TRUE;
        if (!dup) dests[n++] = cd;
    }
    return n;
}

static VOID MsinCallAll(_In_reads_(n) const CONNECT_DATA* const* dests, _In_ ULONG n, _In_ PVOID start, _In_ PVOID end)
{
    ULONG i;
    for (i = 0; i < n; ++i) {
        ULONG took = 0;
        MsinCallClass(dests[i], start, end, &took);
    }
}

/* The routing decision for one batch of packets (DISPATCH_LEVEL). */
static VOID MsinRoute(_In_ PMSIN_FILTER_CONTEXT src, _In_ PVOID start, _In_ PVOID end, _In_ ULONG elementSize, _Inout_ PULONG consumed)
{
    const ULONG count = (ULONG)(((PUCHAR)end - (PUCHAR)start) / elementSize);
    const MSIN_ROUTE* route;
    const CONNECT_DATA* dst = NULL; /* NULL = nobody gets the input */
    const CONNECT_DATA* dests[MSIN_MAX_DESTS];
    ULONG ndests;
    volatile LONG* counter;
    ULONG swallowed = 0;
    KIRQL irql;

    InterlockedAdd(&src->Packets, (LONG)count);
    KeAcquireSpinLock(&g_Lock, &irql);
    route = MsinFindRouteLocked(src->InstanceId);
    if (!route || route->Mode == MSIN_MODE_PASS) {
        dst = &src->UpperConnect;
        counter = &src->Passed;
    } else if (route->Mode == MSIN_MODE_REDIRECT) {
        PMSIN_FILTER_CONTEXT target = MsinFindDeviceLocked(route->TargetInstanceId);
        /* Same kind only: keyboard and mouse packets have different layouts. We call the
         * target's *class* callback, never its filter callback, so routes cannot loop. */
        if (target && target != src && target->Connected && target->Kind == src->Kind) {
            dst = &target->UpperConnect;
            counter = &src->Redirected;
        } else {
            counter = &src->RedirectFailed; /* fail closed: routed input must not leak to the original seat */
        }
    } else {
        counter = &src->Dropped;
    }
    ndests = MsinDestsLocked(src, dst, dests); /* plus the Broadcast copies */
    if (src->Kind == MSIN_KIND_KEYBOARD) {
        /* Deliver the packets in runs, leaving out the hotkey's own. */
        PUCHAR run = (PUCHAR)start, p;
        for (p = (PUCHAR)start; p < (PUCHAR)end; p += elementSize) {
            BOOLEAN fired;
            if (!MsinHotkeyFilter(src, (const KEYBOARD_INPUT_DATA*)p, &fired)) continue;
            if (p > run) MsinCallAll(dests, ndests, run, p);
            if (fired && ndests) {
                KEYBOARD_INPUT_DATA releases[8];
                const ULONG n = MsinModifierReleases(src, ((const KEYBOARD_INPUT_DATA*)p)->UnitId, releases);
                if (n) MsinCallAll(dests, ndests, releases, releases + n);
            }
            run = p + elementSize;
            ++swallowed;
        }
        if (run < (PUCHAR)end) MsinCallAll(dests, ndests, run, end);
    } else {
        MsinCallAll(dests, ndests, start, end);
    }
    KeReleaseSpinLock(&g_Lock, irql);
    InterlockedAdd(counter, (LONG)(count - swallowed));
    *consumed = count; /* the class drivers take every packet (queued or dropped) */
}

/* Port drivers call these instead of the class driver's callback. */
static VOID MsinKeyboardCallback(_In_ PDEVICE_OBJECT DeviceObject, _In_ PKEYBOARD_INPUT_DATA Start, _In_ PKEYBOARD_INPUT_DATA End,
                                 _Inout_ PULONG Consumed)
{
    MsinRoute(MsinGetContext(WdfWdmDeviceGetWdfDeviceHandle(DeviceObject)), Start, End, sizeof(KEYBOARD_INPUT_DATA), Consumed);
}

static VOID MsinMouseCallback(_In_ PDEVICE_OBJECT DeviceObject, _In_ PMOUSE_INPUT_DATA Start, _In_ PMOUSE_INPUT_DATA End,
                              _Inout_ PULONG Consumed)
{
    MsinRoute(MsinGetContext(WdfWdmDeviceGetWdfDeviceHandle(DeviceObject)), Start, End, sizeof(MOUSE_INPUT_DATA), Consumed);
}

/* ------------------------------------------------------------------ driver */

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDFDRIVER driver;
    NTSTATUS status;

    KeInitializeSpinLock(&g_Lock);
    RtlZeroMemory(g_Devices, sizeof(g_Devices));
    RtlZeroMemory(g_Routes, sizeof(g_Routes));
    RtlZeroMemory(&g_HotkeyStatus, sizeof(g_HotkeyStatus));
    RtlZeroMemory(g_Hotkeys, sizeof(g_Hotkeys));
    g_Hotkeys[MSIN_HOTKEY_NEXT_SEAT].MakeCode = 0x51; /* Ctrl+Alt+PageDown */
    g_Hotkeys[MSIN_HOTKEY_NEXT_SEAT].Modifiers = MSIN_HOTKEY_MOD_CTRL | MSIN_HOTKEY_MOD_ALT;
    g_Hotkeys[MSIN_HOTKEY_NEXT_SEAT].Enabled = TRUE;
    g_Hotkeys[MSIN_HOTKEY_VIEWS].MakeCode = 0x49;     /* Ctrl+Alt+PageUp */
    g_Hotkeys[MSIN_HOTKEY_VIEWS].Modifiers = MSIN_HOTKEY_MOD_CTRL | MSIN_HOTKEY_MOD_ALT;
    g_Hotkeys[MSIN_HOTKEY_VIEWS].Enabled = TRUE;

    WDF_DRIVER_CONFIG_INIT(&config, MsinEvtDeviceAdd);
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, &driver);
    if (!NT_SUCCESS(status)) return status;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = driver;
    return WdfWaitLockCreate(&attributes, &g_ControlLock);
}

static NTSTATUS MsinCreateControlDevice(_In_ WDFDRIVER driver)
{
    PWDFDEVICE_INIT init;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDFDEVICE control;
    NTSTATUS status;
    DECLARE_CONST_UNICODE_STRING(ntName, MSIN_NT_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(dosName, MSIN_DOS_DEVICE_NAME);

    init = WdfControlDeviceInitAllocate(driver, &SDDL_DEVOBJ_SYS_ALL_ADM_ALL);
    if (!init) return STATUS_INSUFFICIENT_RESOURCES;
    status = WdfDeviceInitAssignName(init, &ntName);
    if (!NT_SUCCESS(status)) { WdfDeviceInitFree(init); return status; }
    status = WdfDeviceCreate(&init, WDF_NO_OBJECT_ATTRIBUTES, &control);
    if (!NT_SUCCESS(status)) { if (init) WdfDeviceInitFree(init); return status; }
    status = WdfDeviceCreateSymbolicLink(control, &dosName);
    if (NT_SUCCESS(status)) {
        WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchSequential);
        queueConfig.EvtIoDeviceControl = MsinEvtControlIoctl;
        status = WdfIoQueueCreate(control, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    }
    if (!NT_SUCCESS(status)) { WdfObjectDelete(control); return status; }
    WdfControlFinishInitializing(control);
    g_ControlDevice = control;
    return STATUS_SUCCESS;
}

NTSTATUS MsinEvtDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDFMEMORY hwids = NULL, instance = NULL;
    WDF_DEVICE_PROPERTY_DATA prop;
    DEVPROPTYPE type;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDFDEVICE device;
    PMSIN_FILTER_CONTEXT ctx;
    size_t bytes = 0;
    BOOLEAN attach = FALSE, registered = FALSE;
    KIRQL irql;
    ULONG i;
    NTSTATUS status;

    /* Declining (success without a device object) leaves the stack untouched. */
    status = WdfFdoInitAllocAndQueryProperty(DeviceInit, DevicePropertyHardwareID, NonPagedPoolNx, WDF_NO_OBJECT_ATTRIBUTES, &hwids);
    if (NT_SUCCESS(status)) {
        const WCHAR* data = (const WCHAR*)WdfMemoryGetBuffer(hwids, &bytes);
        attach = MsinMultiSzMatches(data, bytes);
        WdfObjectDelete(hwids);
    }
    WDF_DEVICE_PROPERTY_DATA_INIT(&prop, &DEVPKEY_Device_InstanceId);
    status = WdfFdoInitAllocAndQueryPropertyEx(DeviceInit, &prop, NonPagedPoolNx, WDF_NO_OBJECT_ATTRIBUTES, &instance, &type);
    if (!NT_SUCCESS(status)) return STATUS_SUCCESS;
    if (!attach) {
        /* A physical device the service has assigned to a seat (attach_list.h). */
        const WCHAR* id = (const WCHAR*)WdfMemoryGetBuffer(instance, &bytes);
        attach = MsAttachListed(Driver, id, bytes / sizeof(WCHAR));
    }
    if (!attach) { WdfObjectDelete(instance); return STATUS_SUCCESS; }

    WdfFdoInitSetFilter(DeviceInit);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, MSIN_FILTER_CONTEXT);
    attributes.EvtCleanupCallback = MsinEvtFilterCleanup;
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) { WdfObjectDelete(instance); return status; }

    ctx = MsinGetContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    {
        const WCHAR* id = (const WCHAR*)WdfMemoryGetBuffer(instance, &bytes);
        RtlStringCchCopyNW(ctx->InstanceId, MSIN_MAX_ID, id, bytes / sizeof(WCHAR));
        MsinUpcase(ctx->InstanceId, MSIN_MAX_ID);
    }
    WdfObjectDelete(instance);

    /* Only internal device controls need us (the connect IOCTLs); everything
     * else the framework passes down for a filter. */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.EvtIoInternalDeviceControl = MsinEvtInternalIoctl;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;

    KeAcquireSpinLock(&g_Lock, &irql);
    for (i = 0; i < MSIN_MAX_DEVICES && !registered; ++i)
        if (!g_Devices[i]) { g_Devices[i] = ctx; registered = TRUE; }
    KeReleaseSpinLock(&g_Lock, irql);
    /* If the table is full the device still works; it just cannot be routed or listed. */

    WdfWaitLockAcquire(g_ControlLock, NULL);
    ++g_AttachedCount;
    if (!g_ControlDevice && !NT_SUCCESS(MsinCreateControlDevice(Driver)))
        KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "MultiseatInput: control device creation failed\n"));
    WdfWaitLockRelease(g_ControlLock);
    return STATUS_SUCCESS;
}

VOID MsinEvtFilterCleanup(_In_ WDFOBJECT Device)
{
    PMSIN_FILTER_CONTEXT ctx = MsinGetContext((WDFDEVICE)Device);
    WDFDEVICE control = NULL;
    KIRQL irql;
    ULONG i;

    KeAcquireSpinLock(&g_Lock, &irql);
    for (i = 0; i < MSIN_MAX_DEVICES; ++i)
        if (g_Devices[i] == ctx) g_Devices[i] = NULL;
    KeReleaseSpinLock(&g_Lock, irql);

    WdfWaitLockAcquire(g_ControlLock, NULL);
    if (g_AttachedCount) --g_AttachedCount;
    if (!g_AttachedCount && g_ControlDevice) { control = g_ControlDevice; g_ControlDevice = NULL; }
    WdfWaitLockRelease(g_ControlLock);
    if (control) WdfObjectDelete(control);
}

VOID MsinEvtInternalIoctl(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, _In_ size_t OutputBufferLength,
                          _In_ size_t InputBufferLength, _In_ ULONG IoControlCode)
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PMSIN_FILTER_CONTEXT ctx = MsinGetContext(device);
    WDF_REQUEST_SEND_OPTIONS options;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_INTERNAL_KEYBOARD_CONNECT:
    case IOCTL_INTERNAL_MOUSE_CONNECT: {
        PCONNECT_DATA connect;
        size_t length;
        if (ctx->Connected) { WdfRequestComplete(Request, STATUS_SHARING_VIOLATION); return; }
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(CONNECT_DATA), (PVOID*)&connect, &length);
        if (!NT_SUCCESS(status)) { WdfRequestComplete(Request, status); return; }
        /* Keep the class driver's callback, hand the port driver ours. */
        ctx->UpperConnect = *connect;
        ctx->Kind = IoControlCode == IOCTL_INTERNAL_KEYBOARD_CONNECT ? MSIN_KIND_KEYBOARD : MSIN_KIND_MOUSE;
        connect->ClassDeviceObject = WdfDeviceWdmGetDeviceObject(device);
        connect->ClassService = ctx->Kind == MSIN_KIND_KEYBOARD ? (PVOID)(ULONG_PTR)MsinKeyboardCallback
                                                                : (PVOID)(ULONG_PTR)MsinMouseCallback;
        ctx->Connected = TRUE;
        break;
    }
    case IOCTL_INTERNAL_KEYBOARD_DISCONNECT:
    case IOCTL_INTERNAL_MOUSE_DISCONNECT:
        /* Class drivers never send these in practice (kbfiltr does the same). */
        WdfRequestComplete(Request, STATUS_NOT_IMPLEMENTED);
        return;
    default:
        break;
    }

    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_SEND_AND_FORGET);
    if (!WdfRequestSend(Request, WdfDeviceGetIoTarget(device), &options))
        WdfRequestComplete(Request, WdfRequestGetStatus(Request));
}

/* ------------------------------------------------------------------ control IOCTLs */

VOID MsinEvtControlIoctl(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, _In_ size_t OutputBufferLength,
                         _In_ size_t InputBufferLength, _In_ ULONG IoControlCode)
{
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR information = 0;
    KIRQL irql;
    ULONG i;

    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_MSIN_SET_ROUTE: {
        MSIN_ROUTE* in;
        LONG slot = -1;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status)) break;
        in->InstanceId[MSIN_MAX_ID - 1] = 0;
        in->TargetInstanceId[MSIN_MAX_ID - 1] = 0;
        MsinUpcase(in->InstanceId, MSIN_MAX_ID);
        MsinUpcase(in->TargetInstanceId, MSIN_MAX_ID);
        if (!in->InstanceId[0] || in->Mode > MSIN_MODE_COPY ||
            ((in->Mode == MSIN_MODE_REDIRECT || in->Mode == MSIN_MODE_COPY) && !in->TargetInstanceId[0])) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = STATUS_INSUFFICIENT_RESOURCES;
        KeAcquireSpinLock(&g_Lock, &irql);
        for (i = 0; i < MSIN_MAX_ROUTES; ++i) {
            /* The same slot: the device's route, or for a copy the same (device, target). */
            const MSIN_ROUTE* r = &g_Routes[i].Route;
            if (g_Routes[i].Used && wcscmp(r->InstanceId, in->InstanceId) == 0 &&
                (r->Mode == MSIN_MODE_COPY) == (in->Mode == MSIN_MODE_COPY) &&
                (in->Mode != MSIN_MODE_COPY || wcscmp(r->TargetInstanceId, in->TargetInstanceId) == 0)) {
                slot = (LONG)i;
                break;
            }
            if (!g_Routes[i].Used && slot < 0) slot = (LONG)i;
        }
        if (slot >= 0) {
            g_Routes[slot].Used = TRUE;
            g_Routes[slot].Route = *in;
            status = STATUS_SUCCESS;
        }
        KeReleaseSpinLock(&g_Lock, irql);
        break;
    }
    case IOCTL_MSIN_CLEAR_ROUTE: {
        MSIN_ROUTE* in;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status)) break;
        in->InstanceId[MSIN_MAX_ID - 1] = 0;
        in->TargetInstanceId[MSIN_MAX_ID - 1] = 0;
        MsinUpcase(in->InstanceId, MSIN_MAX_ID);
        MsinUpcase(in->TargetInstanceId, MSIN_MAX_ID);
        KeAcquireSpinLock(&g_Lock, &irql);
        for (i = 0; i < MSIN_MAX_ROUTES; ++i) {
            const MSIN_ROUTE* r = &g_Routes[i].Route;
            if (!g_Routes[i].Used) continue;
            if (!in->InstanceId[0]) { g_Routes[i].Used = FALSE; continue; } /* everything */
            if (wcscmp(r->InstanceId, in->InstanceId) != 0) continue;
            if (in->Mode == MSIN_MODE_COPY ? (r->Mode == MSIN_MODE_COPY && wcscmp(r->TargetInstanceId, in->TargetInstanceId) == 0)
                                           : r->Mode != MSIN_MODE_COPY)
                g_Routes[i].Used = FALSE;
        }
        KeReleaseSpinLock(&g_Lock, irql);
        status = STATUS_SUCCESS;
        break;
    }
    case IOCTL_MSIN_QUERY: {
        MSIN_STATUS* out;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID*)&out, NULL);
        if (!NT_SUCCESS(status)) break;
        RtlZeroMemory(out, sizeof(*out));
        KeAcquireSpinLock(&g_Lock, &irql);
        for (i = 0; i < MSIN_MAX_DEVICES; ++i) {
            const PMSIN_FILTER_CONTEXT d = g_Devices[i];
            MSIN_DEVICE_STATUS* s;
            const MSIN_ROUTE* r;
            if (!d) continue;
            s = &out->Devices[out->DeviceCount++];
            RtlCopyMemory(s->InstanceId, d->InstanceId, sizeof(s->InstanceId));
            s->Kind = d->Connected ? d->Kind : MSIN_KIND_UNKNOWN;
            r = MsinFindRouteLocked(d->InstanceId);
            s->Mode = r ? r->Mode : MSIN_MODE_PASS;
            if (r) RtlCopyMemory(s->TargetInstanceId, r->TargetInstanceId, sizeof(s->TargetInstanceId));
            s->Packets = (ULONG)d->Packets;
            s->Passed = (ULONG)d->Passed;
            s->Dropped = (ULONG)d->Dropped;
            s->Redirected = (ULONG)d->Redirected;
            s->RedirectFailed = (ULONG)d->RedirectFailed;
        }
        for (i = 0; i < MSIN_MAX_ROUTES; ++i)
            if (g_Routes[i].Used) out->Routes[out->RouteCount++] = g_Routes[i].Route;
        KeReleaseSpinLock(&g_Lock, irql);
        information = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }
    case IOCTL_MSIN_SET_HOTKEY: {
        MSIN_HOTKEY* in;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status)) break;
        if (in->Slot >= MSIN_MAX_HOTKEYS ||
            (in->Enabled && (!in->MakeCode || in->MakeCode > 0x7F || in->MakeCode == 0x1D || in->MakeCode == 0x38 || in->MakeCode == 0x2A ||
                             in->MakeCode == 0x36 || in->MakeCode == 0x5B || in->MakeCode == 0x5C ||
                             !(in->Modifiers & (MSIN_HOTKEY_MOD_CTRL | MSIN_HOTKEY_MOD_ALT | MSIN_HOTKEY_MOD_WIN)) ||
                             (in->MakeCode == 0x53 && (in->Modifiers & MSIN_HOTKEY_MOD_CTRL) && (in->Modifiers & MSIN_HOTKEY_MOD_ALT))))) {
            status = STATUS_INVALID_PARAMETER; /* (Ctrl+Alt+Del belongs to Windows) */
            break;
        }
        KeAcquireSpinLock(&g_Lock, &irql);
        g_Hotkeys[in->Slot] = *in;
        KeReleaseSpinLock(&g_Lock, irql);
        break;
    }
    case IOCTL_MSIN_VERSION: {
        ULONG* out;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID*)&out, NULL);
        if (!NT_SUCCESS(status)) break;
        *out = MSIN_VERSION;
        information = sizeof(*out);
        break;
    }
    case IOCTL_MSIN_HOTKEY_STATUS: {
        MSIN_HOTKEY_STATUS* out;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID*)&out, NULL);
        if (!NT_SUCCESS(status)) break;
        KeAcquireSpinLock(&g_Lock, &irql);
        *out = g_HotkeyStatus;
        KeReleaseSpinLock(&g_Lock, irql);
        information = sizeof(*out);
        break;
    }
    default:
        break;
    }
    WdfRequestCompleteWithInformation(Request, status, information);
}
