/* Contract between the Multiseat virtual input driver (drivers/vinput, KMDF +
 * Virtual HID Framework) and its user-mode clients (MultiseatVInputCtl, later
 * the service's router). Plain C: included by the kernel driver too.
 *
 * The driver is a root-enumerated device exposing one control interface. Each
 * CREATE makes a separate virtual HID keyboard or mouse (its own device node
 * and instance ID), so tests can pin individual virtual devices to seats.
 * Only SYSTEM and Administrators may open the interface (set in the INF):
 * a virtual keyboard is an input-injection capability. */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#include <windows.h>
#include <winioctl.h>
#endif

/* {6B3C2E1A-4F7D-4C8B-9E52-1A7D3F0C9B44} */
static const GUID GUID_DEVINTERFACE_MULTISEAT_VINPUT =
    { 0x6b3c2e1a, 0x4f7d, 0x4c8b, { 0x9e, 0x52, 0x1a, 0x7d, 0x3f, 0x0c, 0x9b, 0x44 } };

#define MSVI_HARDWARE_ID      L"Root\\MultiseatVInput"
#define MSVI_MAX_DEVICES      80 /* 32 seats x keyboard + mouse, and test devices */
#define MSVI_VENDOR_ID        0x1209   /* pid.codes open-source VID */
#define MSVI_PRODUCT_KEYBOARD 0x0001   /* pid.codes test PIDs */
#define MSVI_PRODUCT_MOUSE    0x0002

#define MSVI_KIND_KEYBOARD 1
#define MSVI_KIND_MOUSE    2
/* Game pads. The driver does not know their layout: the client sends the HID
 * report descriptor (CREATE_HID), so pad layouts live in user mode
 * (vinput_client.cpp). The kind only names them: instance ID XPD01 / GPD01.
 *   XINPUT_PAD:    Xbox-style HID pad with Xbox hardware IDs, so Windows puts its
 *                  XInput driver (xinputhid) on it: XInput and GameInput games see it.
 *   GAMEINPUT_PAD: a plain HID gamepad (pid.codes IDs): GameInput, raw input,
 *                  DirectInput and browsers see it; XInput does not. */
#define MSVI_KIND_XINPUT_PAD    3
#define MSVI_KIND_GAMEINPUT_PAD 4

#define MSVI_IOCTL(n, access) CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900 + (n), METHOD_BUFFERED, access)
#define IOCTL_MSVI_CREATE  MSVI_IOCTL(0, FILE_WRITE_ACCESS) /* in MSVI_CREATE_IN,  out ULONG id */
#define IOCTL_MSVI_DESTROY MSVI_IOCTL(1, FILE_WRITE_ACCESS) /* in MSVI_DESTROY_IN              */
#define IOCTL_MSVI_REPORT  MSVI_IOCTL(2, FILE_WRITE_ACCESS) /* in MSVI_REPORT_IN               */
#define IOCTL_MSVI_LIST    MSVI_IOCTL(3, FILE_READ_ACCESS)  /* out MSVI_LIST_OUT               */
#define IOCTL_MSVI_CREATE_HID MSVI_IOCTL(4, FILE_WRITE_ACCESS) /* in MSVI_CREATE_HID_IN, out ULONG id */
#define IOCTL_MSVI_OUTPUT  MSVI_IOCTL(5, FILE_READ_ACCESS)  /* in MSVI_DESTROY_IN (id), out MSVI_OUTPUT_OUT */

typedef struct _MSVI_CREATE_IN {
    ULONG Kind;   /* MSVI_KIND_* */
    ULONG Index;  /* caller's label (0-999); becomes part of the instance ID, e.g. KBD01, KBD123 */
} MSVI_CREATE_IN;

#define MSVI_MAX_DESCRIPTOR 512
#define MSVI_MAX_HWIDS      128 /* WCHARs */

typedef struct _MSVI_CREATE_HID_IN {
    ULONG Kind;               /* MSVI_KIND_XINPUT_PAD or MSVI_KIND_GAMEINPUT_PAD */
    ULONG Index;              /* as for CREATE */
    USHORT VendorId, ProductId, Version;
    USHORT DescriptorLength;  /* bytes used in Descriptor */
    UCHAR Descriptor[MSVI_MAX_DESCRIPTOR];
    /* REG_MULTI_SZ for the VHF device ("VHF\VID_045E&PID_02FF&IG_00", two NULs at the end); the HID
     * device below gets the same IDs with HID\ in front. Empty = VHF's default. */
    WCHAR HardwareIds[MSVI_MAX_HWIDS];
    ULONG InputReportLength;  /* bytes REPORT must send, report ID included */
} MSVI_CREATE_HID_IN;

typedef struct _MSVI_DESTROY_IN {
    ULONG Id;     /* from CREATE; 0 = destroy all */
} MSVI_DESTROY_IN;

/* Input reports, including the report ID byte:
 *   keyboard (ID 1): [0x01, modifiers, 0, key0..key5]          9 bytes
 *       modifiers: 0x01 LCtrl, 0x02 LShift, 0x04 LAlt, 0x08 LWin
 *       keys: HID keyboard usages (0x04 = 'a' ...), 0 = none
 *   mouse (ID 2):    [0x02, buttons, dx, dy, wheel]            5 bytes
 *       buttons: 0x01 left, 0x02 right, 0x04 middle, 0x08 back, 0x10 forward
 *       dx, dy, wheel: signed 8-bit relative values */
#define MSVI_REPORT_ID_KEYBOARD 1
#define MSVI_REPORT_ID_MOUSE    2
#define MSVI_KEYBOARD_REPORT_LEN 9
#define MSVI_MOUSE_REPORT_LEN    5

/* Pads' reports follow their descriptor (vinput_client.cpp). Older clients send
 * the 16-byte Data of earlier versions; the driver reads only Length bytes. */
typedef struct _MSVI_REPORT_IN {
    ULONG Id;
    ULONG Length;
    UCHAR Data[64];
} MSVI_REPORT_IN;
#define MSVI_REPORT_HEADER 8 /* Id + Length */

/* What Windows last sent a pad: output reports (rumble, LEDs) and feature requests. */
typedef struct _MSVI_OUTPUT_OUT {
    ULONG Writes;        /* output reports so far */
    ULONG Length;        /* of the last one */
    UCHAR Data[64];
    ULONG FeatureGets, FeatureSets;
    UCHAR LastFeatureId;
} MSVI_OUTPUT_OUT;

typedef struct _MSVI_DEVICE_INFO {
    ULONG Id;
    ULONG Kind;
    ULONG Index;
} MSVI_DEVICE_INFO;

typedef struct _MSVI_LIST_OUT {
    ULONG Count;
    MSVI_DEVICE_INFO Devices[MSVI_MAX_DEVICES];
} MSVI_LIST_OUT;
