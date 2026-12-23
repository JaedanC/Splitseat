/* MultiseatAccess: device-access filter (design notes milestone 3).
 *
 * Installed as a class upper filter for Keyboard, Mouse and HIDClass, so it
 * sits on top of kbdclass/mouclass and sees every open of those stacks. It
 * attaches only to devices whose hardware IDs contain MSAC_ATTACH_MATCH and to
 * the physical devices the service lists (attach_list.h: devices assigned to a
 * seat), and declines all others.
 *
 * On an attached stack, a user-mode IRP_MJ_CREATE from a session that the
 * device's policy does not allow is failed with STATUS_ACCESS_DENIED. That is
 * what stops DirectInput / HID / XInput-style direct opens from another seat.
 * Kernel-mode opens are always passed: win32k's raw input thread opens
 * keyboards and mice that way, and routing *that* input per seat is the input
 * filter's job, not this one's. No policy for a device = no restriction.
 *
 * Policies live in a small global table (spin lock), set through an
 * admin-only control device that exists while any device is attached.
 * IDs are upper-cased when stored and compared with wcscmp: code under the
 * spin lock runs at DISPATCH_LEVEL, where locale-aware _wcsicmp is unsafe. */
#include <ntifs.h> /* IoGetRequestorSessionId / IoGetRequestorProcessId (includes ntddk.h) */
#include <wdf.h>
#include <wdmsec.h>
#include <ntstrsafe.h>
#include <initguid.h> /* instantiate DEVPKEY_Device_InstanceId */
#include <devpkey.h>

#include <multiseat/access_ioctl.h>
#include <multiseat/attach_list.h>

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD MsacEvtDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP MsacEvtFilterCleanup;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS MsacEvtCreatePreprocess;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS MsacEvtIoPreprocess;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL MsacEvtControlIoctl;
EVT_WDF_IO_IN_CALLER_CONTEXT MsacEvtControlInCallerContext;
EVT_WDF_DEVICE_SURPRISE_REMOVAL MsacEvtSurpriseRemoval;
EVT_WDF_DEVICE_D0_EXIT MsacEvtD0Exit;

typedef struct _MSAC_FILTER_CONTEXT {
    WCHAR InstanceId[MSAC_MAX_ID];
    /* A game controller (HID game pad / joystick collection): every read, write and IOCTL is
     * checked against its policy *now*, so a controller given to another seat (or held back by
     * the focus) stops reaching the old one at once, open handles included. */
    BOOLEAN IsPad;
    volatile LONG IoDenied;   /* reads/writes/IOCTLs failed since attach */
    /* Attached because its parent is listed (a controller that connected while Multiseat is on):
     * without a policy of its own, its parent's applies, and without that only session 0 may
     * open it until the service sets one (fail closed: no other seat gets a handle first). */
    WCHAR ParentId[MSAC_MAX_ID];
    BOOLEAN ByParent;
    volatile LONG Allowed;
    volatile LONG Denied;
    volatile LONG LastDeniedSession;
    volatile LONG LastDeniedProcessId;
    volatile LONG Removed; /* surprise-removed / powered down for good: the stack lingers while handles are open */
} MSAC_FILTER_CONTEXT, *PMSAC_FILTER_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MSAC_FILTER_CONTEXT, MsacGetFilterContext)

typedef struct _MSAC_POLICY_SLOT {
    BOOLEAN Used;
    MSAC_POLICY Policy;
} MSAC_POLICY_SLOT;

static KSPIN_LOCK g_PolicyLock;
static volatile LONG g_PolicyOwnerPid; /* process that last set a policy: the Multiseat service */
static MSAC_POLICY_SLOT g_Policies[MSAC_MAX_POLICIES];
static MSAC_POLICY_SLOT g_SessionTags[MSAC_MAX_POLICIES]; /* AllowedSessions = session ID (g_PolicyLock) */
/* Which sessions are which seat's (g_PolicyLock). g_HaveMap: the service has sent one, so masks
 * carry seat bits; before that (an older service), bit n is session n as before. */
static MSAC_SESSION_SEAT g_SessionMap[MSAC_MAX_MAP];
static ULONG g_SessionMapCount;
static BOOLEAN g_HaveMap;

static WDFWAITLOCK g_DevicesLock;     /* guards g_Devices and g_ControlDevice */
static WDFCOLLECTION g_Devices;       /* attached filter devices */
static WDFDEVICE g_ControlDevice;

/* ------------------------------------------------------------------ helpers */

static VOID MsacUpcase(_Inout_updates_z_(cch) PWCHAR s, _In_ size_t cch)
{
    size_t i;
    for (i = 0; i < cch && s[i]; ++i) s[i] = RtlUpcaseUnicodeChar(s[i]);
}

/* TRUE if any string in the REG_MULTI_SZ contains 'match' (upper-case; compared case-insensitively). */
static BOOLEAN MsacMultiSzContains(_In_reads_bytes_(bytes) const WCHAR* multiSz, _In_ size_t bytes, _In_z_ const WCHAR* match)
{
    WCHAR buf[MSAC_MAX_ID];
    const WCHAR* p = multiSz;
    const WCHAR* end = multiSz + bytes / sizeof(WCHAR);
    while (p < end && *p) {
        size_t len = 0;
        while (p + len < end && p[len]) ++len;
        if (NT_SUCCESS(RtlStringCchCopyNW(buf, MSAC_MAX_ID, p, len))) {
            MsacUpcase(buf, MSAC_MAX_ID);
            if (wcsstr(buf, match)) return TRUE;
        }
        p += len + 1;
    }
    return FALSE;
}

/* May a process of this session open a device with this mask? Bit 0 = session 0; then seat bits
 * (MSAC_SEAT_BIT) by the session map, or session bits while there is no map. */
static BOOLEAN MsacSessionAllowed(_In_ ULONG session, _In_ ULONGLONG allowed)
{
    KIRQL irql;
    ULONG i;
    BOOLEAN ok = FALSE;
    allowed &= MSAC_SESSION_MASK;
    if (session == 0) return (allowed & 1ull) != 0;
    KeAcquireSpinLock(&g_PolicyLock, &irql);
    if (!g_HaveMap) {
        ok = session < 62 && (allowed & (1ull << session)) != 0;
    } else {
        for (i = 0; i < g_SessionMapCount; ++i)
            if (g_SessionMap[i].SessionId == session) {
                ok = g_SessionMap[i].Seat < MSAC_MAX_SEATS && (allowed & MSAC_SEAT_BIT(g_SessionMap[i].Seat)) != 0;
                break;
            }
    }
    KeReleaseSpinLock(&g_PolicyLock, irql);
    return ok;
}

/* Returns TRUE and the mask if a policy exists for this instance ID. */
static BOOLEAN MsacLookupPolicy(_In_z_ const WCHAR* instanceId, _Out_ ULONGLONG* allowed)
{
    KIRQL irql;
    ULONG i;
    BOOLEAN found = FALSE;
    *allowed = 0;
    KeAcquireSpinLock(&g_PolicyLock, &irql);
    for (i = 0; i < MSAC_MAX_POLICIES; ++i) {
        if (g_Policies[i].Used && wcscmp(g_Policies[i].Policy.InstanceId, instanceId) == 0) {
            *allowed = g_Policies[i].Policy.AllowedSessions;
            found = TRUE;
            break;
        }
    }
    KeReleaseSpinLock(&g_PolicyLock, irql);
    return found;
}

/* The device's policy now: its own, else (attached through its parent) the parent's, else only
 * the Multiseat service (fail closed). FALSE: no policy, nothing is restricted. */
static BOOLEAN MsacEffectivePolicy(_In_ PMSAC_FILTER_CONTEXT ctx, _Out_ ULONGLONG* allowed)
{
    if (MsacLookupPolicy(ctx->InstanceId, allowed)) return TRUE;
    if (ctx->ByParent) {
        if (!MsacLookupPolicy(ctx->ParentId, allowed)) *allowed = 1 | MSAC_POLICY_SESSION0_SERVICE_ONLY;
        return TRUE;
    }
    return FALSE;
}

/* May this opener use a device with this mask? User-mode openers always count; kernel-mode ones
 * (win32k's raw input, in csrss of a session) only with MSAC_POLICY_INCLUDE_KERNEL; openers
 * without a session (the System process) always pass. */
static BOOLEAN MsacOpenerAllowed(_In_ ULONGLONG allowed, _In_ BOOLEAN hasSession, _In_ ULONG session, _In_ BOOLEAN user, _In_ ULONG pid)
{
    BOOLEAN ok;
    if (!hasSession || !(user || (allowed & MSAC_POLICY_INCLUDE_KERNEL))) return TRUE;
    ok = MsacSessionAllowed(session, allowed);
    if (ok && session == 0 && (allowed & MSAC_POLICY_SESSION0_SERVICE_ONLY) && user && (LONG)pid != g_PolicyOwnerPid) ok = FALSE;
    return ok;
}

/* HID and XInput (XUSB) device interfaces of a controller. */
static const GUID kHidInterface = { 0x4d1e55b2, 0xf16f, 0x11cf, { 0x88, 0xcb, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 } };
static const GUID kXusbInterface = { 0xec87f1e3, 0xc13b, 0x4100, { 0xb5, 0xf7, 0x8b, 0x84, 0xd5, 0x42, 0x60, 0xcb } };

/* A controller's policy changed: switch its device interfaces off and on again (PASSIVE_LEVEL).
 * Programs in every session (XInput, raw input, GameInput, browsers) see it leave and arrive,
 * close their handles and open it again, and the opens are checked against the new policy. So a
 * controller moves to another seat without being unplugged or restarted.
 * instanceId: one device, or "" for every controller. */
static VOID MsacReannounce(_In_z_ const WCHAR* instanceId)
{
    WDFDEVICE devices[16];
    ULONG count = 0, i, n, g;
    WdfWaitLockAcquire(g_DevicesLock, NULL);
    n = WdfCollectionGetCount(g_Devices);
    for (i = 0; i < n && count < RTL_NUMBER_OF(devices); ++i) {
        WDFDEVICE d = (WDFDEVICE)WdfCollectionGetItem(g_Devices, i);
        PMSAC_FILTER_CONTEXT c = MsacGetFilterContext(d);
        if (c->IsPad && !c->Removed && (!instanceId[0] || wcscmp(c->InstanceId, instanceId) == 0)) {
            WdfObjectReference(d);
            devices[count++] = d;
        }
    }
    WdfWaitLockRelease(g_DevicesLock);
    for (i = 0; i < count; ++i) {
        PDEVICE_OBJECT pdo = WdfDeviceWdmGetPhysicalDevice(devices[i]);
        for (g = 0; g < 2; ++g) {
            PWSTR list = NULL, p;
            if (!NT_SUCCESS(IoGetDeviceInterfaces(g ? &kXusbInterface : &kHidInterface, pdo, 0, &list)) || !list) continue;
            for (p = list; *p; p += wcslen(p) + 1) {
                UNICODE_STRING link;
                RtlInitUnicodeString(&link, p);
                IoSetDeviceInterfaceState(&link, FALSE);
            }
            /* Disabling completes asynchronously: enabling before it has would be a no-op (still
             * enabled), and then the disable lands and the controller stays hidden. Wait until
             * the interfaces are gone (2 s at most), then enable them. */
            {
                ULONG tries;
                for (tries = 0; tries < 100; ++tries) {
                    PWSTR now = NULL;
                    BOOLEAN gone = !NT_SUCCESS(IoGetDeviceInterfaces(g ? &kXusbInterface : &kHidInterface, pdo, 0, &now)) || !now || !*now;
                    if (now) ExFreePool(now);
                    if (gone) break;
                    {
                        LARGE_INTEGER wait;
                        wait.QuadPart = -20 * 10000; /* 20 ms */
                        KeDelayExecutionThread(KernelMode, FALSE, &wait);
                    }
                }
            }
            {
                /* Enable, and make sure it took (again every 100 ms, 2 s at most): a controller
                 * left disabled would be invisible to every seat. */
                ULONG tries;
                for (tries = 0; tries < 20; ++tries) {
                    PWSTR now = NULL;
                    BOOLEAN back;
                    for (p = list; *p; p += wcslen(p) + 1) {
                        UNICODE_STRING link;
                        RtlInitUnicodeString(&link, p);
                        IoSetDeviceInterfaceState(&link, TRUE);
                    }
                    back = NT_SUCCESS(IoGetDeviceInterfaces(g ? &kXusbInterface : &kHidInterface, pdo, 0, &now)) && now && *now;
                    if (now) ExFreePool(now);
                    if (back) break;
                    {
                        LARGE_INTEGER wait;
                        wait.QuadPart = -100 * 10000; /* 100 ms */
                        KeDelayExecutionThread(KernelMode, FALSE, &wait);
                    }
                }
            }
            ExFreePool(list);
        }
        WdfObjectDereference(devices[i]);
    }
}

/* ------------------------------------------------------------------ driver */

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDFDRIVER driver;
    NTSTATUS status;

    KeInitializeSpinLock(&g_PolicyLock);
    RtlZeroMemory(g_Policies, sizeof(g_Policies));

    WDF_DRIVER_CONFIG_INIT(&config, MsacEvtDeviceAdd);
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, &driver);
    if (!NT_SUCCESS(status)) return status;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = driver;
    status = WdfCollectionCreate(&attributes, &g_Devices);
    if (!NT_SUCCESS(status)) return status;
    return WdfWaitLockCreate(&attributes, &g_DevicesLock);
}

/* ------------------------------------------------------------------ control device */

static NTSTATUS MsacCreateControlDevice(_In_ WDFDRIVER driver)
{
    PWDFDEVICE_INIT init;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDFDEVICE control;
    NTSTATUS status;
    DECLARE_CONST_UNICODE_STRING(ntName, MSAC_NT_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(dosName, MSAC_DOS_DEVICE_NAME);

    /* SYSTEM and Administrators only: policy decides who may use input devices. */
    init = WdfControlDeviceInitAllocate(driver, &SDDL_DEVOBJ_SYS_ALL_ADM_ALL);
    if (!init) return STATUS_INSUFFICIENT_RESOURCES;
    WdfDeviceInitSetExclusive(init, FALSE);
    status = WdfDeviceInitAssignName(init, &ntName);
    if (!NT_SUCCESS(status)) { WdfDeviceInitFree(init); return status; }
    /* IOCTL_MSAC_OPEN_DEVICE creates a handle in the caller's process: needs its context. */
    WdfDeviceInitSetIoInCallerContextCallback(init, MsacEvtControlInCallerContext);

    status = WdfDeviceCreate(&init, WDF_NO_OBJECT_ATTRIBUTES, &control);
    if (!NT_SUCCESS(status)) { if (init) WdfDeviceInitFree(init); return status; }

    status = WdfDeviceCreateSymbolicLink(control, &dosName);
    if (NT_SUCCESS(status)) {
        WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchSequential);
        queueConfig.EvtIoDeviceControl = MsacEvtControlIoctl;
        status = WdfIoQueueCreate(control, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    }
    if (!NT_SUCCESS(status)) { WdfObjectDelete(control); return status; }
    WdfControlFinishInitializing(control);
    g_ControlDevice = control;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ filter devices */

NTSTATUS MsacEvtDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDFMEMORY hwids = NULL, instance = NULL;
    WDF_DEVICE_PROPERTY_DATA prop;
    DEVPROPTYPE type;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDFDEVICE device;
    PMSAC_FILTER_CONTEXT ctx;
    size_t bytes = 0;
    BOOLEAN attach = FALSE, byParent = FALSE, pad = FALSE;
    WCHAR parentId[MSAC_MAX_ID];
    NTSTATUS status;

    parentId[0] = L'\0';
    /* Decide whether to filter this device at all. Declining (success without
     * a device object) leaves the stack exactly as it would be without us. */
    status = WdfFdoInitAllocAndQueryProperty(DeviceInit, DevicePropertyHardwareID, NonPagedPoolNx, WDF_NO_OBJECT_ATTRIBUTES, &hwids);
    if (NT_SUCCESS(status)) {
        const WCHAR* data = (const WCHAR*)WdfMemoryGetBuffer(hwids, &bytes);
        attach = MsacMultiSzContains(data, bytes, MSAC_ATTACH_MATCH);
        /* Every game controller (HID game pad or joystick collection), always: then a controller
         * is already filtered when it connects or is given to another seat, with no restart.
         * Without a policy (Splitseat off) nothing is restricted. */
        pad = MsacMultiSzContains(data, bytes, L"HID_DEVICE_SYSTEM_GAME");
        attach = attach || pad;
        WdfObjectDelete(hwids);
    }
    WDF_DEVICE_PROPERTY_DATA_INIT(&prop, &DEVPKEY_Device_InstanceId);
    status = WdfFdoInitAllocAndQueryPropertyEx(DeviceInit, &prop, NonPagedPoolNx, WDF_NO_OBJECT_ATTRIBUTES, &instance, &type);
    if (!NT_SUCCESS(status)) return STATUS_SUCCESS; /* cannot identify it: do not filter */
    if (!attach) {
        /* A physical device the service has assigned to a seat (attach_list.h). */
        const WCHAR* id = (const WCHAR*)WdfMemoryGetBuffer(instance, &bytes);
        attach = MsAttachListed(Driver, id, bytes / sizeof(WCHAR));
    }
    {
        /* Or one whose parent is listed: the HID collection of a controller that has just
         * connected (its parent, the controller's USB / Bluetooth device, is listed by the
         * service, with a wildcard for a wireless adapter's pairing slot). */
        WDFMEMORY parent = NULL;
        WDF_DEVICE_PROPERTY_DATA_INIT(&prop, &DEVPKEY_Device_Parent);
        if (NT_SUCCESS(WdfFdoInitAllocAndQueryPropertyEx(DeviceInit, &prop, NonPagedPoolNx, WDF_NO_OBJECT_ATTRIBUTES, &parent, &type))) {
            const WCHAR* pid = (const WCHAR*)WdfMemoryGetBuffer(parent, &bytes);
            if (!attach && MsAttachListed(Driver, pid, bytes / sizeof(WCHAR))) {
                attach = TRUE;
                byParent = TRUE;
                RtlStringCchCopyNW(parentId, MSAC_MAX_ID, pid, bytes / sizeof(WCHAR));
                MsacUpcase(parentId, MSAC_MAX_ID);
            }
            WdfObjectDelete(parent);
        }
    }
    if (!attach) { WdfObjectDelete(instance); return STATUS_SUCCESS; }

    WdfFdoInitSetFilter(DeviceInit);
    status = WdfDeviceInitAssignWdmIrpPreprocessCallback(DeviceInit, MsacEvtCreatePreprocess, IRP_MJ_CREATE, NULL, 0);
    if (!NT_SUCCESS(status)) { WdfObjectDelete(instance); return status; }
    if (pad) {
        static const UCHAR kChecked[] = { IRP_MJ_READ, IRP_MJ_WRITE, IRP_MJ_DEVICE_CONTROL, IRP_MJ_INTERNAL_DEVICE_CONTROL };
        ULONG k;
        for (k = 0; k < RTL_NUMBER_OF(kChecked); ++k) {
            status = WdfDeviceInitAssignWdmIrpPreprocessCallback(DeviceInit, MsacEvtIoPreprocess, kChecked[k], NULL, 0);
            if (!NT_SUCCESS(status)) { WdfObjectDelete(instance); return status; }
        }
    }
    {
        /* A removed stack stays in g_Devices until its last handle closes: mark it, so
         * IOCTL_MSAC_OPEN_DEVICE never picks it over the live stack with the same ID. */
        WDF_PNPPOWER_EVENT_CALLBACKS pnp;
        WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
        pnp.EvtDeviceSurpriseRemoval = MsacEvtSurpriseRemoval;
        pnp.EvtDeviceD0Exit = MsacEvtD0Exit;
        WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, MSAC_FILTER_CONTEXT);
    attributes.EvtCleanupCallback = MsacEvtFilterCleanup;
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) { WdfObjectDelete(instance); return status; }

    ctx = MsacGetFilterContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    {
        const WCHAR* id = (const WCHAR*)WdfMemoryGetBuffer(instance, &bytes);
        RtlStringCchCopyNW(ctx->InstanceId, MSAC_MAX_ID, id, bytes / sizeof(WCHAR));
        MsacUpcase(ctx->InstanceId, MSAC_MAX_ID);
    }
    WdfObjectDelete(instance);
    ctx->ByParent = byParent;
    RtlStringCchCopyW(ctx->ParentId, MSAC_MAX_ID, parentId);
    ctx->IsPad = pad;

    /* Session tag: DEVPKEY_Device_SessionId on the PDO before the stack starts. */
    {
        KIRQL irql;
        ULONG i;
        ULONG session = 0;
        BOOLEAN tagged = FALSE;
        KeAcquireSpinLock(&g_PolicyLock, &irql);
        for (i = 0; i < MSAC_MAX_POLICIES; ++i)
            if (g_SessionTags[i].Used && wcscmp(g_SessionTags[i].Policy.InstanceId, ctx->InstanceId) == 0) {
                session = (ULONG)g_SessionTags[i].Policy.AllowedSessions;
                tagged = TRUE;
                break;
            }
        KeReleaseSpinLock(&g_PolicyLock, irql);
        if (tagged) {
            const NTSTATUS s = IoSetDevicePropertyData(WdfDeviceWdmGetPhysicalDevice(device), &DEVPKEY_Device_SessionId, LOCALE_NEUTRAL, 0,
                                                       DEVPROP_TYPE_UINT32, sizeof(session), &session);
            KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, "MultiseatAccess: %ws tagged with session %lu: 0x%08x\n", ctx->InstanceId, session, s));
            UNREFERENCED_PARAMETER(s); /* KdPrintEx is empty in Release */
        }
    }

    WdfWaitLockAcquire(g_DevicesLock, NULL);
    status = WdfCollectionAdd(g_Devices, device);
    if (NT_SUCCESS(status) && !g_ControlDevice) {
        /* Not fatal if it fails: the device is still filtered, just not controllable. */
        if (!NT_SUCCESS(MsacCreateControlDevice(Driver)))
            KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "MultiseatAccess: control device creation failed\n"));
    }
    WdfWaitLockRelease(g_DevicesLock);
    KdPrintEx((DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, "MultiseatAccess: attached to %ws\n", ctx->InstanceId));
    return status;
}

VOID MsacEvtFilterCleanup(_In_ WDFOBJECT Device)
{
    WDFDEVICE control = NULL;
    WdfWaitLockAcquire(g_DevicesLock, NULL);
    WdfCollectionRemove(g_Devices, Device);
    if (WdfCollectionGetCount(g_Devices) == 0 && g_ControlDevice) {
        control = g_ControlDevice; /* last device gone: let the driver unload */
        g_ControlDevice = NULL;
    }
    WdfWaitLockRelease(g_DevicesLock);
    if (control) WdfObjectDelete(control);
}

NTSTATUS MsacEvtCreatePreprocess(_In_ WDFDEVICE Device, _Inout_ PIRP Irp)
{
    PMSAC_FILTER_CONTEXT ctx = MsacGetFilterContext(Device);
    ULONG session = 0;
    ULONGLONG allowed = 0;
    /* Attached through its parent (a controller that has just connected): the parent's policy,
     * else only the Multiseat service until it sets one (fail closed). */
    const BOOLEAN hasPolicy = MsacEffectivePolicy(ctx, &allowed);
    const BOOLEAN hasSession = NT_SUCCESS(IoGetRequestorSessionId(Irp, &session));
    const BOOLEAN user = Irp->RequestorMode == UserMode;
    const ULONG pid = IoGetRequestorProcessId(Irp);

    /* User-mode opens are always checked; kernel-mode opens only with MSAC_POLICY_INCLUDE_KERNEL
     * (and only when they come from a process with a session, e.g. win32k in csrss). */
    if (hasPolicy && !MsacOpenerAllowed(allowed, hasSession, session, user, pid)) {
        InterlockedIncrement(&ctx->Denied);
        InterlockedExchange(&ctx->LastDeniedSession, (LONG)session);
        InterlockedExchange(&ctx->LastDeniedProcessId, (LONG)pid);
        Irp->IoStatus.Status = STATUS_ACCESS_DENIED;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_ACCESS_DENIED;
    }
    if (user) InterlockedIncrement(&ctx->Allowed);
    IoSkipCurrentIrpStackLocation(Irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
}

/* Game controllers: a read, write or IOCTL from a session that may not use the controller now
 * fails as if it were unplugged. Checked by the request's own thread (the caller of ReadFile /
 * DeviceIoControl, or win32k's raw input thread in csrss of its session), like the open. Requests
 * without a thread (built by a driver) pass. */
NTSTATUS MsacEvtIoPreprocess(_In_ WDFDEVICE Device, _Inout_ PIRP Irp)
{
    PMSAC_FILTER_CONTEXT ctx = MsacGetFilterContext(Device);
    ULONG session = 0;
    ULONGLONG allowed = 0;
    if (MsacEffectivePolicy(ctx, &allowed)) {
        const BOOLEAN hasSession = Irp->Tail.Overlay.Thread && NT_SUCCESS(IoGetRequestorSessionId(Irp, &session));
        const ULONG pid = hasSession ? IoGetRequestorProcessId(Irp) : 0;
        if (!MsacOpenerAllowed(allowed, hasSession, session, Irp->RequestorMode == UserMode, pid)) {
            InterlockedIncrement(&ctx->IoDenied);
            InterlockedExchange(&ctx->LastDeniedSession, (LONG)session);
            InterlockedExchange(&ctx->LastDeniedProcessId, (LONG)pid);
            Irp->IoStatus.Status = STATUS_DEVICE_NOT_CONNECTED;
            Irp->IoStatus.Information = 0;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return STATUS_DEVICE_NOT_CONNECTED;
        }
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
}

VOID MsacEvtSurpriseRemoval(_In_ WDFDEVICE Device)
{
    InterlockedExchange(&MsacGetFilterContext(Device)->Removed, 1);
}

NTSTATUS MsacEvtD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    if (TargetState == WdfPowerDeviceD3Final) InterlockedExchange(&MsacGetFilterContext(Device)->Removed, 1);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ control IOCTLs */

/* IOCTL_MSAC_OPEN_DEVICE, in the caller's context (PASSIVE_LEVEL): open a filtered stack's PDO
 * for reading from kernel mode; the handle goes into the caller's handle table. Only stacks
 * this filter is attached to (Multiseat's own devices) can be opened. */
static NTSTATUS MsacOpenDevice(_In_ WDFREQUEST Request, _Out_ size_t* info)
{
    MSAC_POLICY* in;
    ULONGLONG* out;
    WDFDEVICE target = NULL;
    ULONG i, n;
    NTSTATUS status;
    WCHAR pdoName[128];
    ULONG len = 0;
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;

    *info = 0;
    status = WdfRequestRetrieveInputBuffer(Request, sizeof(MSAC_POLICY), (PVOID*)&in, NULL);
    if (!NT_SUCCESS(status)) return status;
    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONGLONG), (PVOID*)&out, NULL);
    if (!NT_SUCCESS(status)) return status;
    in->InstanceId[MSAC_MAX_ID - 1] = 0;
    MsacUpcase(in->InstanceId, MSAC_MAX_ID);

    WdfWaitLockAcquire(g_DevicesLock, NULL);
    n = WdfCollectionGetCount(g_Devices);
    /* Newest live stack with this ID (a removed one may linger while its handles are open). */
    for (i = n; i > 0 && !target; --i) {
        WDFDEVICE d = (WDFDEVICE)WdfCollectionGetItem(g_Devices, i - 1);
        PMSAC_FILTER_CONTEXT c = MsacGetFilterContext(d);
        if (!c->Removed && wcscmp(c->InstanceId, in->InstanceId) == 0) {
            target = d;
            WdfObjectReference(target);
        }
    }
    WdfWaitLockRelease(g_DevicesLock);
    if (!target) return STATUS_NO_SUCH_DEVICE;

    status = IoGetDeviceProperty(WdfDeviceWdmGetPhysicalDevice(target), DevicePropertyPhysicalDeviceObjectName,
                                 sizeof(pdoName) - sizeof(WCHAR), pdoName, &len);
    WdfObjectDereference(target);
    if (!NT_SUCCESS(status)) return status;
    pdoName[min(len / sizeof(WCHAR), RTL_NUMBER_OF(pdoName) - 1)] = 0;
    RtlInitUnicodeString(&name, pdoName);
    /* No OBJ_KERNEL_HANDLE: the handle belongs to the calling process. ZwCreateFile runs with
     * previous mode KernelMode, so kbdclass treats it like win32k's own open. */
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = ZwCreateFile(&h, FILE_GENERIC_READ, &oa, &iosb, NULL, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, 0, NULL, 0);
    if (!NT_SUCCESS(status)) return status;
    *out = (ULONGLONG)(ULONG_PTR)h;
    *info = sizeof(ULONGLONG);
    return STATUS_SUCCESS;
}

VOID MsacEvtControlInCallerContext(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request)
{
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    if (params.Type == WdfRequestTypeDeviceControl && params.Parameters.DeviceIoControl.IoControlCode == IOCTL_MSAC_OPEN_DEVICE) {
        size_t info = 0;
        const NTSTATUS status = MsacOpenDevice(Request, &info);
        WdfRequestCompleteWithInformation(Request, status, info);
        return;
    }
    {
        const NTSTATUS status = WdfDeviceEnqueueRequest(Device, Request);
        if (!NT_SUCCESS(status)) WdfRequestComplete(Request, status);
    }
}

VOID MsacEvtControlIoctl(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, _In_ size_t OutputBufferLength,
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
    case IOCTL_MSAC_SET_POLICY: {
        MSAC_POLICY* in;
        LONG freeSlot = -1;
        BOOLEAN changed = TRUE;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status)) break;
        in->InstanceId[MSAC_MAX_ID - 1] = 0;
        MsacUpcase(in->InstanceId, MSAC_MAX_ID);
        if (!in->InstanceId[0]) { status = STATUS_INVALID_PARAMETER; break; }
        status = STATUS_INSUFFICIENT_RESOURCES;
        KeAcquireSpinLock(&g_PolicyLock, &irql);
        for (i = 0; i < MSAC_MAX_POLICIES; ++i) {
            if (g_Policies[i].Used && wcscmp(g_Policies[i].Policy.InstanceId, in->InstanceId) == 0) { freeSlot = (LONG)i; break; }
            if (!g_Policies[i].Used && freeSlot < 0) freeSlot = (LONG)i;
        }
        if (freeSlot >= 0) {
            changed = !g_Policies[freeSlot].Used || g_Policies[freeSlot].Policy.AllowedSessions != in->AllowedSessions;
            g_Policies[freeSlot].Used = TRUE;
            g_Policies[freeSlot].Policy = *in;
            status = STATUS_SUCCESS;
        }
        KeReleaseSpinLock(&g_PolicyLock, irql);
        /* The process that sets policies is the Multiseat service (the control device is
         * SYSTEM/Administrators only): MSAC_POLICY_SESSION0_SERVICE_ONLY admits it. */
        InterlockedExchange(&g_PolicyOwnerPid, (LONG)IoGetRequestorProcessId(WdfRequestWdmGetIrp(Request)));
        if (NT_SUCCESS(status) && changed) MsacReannounce(in->InstanceId); /* a controller: to its new seat */
        break;
    }
    case IOCTL_MSAC_CLEAR_POLICY: {
        MSAC_POLICY* in;
        BOOLEAN removed = FALSE;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status)) break;
        in->InstanceId[MSAC_MAX_ID - 1] = 0;
        MsacUpcase(in->InstanceId, MSAC_MAX_ID);
        KeAcquireSpinLock(&g_PolicyLock, &irql);
        for (i = 0; i < MSAC_MAX_POLICIES; ++i)
            if (g_Policies[i].Used && (!in->InstanceId[0] || wcscmp(g_Policies[i].Policy.InstanceId, in->InstanceId) == 0)) {
                g_Policies[i].Used = FALSE;
                removed = TRUE;
            }
        KeReleaseSpinLock(&g_PolicyLock, irql);
        status = STATUS_SUCCESS;
        /* Controllers free again (Splitseat off): every session may find them now. */
        if (removed) MsacReannounce(in->InstanceId);
        break;
    }
    case IOCTL_MSAC_SET_SESSION_TAG: {
        MSAC_POLICY* in;
        LONG slot = -1;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status)) break;
        in->InstanceId[MSAC_MAX_ID - 1] = 0;
        MsacUpcase(in->InstanceId, MSAC_MAX_ID);
        if (!in->InstanceId[0]) { status = STATUS_INVALID_PARAMETER; break; }
        status = STATUS_SUCCESS;
        KeAcquireSpinLock(&g_PolicyLock, &irql);
        for (i = 0; i < MSAC_MAX_POLICIES; ++i) {
            if (g_SessionTags[i].Used && wcscmp(g_SessionTags[i].Policy.InstanceId, in->InstanceId) == 0) { slot = (LONG)i; break; }
            if (!g_SessionTags[i].Used && slot < 0) slot = (LONG)i;
        }
        if (in->AllowedSessions == MSAC_NO_SESSION_TAG) {
            if (slot >= 0 && g_SessionTags[slot].Used && wcscmp(g_SessionTags[slot].Policy.InstanceId, in->InstanceId) == 0)
                g_SessionTags[slot].Used = FALSE;
        } else if (slot >= 0) {
            g_SessionTags[slot].Used = TRUE;
            g_SessionTags[slot].Policy = *in;
        } else {
            status = STATUS_INSUFFICIENT_RESOURCES;
        }
        KeReleaseSpinLock(&g_PolicyLock, irql);
        break;
    }
    case IOCTL_MSAC_SET_SESSION_MAP: {
        MSAC_SESSION_MAP* in;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status)) break;
        if (in->Count > MSAC_MAX_MAP) { status = STATUS_INVALID_PARAMETER; break; }
        KeAcquireSpinLock(&g_PolicyLock, &irql);
        RtlCopyMemory(g_SessionMap, in->Entries, in->Count * sizeof(MSAC_SESSION_SEAT));
        g_SessionMapCount = in->Count;
        g_HaveMap = TRUE;
        KeReleaseSpinLock(&g_PolicyLock, irql);
        status = STATUS_SUCCESS;
        break;
    }
    case IOCTL_MSAC_QUERY: {
        MSAC_STATUS* out;
        ULONG n;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID*)&out, NULL);
        if (!NT_SUCCESS(status)) break;
        RtlZeroMemory(out, sizeof(*out));
        WdfWaitLockAcquire(g_DevicesLock, NULL);
        n = WdfCollectionGetCount(g_Devices);
        for (i = 0; i < n && out->DeviceCount < MSAC_MAX_DEVICES; ++i) {
            PMSAC_FILTER_CONTEXT ctx = MsacGetFilterContext((WDFDEVICE)WdfCollectionGetItem(g_Devices, i));
            MSAC_DEVICE_STATUS* d = &out->Devices[out->DeviceCount++];
            RtlStringCchCopyW(d->InstanceId, MSAC_MAX_ID, ctx->InstanceId);
            d->Allowed = (ULONG)ctx->Allowed;
            d->Denied = (ULONG)ctx->Denied + (ULONG)ctx->IoDenied; /* opens + controller requests */
            d->LastDeniedSession = (ULONG)ctx->LastDeniedSession;
            d->LastDeniedProcessId = (ULONG)ctx->LastDeniedProcessId;
            d->HasPolicy = MsacLookupPolicy(ctx->InstanceId, &d->AllowedSessions);
        }
        WdfWaitLockRelease(g_DevicesLock);
        KeAcquireSpinLock(&g_PolicyLock, &irql);
        for (i = 0; i < MSAC_MAX_POLICIES; ++i)
            if (g_Policies[i].Used) out->Policies[out->PolicyCount++] = g_Policies[i].Policy;
        KeReleaseSpinLock(&g_PolicyLock, irql);
        information = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }
    default:
        break;
    }
    WdfRequestCompleteWithInformation(Request, status, information);
}
