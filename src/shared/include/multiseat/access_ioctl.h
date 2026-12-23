/* Contract between the Multiseat device-access filter (drivers/access) and
 * user mode (MultiseatAccessCtl, later the service). Plain C: included by the
 * kernel driver too.
 *
 * The filter is a class upper filter (Keyboard, Mouse, HIDClass) that only
 * attaches to devices whose hardware IDs contain one of its target strings
 * (Multiseat's own virtual devices, VID_1209; every game controller collection,
 * HID_DEVICE_SYSTEM_GAME; the service's attach list). On each attached stack it
 * checks every user-mode IRP_MJ_CREATE: the opener must be allowed by the
 * device's mask (game controllers: every read, write and IOCTL too): bit 0 = session 0, bit 1+s = seat s, where the service tells
 * the filter which sessions are which seat's (IOCTL_MSAC_SET_SESSION_MAP). Seat
 * bits, not session bits: session IDs keep growing with every sign-in, seats
 * do not (a session-bit mask stopped working at session 62). Devices without a policy are not restricted
 * (dormant pass-through), and kernel-mode opens (win32k's input thread, other
 * drivers) are always allowed.
 *
 * Control device: \\.\MultiseatAccess, SYSTEM and Administrators only. It
 * exists while at least one device is attached. */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#include <windows.h>
#include <winioctl.h>
#endif

#define MSAC_SERVICE_NAME      L"MultiseatAccess"
#define MSAC_NT_DEVICE_NAME    L"\\Device\\MultiseatAccess"
#define MSAC_DOS_DEVICE_NAME   L"\\DosDevices\\MultiseatAccess"
#define MSAC_USER_PATH         L"\\\\.\\MultiseatAccess"
#define MSAC_ATTACH_MATCH      L"VID_1209"   /* Multiseat's virtual devices; plus attach_list.h */

#define MSAC_MAX_ID         200   /* WCHARs, instance IDs are upper-cased */
#define MSAC_MAX_POLICIES   256
#define MSAC_MAX_DEVICES    192
#define MSAC_MAX_SEATS      61    /* seat bits 1..61; bits 62/63 are flags */
#define MSAC_SEAT_BIT(seat) (1ull << (1 + (seat)))
#define MSAC_MAX_MAP        256   /* session -> seat entries */

#define MSAC_IOCTL(n, access) CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA00 + (n), METHOD_BUFFERED, access)
#define IOCTL_MSAC_SET_POLICY   MSAC_IOCTL(0, FILE_WRITE_ACCESS) /* in MSAC_POLICY                       */
#define IOCTL_MSAC_CLEAR_POLICY MSAC_IOCTL(1, FILE_WRITE_ACCESS) /* in MSAC_POLICY (InstanceId "" = all) */
#define IOCTL_MSAC_QUERY        MSAC_IOCTL(2, FILE_READ_ACCESS)  /* out MSAC_STATUS                      */
/* in MSAC_POLICY (InstanceId of a filtered stack; AllowedSessions ignored), out ULONGLONG handle.
 * Opens the device for reading from kernel mode (kbdclass/mouclass refuse user-mode readers) and
 * returns the handle in the caller's process: the seat's input source for its session, handed to
 * termsrv through the protocol provider (GetInputHandles) like RDP's terminpt handles. */
#define IOCTL_MSAC_OPEN_DEVICE  MSAC_IOCTL(3, FILE_WRITE_ACCESS)
/* in MSAC_POLICY with AllowedSessions = a session ID (MSAC_NO_SESSION_TAG removes the tag).
 * When the stack is added, the filter sets DEVPKEY_Device_SessionId on its PDO, as RDP's
 * terminpt keyboards/mice carry: win32k scopes keyboards/mice to sessions by it. The
 * property is volatile and reset when a device starts, so it must be in place before the
 * device is (re)created. */
#define IOCTL_MSAC_SET_SESSION_TAG MSAC_IOCTL(4, FILE_WRITE_ACCESS)
#define MSAC_NO_SESSION_TAG        (~0ull)
/* in MSAC_SESSION_MAP: which sessions are which seat's (replaces the whole map). A session not in
 * the map has no seat bit; session 0 is always bit 0. Drivers without it (STATUS_INVALID_DEVICE_REQUEST)
 * read the mask as session bits (bit n = session n), as before. */
#define IOCTL_MSAC_SET_SESSION_MAP MSAC_IOCTL(5, FILE_WRITE_ACCESS)

typedef struct _MSAC_SESSION_SEAT {
    ULONG SessionId;
    ULONG Seat;                      /* 0..MSAC_MAX_SEATS-1 (0 = the Desktop) */
} MSAC_SESSION_SEAT;

typedef struct _MSAC_SESSION_MAP {
    ULONG Count;
    MSAC_SESSION_SEAT Entries[MSAC_MAX_MAP];
} MSAC_SESSION_MAP;

typedef struct _MSAC_POLICY {
    WCHAR InstanceId[MSAC_MAX_ID];   /* device instance ID of the attached stack (e.g. the HID collection) */
    ULONGLONG AllowedSessions;       /* bit 0: session 0; bit 1+s (MSAC_SEAT_BIT): seat s's sessions may open it from user mode */
} MSAC_POLICY;

/* Flag in AllowedSessions (bit 63): check kernel-mode opens too.
 * For seat virtual keyboards/mice: kbdclass allows one reader, so the console session's
 * win32k (which opens every keyboard from kernel mode, in csrss of its session) must not
 * claim a seat's device; the seat's session gets it through the protocol provider. */
#define MSAC_POLICY_INCLUDE_KERNEL (1ull << 63)
/* Flag (bit 62): session 0 means only the process that sets the policies (the Multiseat service),
 * not every service. For game controllers: Windows' GameInput service runs in session 0, reads
 * every controller it may open and hands their input to the focused app in any session, so a
 * seat's controller would reach the Desktop (and the other way round). The GameInput copy inside
 * each seat's session still reads that seat's controllers. */
#define MSAC_POLICY_SESSION0_SERVICE_ONLY (1ull << 62)
#define MSAC_SESSION_MASK          (~(MSAC_POLICY_INCLUDE_KERNEL | MSAC_POLICY_SESSION0_SERVICE_ONLY))

typedef struct _MSAC_DEVICE_STATUS {
    WCHAR InstanceId[MSAC_MAX_ID];
    ULONG HasPolicy;
    ULONGLONG AllowedSessions;
    ULONG Allowed;                   /* user-mode opens allowed / denied since attach */
    ULONG Denied;
    ULONG LastDeniedSession;
    ULONG LastDeniedProcessId;
} MSAC_DEVICE_STATUS;

typedef struct _MSAC_STATUS {
    ULONG DeviceCount;
    ULONG PolicyCount;
    MSAC_DEVICE_STATUS Devices[MSAC_MAX_DEVICES];
    MSAC_POLICY Policies[MSAC_MAX_POLICIES];   /* includes policies for devices not attached yet */
} MSAC_STATUS;
