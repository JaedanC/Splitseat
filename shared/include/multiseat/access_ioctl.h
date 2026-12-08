/* Contract between the Multiseat device-access filter (drivers/access) and
 * user mode (MultiseatAccessCtl, later the service). Plain C: included by the
 * kernel driver too.
 *
 * The filter is a class upper filter (Keyboard, Mouse, HIDClass) that only
 * attaches to devices whose hardware IDs contain one of its target strings
 * (v1: Multiseat's own virtual devices, VID_1209). On each attached stack it
 * checks every user-mode IRP_MJ_CREATE: the opener's session must be in the
 * device's allowed-session mask. Devices without a policy are not restricted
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
#define MSAC_ATTACH_MATCH      L"VID_1209"   /* v1: only Multiseat's virtual devices */

#define MSAC_MAX_ID         200   /* WCHARs, instance IDs are upper-cased */
#define MSAC_MAX_POLICIES   64
#define MSAC_MAX_DEVICES    32

#define MSAC_IOCTL(n, access) CTL_CODE(FILE_DEVICE_UNKNOWN, 0xA00 + (n), METHOD_BUFFERED, access)
#define IOCTL_MSAC_SET_POLICY   MSAC_IOCTL(0, FILE_WRITE_ACCESS) /* in MSAC_POLICY                       */
#define IOCTL_MSAC_CLEAR_POLICY MSAC_IOCTL(1, FILE_WRITE_ACCESS) /* in MSAC_POLICY (InstanceId "" = all) */
#define IOCTL_MSAC_QUERY        MSAC_IOCTL(2, FILE_READ_ACCESS)  /* out MSAC_STATUS                      */

typedef struct _MSAC_POLICY {
    WCHAR InstanceId[MSAC_MAX_ID];   /* device instance ID of the attached stack (e.g. the HID collection) */
    ULONGLONG AllowedSessions;       /* bit n: session n may open the device from user mode */
} MSAC_POLICY;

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
