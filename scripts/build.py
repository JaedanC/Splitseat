"""Builds Splitseat: the programs, the drivers, and build/package (what setup.py installs).

    python scripts/build.py               everything: release programs + drivers -> build/package
    python scripts/build.py --debug       debug programs only (development) -> build/debug/bin
    python scripts/build.py --run         ...then start the app
    python scripts/build.py --sln         Visual Studio solution build/vs/Multiseat.slnx (Debug + Release), opened in VS
    python scripts/build.py --vm          build the drivers in the test VM even if this PC has the WDK
    python scripts/build.py --dist        ...and zip build/package into build/Splitseat-Win11-<date>.zip and -Win10- (same contents) to hand out

Programs: finds Visual Studio with vswhere, loads its x64 developer environment and runs the
CMake preset with the CMake + Ninja that come with VS. compile_commands.json is copied to the
repo root for clangd.

Drivers: they need the Windows Driver Kit (kernel headers such as ntifs.h). With the WDK on this
PC they are built here (build/drivers/Debug), otherwise in the test VM (scripts/vm.py; the VM's
copy of the repo is synced first) and copied back to build/drivers-vm. They are only rebuilt
when their sources changed.
"""
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent  # scripts/
ROOT = HERE.parent
SRC = ROOT / "src"
VSWHERE = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
DRIVER_CONFIG = "Debug"  # the configuration tested in the VM

# What build/package holds (setup.py installs from it).
BIN_FILES = ["MultiseatService.exe", "MultiseatFrontend.exe", "MultiseatCompositor.exe", "MultiseatTestSource.exe",
             "MultiseatAgent.exe", "MultiseatProtocol.dll", "MultiseatCredProv.dll", "MultiseatVInputCtl.exe", "MultiseatInputCtl.exe", "MultiseatAccessCtl.exe",
             "MultiseatNetCtl.exe", "MultiseatPadView.exe"]
DRIVER_FILES = ["MultiseatVInput/MultiseatVInput.inf", "MultiseatVInput/MultiseatVInput.sys", "MultiseatVInput/multiseatvinput.cat",
                "MultiseatSeatDisplay/MultiseatSeatDisplay.inf", "MultiseatSeatDisplay/MultiseatSeatDisplay.dll",
                "MultiseatSeatDisplay/multiseatseatdisplay.cat", "MultiseatInput.sys", "MultiseatAccess.sys", "MultiseatNet.sys",
                "MultiseatVInput.cer"]
PACKAGE = ROOT / "build" / "package"


class BuildError(RuntimeError):
    pass


def say(text: str) -> None:
    print(text, flush=True)


def run(args, env=None, cwd=ROOT) -> None:
    args = [str(a) for a in args]
    if env:  # Windows looks the program up on our PATH, not the child's: resolve it on the VS one
        path = next((v for k, v in env.items() if k.upper() == "PATH"), None)
        found = shutil.which(args[0], path=path)
        if found:
            args[0] = found
    if subprocess.run(args, env=env, cwd=cwd).returncode:
        raise BuildError(f"failed: {' '.join(str(a) for a in args)}")


def vswhere(*args: str) -> list:
    if not VSWHERE.exists():
        raise BuildError("Visual Studio is not installed (vswhere.exe not found). Install Visual Studio 2022 or 2026 "
                         "with 'Desktop development with C++'.")
    r = subprocess.run([str(VSWHERE), *args], capture_output=True, text=True)
    return [l.strip() for l in r.stdout.splitlines() if l.strip()]


def vs_environment() -> dict:
    """The environment of an x64 'Developer Command Prompt' (cl, cmake, ninja on PATH)."""
    vs = vswhere("-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath")
    if not vs:
        raise BuildError("No Visual Studio with the C++ x64 tools ('Desktop development with C++').")
    bat = Path(vs[0]) / "Common7" / "Tools" / "VsDevCmd.bat"
    env = dict(os.environ)
    env["PATH"] = str(VSWHERE.parent) + os.pathsep + env.get("PATH", "")  # VsDevCmd calls vswhere itself
    out = subprocess.run(f'"{bat}" -arch=x64 -host_arch=x64 -no_logo && set', shell=True, env=env,
                         capture_output=True, text=True, errors="replace").stdout
    result = {}
    for line in out.splitlines():
        k, sep, v = line.partition("=")
        if sep and k:
            result[k] = v
    if "VCINSTALLDIR" not in result:
        raise BuildError(f"Loading the Visual Studio environment failed ({bat})")
    return result


# ------------------------------------------------------------------ programs

def build_programs(preset: str) -> Path:
    if not (ROOT / "third_party" / "imgui" / "imgui.h").exists():
        run(["git", "submodule", "update", "--init", "--recursive"])
    env = vs_environment()
    say(f"== Programs ({preset})")
    run(["cmake", "--preset", preset, "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"], env=env)
    run(["cmake", "--build", "--preset", preset], env=env)
    cc = ROOT / "build" / preset / "compile_commands.json"
    if cc.exists():
        shutil.copyfile(cc, ROOT / "compile_commands.json")
    out = ROOT / "build" / preset / "bin"
    say(f"Built {out}")
    return out


def build_solution(open_it: bool) -> None:
    env = vs_environment()
    run(["cmake", "--preset", "vs2026"], env=env)
    for p in ("vs-debug", "vs-release"):
        run(["cmake", "--build", "--preset", p], env=env)
    slnx = ROOT / "build" / "vs" / "Multiseat.slnx"
    say(f"Solution: {slnx}")
    if open_it:
        vs = vswhere("-latest", "-products", "*", "-property", "installationPath")
        if vs:
            subprocess.Popen([str(Path(vs[0]) / "Common7" / "IDE" / "devenv.exe"), str(slnx)])


# ------------------------------------------------------------------ drivers

def local_wdk_instance():
    """A Visual Studio with the WDK's kernel-mode toolset, when the WDK's kernel headers are
    installed too; else None."""
    kits = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / "Windows Kits" / "10" / "Include"
    if not list(kits.glob("*/km/ntifs.h")):
        return None
    for inst in vswhere("-all", "-products", "*", "-property", "installationPath"):
        if list(Path(inst).glob("MSBuild/Microsoft/VC/*/Platforms/x64/PlatformToolsets/WindowsKernelModeDriver10.0")):
            return Path(inst)
    return None


def driver_sources_hash() -> str:
    """Everything the drivers are built from: src/drivers/ and the shared headers they include."""
    h = hashlib.sha256()
    files = {p for p in (SRC / "drivers").rglob("*")
             if p.is_file() and p.suffix.lower() in (".c", ".cpp", ".h", ".inf", ".inx", ".vcxproj", ".props", ".targets", ".rc", ".def")}
    shared = SRC / "shared" / "include"
    todo = list(files)
    while todo:  # headers included from shared/include, and the ones they include
        text = todo.pop().read_text(encoding="utf-8", errors="replace")
        for inc in re.findall(r'#\s*include\s*[<"](multiseat/[^>"]+)[>"]', text):
            p = shared / inc
            if p.exists() and p not in files:
                files.add(p)
                todo.append(p)
    for p in sorted(files):
        h.update(str(p.relative_to(ROOT)).replace("\\", "/").encode())
        h.update(p.read_bytes().replace(b"\r\n", b"\n"))  # line endings differ between checkouts
    return h.hexdigest()


def drivers_complete(d: Path) -> bool:
    return all((d / f).exists() or (d / Path(f).name).exists() for f in DRIVER_FILES)


def build_drivers(force_vm: bool = False) -> Path:
    stamp_name = ".sources-sha256"
    want = driver_sources_hash()
    inst = None if force_vm else local_wdk_instance()
    out = ROOT / "build" / "drivers" / DRIVER_CONFIG if inst else ROOT / "build" / "drivers-vm"
    stamp = out / stamp_name
    if drivers_complete(out) and stamp.exists() and stamp.read_text().strip() == want:
        say(f"== Drivers: up to date ({out})")
        return out
    if inst:
        say(f"== Drivers (WDK on this PC, {DRIVER_CONFIG})")
        msbuild = inst / "MSBuild" / "Current" / "Bin" / "amd64" / "MSBuild.exe"
        for proj in sorted((SRC / "drivers").glob("*/*.vcxproj")):
            say(f"Building {proj.name}")
            run([str(msbuild), str(proj), f"/p:Configuration={DRIVER_CONFIG}", "/p:Platform=x64", "/m", "/nologo", "/v:minimal"])
    else:
        say("== Drivers: this PC has no Windows Driver Kit, so they are built in the test VM (scripts/vm.py)")
        sys.path.insert(0, str(HERE))
        import vm
        try:
            vm.build_drivers_in_vm(out, DRIVER_CONFIG)
        except vm.VmError as e:
            raise BuildError(f"Building the drivers in the VM failed: {e}\n"
                             "Is the VM running and reachable? ('python scripts/vm.py ip' after a host restart)")
    if not drivers_complete(out):
        raise BuildError(f"The driver build in {out} is incomplete")
    stamp.write_text(want)
    return out


# ------------------------------------------------------------------ package

def make_package(bin_dir: Path, driver_dir: Path, dest: Path = PACKAGE) -> Path:
    """build/package: what setup.py installs (it can also be copied to another PC)."""
    PACKAGE = dest
    if PACKAGE.exists():
        shutil.rmtree(PACKAGE)
    (PACKAGE / "bin").mkdir(parents=True)
    for f in BIN_FILES:
        shutil.copy2(bin_dir / f, PACKAGE / "bin" / f)
    for f in DRIVER_FILES:
        src = driver_dir / f
        if not src.exists():
            src = driver_dir / Path(f).name  # flat layout
        dst = PACKAGE / "drivers" / f
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)
    shutil.copy2(HERE / "setup.py", PACKAGE / "setup.py")
    shutil.copy2(ROOT / "docs" / "SETUP.md", PACKAGE / "SETUP.md")
    # Double-click scripts and the README for people who get the package without the repo.
    for f in sorted((HERE / "dist").iterdir()):
        text = "\r\n".join(f.read_text(encoding="utf-8").splitlines()) + "\r\n"  # cmd.exe needs CRLF
        (PACKAGE / f.name).write_bytes(text.encode("utf-8"))
    lines = []
    for p in sorted(PACKAGE.rglob("*")):
        if p.is_file():
            lines.append(f"{hashlib.sha256(p.read_bytes()).hexdigest().upper()}  {p.relative_to(PACKAGE)}")
    (PACKAGE / "SHA256SUMS.txt").write_text("\n".join(lines) + "\n", encoding="ascii")
    say(f"Package: {PACKAGE}")
    return PACKAGE


def make_dist(package: Path) -> list:
    """build/Splitseat-Win11-<date>.zip and Splitseat-Win10-<date>.zip: a package as one file to
    hand to someone (no build tools needed). The contents are the same (setup.py handles what
    differs on Windows 10 itself); the names just tell people which one is for their PC."""
    import datetime
    import zipfile
    outs = []
    for name in ("Win11", "Win10"):
        out = ROOT / "build" / f"Splitseat-{name}-{datetime.date.today():%Y%m%d}.zip"
        with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
            for p in sorted(package.rglob("*")):
                if p.is_file() and p.suffix != ".ini":  # not a frontend's settings from a test run
                    z.write(p, Path("Splitseat") / p.relative_to(package))
        say(f"Distributable: {out} (unzip, then README.txt)")
        outs.append(out)
    return outs


def build_all(force_vm: bool = False) -> Path:
    """Release programs + drivers + package. Returns the package folder."""
    bin_dir = build_programs("release")
    driver_dir = build_drivers(force_vm)
    return make_package(bin_dir, driver_dir)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Build Splitseat", formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__)
    ap.add_argument("--debug", action="store_true", help="debug programs only (development)")
    ap.add_argument("--run", action="store_true", help="start the frontend afterwards")
    ap.add_argument("--sln", action="store_true", help="Visual Studio solution (Debug + Release), opened in VS")
    ap.add_argument("--no-open", action="store_true", help="with --sln: do not open VS")
    ap.add_argument("--vm", action="store_true", help="build the drivers in the test VM even with a local WDK")
    ap.add_argument("--dist", action="store_true", help="also zip the package: build/Splitseat-Win11/Win10-<date>.zip")
    a = ap.parse_args(argv)
    try:
        if a.sln:
            build_solution(not a.no_open)
            return 0
        if a.debug:
            bin_dir = build_programs("debug")
        else:
            if a.dist:  # staged separately: build/package may be in use (a running frontend)
                make_dist(make_package(build_programs("release"), build_drivers(a.vm), ROOT / "build" / "dist" / "Splitseat"))
            else:
                build_all(a.vm)
            bin_dir = ROOT / "build" / "release" / "bin"
            say("")
            say("Install or update this PC: python scripts/setup.py install")
        if a.run:
            subprocess.Popen([str(bin_dir / "MultiseatFrontend.exe")], cwd=bin_dir)
    except BuildError as e:
        print(f"\nBuild failed: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
