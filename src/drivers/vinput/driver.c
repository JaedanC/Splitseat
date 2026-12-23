/* MultiseatVInput: root-enumerated KMDF driver that creates virtual HID
 * keyboards, mice and game pads on request, using the Virtual HID Framework
 * (VHF). Keyboards and mice have their descriptors here; a pad's descriptor
 * and hardware IDs come from the client (IOCTL_MSVI_CREATE_HID).
 *
 * Today it is a test instrument: it gives a VM (where USB passthrough is
 * awkward) any number of distinct keyboards and mice to pin to seats. Later
 * the same virtual devices are what each seat sees in routed mode, fed by
 * the input router (design notes: "Device routing model").
 *
 * VHF requires it as a lower filter of this device (see the INF). All
 * requests arrive on one sequential queue at PASSIVE_LEVEL, which VhfCreate,
 * VhfStart and VhfDelete need, and which serialises access to the slots. */
#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include <vhf.h>

#include <multiseat/vinput_ioctl.h>

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD MsviEvtDeviceAdd;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL MsviEvtIoDeviceControl;
EVT_WDF_OBJECT_CONTEXT_CLEANUP MsviEvtDeviceCleanup;

/* A pad's own data: its descriptor and IDs (kept alive for the device's
 * lifetime) and what Windows last sent it. */
typedef struct _MSVI_PAD {
    UCHAR Descriptor[MSVI_MAX_DESCRIPTOR];
    USHORT DescriptorLength;
    WCHAR HardwareIds[MSVI_MAX_HWIDS];
    ULONG InputReportLength;
    KSPIN_LOCK Lock;        /* guards Output: VHF calls back at <= DISPATCH_LEVEL */
    MSVI_OUTPUT_OUT Output;
} MSVI_PAD;

typedef struct _MSVI_SLOT {
    VHFHANDLE Vhf;          /* NULL = free */
    ULONG Kind;
    ULONG Index;
    WCHAR InstanceId[16];   /* kept alive for the device's lifetime */
    MSVI_PAD* Pad;          /* pads only */
} MSVI_SLOT;

#define MSVI_POOL_TAG 'dPVM'

typedef struct _MSVI_CONTEXT {
    WDFDEVICE Device;
    MSVI_SLOT Slots[MSVI_MAX_DEVICES];
} MSVI_CONTEXT, *PMSVI_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MSVI_CONTEXT, MsviGetContext)

/* Keyboard, report ID 1: 8 modifier bits, 1 reserved byte, 6 key slots.
 * No LED output report, so there is nothing for us to answer. */
static UCHAR g_KeyboardDescriptor[] = {
    0x05, 0x01,       /* Usage Page (Generic Desktop) */
    0x09, 0x06,       /* Usage (Keyboard) */
    0xA1, 0x01,       /* Collection (Application) */
    0x85, MSVI_REPORT_ID_KEYBOARD,
    0x05, 0x07,       /*   Usage Page (Keyboard/Keypad) */
    0x19, 0xE0,       /*   Usage Minimum (Left Control) */
    0x29, 0xE7,       /*   Usage Maximum (Right GUI) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x01,       /*   Logical Maximum (1) */
    0x75, 0x01,       /*   Report Size (1) */
    0x95, 0x08,       /*   Report Count (8) */
    0x81, 0x02,       /*   Input (Data, Variable, Absolute): modifiers */
    0x95, 0x01,       /*   Report Count (1) */
    0x75, 0x08,       /*   Report Size (8) */
    0x81, 0x01,       /*   Input (Constant): reserved */
    0x95, 0x06,       /*   Report Count (6) */
    0x75, 0x08,       /*   Report Size (8) */
    0x15, 0x00,       /*   Logical Minimum (0) */
    0x25, 0x65,       /*   Logical Maximum (101) */
    0x05, 0x07,       /*   Usage Page (Keyboard/Keypad) */
    0x19, 0x00,       /*   Usage Minimum (0) */
    0x29, 0x65,       /*   Usage Maximum (101) */
    0x81, 0x00,       /*   Input (Data, Array): key slots */
    0xC0              /* End Collection */
};

/* Mouse, report ID 2: 5 buttons, relative X, Y, wheel. */
static UCHAR g_MouseDescriptor[] = {
    0x05, 0x01,       /* Usage Page (Generic Desktop) */
    0x09, 0x02,       /* Usage (Mouse) */
    0xA1, 0x01,       /* Collection (Application) */
    0x85, MSVI_REPORT_ID_MOUSE,
    0x09, 0x01,       /*   Usage (Pointer) */
    0xA1, 0x00,       /*   Collection (Physical) */
    0x05, 0x09,       /*     Usage Page (Button) */
    0x19, 0x01,       /*     Usage Minimum (1) */
    0x29, 0x05,       /*     Usage Maximum (5) */
    0x15, 0x00,       /*     Logical Minimum (0) */
    0x25, 0x01,       /*     Logical Maximum (1) */
    0x95, 0x05,       /*     Report Count (5) */
    0x75, 0x01,       /*     Report Size (1) */
    0x81, 0x02,       /*     Input (Data, Variable, Absolute): buttons */
    0x95, 0x01,       /*     Report Count (1) */
    0x75, 0x03,       /*     Report Size (3) */
    0x81, 0x01,       /*     Input (Constant): padding */
    0x05, 0x01,       /*     Usage Page (Generic Desktop) */
    0x09, 0x30,       /*     Usage (X) */
    0x09, 0x31,       /*     Usage (Y) */
    0x09, 0x38,       /*     Usage (Wheel) */
    0x15, 0x81,       /*     Logical Minimum (-127) */
    0x25, 0x7F,       /*     Logical Maximum (127) */
    0x75, 0x08,       /*     Report Size (8) */
    0x95, 0x03,       /*     Report Count (3) */
    0x81, 0x06,       /*     Input (Data, Variable, Relative) */
    0xC0,             /*   End Collection */
    0xC0              /* End Collection */
};

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, MsviEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

NTSTATUS MsviEvtDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDFDEVICE device;
    PMSVI_CONTEXT ctx;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, MSVI_CONTEXT);
    attributes.EvtCleanupCallback = MsviEvtDeviceCleanup;
    attributes.ExecutionLevel = WdfExecutionLevelPassive; /* VHF create/delete need PASSIVE_LEVEL */
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) return status;

    ctx = MsviGetContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = device;

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_MULTISEAT_VINPUT, NULL);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchSequential);
    queueConfig.EvtIoDeviceControl = MsviEvtIoDeviceControl;
    return WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
}

static VOID MsviDestroySlot(_Inout_ MSVI_SLOT* slot)
{
    if (slot->Vhf) {
        VhfDelete(slot->Vhf, TRUE); /* waits until the HID child (and its callbacks) are gone */
        if (slot->Pad) ExFreePoolWithTag(slot->Pad, MSVI_POOL_TAG);
        RtlZeroMemory(slot, sizeof(*slot));
    }
}

static BOOLEAN MsviIsPad(_In_ ULONG kind) { return kind == MSVI_KIND_XINPUT_PAD || kind == MSVI_KIND_GAMEINPUT_PAD; }

/* Output reports (rumble, player LEDs): remember the last one, accept it. */
static VOID MsviEvtWriteReport(_In_ PVOID clientContext, _In_ VHFOPERATIONHANDLE op, _In_opt_ PVOID opContext,
                               _In_ PHID_XFER_PACKET packet)
{
    MSVI_SLOT* slot = (MSVI_SLOT*)clientContext;
    KIRQL irql;
    UNREFERENCED_PARAMETER(opContext);
    KeAcquireSpinLock(&slot->Pad->Lock, &irql);
    slot->Pad->Output.Writes++;
    slot->Pad->Output.Length = min(packet->reportBufferLen, (ULONG)sizeof(slot->Pad->Output.Data));
    RtlCopyMemory(slot->Pad->Output.Data, packet->reportBuffer, slot->Pad->Output.Length);
    KeReleaseSpinLock(&slot->Pad->Lock, irql);
    VhfAsyncOperationComplete(op, STATUS_SUCCESS);
}

/* Feature reports: none are declared; count them so a client can see what was asked. */
static VOID MsviEvtFeature(_In_ PVOID clientContext, _In_ VHFOPERATIONHANDLE op, _In_ PHID_XFER_PACKET packet, _In_ BOOLEAN get)
{
    MSVI_SLOT* slot = (MSVI_SLOT*)clientContext;
    KIRQL irql;
    KeAcquireSpinLock(&slot->Pad->Lock, &irql);
    if (get) slot->Pad->Output.FeatureGets++;
    else slot->Pad->Output.FeatureSets++;
    slot->Pad->Output.LastFeatureId = packet->reportId;
    KeReleaseSpinLock(&slot->Pad->Lock, irql);
    VhfAsyncOperationComplete(op, get ? STATUS_NOT_SUPPORTED : STATUS_SUCCESS);
}

static VOID MsviEvtGetFeature(_In_ PVOID clientContext, _In_ VHFOPERATIONHANDLE op, _In_opt_ PVOID opContext,
                              _In_ PHID_XFER_PACKET packet)
{
    UNREFERENCED_PARAMETER(opContext);
    MsviEvtFeature(clientContext, op, packet, TRUE);
}

static VOID MsviEvtSetFeature(_In_ PVOID clientContext, _In_ VHFOPERATIONHANDLE op, _In_opt_ PVOID opContext,
                              _In_ PHID_XFER_PACKET packet)
{
    UNREFERENCED_PARAMETER(opContext);
    MsviEvtFeature(clientContext, op, packet, FALSE);
}

VOID MsviEvtDeviceCleanup(_In_ WDFOBJECT Object)
{
    PMSVI_CONTEXT ctx = MsviGetContext((WDFDEVICE)Object);
    ULONG i;
    for (i = 0; i < MSVI_MAX_DEVICES; ++i) MsviDestroySlot(&ctx->Slots[i]);
}

/* hid/pad: NULL for keyboards and mice. For a pad, the filled-in MSVI_PAD,
 * which the slot then owns (freed here on failure). */
static NTSTATUS MsviCreateSlot(_In_ PMSVI_CONTEXT ctx, _Inout_ MSVI_SLOT* slot, _In_ ULONG kind, _In_ ULONG index,
                               _In_opt_ MSVI_PAD* pad, _In_opt_ const MSVI_CREATE_HID_IN* hid)
{
    VHF_CONFIG config;
    NTSTATUS status;
    const BOOLEAN keyboard = kind == MSVI_KIND_KEYBOARD;
    const WCHAR* prefix = keyboard ? L"KBD" : kind == MSVI_KIND_MOUSE ? L"MOU" : kind == MSVI_KIND_XINPUT_PAD ? L"XPD" : L"GPD";
    size_t hwidChars = 0;

    slot->Pad = pad;
    status = RtlStringCbPrintfW(slot->InstanceId, sizeof(slot->InstanceId), L"%s%02lu", prefix, index);
    if (!NT_SUCCESS(status)) goto fail;

    if (pad && hid) {
        VHF_CONFIG_INIT(&config, WdfDeviceWdmGetDeviceObject(ctx->Device), pad->DescriptorLength, pad->Descriptor);
        config.VendorID = hid->VendorId;
        config.ProductID = hid->ProductId;
        config.VersionNumber = hid->Version;
        config.VhfClientContext = slot;
        config.EvtVhfAsyncOperationWriteReport = MsviEvtWriteReport;
        config.EvtVhfAsyncOperationGetFeature = MsviEvtGetFeature;
        config.EvtVhfAsyncOperationSetFeature = MsviEvtSetFeature;
        /* REG_MULTI_SZ: strings up to the empty one; the length counts the final NUL too. */
        while (hwidChars + 1 < MSVI_MAX_HWIDS && pad->HardwareIds[hwidChars]) {
            while (hwidChars + 1 < MSVI_MAX_HWIDS && pad->HardwareIds[hwidChars]) ++hwidChars;
            ++hwidChars; /* the string's own NUL */
        }
        if (hwidChars) {
            config.HardwareIDs = pad->HardwareIds;
            config.HardwareIDsLength = (USHORT)((hwidChars + 1) * sizeof(WCHAR));
        }
    } else {
        VHF_CONFIG_INIT(&config, WdfDeviceWdmGetDeviceObject(ctx->Device),
                        keyboard ? (USHORT)sizeof(g_KeyboardDescriptor) : (USHORT)sizeof(g_MouseDescriptor),
                        keyboard ? g_KeyboardDescriptor : g_MouseDescriptor);
        config.VendorID = MSVI_VENDOR_ID;
        config.ProductID = keyboard ? MSVI_PRODUCT_KEYBOARD : MSVI_PRODUCT_MOUSE;
        config.VersionNumber = (USHORT)index;
    }
    /* Every VHF child has the same device ID (VHF\HID_DEVICE_SYSTEM_VHF), so
     * this instance ID is the only thing keeping siblings apart: two equal
     * ones are a duplicate PDO, which PnP treats as fatal (bugcheck 0xCA).
     * VHF expects the length in bytes *including* the terminating NUL; without
     * it the last character is dropped ("KBD01" and "KBD02" both become "KBD0"). */
    config.InstanceID = slot->InstanceId;
    config.InstanceIDLength = (USHORT)((wcslen(slot->InstanceId) + 1) * sizeof(WCHAR));
    /* No EvtVhfReadyForNextReadReport: VHF queues the reports we submit. */

    status = VhfCreate(&config, &slot->Vhf);
    if (!NT_SUCCESS(status)) {
        slot->Vhf = NULL;
        goto fail;
    }
    slot->Kind = kind;
    slot->Index = index;
    status = VhfStart(slot->Vhf);
    if (!NT_SUCCESS(status)) goto fail;
    return STATUS_SUCCESS;

fail:
    if (slot->Vhf) VhfDelete(slot->Vhf, TRUE);
    if (pad) ExFreePoolWithTag(pad, MSVI_POOL_TAG);
    RtlZeroMemory(slot, sizeof(*slot));
    return status;
}

/* Kind + index define the instance ID, so a repeat would be a duplicate PDO
 * (bugcheck 0xCA). Refuse it; it also keeps each virtual device's identity
 * stable across re-creation, which seat pinning relies on. Then: the first free slot. */
static NTSTATUS MsviFindFreeSlot(_In_ PMSVI_CONTEXT ctx, _In_ ULONG kind, _In_ ULONG index, _Out_ ULONG* slotIndex)
{
    ULONG i;
    *slotIndex = 0;
    for (i = 0; i < MSVI_MAX_DEVICES; ++i)
        if (ctx->Slots[i].Vhf && ctx->Slots[i].Kind == kind && ctx->Slots[i].Index == index) return STATUS_OBJECT_NAME_COLLISION;
    for (i = 0; i < MSVI_MAX_DEVICES; ++i)
        if (!ctx->Slots[i].Vhf) { *slotIndex = i; return STATUS_SUCCESS; }
    return STATUS_INSUFFICIENT_RESOURCES;
}

static MSVI_SLOT* MsviSlotFromId(_In_ PMSVI_CONTEXT ctx, _In_ ULONG id)
{
    if (id == 0 || id > MSVI_MAX_DEVICES) return NULL;
    return ctx->Slots[id - 1].Vhf ? &ctx->Slots[id - 1] : NULL;
}

VOID MsviEvtIoDeviceControl(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, _In_ size_t OutputBufferLength,
                            _In_ size_t InputBufferLength, _In_ ULONG IoControlCode)
{
    PMSVI_CONTEXT ctx = MsviGetContext(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR information = 0;
    ULONG i;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_MSVI_CREATE: {
        MSVI_CREATE_IN* in;
        ULONG* out;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status)) break;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID*)&out, NULL);
        if (!NT_SUCCESS(status)) break;
        if ((in->Kind != MSVI_KIND_KEYBOARD && in->Kind != MSVI_KIND_MOUSE) || in->Index > 999) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = MsviFindFreeSlot(ctx, in->Kind, in->Index, &i);
        if (!NT_SUCCESS(status)) break;
        status = MsviCreateSlot(ctx, &ctx->Slots[i], in->Kind, in->Index, NULL, NULL);
        if (NT_SUCCESS(status)) {
            *out = i + 1;
            information = sizeof(*out);
        }
        break;
    }
    case IOCTL_MSVI_CREATE_HID: {
        MSVI_CREATE_HID_IN* in;
        ULONG* out;
        MSVI_PAD* pad;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status)) break;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID*)&out, NULL);
        if (!NT_SUCCESS(status)) break;
        if (!MsviIsPad(in->Kind) || in->Index > 999 || in->DescriptorLength == 0 || in->DescriptorLength > MSVI_MAX_DESCRIPTOR ||
            in->InputReportLength == 0 || in->InputReportLength > sizeof(((MSVI_REPORT_IN*)0)->Data)) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = MsviFindFreeSlot(ctx, in->Kind, in->Index, &i);
        if (!NT_SUCCESS(status)) break;
        pad = (MSVI_PAD*)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(MSVI_PAD), MSVI_POOL_TAG);
        if (!pad) { status = STATUS_INSUFFICIENT_RESOURCES; break; }
        RtlCopyMemory(pad->Descriptor, in->Descriptor, in->DescriptorLength);
        pad->DescriptorLength = in->DescriptorLength;
        RtlCopyMemory(pad->HardwareIds, in->HardwareIds, sizeof(pad->HardwareIds));
        pad->HardwareIds[MSVI_MAX_HWIDS - 2] = 0; /* always ends in an empty string */
        pad->HardwareIds[MSVI_MAX_HWIDS - 1] = 0;
        pad->InputReportLength = in->InputReportLength;
        KeInitializeSpinLock(&pad->Lock);
        status = MsviCreateSlot(ctx, &ctx->Slots[i], in->Kind, in->Index, pad, in); /* owns pad now */
        if (NT_SUCCESS(status)) {
            *out = i + 1;
            information = sizeof(*out);
        }
        break;
    }
    case IOCTL_MSVI_OUTPUT: {
        MSVI_DESTROY_IN* in;
        MSVI_OUTPUT_OUT* out;
        MSVI_SLOT* slot;
        KIRQL irql;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status)) break;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID*)&out, NULL);
        if (!NT_SUCCESS(status)) break;
        slot = MsviSlotFromId(ctx, in->Id);
        if (!slot || !slot->Pad) { status = STATUS_NOT_FOUND; break; }
        KeAcquireSpinLock(&slot->Pad->Lock, &irql);
        *out = slot->Pad->Output;
        KeReleaseSpinLock(&slot->Pad->Lock, irql);
        information = sizeof(*out);
        break;
    }
    case IOCTL_MSVI_DESTROY: {
        MSVI_DESTROY_IN* in;
        MSVI_SLOT* slot;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status)) break;
        if (in->Id == 0) {
            for (i = 0; i < MSVI_MAX_DEVICES; ++i) MsviDestroySlot(&ctx->Slots[i]);
            status = STATUS_SUCCESS;
            break;
        }
        slot = MsviSlotFromId(ctx, in->Id);
        if (!slot) { status = STATUS_NOT_FOUND; break; }
        MsviDestroySlot(slot);
        status = STATUS_SUCCESS;
        break;
    }
    case IOCTL_MSVI_REPORT: {
        MSVI_REPORT_IN* in;
        MSVI_SLOT* slot;
        HID_XFER_PACKET packet;
        ULONG expected;
        size_t inLen = 0;
        /* Only the header is required: older clients send a shorter Data. */
        status = WdfRequestRetrieveInputBuffer(Request, MSVI_REPORT_HEADER + 1, (PVOID*)&in, &inLen);
        if (!NT_SUCCESS(status)) break;
        slot = MsviSlotFromId(ctx, in->Id);
        if (!slot) { status = STATUS_NOT_FOUND; break; }
        if (slot->Pad) {
            /* The pad's layout is the client's: the length is all there is to check. */
            if (in->Length != slot->Pad->InputReportLength || inLen < MSVI_REPORT_HEADER + in->Length) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
        } else {
            expected = slot->Kind == MSVI_KIND_KEYBOARD ? MSVI_KEYBOARD_REPORT_LEN : MSVI_MOUSE_REPORT_LEN;
            if (in->Length != expected || inLen < MSVI_REPORT_HEADER + expected ||
                in->Data[0] != (slot->Kind == MSVI_KIND_KEYBOARD ? MSVI_REPORT_ID_KEYBOARD : MSVI_REPORT_ID_MOUSE)) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
        }
        packet.reportBuffer = in->Data; /* VHF copies the report into its own queue */
        packet.reportBufferLen = in->Length;
        packet.reportId = in->Data[0];
        status = VhfReadReportSubmit(slot->Vhf, &packet);
        break;
    }
    case IOCTL_MSVI_LIST: {
        MSVI_LIST_OUT* out;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID*)&out, NULL);
        if (!NT_SUCCESS(status)) break;
        RtlZeroMemory(out, sizeof(*out));
        for (i = 0; i < MSVI_MAX_DEVICES; ++i) {
            if (!ctx->Slots[i].Vhf) continue;
            out->Devices[out->Count].Id = i + 1;
            out->Devices[out->Count].Kind = ctx->Slots[i].Kind;
            out->Devices[out->Count].Index = ctx->Slots[i].Index;
            out->Count++;
        }
        information = sizeof(*out);
        break;
    }
    default:
        break;
    }
    WdfRequestCompleteWithInformation(Request, status, information);
}
