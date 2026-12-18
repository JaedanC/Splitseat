// Each seat's colour (frontend, compositor). The first eight are the hand-picked ones Splitseat has
// always used (Desktop blue, Seat 1 orange, Seat 2 green, ...); further seats get hues spread by the
// golden angle, alternating lightness, so neighbours stay easy to tell apart.
#pragma once
#include <multiseat/protocol.h>

#include <array>
#include <cmath>

namespace multiseat {

struct Rgb { float r, g, b; };

inline Rgb SeatColor(int seat)
{
    static const Rgb kFirst[8] = { { 0.30f, 0.60f, 1.00f }, { 1.00f, 0.60f, 0.20f }, { 0.35f, 0.85f, 0.40f }, { 0.80f, 0.45f, 1.00f },
                                   { 1.00f, 0.40f, 0.45f }, { 0.25f, 0.85f, 0.85f }, { 0.95f, 0.85f, 0.25f }, { 1.00f, 0.55f, 0.80f } };
    if (seat >= 0 && seat < 8) return kFirst[seat];
    // HSV -> RGB, hue by the golden angle from a start between the first eight.
    const float h = std::fmod(0.07f + (float)(seat - 8) * 0.38196601f, 1.0f) * 6.0f;
    const float s = seat % 2 ? 0.55f : 0.75f, v = seat % 3 == 0 ? 0.80f : 1.00f;
    const int i = (int)h;
    const float f = h - (float)i, p = v * (1 - s), q = v * (1 - s * f), t = v * (1 - s * (1 - f));
    switch (i % 6) {
    case 0: return { v, t, p };
    case 1: return { q, v, p };
    case 2: return { p, v, t };
    case 3: return { p, q, v };
    case 4: return { t, p, v };
    default: return { v, p, q };
    }
}

inline std::array<Rgb, kMaxSeats> SeatColors()
{
    std::array<Rgb, kMaxSeats> a{};
    for (int i = 0; i < kMaxSeats; ++i) a[i] = SeatColor(i);
    return a;
}

} // namespace multiseat
