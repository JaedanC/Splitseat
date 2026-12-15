// About page: what Splitseat is, where it lives, and which build of each part is installed.
#include "app.h"
#include "ui_common.h"

#include <multiseat/protocol.h>
#include <multiseat/strings.h>

#include <shellapi.h>
#include <cstdio>
#include <string>
#include <vector>

using namespace ui;

namespace {

constexpr const char* kRepoUrl = "https://github.com/JaedanC/Splitseat";

// "2026-12-15 13:10  (412 KB)", or "" when the file is not there.
std::string FileStamp(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return "";
    FILETIME local;
    SYSTEMTIME t;
    FileTimeToLocalFileTime(&a.ftLastWriteTime, &local);
    FileTimeToSystemTime(&local, &t);
    const ULONGLONG size = ((ULONGLONG)a.nFileSizeHigh << 32) | a.nFileSizeLow;
    char b[96];
    snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d   (%llu KB)", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, (size + 1023) / 1024);
    return b;
}

std::wstring Folder(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"" : path.substr(0, slash);
}

// Where Windows runs the Splitseat service from ("" = not installed).
std::wstring InstalledServicePath()
{
    std::wstring path;
    if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
        if (SC_HANDLE svc = OpenServiceW(scm, multiseat::kServiceName, SERVICE_QUERY_CONFIG)) {
            DWORD need = 0;
            QueryServiceConfigW(svc, nullptr, 0, &need);
            std::vector<BYTE> buf(need + 16);
            auto* qc = (QUERY_SERVICE_CONFIGW*)buf.data();
            if (QueryServiceConfigW(svc, qc, (DWORD)buf.size(), &need) && qc->lpBinaryPathName) {
                path = qc->lpBinaryPathName;
                if (!path.empty() && path[0] == L'"') path = path.substr(1, path.find(L'"', 1) - 1);
                else if (path.find(L".exe") != std::wstring::npos) path = path.substr(0, path.find(L".exe") + 4);
            }
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
    }
    return path;
}

void FileRow(const char* what, const std::wstring& path)
{
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(what);
    ImGui::TableNextColumn();
    const std::string stamp = FileStamp(path);
    if (stamp.empty()) ImGui::TextColored(kDim, "not installed");
    else ImGui::TextUnformatted(stamp.c_str());
    ImGui::TableNextColumn();
    ImGui::TextColored(kDim, "%s", Utf8(path).c_str());
}

} // namespace

void App::DrawAbout()
{
    if (!ImGui::Begin("About")) { ImGui::End(); return; }
    const float fs = ImGui::GetFontSize();

    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.6f);
    ImGui::TextUnformatted("Splitseat");
    ImGui::PopFont();
    ImGui::TextColored(kDim, "One PC, several players: each seat gets its own screen, keyboard, mouse, controller, sound and network address.");
    ImGui::Spacing();
    if (ImGui::TextLink(kRepoUrl)) ShellExecuteA(nullptr, "open", kRepoUrl, nullptr, nullptr, SW_SHOWNORMAL);
    ImGui::SetItemTooltip("The source code, issues and releases, on GitHub");
    ImGui::Spacing();

    // ---- this app
    ImGui::SeparatorText("This app");
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    ImGui::Text("Version %s, protocol %u", multiseat::kBuildVersion, multiseat::kProtocolVersion);
    ImGui::Text("Built %s", FileStamp(self).c_str());
    ImGui::TextColored(kDim, "%s", Utf8(self).c_str());
    ImGui::TextColored(kDim, "Dear ImGui %s", IMGUI_VERSION);

    // ---- installed
    ImGui::SeparatorText("Installed");
    if (service_.Connected())
        ImGui::Text("Service: connected, version %s%s", service_.serviceBuild.c_str(), service_.serviceConsoleMode ? " (console mode)" : "");
    else
        ImGui::TextColored(kWarn, "Service: not connected (%s)", service_.Status().c_str());
    if (!serviceMismatch_.empty()) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kWarn, "%s", serviceMismatch_.c_str());
        ImGui::PopTextWrapPos();
    }
    const std::wstring svc = InstalledServicePath();
    const std::wstring dir = svc.empty() ? L"" : Folder(svc);
    wchar_t sys[MAX_PATH] = {};
    GetSystemDirectoryW(sys, MAX_PATH);
    const std::wstring drivers = std::wstring(sys) + L"\\drivers\\";
    if (svc.empty()) {
        ImGui::TextColored(kDim, "Splitseat is not installed on this PC (python scripts/setup.py install).");
    } else if (ImGui::BeginTable("installed", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupColumn("Part");
        ImGui::TableSetupColumn("Built");
        ImGui::TableSetupColumn("File", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        FileRow("Service", svc);
        FileRow("App", dir + L"\\MultiseatFrontend.exe");
        FileRow("Compositor (seat screens)", dir + L"\\MultiseatCompositor.exe");
        FileRow("Seat agent", dir + L"\\MultiseatAgent.exe");
        FileRow("Seat session provider", dir + L"\\MultiseatProtocol.dll");
        FileRow("Seat unlock", dir + L"\\MultiseatCredProv.dll");
        FileRow("Input filter driver", drivers + L"MultiseatInput.sys");
        FileRow("Device access driver", drivers + L"MultiseatAccess.sys");
        FileRow("Seat network driver", drivers + L"MultiseatNet.sys");
        FileRow("Virtual keyboard/mouse driver", dir + L"\\drivers\\MultiseatVInput\\MultiseatVInput.sys");
        FileRow("Seat display driver", dir + L"\\drivers\\MultiseatSeatDisplay\\MultiseatSeatDisplay.dll");
        ImGui::EndTable();
    }

    // ---- for developers
    ImGui::SeparatorText("For developers");
    ImGui::Checkbox("Show the Dear ImGui demo window", &showDemo_);
    ImGui::SetItemTooltip("Dear ImGui's own showcase of every widget (the UI toolkit Splitseat is drawn with).");
    (void)fs;
    ImGui::End();
}
