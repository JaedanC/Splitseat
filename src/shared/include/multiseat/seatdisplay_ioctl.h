/* MultiseatSeatDisplay: requests from the protocol provider to the seat display driver.
 *
 * A remote session's display layout can only be set when the protocol hands the driver
 * over: termsrv calls the provider's IWRdsWddmIddProps1::OnDriverLoad(session, interface
 * path); the provider opens that path and sends IOCTL_MSSD_CONNECT, and the driver creates
 * the monitor and sets the layout inside the request (as RdpIdd does for rdpcorets).
 * Earlier (in EvtIddCxAdapterInitFinished) dxgkrnl live-dumps and termsrv drops the
 * session; later the kernel refuses the layout. Shared by user mode and the UMDF driver. */
#pragma once

/* CTL_CODE(0x8000, 0x900, METHOD_BUFFERED, FILE_ANY_ACCESS), spelled out: no winioctl.h, whose GUID
 * section clashes with initguid.h in the driver. */
#define IOCTL_MSSD_CONNECT 0x80002400UL /* in MSSD_CONNECT */

typedef struct _MSSD_CONNECT {
    ULONG Size;          /* sizeof(MSSD_CONNECT) */
    ULONG Width, Height; /* the seat's resolution; must be one of the driver's modes */
    ULONG RefreshHz;     /* 60 */
    ULONG WidthMm, HeightMm; /* physical size of the seat's real monitor, 0 = unknown */
} MSSD_CONNECT;

/* The seat's monitors, from the compositor's layout (any time after the connect): the driver
 * creates or removes virtual monitors to match, offers each one exactly its size as a mode,
 * and arranges them side by side as one desktop (monitor 0 primary, then left to right). Each
 * monitor's frames are published separately (seatframes.h, monitor index). Sizes are rounded
 * by the driver (width to a multiple of 8, height to even). CTL_CODE(0x8000, 0x901,
 * METHOD_BUFFERED, FILE_ANY_ACCESS). */
#define IOCTL_MSSD_SET_MONITORS 0x80002404UL /* in MSSD_SET_MONITORS */
#define MSSD_MAX_MONITORS 4

typedef struct _MSSD_MONITOR {
    ULONG Width, Height;
    ULONG RefreshHz;         /* 0 = 60 */
    ULONG WidthMm, HeightMm; /* 0 = derived from the size at 96 dpi */
} MSSD_MONITOR;

typedef struct _MSSD_SET_MONITORS {
    ULONG Size;  /* sizeof(MSSD_SET_MONITORS) */
    ULONG Count; /* 1..MSSD_MAX_MONITORS */
    MSSD_MONITOR Monitors[MSSD_MAX_MONITORS];
} MSSD_SET_MONITORS;

/* termsrv's remote display device interface of the seat display, opened by the provider and
 * the compositor: \\?\SWD#RemoteDisplayEnum#MultiseatSeatDisplay&SessionId_NNNN#{this} */
#define MSSD_INTERFACE_GUID_TEXT L"{1ca05181-a699-450a-9a0c-de4fbe3ddd89}"
