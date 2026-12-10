// A small notice at the top of the main monitor, above everything (the seat screens too),
// that never takes the keyboard: says when the seat screens are hidden or shown again and how
// to switch. When they are hidden it stays as a compact pill so nobody thinks Multiseat
// stopped working; clicking it shows the screens again.
#pragma once
#include <windows.h>

#include <functional>
#include <string>

class ScreenNotice {
public:
    ~ScreenNotice();
    // Once per frame. active: Multiseat is on (nothing is shown otherwise). shortcut: the
    // show/hide shortcut as text. onClick: show the screens.
    void Update(bool active, bool hidden, const std::string& shortcut, double now, std::function<void()> onClick);
    bool enabled = true; // the compact pill while hidden (View menu); the short messages always show

private:
    enum class Mode { None, HiddenBig, HiddenPill, Shown };
    void Show(Mode m, double now);
    void Layout();
    void Paint(HDC dc);
    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);

    HWND hwnd_ = nullptr;
    Mode mode_ = Mode::None;
    int known_ = -1; // last hidden state seen (-1 = none yet / off)
    double until_ = 0, raisedAt_ = 0;
    std::string shortcut_;
    std::wstring title_, body_;
    std::function<void()> onClick_;
};
