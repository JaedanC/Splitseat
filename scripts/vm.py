"""Dev helpers for the Hyper-V test VM (see src/drivers/README.md).

    python scripts/vm.py ip                    find the VM's IPv4 via Hyper-V and point the SSH alias at it
                                             (the Default Switch changes subnet when the host restarts)
    python scripts/vm.py sync                  make the VM's clone = HEAD + this tree's uncommitted changes
    python scripts/vm.py build                 sync, then build the programs in the VM (debug)
    python scripts/vm.py drivers [--out DIR]   sync, build the drivers in the VM, copy them back
                                             (default build/drivers-vm)
    python scripts/vm.py run "<powershell>"    run a command in the VM over SSH (in the repo folder)
    python scripts/vm.py session <exe> [args]  start a program on the VM's signed-in desktop (elevated)
    python scripts/vm.py shot [--out F.png] [--activate "Title"]
                                             capture the VM desktop (from inside the user's session)
    python scripts/vm.py checkpoint [name]     Hyper-V checkpoint
    python scripts/vm.py restore [name]        revert to a checkpoint (no name: list them)

Requirements: the VM's OpenSSH server with the key ~/.ssh/multiseatvm.key and an SSH alias
(MULTISEAT_VM_SSH, default 'multiseatvm'); the host user in "Hyper-V Administrators" (ip,
checkpoint, restore); the desktop user signed in on the VM console (session, shot). Nothing
needs Python inside the VM: the VM side is driven with PowerShell over SSH.
"""
import argparse
import base64
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VM_NAME = os.environ.get("MULTISEAT_VM_NAME", "MultiseatVM")
SSH_ALIAS = os.environ.get("MULTISEAT_VM_SSH", "multiseatvm")
VM_USER = os.environ.get("MULTISEAT_VM_USER", "jaeca")                 # SSH account (owns the clone)
DESKTOP_USER = os.environ.get("MULTISEAT_VM_DESKTOP", "MultiseatAdmin")  # signed in on the VM console
VM_REPO = os.environ.get("MULTISEAT_VM_REPO", r"C:\Users\jaeca\Projects\Multiseat-Claude")


class VmError(RuntimeError):
    pass


def host_powershell(script: str) -> str:
    """Runs PowerShell on this PC (Hyper-V cmdlets) and returns its output."""
    r = subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command", script],
                       capture_output=True, text=True)
    if r.returncode:
        raise VmError((r.stderr or r.stdout).strip())
    return r.stdout


def remote(script: str, check: bool = True) -> str:
    """Runs PowerShell in the VM over SSH. Base64 (-EncodedCommand), so no layer of Windows
    argument parsing can eat quotes; every stream is folded into plain text."""
    wrapped = ("$ProgressPreference = 'SilentlyContinue'\n"
               "try { & {\n" + script + "\n} *>&1 | ForEach-Object { \"$_\" } } catch { \"ERROR: $_\"; exit 1 }\n"
               "if ($LASTEXITCODE) { exit $LASTEXITCODE } else { exit 0 }")
    encoded = base64.b64encode(wrapped.encode("utf-16-le")).decode()
    r = subprocess.run(["ssh", "-o", "ConnectTimeout=10", SSH_ALIAS,
                        f"powershell -NoProfile -NonInteractive -OutputFormat Text -EncodedCommand {encoded}"],
                       capture_output=True, text=True, encoding="utf-8", errors="replace")
    out = r.stdout
    if check and r.returncode:
        raise VmError(f"VM command failed (exit {r.returncode}):\n{out}{r.stderr}")
    return out


def scp(src: str, dst: str, recursive: bool = False) -> None:
    args = ["scp", "-q"] + (["-r"] if recursive else []) + [src, dst]
    if subprocess.run(args).returncode:
        raise VmError(f"scp {src} -> {dst} failed")


def git(*args: str, check: bool = True) -> str:
    r = subprocess.run(["git", "-c", "core.quotepath=off", "-c", "core.safecrlf=false", *args], cwd=ROOT,
                       capture_output=True, text=True, encoding="utf-8")
    if check and r.returncode:
        raise VmError(f"git {' '.join(args)} failed: {r.stderr.strip()}")
    return r.stdout


# ------------------------------------------------------------------ commands

def cmd_ip() -> None:
    ip = host_powershell(f"(Get-VMNetworkAdapter -VMName '{VM_NAME}').IPAddresses | "
                         r"Where-Object { $_ -match '^\d+\.\d+\.\d+\.\d+$' } | Select-Object -First 1").strip()
    if not ip:
        raise VmError(f"{VM_NAME} reports no IPv4 address (is it running?)")
    cfg = Path.home() / ".ssh" / "config"
    text = cfg.read_text(encoding="ascii")
    new = re.sub(rf"(Host {re.escape(SSH_ALIAS)}\s+(?:\S+[ \t]+\S+\s+)*?Hostname[ \t]+)\S+", lambda m: m.group(1) + ip, text)
    if new != text:
        cfg.write_text(new, encoding="ascii")
    print(f"VM {VM_NAME} at {ip}; SSH alias '{SSH_ALIAS}' points at it. If SSH still times out, run 'ipconfig /renew' in the VM.")


def cmd_sync() -> None:
    """The VM clone keeps whatever commit it has checked out. Files that differ between that
    commit and this working tree travel (tar over scp), deletions are replayed, and the VM's own
    uncommitted changes are reset first, so afterwards its working tree equals this one."""
    vm_head = remote(f"git -C '{VM_REPO}' rev-parse HEAD").strip().splitlines()[-1].strip()
    known = subprocess.run(["git", "cat-file", "-e", vm_head + "^{commit}"], cwd=ROOT, capture_output=True).returncode == 0
    if known:
        changed = git("diff", "--name-only", "--no-renames", "--diff-filter=d", vm_head).splitlines()
        deleted = git("diff", "--name-only", "--no-renames", "--diff-filter=D", vm_head).splitlines()
    else:  # the VM is on a commit this clone does not have: send everything
        changed, deleted = git("ls-files").splitlines(), []
    untracked = git("ls-files", "-o", "--exclude-standard").splitlines()
    files = sorted({f for f in changed + untracked
                    if f and not f.endswith(".mscfg") and not f.startswith("third_party/") and (ROOT / f).exists()})
    with tempfile.TemporaryDirectory() as tmp:
        listing = Path(tmp) / "files.txt"
        listing.write_text("\n".join(files) + "\n", encoding="mbcs")  # Windows tar reads -T names in the ANSI code page
        tgz = Path(tmp) / "multiseat_vm_sync.tgz"
        tar = Path(os.environ["SystemRoot"]) / "System32" / "tar.exe"
        if subprocess.run([str(tar), "-czf", str(tgz), "-T", str(listing)], cwd=ROOT).returncode:
            raise VmError("tar failed")
        scp(str(tgz), f"{SSH_ALIAS}:C:/Users/{VM_USER}/multiseat_vm_sync.tgz")
        # The deletions travel as a file: hundreds of them (a folder moved) overflow a command line.
        gone = Path(tmp) / "multiseat_vm_deleted.txt"
        gone.write_text("\n".join(deleted) + "\n", encoding="utf-8")
        scp(str(gone), f"{SSH_ALIAS}:C:/Users/{VM_USER}/multiseat_vm_deleted.txt")
    removals = (f"Get-Content -Encoding UTF8 C:\\Users\\{VM_USER}\\multiseat_vm_deleted.txt | Where-Object {{ $_ }} | "
                "ForEach-Object { Remove-Item -LiteralPath $_ -ErrorAction SilentlyContinue }\n"
                f"Remove-Item C:\\Users\\{VM_USER}\\multiseat_vm_deleted.txt\n"
                "Get-ChildItem -Directory -Recurse | Sort-Object { $_.FullName.Length } -Descending | "
                "Where-Object { $_.FullName -notmatch '\\\\(build|third_party|\\.git)(\\\\|$)' -and -not (Get-ChildItem -LiteralPath $_.FullName -Force) } | "
                "Remove-Item -ErrorAction SilentlyContinue")
    print(remote(f"""
Set-Location '{VM_REPO}'
git fetch -q origin 2>$null
git checkout -q -- .
git clean -fdq -e build -e '*.mscfg'
tar -xzf C:\\Users\\{VM_USER}\\multiseat_vm_sync.tgz
Remove-Item C:\\Users\\{VM_USER}\\multiseat_vm_sync.tgz
{removals}
"VM clone: $(git rev-parse --short HEAD) + $((git status --porcelain).Count) changed path(s)"
""").strip())


# Finds a Visual Studio with the WDK's kernel-mode toolset in the VM and builds every driver project.
_VM_DRIVER_BUILD = r"""
Set-Location '{repo}'
$vswhere = "${{env:ProgramFiles(x86)}}\Microsoft Visual Studio\Installer\vswhere.exe"
$inst = & $vswhere -all -products * -property installationPath | Where-Object {{
    Get-ChildItem "$_\MSBuild\Microsoft\VC\*\Platforms\x64\PlatformToolsets\WindowsKernelModeDriver10.0" -ErrorAction SilentlyContinue }} | Select-Object -First 1
if (-not $inst) {{ throw 'No Visual Studio with the Windows Driver Kit in the VM' }}
$msbuild = "$inst\MSBuild\Current\Bin\amd64\MSBuild.exe"
foreach ($proj in Get-ChildItem src\drivers\*\*.vcxproj) {{
    "Building $($proj.Name)"
    $out = & $msbuild $proj.FullName /p:Configuration={config} /p:Platform=x64 /m /nologo /v:minimal 2>&1
    if ($LASTEXITCODE) {{ $out | Select-String -Pattern 'error' | ForEach-Object {{ $_.Line }}; throw "Driver build failed: $($proj.Name)" }}
}}
"""


def build_drivers_in_vm(out_dir: Path, config: str = "Debug") -> None:
    """Sync, build the drivers in the VM, copy build/drivers/<config> back to out_dir."""
    cmd_sync()
    print(remote(_VM_DRIVER_BUILD.format(repo=VM_REPO, config=config)).strip())
    staging = out_dir.with_name(out_dir.name + ".new")
    if staging.exists():
        _rmtree(staging)
    staging.mkdir(parents=True)
    src = VM_REPO.replace("\\", "/") + f"/build/drivers/{config}/*"
    scp(f"{SSH_ALIAS}:{src}", str(staging) + "\\", recursive=True)
    if not (staging / "MultiseatInput.sys").exists():
        raise VmError("the drivers did not come back from the VM")
    if out_dir.exists():
        _rmtree(out_dir)
    staging.rename(out_dir)
    print(f"Drivers from the VM: {out_dir}")


def cmd_build() -> None:
    """The programs (debug) in the VM clone. An installed or running Multiseat locks its programs:
    stop them around the build."""
    cmd_sync()
    print(remote(rf"""
Set-Location '{VM_REPO}'
$svc = Get-Service MultiseatService -ErrorAction SilentlyContinue
$was = $svc -and $svc.Status -eq 'Running'
if ($was) {{ Stop-Service MultiseatService; 'MultiseatService stopped for the build' }}
Get-Process MultiseatFrontend, MultiseatAgent, MultiseatCompositor, MultiseatTestSource -ErrorAction SilentlyContinue | Stop-Process -Force
try {{
    $vswhere = "${{env:ProgramFiles(x86)}}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    cmd /c "`"$vs\Common7\Tools\VsDevCmd.bat`" -arch=x64 -host_arch=x64 -no_logo && cmake --preset debug && cmake --build --preset debug" 2>&1 |
        Select-String -Pattern 'error|FAILED|Linking' | ForEach-Object {{ $_.Line }}
    if ($LASTEXITCODE) {{ throw 'build failed' }}
    'Built build\debug\bin'
}} finally {{ if ($was) {{ Start-Service MultiseatService; 'MultiseatService restarted' }} }}
""").strip())


def start_in_session(exe: str, arguments: str, task: str) -> None:
    """Runs a program on the signed-in user's desktop via a one-off scheduled task (SSH sessions
    have no desktop). Repo-relative paths are resolved in the VM clone."""
    if re.search(r"[\\/]", exe) and not re.match(r"^[A-Za-z]:", exe):
        exe = VM_REPO + "\\" + exe.replace("/", "\\")
    workdir = exe.rsplit("\\", 1)[0] if re.match(r"^[A-Za-z]:", exe) else VM_REPO
    arg_part = "-Argument '{}'".format(arguments.replace("'", "''")) if arguments else ""
    remote(f"""
$p = New-ScheduledTaskPrincipal -UserId '{DESKTOP_USER}' -LogonType Interactive -RunLevel Highest
$a = New-ScheduledTaskAction -Execute '{exe}' {arg_part} -WorkingDirectory '{workdir}'
Register-ScheduledTask -TaskName '{task}' -Action $a -Principal $p -Force | Out-Null
Start-ScheduledTask -TaskName '{task}'
""")


def cmd_shot(out: str, activate: str) -> None:
    shot = f"C:\\Users\\{VM_USER}\\multiseat_vm_desktop.png"
    script = f"C:\\Users\\{VM_USER}\\multiseat_vm_shot.ps1"
    activate_line = (f"$null = (New-Object -ComObject WScript.Shell).AppActivate('{activate}'); Start-Sleep -Milliseconds 800\n"
                     if activate else "")
    remote(f"""
Set-Content '{script}' @'
Add-Type -AssemblyName System.Drawing, System.Windows.Forms
{activate_line}$b = [System.Windows.Forms.SystemInformation]::VirtualScreen
$bmp = New-Object System.Drawing.Bitmap $b.Width, $b.Height
[System.Drawing.Graphics]::FromImage($bmp).CopyFromScreen($b.X, $b.Y, 0, 0, $bmp.Size)
$bmp.Save('{shot}')
'@
Remove-Item '{shot}' -ErrorAction SilentlyContinue
""")
    start_in_session("powershell.exe", f"-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File {script}", "MultiseatShot")
    time.sleep(4)
    try:
        scp(f"{SSH_ALIAS}:{shot.replace(chr(92), '/')}", out)
    except VmError:
        raise VmError("No screenshot (is a user signed in on the VM console?)")
    print(out)


def _rmtree(path: Path) -> None:
    import shutil
    shutil.rmtree(path, ignore_errors=False)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Multiseat test VM helpers", formatter_class=argparse.RawDescriptionHelpFormatter,
                                 epilog=__doc__)
    sub = ap.add_subparsers(dest="command", required=True)
    sub.add_parser("ip")
    sub.add_parser("sync")
    sub.add_parser("build")
    d = sub.add_parser("drivers")
    d.add_argument("--out", default=str(ROOT / "build" / "drivers-vm"))
    r = sub.add_parser("run")
    r.add_argument("script", nargs=argparse.REMAINDER)
    s = sub.add_parser("session")
    s.add_argument("exe")
    s.add_argument("args", nargs=argparse.REMAINDER)
    sh = sub.add_parser("shot")
    sh.add_argument("--out", default=str(Path(tempfile.gettempdir()) / "multiseat_vm_desktop.png"))
    sh.add_argument("--activate", default="")
    c = sub.add_parser("checkpoint")
    c.add_argument("name", nargs="*")
    rs = sub.add_parser("restore")
    rs.add_argument("name", nargs="*")
    a = ap.parse_args(argv)
    try:
        if a.command == "ip":
            cmd_ip()
        elif a.command == "sync":
            cmd_sync()
        elif a.command == "build":
            cmd_build()
        elif a.command == "drivers":
            build_drivers_in_vm(Path(a.out))
        elif a.command == "run":
            print(remote(f"Set-Location '{VM_REPO}'; " + " ".join(a.script)), end="")
        elif a.command == "session":
            start_in_session(a.exe, " ".join(a.args), "MultiseatSession")
            print(f"Started {a.exe} on the VM desktop.")
        elif a.command == "shot":
            cmd_shot(a.out, a.activate)
        elif a.command == "checkpoint":
            name = " ".join(a.name) or time.strftime("dev %Y-%m-%d %H:%M")
            host_powershell(f"Checkpoint-VM -Name '{VM_NAME}' -SnapshotName '{name}'")
            print(f"Checkpoint '{name}' created.")
        elif a.command == "restore":
            if not a.name:
                print(host_powershell(f"Get-VMCheckpoint -VMName '{VM_NAME}' | Format-Table Name, CreationTime | Out-String"))
            else:
                name = " ".join(a.name)
                host_powershell(f"Restore-VMCheckpoint -VMName '{VM_NAME}' -Name '{name}' -Confirm:$false; "
                                f"if ((Get-VM '{VM_NAME}').State -ne 'Running') {{ Start-VM '{VM_NAME}' }}")
                print(f"Restored '{name}'.")
    except VmError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
