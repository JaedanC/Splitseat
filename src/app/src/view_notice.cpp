#include "view_notice.h"

#include <algorithm>

namespace {

constexpr wchar_t kClass[] = L"MultiseatViewNotice";

int Dpi(HWND h)
{
    const UINT d = h ? GetDpiForWindow(h) : 0;
    return d ? (int)d : 96;
}

HFONT Font(int dpi, int pt, bool bold)
{
    return CreateFontW(-MulDiv(pt, dpi, 72), 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
}

bool SameItem(const ViewNotices::Item& a, const ViewNotices::Item& b)
{
    return EqualRect(&a.view, &b.view) && a.title == b.title && a.body == b.body && a.dot == b.dot;
}

} // namespace

ViewNotices::~ViewNotices()
{
    Clear();
}

void ViewNotices::Clear()
{
    for (auto& p : panels_)
        if (p->hwnd) DestroyWindow(p->hwnd);
    panels_.clear();
}

void ViewNotices::Set(const std::vector<Item>& items, float alpha, double now)
{
    while (panels_.size() > items.size()) {
        if (panels_.back()->hwnd) DestroyWindow(panels_.back()->hwnd);
        panels_.pop_back();
    }
    while (panels_.size() < items.size()) panels_.push_back(std::make_unique<Panel>());
    const bool raise = now - raisedAt_ > 0.5; // seat screens are topmost too: stay above them
    if (raise) raisedAt_ = now;
    for (size_t i = 0; i < items.size(); ++i) {
        Panel& p = *panels_[i];
        const bool created = !p.hwnd;
        if (created) {
            WNDCLASSEXW wc = { sizeof(wc) };
            wc.lpfnWndProc = Proc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = kClass;
            RegisterClassExW(&wc);
            p.hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT, kClass, L"Splitseat",
                                     WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, wc.hInstance, nullptr);
            if (!p.hwnd) continue;
        }
        if (created || !SameItem(p.item, items[i])) {
            p.item = items[i];
            SetWindowLongPtrW(p.hwnd, GWLP_USERDATA, (LONG_PTR)&p.item);
            Place(p);
            InvalidateRect(p.hwnd, nullptr, TRUE);
        }
        const BYTE a = (BYTE)std::clamp((int)(alpha * items[i].alpha * 235.0f), 0, 235);
        if (created || a != p.alpha) {
            p.alpha = a;
            SetLayeredWindowAttributes(p.hwnd, 0, a, LWA_ALPHA);
        }
        if (created || raise) SetWindowPos(p.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
}

// Sized to the text (at most the view's width), centred near the top of the view.
void ViewNotices::Place(Panel& p)
{
    const RECT& v = p.item.view;
    const POINT centre = { (v.left + v.right) / 2, (v.top + v.bottom) / 2 };
    // The DPI of the monitor the view is on (the panel moves there below).
    SetWindowPos(p.hwnd, nullptr, centre.x, centre.y, 10, 10, SWP_NOZORDER | SWP_NOACTIVATE);
    const int dpi = Dpi(p.hwnd);
    HDC dc = GetDC(p.hwnd);
    HFONT bold = Font(dpi, 12, true), normal = Font(dpi, 10, false);
    RECT t = {}, b = {};
    HGDIOBJ old = SelectObject(dc, bold);
    DrawTextW(dc, p.item.title.c_str(), -1, &t, DT_CALCRECT | DT_NOPREFIX);
    SelectObject(dc, normal);
    DrawTextW(dc, p.item.body.c_str(), -1, &b, DT_CALCRECT | DT_NOPREFIX);
    SelectObject(dc, old);
    DeleteObject(bold);
    DeleteObject(normal);
    ReleaseDC(p.hwnd, dc);
    const int pad = MulDiv(16, dpi, 96), gap = MulDiv(4, dpi, 96), dot = MulDiv(10, dpi, 96);
    const int w = std::min<int>(pad * 2 + dot + gap * 2 + std::max(t.right - t.left, b.right - b.left), v.right - v.left);
    const int h = pad * 2 + (t.bottom - t.top) + gap + (b.bottom - b.top);
    const int x = centre.x - w / 2, y = v.top + std::min<int>(MulDiv(24, dpi, 96), std::max<int>(0, (v.bottom - v.top - h) / 2));
    SetWindowPos(p.hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
    const int r = MulDiv(16, dpi, 96);
    SetWindowRgn(p.hwnd, CreateRoundRectRgn(0, 0, w + 1, h + 1, r, r), TRUE);
}

void ViewNotices::Paint(HWND h, HDC dc, const Item& item)
{
    RECT rc;
    GetClientRect(h, &rc);
    const int dpi = Dpi(h);
    HBRUSH bg = CreateSolidBrush(RGB(32, 33, 38));
    FillRect(dc, &rc, bg);
    DeleteObject(bg);
    const int pad = MulDiv(16, dpi, 96), gap = MulDiv(4, dpi, 96), dot = MulDiv(10, dpi, 96);
    HBRUSH db = CreateSolidBrush(item.dot);
    HGDIOBJ oldBrush = SelectObject(dc, db);
    HGDIOBJ oldPen = SelectObject(dc, GetStockObject(NULL_PEN));
    const int dy = pad + MulDiv(5, dpi, 96);
    Ellipse(dc, pad, dy, pad + dot, dy + dot);
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
    DeleteObject(db);

    SetBkMode(dc, TRANSPARENT);
    HFONT bold = Font(dpi, 12, true), normal = Font(dpi, 10, false);
    HGDIOBJ old = SelectObject(dc, bold);
    RECT t = { pad + dot + gap * 2, pad, rc.right - pad, rc.bottom };
    RECT m = t;
    DrawTextW(dc, item.title.c_str(), -1, &m, DT_CALCRECT | DT_NOPREFIX);
    SetTextColor(dc, RGB(240, 240, 242));
    DrawTextW(dc, item.title.c_str(), -1, &t, DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, normal);
    SetTextColor(dc, RGB(190, 192, 200));
    RECT b = { t.left, m.bottom + gap, rc.right - pad, rc.bottom - pad };
    DrawTextW(dc, item.body.c_str(), -1, &b, DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, old);
    DeleteObject(bold);
    DeleteObject(normal);
}

LRESULT CALLBACK ViewNotices::Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (auto* item = (const Item*)GetWindowLongPtrW(h, GWLP_USERDATA)) Paint(h, dc, *item);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_NCHITTEST: return HTTRANSPARENT;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
