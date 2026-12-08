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
