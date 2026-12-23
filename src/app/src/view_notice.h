// Short notices on the seat screens themselves: one small panel near the top of each shown view,
// above everything, never taking the keyboard or the mouse (clicks go through). Says where the
// keyboards and mice go after a KVM switch, and reminds the players of the shortcuts when the
// screens appear (in a split-screen setup nobody may be looking at the Desktop or this window).
#pragma once
#include <windows.h>

#include <memory>
#include <string>
#include <vector>

class ViewNotices {
public:
    struct Item {
        RECT view{};           // the view's rectangle on the desktop
        std::wstring title, body;
        COLORREF dot = RGB(90, 217, 102);
        float alpha = 1;       // times Set's alpha (each fades on its own)
    };
    ~ViewNotices();
    // Once per frame while a notice is up: exactly these panels, at 'alpha' (0..1, for the fade).
    void Set(const std::vector<Item>& items, float alpha, double now);
    void Clear();

private:
    struct Panel {
        HWND hwnd = nullptr;
        Item item;
        BYTE alpha = 0;
    };
    void Place(Panel& p);
    static void Paint(HWND h, HDC dc, const Item& item);
    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    std::vector<std::unique_ptr<Panel>> panels_; // stable addresses: each window points at its item
    double raisedAt_ = 0;
};
