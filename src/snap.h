// Where the picture-in-picture window goes while it is dragged or sized.
#pragma once
#include <windows.h>

#include <cstdlib>

// Moves r to the nearest edge within `reach`: of the work area (so to the taskbar) or of the screen itself.
inline void SnapMove(RECT& r, const RECT& work, const RECT& screen, int reach) {
    auto shift = [reach](LONG low, LONG high, const LONG (&lows)[2], const LONG (&highs)[2]) {
        LONG best = reach + 1;
        for (LONG e : lows) if (std::abs(e - low) < std::abs(best)) best = e - low;
        for (LONG e : highs) if (std::abs(e - high) < std::abs(best)) best = e - high;
        return std::abs(best) <= reach ? best : 0;
    };
    const LONG dx = shift(r.left, r.right, {work.left, screen.left}, {work.right, screen.right});
    const LONG dy = shift(r.top, r.bottom, {work.top, screen.top}, {work.bottom, screen.bottom});
    OffsetRect(&r, dx, dy);
}

// Keeps r at 16:9 while the edge WMSZ_... is dragged. A side that touches the work area or the screen stays there.
inline void KeepShape(WPARAM edge, RECT& r, const RECT& work, const RECT& screen) {
    if (edge == WMSZ_TOP || edge == WMSZ_BOTTOM) {
        const LONG w = (r.bottom - r.top) * 16 / 9;
        if (r.right == work.right || r.right == screen.right) r.left = r.right - w;
        else r.right = r.left + w;
        return;
    }
    const LONG h = (r.right - r.left) * 9 / 16;
    const bool sideways = edge == WMSZ_LEFT || edge == WMSZ_RIGHT;
    if (edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT || (sideways && (r.bottom == work.bottom || r.bottom == screen.bottom))) r.top = r.bottom - h;
    else r.bottom = r.top + h;
}
