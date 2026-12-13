#include "screen_notice.h"

#include <multiseat/strings.h>

#include <algorithm>

namespace {

constexpr wchar_t kClass[] = L"MultiseatScreenNotice";
constexpr double kBigSeconds = 6.0, kShownSeconds = 2.5;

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

} // namespace

ScreenNotice::~ScreenNotice()
{
    if (hwnd_) DestroyWindow(hwnd_);
}

void ScreenNotice::Update(bool active, bool hidden, const std::string& shortcut, double now, std::function<void()> onClick)
{
    onClick_ = std::move(onClick);
    const bool shortcutChanged = shortcut != shortcut_;
    shortcut_ = shortcut;
    if (!active) {
        known_ = -1;
        if (mode_ != Mode::None) Show(Mode::None, now);
        return;
    }
    const int state = hidden ? 1 : 0;
    if (state != known_) {
        // The first state seen after turning on: only say something if the screens are hidden.
        if (hidden) Show(Mode::HiddenBig, now);
        else if (known_ == 1) Show(Mode::Shown, now);
        known_ = state;
    } else if ((mode_ == Mode::HiddenBig || mode_ == Mode::Shown) && now >= until_) {
        Show(hidden && enabled ? Mode::HiddenPill : Mode::None, now);
    } else if (mode_ == Mode::None && hidden && enabled) {
        Show(Mode::HiddenPill, now);
    } else if (mode_ == Mode::HiddenPill && !enabled) {
        Show(Mode::None, now);
    } else if (shortcutChanged && mode_ != Mode::None) {
        Show(mode_, now);
    }
    // Seat screens are topmost windows too: stay above them.
    if (hwnd_ && mode_ != Mode::None && now - raisedAt_ > 1.0) {
        raisedAt_ = now;
        SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
}

void ScreenNotice::Show(Mode m, double now)
{
    const std::wstring key = Wide(shortcut_);
    if (m != mode_) until_ = now + (m == Mode::HiddenBig ? kBigSeconds : kShownSeconds);
    mode_ = m;
    switch (m) {
    case Mode::HiddenBig:
        title_ = L"Seat screens hidden";
        body_ = L"You're on the Desktop: every keyboard and mouse works here now.\nPress " + key + L" (or click here) to show the seats again.";
        break;
    case Mode::HiddenPill:
        title_ = L"Seat screens hidden";
        body_ = key + L" or click to show";
        break;
    case Mode::Shown:
        title_ = L"Seat screens shown";
        body_ = key + L" hides them and takes you to the Desktop";
        break;
    case Mode::None:
        if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
        return;
    }
    if (!hwnd_) {
        WNDCLASSEXW wc = { sizeof(wc) };
        wc.lpfnWndProc = Proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        wc.lpszClassName = kClass;
        RegisterClassExW(&wc);
        hwnd_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, kClass, L"Splitseat", WS_POPUP, 0, 0, 10, 10,
                                nullptr, nullptr, wc.hInstance, nullptr);
        if (!hwnd_) return;
        SetWindowLongPtrW(hwnd_, GWLP_USERDATA, (LONG_PTR)this);
        SetLayeredWindowAttributes(hwnd_, 0, 238, LWA_ALPHA);
    }
    Layout();
    InvalidateRect(hwnd_, nullptr, TRUE);
    raisedAt_ = now;
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

// Size to the text, centred at the top of the main monitor's work area.
void ScreenNotice::Layout()
{
    const int dpi = Dpi(hwnd_);
    const bool pill = mode_ == Mode::HiddenPill;
    HDC dc = GetDC(hwnd_);
    HFONT bold = Font(dpi, pill ? 10 : 12, true), normal = Font(dpi, 10, false);
    RECT t = {}, b = {};
    HGDIOBJ old = SelectObject(dc, bold);
    DrawTextW(dc, title_.c_str(), -1, &t, DT_CALCRECT | DT_NOPREFIX);
    SelectObject(dc, normal);
    DrawTextW(dc, body_.c_str(), -1, &b, DT_CALCRECT | DT_NOPREFIX);
    SelectObject(dc, old);
    DeleteObject(bold);
    DeleteObject(normal);
    ReleaseDC(hwnd_, dc);
    const int pad = MulDiv(pill ? 10 : 18, dpi, 96), gap = MulDiv(pill ? 10 : 4, dpi, 96), dot = MulDiv(10, dpi, 96);
    int w, h;
    if (pill) { // one line: "● Seat screens hidden   Ctrl+Alt+PageUp or click to show"
        w = pad + dot + gap + (t.right - t.left) + gap * 2 + (b.right - b.left) + pad;
        h = std::max(t.bottom - t.top, b.bottom - b.top) + pad;
    } else {
        w = pad * 2 + dot + gap + std::max(t.right - t.left, b.right - b.left);
        h = pad * 2 + (t.bottom - t.top) + gap + (b.bottom - b.top);
    }
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi);
    const int x = (mi.rcWork.left + mi.rcWork.right - w) / 2, y = mi.rcWork.top + MulDiv(14, dpi, 96);
    SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
    const int r = pill ? h : MulDiv(16, dpi, 96);
    SetWindowRgn(hwnd_, CreateRoundRectRgn(0, 0, w + 1, h + 1, r, r), TRUE);
}

void ScreenNotice::Paint(HDC dc)
{
    RECT rc;
    GetClientRect(hwnd_, &rc);
    const int dpi = Dpi(hwnd_);
    const bool pill = mode_ == Mode::HiddenPill, hidden = mode_ != Mode::Shown;
    HBRUSH bg = CreateSolidBrush(RGB(32, 33, 38));
    FillRect(dc, &rc, bg);
    DeleteObject(bg);
    const int pad = MulDiv(pill ? 10 : 18, dpi, 96), gap = MulDiv(pill ? 10 : 4, dpi, 96), dot = MulDiv(10, dpi, 96);
    // Status dot: amber = hidden, green = shown.
    HBRUSH db = CreateSolidBrush(hidden ? RGB(255, 191, 64) : RGB(90, 217, 102));
    HGDIOBJ oldBrush = SelectObject(dc, db);
    HGDIOBJ oldPen = SelectObject(dc, GetStockObject(NULL_PEN));
    const int dy = pill ? (rc.bottom - dot) / 2 : pad + MulDiv(5, dpi, 96);
    Ellipse(dc, pad, dy, pad + dot, dy + dot);
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
    DeleteObject(db);

    SetBkMode(dc, TRANSPARENT);
    HFONT bold = Font(dpi, pill ? 10 : 12, true), normal = Font(dpi, 10, false);
    HGDIOBJ old = SelectObject(dc, bold);
    RECT t = { pad + dot + gap, pill ? 0 : pad, rc.right - pad, pill ? rc.bottom : rc.bottom };
    SetTextColor(dc, RGB(240, 240, 242));
    if (pill) {
        DrawTextW(dc, title_.c_str(), -1, &t, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        RECT m = {};
        DrawTextW(dc, title_.c_str(), -1, &m, DT_CALCRECT | DT_NOPREFIX);
        SelectObject(dc, normal);
        SetTextColor(dc, RGB(170, 172, 180));
        RECT b = { t.left + (m.right - m.left) + gap * 2, 0, rc.right - pad, rc.bottom };
        DrawTextW(dc, body_.c_str(), -1, &b, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    } else {
        RECT m = t;
        DrawTextW(dc, title_.c_str(), -1, &m, DT_CALCRECT | DT_NOPREFIX);
        DrawTextW(dc, title_.c_str(), -1, &t, DT_NOPREFIX);
        SelectObject(dc, normal);
        SetTextColor(dc, RGB(190, 192, 200));
        RECT b = { t.left, m.bottom + gap, rc.right - pad, rc.bottom - pad };
        DrawTextW(dc, body_.c_str(), -1, &b, DT_NOPREFIX);
    }
    SelectObject(dc, old);
    DeleteObject(bold);
    DeleteObject(normal);
}

LRESULT CALLBACK ScreenNotice::Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    auto* self = (ScreenNotice*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (self) self->Paint(dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_LBUTTONUP:
        if (self && self->onClick_ && self->mode_ != Mode::Shown) self->onClick_();
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
