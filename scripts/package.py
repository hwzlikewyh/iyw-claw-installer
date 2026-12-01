"""打包各平台安装向导，检查架构和依赖，并生成 SHA-256 清单。"""
import argparse
import hashlib
import os
from pathlib import Path
import platform
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parent.parent
PACKAGES = ROOT / "packages"
STAGING = ROOT / "build-package"
APP_NAME = os.environ.get("IYW_BRAND_NAME", "原助理") + "安装向导"
BRAND_ID = os.environ.get("IYW_BRAND_ID", "iyw")
LINUX_NAME = "yuan-assistant-installer" if BRAND_ID == "iyw" else f"iyw-{BRAND_ID}-installer"
ARTIFACT_PREFIX = "YuanAssistant-Setup" if BRAND_ID == "iyw" else f"{BRAND_ID}-Setup"
if BRAND_ID != "iyw":
    PACKAGES = PACKAGES / BRAND_ID
    STAGING = STAGING / BRAND_ID
VERSION = "0.2.23"
WX_SOURCE = ROOT / ".cache/wxWidgets-3.2.12"


def run(*args):
    result = subprocess.run([str(arg) for arg in args], check=True, text=True,
                            encoding="utf-8", errors="replace",
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    print(result.stdout, end="")
    return result.stdout


def notices(destination):
    destination.mkdir(parents=True, exist_ok=True)
    sources = {
        ROOT / "vendor/nlohmann/LICENSE.MIT": "nlohmann-json-LICENSE.txt",
        WX_SOURCE / "docs/licence.txt": "wxWidgets-LICENSE.txt",
        WX_SOURCE / "docs/lgpl.txt": "wxWidgets-LGPL.txt",
    }
    if platform.system() == "Windows":
        sources[ROOT / ".cache/libsodium-1.0.22/LICENSE"] = "libsodium-LICENSE.txt"
        sources[ROOT / ".cache/libarchive-3.8.11/COPYING"] = "libarchive-LICENSE.txt"
        sources[WX_SOURCE / "src/zlib/README"] = "zlib-LICENSE.txt"
    if platform.system() == "Darwin":
        sources[ROOT / ".cache/libsodium-1.0.22/LICENSE"] = "libsodium-LICENSE.txt"
        sources[ROOT / ".cache/libarchive-3.8.11/COPYING"] = "libarchive-LICENSE.txt"
    for source, name in sources.items():
        shutil.copy2(source, destination / name)
    (destination / "使用说明.txt").write_text(
        f"{APP_NAME}\n\n运行向导后选择安装位置，按实际进度下载匹配的发布版本和预置环境。\n"
        f"安装完成后点击“启动{os.environ.get('IYW_BRAND_NAME', '原助理')}”。已安装且健康的组件会复用。\n"
        "Windows 发布包的签名状态以发布页 SHA256SUMS 和系统签名验证为准。\n"
        "Windows：支持 Windows 10、11，暂不支持 Win7 系统。\n"
        "macOS: 11.0+，Intel/Apple Silicon 通用包；首次打开受 Gatekeeper 管理。\n"
        "Linux: Ubuntu 22.04+ / Debian 12+；DEB 自动声明 GTK/curl/archive/sodium/WebKitGTK 依赖。\n"
        "源码及构建记录：https://github.com/hwzlikewyh/iyw-claw-installer\n",
        encoding="utf-8",
    )


def zip_folder(source, output):
    with zipfile.ZipFile(output, "w", compression=zipfile.ZIP_DEFLATED) as archive:
        for path in sorted(source.rglob("*")):
            if path.is_file():
                archive.write(path, path.relative_to(source))


def extract_zip(source, destination):
    base = destination.resolve()
    with zipfile.ZipFile(source) as archive:
        for member in archive.infolist():
            target = (base / member.filename).resolve()
            if target != base and base not in target.parents:
                raise RuntimeError(f"Unsafe ZIP path: {member.filename}")
            archive.extract(member, base)


def windows():
    executable = ROOT / f"build-Win32/bin/{APP_NAME}.exe"
    data = executable.read_bytes()
    pe_offset = struct.unpack_from("<I", data, 0x3C)[0]
    if struct.unpack_from("<H", data, pe_offset + 4)[0] != 0x14C:
        raise RuntimeError("Windows entry point must be i386")
    vswhere = Path(os.environ["ProgramFiles(x86)"]) / "Microsoft Visual Studio/Installer/vswhere.exe"
    visual_studio = run(vswhere, "-latest", "-products", "*", "-property", "installationPath").strip()
    dumpbin = sorted(Path(visual_studio).glob("VC/Tools/MSVC/*/bin/Hostx64/x86/dumpbin.exe"))[-1]
    dependencies = run(dumpbin, "/DEPENDENTS", executable)
    if re.search(r"(?:VCRUNTIME|MSVCP|wxmsw).*\.dll", dependencies, re.IGNORECASE):
        raise RuntimeError("Unexpected external GUI or CRT dependency")
    imports = run(dumpbin, "/IMPORTS", executable)
    for name in ("GetSystemTimePreciseAsFileTime", "ProcessPrng", "CreatePseudoConsole", "CreateFile2", "CopyFile2"):
        if name in imports:
            raise RuntimeError(f"Unsupported Win7 import: {name}")
    folder = STAGING / "windows"
    folder.mkdir(parents=True, exist_ok=True)
    shutil.copy2(executable, folder / executable.name)
    notices(folder / "licenses")
    shutil.copy2(executable, PACKAGES / f"{ARTIFACT_PREFIX}-windows.exe")
    zip_folder(folder, PACKAGES / f"{ARTIFACT_PREFIX}-windows.zip")


def finalize_windows():
    executable = PACKAGES / f"{ARTIFACT_PREFIX}-windows.exe"
    archive = PACKAGES / f"{ARTIFACT_PREFIX}-windows.zip"
    if not executable.is_file() or not archive.is_file():
        raise RuntimeError("Windows signing inputs are incomplete")

    with tempfile.TemporaryDirectory(prefix="iyw-windows-package-") as directory:
        extracted = Path(directory)
        extract_zip(archive, extracted)
        embedded = sorted(extracted.rglob("*.exe"))
        if len(embedded) != 1:
            raise RuntimeError("Windows ZIP must contain exactly one EXE")
        shutil.copy2(executable, embedded[0])
        zip_folder(extracted, archive)


def verify_macos_deployment(executable, archs):
    for arch in archs:
        commands = run("otool", "-arch", arch, "-l", executable)
        versions = []
        for command in re.split(r"Load command \d+", commands):
            key = "minos" if "cmd LC_BUILD_VERSION" in command else "version"
            if "cmd LC_BUILD_VERSION" not in command and "cmd LC_VERSION_MIN_MACOSX" not in command:
                continue
            match = re.search(rf"\b{key}\s+(\d+\.\d+(?:\.\d+)?)", command)
            if match:
                parts = tuple(map(int, match[1].split(".")))
                versions.append(parts + (0,) * (3 - len(parts)))
        if not versions or max(versions) > (11, 0, 0):
            raise RuntimeError(f"Installer {arch} must support macOS 11.0: {versions}")


def macos():
    source = ROOT / f"build-native/bin/{APP_NAME}.app"
    folder = STAGING / "macos"
    folder.mkdir(parents=True, exist_ok=True)
    bundle = folder / source.name
    shutil.copytree(source, bundle, dirs_exist_ok=True, symlinks=True)
    executable = bundle / f"Contents/MacOS/{APP_NAME}"
    archs = run("lipo", "-archs", executable).split()
    if set(archs) != {"arm64", "x86_64"}:
        raise RuntimeError(f"Expected universal app, got {archs}")
    verify_macos_deployment(executable, archs)
    linked = run("otool", "-L", executable)
    for line in linked.splitlines():
        if "compatibility version" in line and not line.strip().startswith(("/usr/lib/", "/System/Library/")):
            raise RuntimeError(f"Unbundled macOS dependency: {line.strip()}")
    plist_path = bundle / "Contents/Info.plist"
    with plist_path.open("rb") as source_plist:
        plist = plistlib.load(source_plist)
    plist["LSMinimumSystemVersion"] = "11.0"
    with plist_path.open("wb") as output:
        plistlib.dump(plist, output)
    notices(bundle / "Contents/Resources/licenses")
    run("codesign", "--force", "--deep", "--sign", "-", bundle)
    run("codesign", "--verify", "--deep", "--strict", bundle)
    run("ditto", "-c", "-k", "--sequesterRsrc", "--keepParent", bundle,
        PACKAGES / f"{ARTIFACT_PREFIX}-macos-universal.zip")
    run("hdiutil", "create", "-volname", APP_NAME, "-srcfolder", folder,
        "-ov", "-format", "UDZO", PACKAGES / f"{ARTIFACT_PREFIX}-macos-universal.dmg")


def linux():
    arch = platform.machine()
    deb_arch = {"x86_64": "amd64", "aarch64": "arm64"}[arch]
    executable = ROOT / f"build-native/bin/{APP_NAME}"
    linked = run("ldd", executable)
    if "not found" in linked:
        raise RuntimeError("Missing Linux runtime dependency")
    run("file", executable)
    folder = STAGING / f"linux-{arch}"
    application = folder / "opt" / LINUX_NAME
    application.mkdir(parents=True, exist_ok=True)
    shutil.copy2(executable, application / LINUX_NAME)
    os.chmod(application / LINUX_NAME, 0o755)
    notices(application / "licenses")
    desktop = folder / "usr/share/applications"
    desktop.mkdir(parents=True, exist_ok=True)
    icon = "system-software-install"
    if (Path(os.environ.get("IYW_BRAND_ASSETS", str(ROOT / "resources"))) / "icon.png").exists():
        icons = folder / "usr/share/icons/hicolor/256x256/apps"
        icons.mkdir(parents=True, exist_ok=True)
        shutil.copy2(Path(os.environ.get("IYW_BRAND_ASSETS", str(ROOT / "resources"))) / "icon.png", icons / f"{LINUX_NAME}.png")
        icon = LINUX_NAME
    (desktop / f"{LINUX_NAME}.desktop").write_text(
        f"[Desktop Entry]\nType=Application\nName={APP_NAME}\n"
        f"Exec=/opt/{LINUX_NAME}/{LINUX_NAME}\n"
        f"Icon={icon}\nTerminal=false\nCategories=Utility;\n", encoding="utf-8")
    metadata = folder / "DEBIAN"
    metadata.mkdir(parents=True, exist_ok=True)
    (metadata / "control").write_text(
        f"Package: {LINUX_NAME}\nVersion: {VERSION}\nArchitecture: {deb_arch}\n"
        "Maintainer: IYW <hwzlikewyh@users.noreply.github.com>\nSection: utils\nPriority: optional\n"
        "Depends: libc6 (>= 2.35), libstdc++6 (>= 11), libgtk-3-0, libsm6, libcurl4, libarchive13, libsodium23, libwebkit2gtk-4.1-0\n"
        "Recommends: fonts-noto-cjk\nDescription: Yuan Assistant online setup wizard\n",
        encoding="utf-8")
    run("dpkg-deb", "--root-owner-group", "--build", folder,
        PACKAGES / f"{ARTIFACT_PREFIX}-linux-{arch}.deb")
    with tarfile.open(PACKAGES / f"{ARTIFACT_PREFIX}-linux-{arch}.tar.gz", "w:gz") as archive:
        archive.add(application, arcname=LINUX_NAME)


def checksums():
    rows = []
    for artifact in sorted(PACKAGES.iterdir()):
        if artifact.suffix == ".txt":
            continue
        digest = hashlib.sha256()
        with artifact.open("rb") as source:
            while block := source.read(1024 * 1024):
                digest.update(block)
        rows.append(f"{digest.hexdigest()}  {artifact.name}")
    (PACKAGES / "SHA256SUMS.txt").write_text("\n".join(rows) + "\n", encoding="utf-8")
    print("\n".join(rows))


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "target", choices=("windows", "finalize-windows", "macos", "linux")
    )
    options = parser.parse_args()
    PACKAGES.mkdir(parents=True, exist_ok=True)
    builders = {
        "windows": windows,
        "finalize-windows": finalize_windows,
        "macos": macos,
        "linux": linux,
    }
    builders[options.target]()
    checksums()


if __name__ == "__main__":
    main()
