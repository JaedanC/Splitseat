/* A seat's frames, handed from MultiseatSeatDisplay to the compositor.
 *
 * The display driver (UMDF host, session 0) receives every frame of each of a seat session's
 * monitors through its IddCx swap chain and copies it, GPU to GPU, into one of MSSF_RING
 * shared textures. The compositor opens those textures on the same adapter and presents the
 * newest one on a physical monitor (or a window, in test mode). No CPU copies.
 *
 * Objects, all in the Global\ namespace (session = the seat's session id, monitor = the seat
 * monitor's index, 0..MSSD_MAX_MONITORS-1):
 *   section   Global\MultiseatSeatFrames<session>_<monitor>                 MSSF_HEADER
 *   event     Global\MultiseatSeatFrameReady<session>_<monitor>             auto-reset; set for each frame
 *   textures  Global\MultiseatSeatFrame<session>_<monitor>_<gen>_<i>        NT shared handles, keyed mutex
 *
 * Protocol: the producer writes texture i under keyed-mutex key 0 (AcquireSync(0, 0): a frame
 * is dropped rather than waited for if the compositor is still reading that texture), then
 * publishes Latest = i, increments FrameCount and sets the event. The consumer reads Latest,
 * takes the same texture with AcquireSync(0, ...), samples it and releases key 0. Generation
 * changes when the textures are recreated (new size or format, new swap chain); the consumer
 * then reopens them by name. Shared by user mode and the UMDF driver. */
#pragma once

#define MSSF_MAGIC 0x4653534DUL /* 'MSSF' */
#define MSSF_VERSION 2UL        /* 2: per-monitor names */
#define MSSF_RING 3UL

#define MSSF_SECTION_FMT L"Global\\MultiseatSeatFrames%lu_%lu"            /* session, monitor */
#define MSSF_EVENT_FMT L"Global\\MultiseatSeatFrameReady%lu_%lu"          /* session, monitor */
#define MSSF_TEXTURE_FMT L"Global\\MultiseatSeatFrame%lu_%lu_%lu_%lu"     /* session, monitor, generation, index */

/* Test sources (src/tools/testsource): "sessions" from MSSF_TEST_SESSION_BASE up are synthetic
 * frame sources in the consumer's own session; seat N while simulating (or a seat whose
 * account is "test:N") shows source MSSF_TEST_SESSION_BASE + N. Their objects use the
 * session-local namespace, so no privilege is needed to create them. */
#define MSSF_TEST_SESSION_BASE 0x10000UL
#define MSSF_LOCAL_SECTION_FMT L"Local\\MultiseatSeatFrames%lu_%lu"
#define MSSF_LOCAL_EVENT_FMT L"Local\\MultiseatSeatFrameReady%lu_%lu"
#define MSSF_LOCAL_TEXTURE_FMT L"Local\\MultiseatSeatFrame%lu_%lu_%lu_%lu"

#ifdef __cplusplus
#include <cstdio>
enum class MssfName { Section, Event, Texture };
template <size_t N>
inline void MssfFormat(wchar_t (&out)[N], MssfName kind, ULONG session, ULONG monitor, ULONG generation = 0, ULONG index = 0)
{
    const bool test = session >= MSSF_TEST_SESSION_BASE;
    switch (kind) {
    case MssfName::Section: swprintf_s(out, test ? MSSF_LOCAL_SECTION_FMT : MSSF_SECTION_FMT, session, monitor); break;
    case MssfName::Event: swprintf_s(out, test ? MSSF_LOCAL_EVENT_FMT : MSSF_EVENT_FMT, session, monitor); break;
    case MssfName::Texture: swprintf_s(out, test ? MSSF_LOCAL_TEXTURE_FMT : MSSF_TEXTURE_FMT, session, monitor, generation, index); break;
    }
}
#endif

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
    ULONG Monitor;        /* the seat monitor these frames belong to */
    volatile LONG64 FrameCount; /* frames published since the section was created */
    volatile LONG64 PublishQpc; /* QueryPerformanceCounter when Latest was published */
    volatile LONG64 Dropped;    /* frames skipped because the compositor held the texture */
} MSSF_HEADER;
