/* MultiseatAccess: device-access filter (design notes milestone 3).
 *
 * Installed as a class upper filter for Keyboard, Mouse and HIDClass, so it
 * sits on top of kbdclass/mouclass and sees every open of those stacks. It
 * attaches only to devices whose hardware IDs contain MSAC_ATTACH_MATCH and
 * declines all others, so ordinary input devices are never touched.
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

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD MsacEvtDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP MsacEvtFilterCleanup;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS MsacEvtCreatePreprocess;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL MsacEvtControlIoctl;

typedef struct _MSAC_FILTER_CONTEXT {
    WCHAR InstanceId[MSAC_MAX_ID];
    volatile LONG Allowed;
    volatile LONG Denied;
    volatile LONG LastDeniedSession;
    volatile LONG LastDeniedProcessId;
} MSAC_FILTER_CONTEXT, *PMSAC_FILTER_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MSAC_FILTER_CONTEXT, MsacGetFilterContext)

typedef struct _MSAC_POLICY_SLOT {
    BOOLEAN Used;
    MSAC_POLICY Policy;
} MSAC_POLICY_SLOT;

static KSPIN_LOCK g_PolicyLock;
static MSAC_POLICY_SLOT g_Policies[MSAC_MAX_POLICIES];

static WDFWAITLOCK g_DevicesLock;     /* guards g_Devices and g_ControlDevice */
static WDFCOLLECTION g_Devices;       /* attached filter devices */
static WDFDEVICE g_ControlDevice;

/* ------------------------------------------------------------------ helpers */

static VOID MsacUpcase(_Inout_updates_z_(cch) PWCHAR s, _In_ size_t cch)
{
    size_t i;
    for (i = 0; i < cch && s[i]; ++i) s[i] = RtlUpcaseUnicodeChar(s[i]);
}

/* TRUE if any string in the REG_MULTI_SZ contains MSAC_ATTACH_MATCH (case-insensitive). */
static BOOLEAN MsacMultiSzMatches(_In_reads_bytes_(bytes) const WCHAR* multiSz, _In_ size_t bytes)
{
    WCHAR buf[MSAC_MAX_ID];
    const WCHAR* p = multiSz;
    const WCHAR* end = multiSz + bytes / sizeof(WCHAR);
    while (p < end && *p) {
        size_t len = 0;
        while (p + len < end && p[len]) ++len;
        if (NT_SUCCESS(RtlStringCchCopyNW(buf, MSAC_MAX_ID, p, len))) {
            MsacUpcase(buf, MSAC_MAX_ID);
            if (wcsstr(buf, MSAC_ATTACH_MATCH)) return TRUE;
        }
        p += len + 1;
    }
    return FALSE;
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
    BOOLEAN attach = FALSE;
    NTSTATUS status;

    /* Decide whether to filter this device at all. Declining (success without
     * a device object) leaves the stack exactly as it would be without us. */
    status = WdfFdoInitAllocAndQueryProperty(DeviceInit, DevicePropertyHardwareID, NonPagedPoolNx, WDF_NO_OBJECT_ATTRIBUTES, &hwids);
    if (NT_SUCCESS(status)) {
        const WCHAR* data = (const WCHAR*)WdfMemoryGetBuffer(hwids, &bytes);
        attach = MsacMultiSzMatches(data, bytes);
        WdfObjectDelete(hwids);
    }
    if (!attach) return STATUS_SUCCESS;

    WDF_DEVICE_PROPERTY_DATA_INIT(&prop, &DEVPKEY_Device_InstanceId);
    status = WdfFdoInitAllocAndQueryPropertyEx(DeviceInit, &prop, NonPagedPoolNx, WDF_NO_OBJECT_ATTRIBUTES, &instance, &type);
    if (!NT_SUCCESS(status)) return STATUS_SUCCESS; /* cannot identify it: do not filter */

    WdfFdoInitSetFilter(DeviceInit);
    status = WdfDeviceInitAssignWdmIrpPreprocessCallback(DeviceInit, MsacEvtCreatePreprocess, IRP_MJ_CREATE, NULL, 0);
    if (!NT_SUCCESS(status)) { WdfObjectDelete(instance); return status; }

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
    ULONGLONG allowed;

    if (Irp->RequestorMode == UserMode && NT_SUCCESS(IoGetRequestorSessionId(Irp, &session)) &&
        MsacLookupPolicy(ctx->InstanceId, &allowed)) {
        const BOOLEAN ok = session < 64 && (allowed & (1ull << session)) != 0;
        if (!ok) {
            InterlockedIncrement(&ctx->Denied);
            InterlockedExchange(&ctx->LastDeniedSession, (LONG)session);
            InterlockedExchange(&ctx->LastDeniedProcessId, (LONG)IoGetRequestorProcessId(Irp));
            Irp->IoStatus.Status = STATUS_ACCESS_DENIED;
            Irp->IoStatus.Information = 0;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return STATUS_ACCESS_DENIED;
        }
    }
    if (Irp->RequestorMode == UserMode) InterlockedIncrement(&ctx->Allowed);
    IoSkipCurrentIrpStackLocation(Irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
}

/* ------------------------------------------------------------------ control IOCTLs */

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
            g_Policies[freeSlot].Used = TRUE;
            g_Policies[freeSlot].Policy = *in;
            status = STATUS_SUCCESS;
        }
        KeReleaseSpinLock(&g_PolicyLock, irql);
        break;
    }
    case IOCTL_MSAC_CLEAR_POLICY: {
        MSAC_POLICY* in;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status)) break;
        in->InstanceId[MSAC_MAX_ID - 1] = 0;
        MsacUpcase(in->InstanceId, MSAC_MAX_ID);
        KeAcquireSpinLock(&g_PolicyLock, &irql);
        for (i = 0; i < MSAC_MAX_POLICIES; ++i)
            if (g_Policies[i].Used && (!in->InstanceId[0] || wcscmp(g_Policies[i].Policy.InstanceId, in->InstanceId) == 0))
                g_Policies[i].Used = FALSE;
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
            d->Denied = (ULONG)ctx->Denied;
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
