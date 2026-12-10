/* Contract between the Multiseat input filter (drivers/input) and user mode
 * (MultiseatInputCtl, later the service's router). Plain C: included by the
 * kernel driver too.
 *
 * The filter is a class upper filter for Keyboard and Mouse placed *below*
 * kbdclass/mouclass (first in UpperFilters), the kbfiltr/moufiltr position:
 * it hooks the class connect IOCTL and sees every input packet of a device
 * before the class driver does, tagged with the device it came from.
 *
 * Per device (by instance ID) a route decides what happens to its packets:
 *   PASS      deliver as normal (default; no route = PASS)
 *   DROP      deliver to nobody
 *   REDIRECT  deliver into another filtered device's stream of the same kind,
 *             so the input appears to come from that device (e.g. a physical
 *             keyboard feeding a seat's virtual keyboard)
 * It attaches to Multiseat's virtual devices (hardware ID contains VID_1209)
 * and to the physical devices the service lists (attach_list.h). Control device: \\.\MultiseatInput,
 * SYSTEM and Administrators only, present while any device is attached. */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#include <windows.h>
#include <winioctl.h>
#endif

#define MSIN_SERVICE_NAME    L"MultiseatInput"
#define MSIN_NT_DEVICE_NAME  L"\\Device\\MultiseatInput"
#define MSIN_DOS_DEVICE_NAME L"\\DosDevices\\MultiseatInput"
#define MSIN_USER_PATH       L"\\\\.\\MultiseatInput"
#define MSIN_ATTACH_MATCH    L"VID_1209"

#define MSIN_MAX_ID      200
#define MSIN_MAX_DEVICES 32
#define MSIN_MAX_ROUTES  32

#define MSIN_MODE_PASS     0
#define MSIN_MODE_DROP     1
#define MSIN_MODE_REDIRECT 2

#define MSIN_KIND_UNKNOWN  0   /* attached, class driver not connected yet */
#define MSIN_KIND_KEYBOARD 1
#define MSIN_KIND_MOUSE    2

#define MSIN_IOCTL(n, access) CTL_CODE(FILE_DEVICE_UNKNOWN, 0xB00 + (n), METHOD_BUFFERED, access)
#define IOCTL_MSIN_SET_ROUTE   MSIN_IOCTL(0, FILE_WRITE_ACCESS) /* in MSIN_ROUTE                        */
#define IOCTL_MSIN_CLEAR_ROUTE MSIN_IOCTL(1, FILE_WRITE_ACCESS) /* in MSIN_ROUTE (InstanceId "" = all)  */
#define IOCTL_MSIN_QUERY       MSIN_IOCTL(2, FILE_READ_ACCESS)  /* out MSIN_STATUS                      */

typedef struct _MSIN_ROUTE {
    WCHAR InstanceId[MSIN_MAX_ID];       /* source device (its keyboard/mouse collection) */
    ULONG Mode;                          /* MSIN_MODE_* */
    WCHAR TargetInstanceId[MSIN_MAX_ID]; /* REDIRECT: destination device of the same kind */
} MSIN_ROUTE;

typedef struct _MSIN_DEVICE_STATUS {
    WCHAR InstanceId[MSIN_MAX_ID];
    ULONG Kind;                          /* MSIN_KIND_* */
    ULONG Mode;                          /* effective route mode */
    WCHAR TargetInstanceId[MSIN_MAX_ID];
    ULONG Packets;                       /* input packets produced by this device */
    ULONG Passed;
    ULONG Dropped;
    ULONG Redirected;
    ULONG RedirectFailed;                /* target missing / not connected / wrong kind: dropped */
} MSIN_DEVICE_STATUS;

typedef struct _MSIN_STATUS {
    ULONG DeviceCount;
    ULONG RouteCount;
    MSIN_DEVICE_STATUS Devices[MSIN_MAX_DEVICES];
    MSIN_ROUTE Routes[MSIN_MAX_ROUTES];
} MSIN_STATUS;
