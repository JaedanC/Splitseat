// Helpers of the Displays window (app_displays.cpp): the link to the compositor and live
// previews of the seats' screens.
#pragma once
#include <multiseat/display_layout.h>
#include <multiseat/pipe.h>
#include <multiseat/protocol.h>
#include <multiseat/seatframes.h>

#include <d3d11_1.h>
#include <wrl/client.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// After views[removed] was erased: KVM groups stop pointing at it, later indices move down one.
void FixKvmAfterRemove(multiseat::DisplayLayout& l, int removed);

// Control pipe to MultiseatCompositor in this session. A background thread keeps trying to
// connect and collects the compositor's status; the UI thread sends layouts.
struct CompositorLink {
    struct ViewStatus {
        multiseat::ViewState state = multiseat::ViewState::NoSession;
        uint32_t session = 0, width = 0, height = 0;
        float fps = 0, latencyAvgMs = 0, latencyMaxMs = 0;
        uint64_t dropped = 0;
        bool shown = true;
    };
    struct Moved { int view; int x, y, w, h; };

    CompositorLink();
    ~CompositorLink();
    bool Connected() const { return connected_; }
    bool TakeJustConnected() { return justConnected_.exchange(false); }
    bool ViewsHidden() const { return viewsHidden_; } // every view hidden (Ctrl+Alt+End)
    bool Send(const std::string& msg);
    std::vector<ViewStatus> Status();
    std::vector<Moved> TakeMoved();

private:
    void Run();
    std::thread thread_;
    HANDLE stop_;
    std::atomic<bool> connected_{ false }, justConnected_{ false }, viewsHidden_{ false };
    std::mutex mu_;
    std::unique_ptr<multiseat::PipeChannel> ch_;
    std::vector<ViewStatus> status_;
    std::vector<Moved> moved_;
};

// Live thumbnails: opens a seat's shared frame textures (when they live on the frontend's
// adapter) and copies the newest frame into a private texture ImGui can draw.
struct PreviewSet {
    struct Seat {
        std::string account;
        uint32_t session = 0;
        HANDLE section = nullptr;
        const MSSF_HEADER* header = nullptr;
        LONG generation = 0;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> ring[MSSF_RING];
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> mutex[MSSF_RING];
        Microsoft::WRL::ComPtr<ID3D11Texture2D> copy;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        LONG64 lastFrame = -1;
        double lastCopy = 0, nextCheck = 0;
        bool otherAdapter = false;
        // Frames on another adapter: opened with a device there, read back through a staging
        // texture, downscaled on the CPU and uploaded into 'copy' (slower; previews only).
        Microsoft::WRL::ComPtr<ID3D11Device1> xdev;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> xctx;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
        LUID xluid = {};
        std::vector<uint32_t> pixels;
        void Close();
    };
    Seat seats[multiseat::kMaxSeats * multiseat::kMaxSeatMonitors]; // [seat * kMaxSeatMonitors + seat monitor]
    ~PreviewSet() { for (auto& s : seats) s.Close(); }
    // account per seat; 'now' in seconds. Copies at most 'fps' frames per second per seat.
    void Update(ID3D11Device* device, ID3D11DeviceContext* context, const std::string* accounts, double now, double fps);
};
