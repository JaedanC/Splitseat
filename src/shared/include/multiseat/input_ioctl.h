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
 * On top of that one route, COPY routes (driver version 2) deliver the same input into more
 * devices' streams as well, one route per (device, target): Broadcast, one keyboard typing into
 * several seats. A COPY whose target is the device itself means "its own stream too" (the
 * Desktop). Every target gets the input at most once; hotkeys are caught once, before any.
 * It attaches to Multiseat's virtual devices (hardware ID contains VID_1209)
 * and to the physical devices the service lists (attach_list.h). Control device: \\.\MultiseatInput,
 * SYSTEM and Administrators only, present while any device is attached.
 *
 * Hotkeys: on every filtered keyboard the filter watches for a few shortcuts (modifiers + one
 * key; slot MSIN_HOTKEY_VIEWS: show/hide the seat screens, default Ctrl+Alt+PageUp; slot
 * MSIN_HOTKEY_NEXT_SEAT: the KVM's next step, default Ctrl+Alt+PageDown). The key's press,
 * repeats and release are swallowed (nobody sees them). On the key's press the slot's counter
 * goes up and the keyboard is remembered, and whoever got the held modifiers' presses gets their
 * releases at once (so none stays stuck when the keyboard moves); pressing the key again with
 * the modifiers still held fires again, like Alt+Tab. The service polls
 * IOCTL_MSIN_HOTKEY_STATUS. Detected before routing, so they work whichever seat the keyboard
 * currently feeds. */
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
#define MSIN_MAX_DEVICES 192 /* keyboard/mouse collections: 32 seats' virtual ones plus the PC's own */
#define MSIN_MAX_ROUTES  384 /* the devices' routes plus Broadcast copies */

#define MSIN_MODE_PASS     0
#define MSIN_MODE_DROP     1
#define MSIN_MODE_REDIRECT 2
#define MSIN_MODE_COPY     3   /* also deliver into TargetInstanceId (version 2) */

#define MSIN_VERSION       2   /* IOCTL_MSIN_VERSION; a driver without it is version 1 (no COPY) */

#define MSIN_KIND_UNKNOWN  0   /* attached, class driver not connected yet */
#define MSIN_KIND_KEYBOARD 1
#define MSIN_KIND_MOUSE    2

#define MSIN_IOCTL(n, access) CTL_CODE(FILE_DEVICE_UNKNOWN, 0xB00 + (n), METHOD_BUFFERED, access)
#define IOCTL_MSIN_SET_ROUTE   MSIN_IOCTL(0, FILE_WRITE_ACCESS) /* in MSIN_ROUTE                        */
#define IOCTL_MSIN_CLEAR_ROUTE MSIN_IOCTL(1, FILE_WRITE_ACCESS) /* in MSIN_ROUTE (InstanceId "" = all)  */
#define IOCTL_MSIN_QUERY       MSIN_IOCTL(2, FILE_READ_ACCESS)  /* out MSIN_STATUS                      */
#define IOCTL_MSIN_SET_HOTKEY  MSIN_IOCTL(3, FILE_WRITE_ACCESS) /* in MSIN_HOTKEY                       */
#define IOCTL_MSIN_HOTKEY_STATUS MSIN_IOCTL(4, FILE_READ_ACCESS) /* out MSIN_HOTKEY_STATUS              */
#define IOCTL_MSIN_VERSION     MSIN_IOCTL(5, FILE_READ_ACCESS)  /* out ULONG MSIN_VERSION                */
/* SET_ROUTE: Mode PASS/DROP/REDIRECT replaces the device's route; Mode COPY adds (or keeps) the
 * copy into TargetInstanceId. CLEAR_ROUTE: InstanceId "" clears every route and copy; Mode COPY
 * with a target clears that copy; any other mode clears the device's route (its copies stay). */

#define MSIN_MAX_HOTKEYS      4
#define MSIN_HOTKEY_NEXT_SEAT 0   /* default Ctrl+Alt+PageDown */
#define MSIN_HOTKEY_VIEWS     1   /* default Ctrl+Alt+PageUp */
#define MSIN_HOTKEY_DESK      2   /* default Ctrl+Alt+Insert: a shared desk's next seat (set by the service) */

#define MSIN_HOTKEY_MOD_CTRL  1   /* either side; the held set must match exactly */
#define MSIN_HOTKEY_MOD_ALT   2
#define MSIN_HOTKEY_MOD_SHIFT 4
#define MSIN_HOTKEY_MOD_WIN   8

typedef struct _MSIN_HOTKEY {
    ULONG Slot;                          /* < MSIN_MAX_HOTKEYS */
    ULONG MakeCode;                      /* set-1 scan code (with or without the E0 prefix) */
    ULONG Modifiers;                     /* MSIN_HOTKEY_MOD_*: needs CTRL, ALT or WIN */
    ULONG Enabled;                       /* 0 = slot unused */
} MSIN_HOTKEY;

typedef struct _MSIN_HOTKEY_STATUS {
    ULONG Count[MSIN_MAX_HOTKEYS];                     /* completed since the driver loaded */
    WCHAR LastInstanceId[MSIN_MAX_HOTKEYS][MSIN_MAX_ID]; /* keyboard that completed the last one */
} MSIN_HOTKEY_STATUS;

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
