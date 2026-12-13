# Captures the running frontend's main window client area (works even when
# another window is on top). Usage: .\scripts\screenshot.ps1 [-Out path.png]
param([string]$Out = "$env:TEMP\multiseat_frontend.png")
Add-Type -AssemblyName System.Drawing
Add-Type @'
using System; using System.Runtime.InteropServices;
public static class MsCapture {
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowW(string cls, string title);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint f);
    public struct RECT { public int L, T, R, B; }
}
'@
# Find the main window by class: Process.MainWindowHandle can return an ImGui
# viewport (e.g. a monitor-identify overlay) instead.
$h = [MsCapture]::FindWindowW("MultiseatFrontend", [NullString]::Value)
if ($h -eq [IntPtr]::Zero) { throw "MultiseatFrontend window not found" }
$r = New-Object MsCapture+RECT
[MsCapture]::GetClientRect($h, [ref]$r) | Out-Null
$bmp = New-Object System.Drawing.Bitmap $r.R, $r.B
$g = [System.Drawing.Graphics]::FromImage($bmp)
$hdc = $g.GetHdc()
[MsCapture]::PrintWindow($h, $hdc, 3) | Out-Null # PW_CLIENTONLY | PW_RENDERFULLCONTENT
$g.ReleaseHdc($hdc)
$bmp.Save($Out)
$Out
