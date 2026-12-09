/* A seat's frames, handed from MultiseatSeatDisplay to the compositor.
 *
 * The display driver (UMDF host, session 0) receives every frame of a seat session's desktop
 * through its IddCx swap chain and copies it, GPU to GPU, into one of MSSF_RING shared
 * textures. The compositor opens those textures on the same adapter and presents the newest
 * one on a physical monitor (or a window, in test mode). No CPU copies.
 *
 * Objects, all in the Global\ namespace (%lu = the seat's session id):
 *   section   Global\MultiseatSeatFrames<session>              MSSF_HEADER
 *   event     Global\MultiseatSeatFrameReady<session>          auto-reset; set for each frame
 *   textures  Global\MultiseatSeatFrame<session>_<gen>_<i>     NT shared handles, keyed mutex
 *
 * Protocol: the producer writes texture i under keyed-mutex key 0 (AcquireSync(0, 0): a frame
 * is dropped rather than waited for if the compositor is still reading that texture), then
 * publishes Latest = i, increments FrameCount and sets the event. The consumer reads Latest,
 * takes the same texture with AcquireSync(0, ...), samples it and releases key 0. Generation
 * changes when the textures are recreated (new size or format, new swap chain); the consumer
 * then reopens them by name. Shared by user mode and the UMDF driver; plain C. */
#pragma once

#define MSSF_MAGIC 0x4653534DUL /* 'MSSF' */
#define MSSF_VERSION 1UL
#define MSSF_RING 3UL

#define MSSF_SECTION_FMT L"Global\\MultiseatSeatFrames%lu"
#define MSSF_EVENT_FMT L"Global\\MultiseatSeatFrameReady%lu"
#define MSSF_TEXTURE_FMT L"Global\\MultiseatSeatFrame%lu_%lu_%lu" /* session, generation, index */

typedef struct _MSSF_HEADER {
    ULONG Magic;          /* MSSF_MAGIC once the producer has filled it in */
    ULONG Version;        /* MSSF_VERSION */
    ULONG Session;
    volatile LONG Generation; /* bumps whenever the textures are recreated; 0 = none yet */
    ULONG Width, Height;
    ULONG Format;         /* DXGI_FORMAT (B8G8R8A8_UNORM for the desktop) */
    ULONG RingSize;       /* MSSF_RING */
    LUID Adapter;         /* the adapter the textures live on; open them with a device there */
    volatile LONG Latest; /* index of the newest complete frame, -1 = none */
    ULONG Reserved;
    volatile LONG64 FrameCount; /* frames published since the section was created */
    volatile LONG64 PublishQpc; /* QueryPerformanceCounter when Latest was published */
    volatile LONG64 Dropped;    /* frames skipped because the compositor held the texture */
} MSSF_HEADER;
