import os
import re
import shutil
import sys
import subprocess
import hashlib
import multiprocessing
import tempfile
from pathlib import Path

# Environment variables
env_file_path = ".env"
default_env_content = """
# ==============================
# Project Environment Variables
# ==============================
#
# This file defines environment variables used by the build system
# (CMake, Conan, deployment tools, and platform-specific scripts).
#
# Fill in the values below and save this file.
#

# ------------------------------------------------
# BUILD_FOR
# ------------------------------------------------
# Selects the target platform to build for.
#
# Allowed values:
#   Desktop
#   Android
#   All
#
# Example:
#   BUILD_FOR=Desktop
#   BUILD_FOR=Android
#   BUILD_FOR=All
#
BUILD_FOR=

# ------------------------------------------------
# DISABLE_DEBUG
# ------------------------------------------------
# Controls whether the Debug configuration is built.
#
# true / 1 / yes / on  -> Debug disabled
# false / 0 / no / off -> Debug enabled
#
# Example:
#   DISABLE_DEBUG=false
#
DISABLE_DEBUG=

# ------------------------------------------------
# BUILD_TESTS
# ------------------------------------------------
# Controls whether test targets are built.
#
# true / 1 / yes / on  -> Build tests
# false / 0 / no / off -> Skip tests
#
# Notes:
# - On Desktop: controls C++ test targets.
# - On Android: controls mobile test APK targets.
#
# Example:
#   BUILD_TESTS=true
#
BUILD_TESTS=true

# ===================
# Desktop only
# ===================

# ------------------------------------------------
# QT_DIR_DESKTOP
# ------------------------------------------------
# Full path to your Qt installation for desktop builds.
#
# Example (Windows, Qt 6.8.3, MSVC 2022 64-bit):
#   QT_DIR_DESKTOP=C:\\Qt\\6.8.3\\msvc2022_64
#
# Example (Linux):
#   QT_DIR_DESKTOP=/opt/Qt/6.8.3/gcc_64
#
QT_DIR_DESKTOP=

# ===================
# Android only
# ===================

# ------------------------------------------------
# QT_DIR_ANDROID
# ------------------------------------------------
# Full path to the Qt installation built for Android.
#
# Example:
#   QT_DIR_ANDROID=C:\\Qt\\6.8.3\\android_arm64_v8a
#
QT_DIR_ANDROID=

# ------------------------------------------------
# ANDROID_NDK_DIR
# ------------------------------------------------
# Full path to the Android NDK installation.
#
# Example:
#   ANDROID_NDK_DIR=C:\\Android\\AndroidNDK\\android-ndk-r27c
#
ANDROID_NDK_DIR=

# ------------------------------------------------
# ANDROID_SDK_DIR
# ------------------------------------------------
# Full path to the Android SDK installation.
#
# Example:
#   ANDROID_SDK_DIR=C:\\Android\\android-sdk
#
ANDROID_SDK_DIR=

# ------------------------------------------------
# ANDROID_ARCH
# ------------------------------------------------
# Target Android ABI.
#
# Common values:
#   armv8   (arm64-v8a)
#   armv7   (armeabi-v7a)
#   x86_64
#
ANDROID_ARCH=

# ------------------------------------------------
# ANDROID_CLANG_VERSION
# ------------------------------------------------
# Clang version used by the Android NDK toolchain.
#
# Example:
#   ANDROID_CLANG_VERSION=18
#
ANDROID_CLANG_VERSION=

# ------------------------------------------------
# ANDROID_OS_API_LEVEL
# ------------------------------------------------
# Android API level to target.
#
# Example:
#   ANDROID_OS_API_LEVEL=24
#
ANDROID_OS_API_LEVEL=
"""


# Check for environment variables file 
if not os.path.exists(env_file_path):
    with open(env_file_path, "w") as f:
        f.write(default_env_content)
    print(f"Fill env properties in: \"{env_file_path}\".")
    input("Press Enter to continue...")
    exit(-1)

# Load .env
with open(env_file_path, "r") as f:
    for line in f:
        line = line.strip()
        if line and not line.startswith("#"):
            key, _, value = line.partition("=")
            os.environ[key.strip()] = value.strip()

def check_env_var(name: str):
    if not os.environ.get(name):
        print(f"${name} is not set in \"{env_file_path}\"! Fill it before running this script.")
        input("Press Enter to continue...")
        exit(-1)

check_env_var("DISABLE_DEBUG")
check_env_var("BUILD_FOR")
check_env_var("BUILD_TESTS")

build_for = os.environ.get("BUILD_FOR")

if build_for == "Desktop":
    check_env_var("QT_DIR_DESKTOP")
elif build_for == "Android":
    check_env_var("QT_DIR_ANDROID")
    check_env_var("ANDROID_NDK_DIR")
    check_env_var("ANDROID_SDK_DIR")
    check_env_var("ANDROID_ARCH")
    check_env_var("ANDROID_CLANG_VERSION")
    check_env_var("ANDROID_OS_API_LEVEL")
elif build_for == "All":
    check_env_var("QT_DIR_DESKTOP")
    check_env_var("QT_DIR_ANDROID")
    check_env_var("ANDROID_NDK_DIR")
    check_env_var("ANDROID_SDK_DIR")
    check_env_var("ANDROID_ARCH")
    check_env_var("ANDROID_CLANG_VERSION")
    check_env_var("ANDROID_OS_API_LEVEL")
else:
    print(f"BUILD_FOR is not set correctly in \"{env_file_path}\"! Allowed values: [Desktop, Android].")
    input("Press Enter to continue...")
    exit(-1)


platform = sys.platform

if platform == "win32":
    cppstd = "20"
    gtest_cppstd = "17"
    extra_conan_args = []
elif platform.startswith("linux"):
    cppstd = "gnu20"
    gtest_cppstd = "gnu17"
    extra_conan_args = [
        "-c", "tools.system.package_manager:mode=install",
        "-c", "tools.system.package_manager:sudo=True",
    ]
elif platform == "darwin":
    cppstd = "20"
    gtest_cppstd = "gnu17"
    extra_conan_args = []
else:
    cppstd = "20"
    gtest_cppstd = "17"
    extra_conan_args = []

build_tests = os.environ.get("BUILD_TESTS", "true").strip().lower() in ["1", "true", "yes", "on"]


def _detect_tool_version(cmd: list[str]) -> str | None:
    if not shutil.which(cmd[0]):
        return None
    try:
        output = subprocess.check_output(cmd, text=True, stderr=subprocess.STDOUT)
    except (subprocess.SubprocessError, OSError):
        return None
    match = re.search(r"(\d+\.\d+(?:\.\d+)?)", output)
    if not match:
        return None
    version = match.group(1)
    if version.count(".") == 1:
        version += ".0"
    return version


def _detect_platform_tool_requires() -> list[str]:
    entries = []
    cmake_ver = _detect_tool_version(["cmake", "--version"])
    if cmake_ver:
        entries.append(f"cmake/{cmake_ver}")
    ninja_ver = _detect_tool_version(["ninja", "--version"])
    if ninja_ver:
        entries.append(f"ninja/{ninja_ver}")
    pkgconf_ver = _detect_tool_version(["pkgconf", "--version"]) or _detect_tool_version(["pkg-config", "--version"])
    if pkgconf_ver:
        entries.append(f"pkgconf/{pkgconf_ver}")
    return entries


def _write_build_profile() -> str:
    platform_tools = _detect_platform_tool_requires()
    lines = ["include(default)"]
    if platform_tools:
        lines.append("[platform_tool_requires]")
        lines.extend(platform_tools)
    with tempfile.NamedTemporaryFile(mode="w", delete=False, suffix=".profile") as tmp_profile:
        tmp_profile.write("\n".join(lines) + "\n")
        return tmp_profile.name


def install_linux_dependencies():
    if os.environ.get("CI", "").strip().lower() == "true":
        print("CI environment detected; skipping duplicate apt-get install.")
        return

    if not shutil.which("apt-get"):
        print("WARNING: 'apt-get' not found. Skipping system dependency installation.")
        return

    try:
        arch = subprocess.check_output(["dpkg", "--print-architecture"], text=True).strip()
        codename = subprocess.check_output(["lsb_release", "-cs"], text=True).strip()
        print(f"Detected architecture: {arch}, Ubuntu codename: {codename}")

        print("Updating package lists...")
        subprocess.run(["sudo", "apt-get", "update"], check=True)

        print("Installing packages...")

        packages = [
            "build-essential",
            "cmake",
            "ninja-build",
            "pkg-config",
            "git",
            "libgl1-mesa-dev",
            "libxkbcommon-x11-0",
            "libdbus-1-dev",
            "libfontconfig1",
            "libxcb-icccm4",
            "libxcb-image0",
            "libxcb-keysyms1",
            "libxcb-randr0",
            "libxcb-render-util0",
            "libxcb-shape0",
            "libxcb-xinerama0",
            "libxcb-xkb1",
            "libxkbcommon-dev",
            "libdrm-dev",
            "libva-dev",
            "libx11-dev",
            "libxcb1-dev",
            "libxcb-shm0-dev",
            "libxcb-xfixes0-dev",
            "libwayland-dev",
            "wayland-protocols",
            "libpipewire-0.3-dev",
            "libasound2-dev",
            "libavcodec-dev",
            "libavdevice-dev",
            "libavfilter-dev",
            "libavformat-dev",
            "libavutil-dev",
            "libpostproc-dev",
            "libswresample-dev",
            "libswscale-dev",
        ]

        cmd = ["sudo", "apt-get", "install", "-y"] + packages
        subprocess.run(cmd, check=True)

        print("System dependencies installed successfully.")

    except subprocess.CalledProcessError as e:
        print(f"ERROR: Failed to install system dependencies. {e}")
        sys.exit(e.returncode)


def _ensure_msvc_195_compatibility():
    """Allow VS 2026 (msvc 195 / v145) to reuse ABI-compatible msvc 194 (v143) ConanCenter binaries."""
    if platform != "win32":
        return
    try:
        conan_home = Path(subprocess.check_output(["conan", "config", "home"], text=True).strip())
    except (subprocess.SubprocessError, OSError):
        return
    compat_file = conan_home / "extensions" / "plugins" / "compatibility" / "compatibility.py"
    if not compat_file.exists():
        return
    content = compat_file.read_text(encoding="utf-8")
    old_rule = 'msvc_fallback = {"194": "193"}.get(compiler_version)'
    if old_rule not in content:
        return
    lines = [
        line for line in content.splitlines()
        if not line.startswith("# This file was generated by Conan")
        and not line.startswith("# will destroy your changes")
    ]
    updated = "\n".join(lines).replace(
        old_rule,
        'msvc_fallback = {"195": "194", "194": "193"}.get(compiler_version)',
    ) + "\n"
    compat_file.write_text(updated, encoding="utf-8")


def run_conan_install(build_type: str, output_folder: Path):
    _ensure_msvc_195_compatibility()
    build_profile_path = _write_build_profile()
    try:
        cmd_args = [
            "conan",
            "install",
            ".",
            f"--output-folder={output_folder}",
            "-pr:h", build_profile_path,
            "-pr:b", build_profile_path,
            "-c", "tools.cmake.cmaketoolchain:generator=Ninja",
            "--build=missing",
            "-g", "CMakeToolchain",
            "-g", "CMakeDeps",
            "-s", f"compiler.cppstd={cppstd}",
            "-s", f"build_type={build_type}",
            "-o", f"&:with_tests={build_tests}",
        ]

        if build_tests:
            # ConanCenter publishes gtest/1.17.0 for C++17 (ABI-compatible with C++20).
            cmd_args.extend(["-s", f"gtest/*:compiler.cppstd={gtest_cppstd}"])

        target_arch = os.environ.get("TARGET_ARCH")
        if target_arch:
            cmd_args.extend(["-s", f"arch={target_arch}"])

        if platform == "win32":
            cmd_args.extend(["-s", "compiler.runtime=dynamic"])

        cmd_args.extend(extra_conan_args)

        print(f"Running: {' '.join(cmd_args)}")
        print("Python sees cmake:", shutil.which("cmake"))

        result = subprocess.run(cmd_args, env=os.environ)
        if result.returncode != 0:
            print(f"conan install failed for build_type={build_type} (exit {result.returncode})")
            sys.exit(result.returncode)
    finally:
        if os.path.exists(build_profile_path):
            os.remove(build_profile_path)

def run_conan_install_android(build_type: str, output_folder: Path):
    arch_type = os.environ.get("ANDROID_ARCH")
    ndk = Path(os.environ.get("ANDROID_NDK_DIR")).expanduser()
    clang_version = os.environ.get("ANDROID_CLANG_VERSION")
    api_level = os.environ.get("ANDROID_OS_API_LEVEL")

    ndk_path = Path(ndk)
    toolchain_base = ndk_path / "toolchains" / "llvm" / "prebuilt"

    try:
        host_tag = next(toolchain_base.iterdir()).name
    except (StopIteration, FileNotFoundError):
        print(f"ERROR: NDK structure invalid at {toolchain_base}")
        sys.exit(1)

    exe_ext = ".exe" if sys.platform == "win32" else ""
    bin_dir = toolchain_base / host_tag / "bin"

    ndk_arch_prefix = ""
    if arch_type == "armv8":
        ndk_arch_prefix = f"aarch64-linux-android{api_level}-"
    elif arch_type == "armv7":
        ndk_arch_prefix = f"armv7a-linux-androideabi{api_level}-"
    elif arch_type == "x86_64":
        ndk_arch_prefix = f"x86_64-linux-android{api_level}-"
    elif arch_type == "x86":
        ndk_arch_prefix = f"i686-linux-android{api_level}-"

    compiler_suffix = ".cmd" if sys.platform == "win32" else ""
    c_compiler = f"{ndk_arch_prefix}clang{compiler_suffix}"
    cpp_compiler = f"{ndk_arch_prefix}clang++{compiler_suffix}"

    strip_tool = str(bin_dir / f"llvm-strip{exe_ext}").replace("\\", "/")
    ar_tool = str(bin_dir / f"llvm-ar{exe_ext}").replace("\\", "/")
    nm_tool = str(bin_dir / f"llvm-nm{exe_ext}").replace("\\", "/")
    ranlib_tool = str(bin_dir / f"llvm-ranlib{exe_ext}").replace("\\", "/")

    platform_tools = _detect_platform_tool_requires()
    platform_tools_section = ""
    if platform_tools:
        platform_tools_section = "\n[platform_tool_requires]\n" + "\n".join(platform_tools) + "\n"

    profile_content = f"""include(default)
[buildenv]
STRIP={strip_tool}
AR={ar_tool}
NM={nm_tool}
RANLIB={ranlib_tool}
{platform_tools_section}"""

    with tempfile.NamedTemporaryFile(mode='w', delete=False, suffix=".jinja") as tmp_profile:
        tmp_profile.write(profile_content)
        tmp_profile_path = tmp_profile.name

    build_profile_path = _write_build_profile()

    try:
        cmd_args = [
            "conan", "install", ".",
            "--build=missing",
            f"--output-folder={output_folder}",
            "-pr:h", tmp_profile_path,
            "-pr:b", build_profile_path,

            "-g", "CMakeToolchain",
            "-g", "CMakeDeps",

            "-s", f"build_type={build_type}",
            "-s:h", "os=Android",
            "-s:h", f"os.api_level={api_level}",
            "-s:h", f"arch={arch_type}",
            "-s:h", "compiler=clang",
            "-s:h", f"compiler.version={clang_version}",
            "-s:h", "compiler.libcxx=c++_shared",
            "-s:h", "compiler.cppstd=20",

            "-o", "*:fPIC=True",
            "-c", "tools.build:cflags=['-fPIC']",
            "-c", "tools.build:cxxflags=['-fPIC']",

            "-c", "tools.cmake.cmaketoolchain:generator=Ninja",
            "-c", f"tools.build:compiler_executables={{'c': '{c_compiler}', 'cpp': '{cpp_compiler}'}}",
            "-c", f"tools.android:ndk_path={ndk}",
        ]

        env = os.environ.copy()
        env["PATH"] = str(bin_dir) + os.pathsep + env["PATH"]

        print(f"Running conan install with profile: {tmp_profile_path}")
        result = subprocess.run(cmd_args, env=env)

        if result.returncode != 0:
            print(f"conan install failed for build_type={build_type} (exit {result.returncode})")
            sys.exit(result.returncode)

    finally:
        if os.path.exists(tmp_profile_path):
            os.remove(tmp_profile_path)
        if os.path.exists(build_profile_path):
            os.remove(build_profile_path)

disable_debug = os.environ.get("DISABLE_DEBUG", "").strip().lower() in ["1", "true", "yes", "on"]

if platform.startswith("linux") and build_for in ("Desktop", "All"):
    install_linux_dependencies()
    tools_dir = Path("~/.local/bin").expanduser()
    tools_dir.mkdir(parents=True, exist_ok=True)

    linuxdeploy = tools_dir / "linuxdeploy"
    plugin_qt = tools_dir / "linuxdeploy-plugin-qt"

    arch = os.uname().machine
    if arch == "x86_64":
        linuxdeploy_url = "https://github.com/linuxdeploy/linuxdeploy/releases/download/1-alpha-20251107-1/linuxdeploy-x86_64.AppImage"
        plugin_qt_url = "https://github.com/linuxdeploy/linuxdeploy-plugin-qt/releases/download/1-alpha-20250213-1/linuxdeploy-plugin-qt-x86_64.AppImage"
    elif arch == "aarch64":
        linuxdeploy_url = "https://github.com/linuxdeploy/linuxdeploy/releases/download/1-alpha-20251107-1/linuxdeploy-aarch64.AppImage"
        plugin_qt_url = "https://github.com/linuxdeploy/linuxdeploy-plugin-qt/releases/download/1-alpha-20250213-1/linuxdeploy-plugin-qt-aarch64.AppImage"
    else:
        print(f"Unsupported architecture: {arch}")
        sys.exit(1)

    if not linuxdeploy.exists():
        print("Installing linuxdeploy...")
        subprocess.run(["wget", "-q", "-O", str(linuxdeploy), linuxdeploy_url], check=True)
        subprocess.run(["chmod", "+x", str(linuxdeploy)], check=True)

    if not plugin_qt.exists():
        print("Installing linuxdeploy-plugin-qt...")
        subprocess.run(["wget", "-q", "-O", str(plugin_qt), plugin_qt_url], check=True)
        subprocess.run(["chmod", "+x", str(plugin_qt)], check=True)

    path_str = str(tools_dir)
    home = Path.home()
    profiles = [home / ".bashrc", home / ".zshrc", home / ".profile"]
    for profile in profiles:
        if profile.exists():
            content = profile.read_text()
            if path_str in content:
                break
    else:
        export_line = f'\n# Added by Qt setup script\nexport PATH="{path_str}:$PATH"\n'
        target = home / ".bashrc"
        with open(target, "a") as f:
            f.write(export_line)

def prepare_desktop_deps():
    def run(cmd, cwd=None):
        subprocess.run(cmd, cwd=cwd, check=True)

    if platform == "win32":
        ffmpeg_root = None

        raw_env_path = os.environ.get("FFMPEG_DIR", "")
        env_ffmpeg_dir = raw_env_path.strip().strip('"').strip("'").replace("/", "\\")

        if env_ffmpeg_dir:
            print(f"Found FFMPEG_DIR in environment: '{env_ffmpeg_dir}'")
            ffmpeg_path = Path(env_ffmpeg_dir)

            if ffmpeg_path.exists():
                ffmpeg_root = ffmpeg_path

        if not ffmpeg_root:
            try:
                print("FFMPEG_DIR not set. Attempting to install ffmpeg via winget...")
                cmd = [
                    "winget",
                    "install",
                    "-e",
                    "--id",
                    "Gyan.FFmpeg.Shared",
                    "--version",
                    "7.1.1",
                    "--source",
                    "winget",
                    "--silent",
                    "--accept-package-agreements",
                    "--accept-source-agreements",
                    "--disable-interactivity"
                ]
                subprocess.run(cmd, check=True, capture_output=True, text=True, shell=True)
                print("FFmpeg installed via winget")
            except (subprocess.CalledProcessError, FileNotFoundError):
                print("Winget installation failed or winget not found. skipping...")


            result = subprocess.run(["where", "ffmpeg"], capture_output=True, text=True)
            for path in result.stdout.splitlines():
                if path:
                    ffmpeg_root = Path(path).parent.parent
                    break

        if ffmpeg_root and ffmpeg_root.exists():
            print(f"Deploying FFmpeg from: {ffmpeg_root}")

            bin_dir = Path("./build/ffmpeg/bin")
            lib_dir = Path("./build/ffmpeg/lib")
            include_dst = Path("./build/ffmpeg/include")

            bin_dir.mkdir(parents=True, exist_ok=True)
            lib_dir.mkdir(parents=True, exist_ok=True)
            include_dst.mkdir(parents=True, exist_ok=True)

            dll_src = ffmpeg_root / "bin"
            lib_src = ffmpeg_root / "lib"
            include_src = ffmpeg_root / "include"

            # Copy DLLs
            if dll_src.exists():
                for file in dll_src.iterdir():
                    if file.is_file() and file.suffix.lower() == ".dll":
                        shutil.copy2(file, bin_dir)
            else:
                print(f"Warning: dll source not found at {dll_src}")

            # Copy LIBs
            if lib_src.exists():
                for file in lib_src.iterdir():
                    if file.is_file() and file.suffix.lower() == ".lib":
                        shutil.copy2(file, lib_dir)

            # Copy includes
            if include_src.exists():
                shutil.copytree(include_src, include_dst, dirs_exist_ok=True)

            print("FFmpeg deployed successfully.")
        else:
            print("Error: Could not locate FFmpeg installation (Checked FFMPEG_DIR and PATH).")
            sys.exit(1)
    elif sys.platform.startswith("linux"):
        use_system_ffmpeg = (
            os.environ.get("LIBRECONNECT_USE_SYSTEM_FFMPEG") == "1"
            or (
                shutil.which("pkg-config") is not None
                and subprocess.run(
                    ["pkg-config", "--exists", "libavcodec"],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                ).returncode == 0
            )
        )
        if use_system_ffmpeg:
            include_dir = Path(subprocess.check_output(
                ["pkg-config", "--variable=includedir", "libavcodec"], text=True).strip())
            lib_dir = Path(subprocess.check_output(
                ["pkg-config", "--variable=libdir", "libavcodec"], text=True).strip())
            names = ("avcodec", "avdevice", "avfilter", "avformat", "avutil",
                     "postproc", "swresample", "swscale")
            for name in names:
                shutil.copytree(include_dir / f"lib{name}", Path("build/ffmpeg/include") / f"lib{name}", dirs_exist_ok=True)
                libraries = list(lib_dir.glob(f"lib{name}.so*"))
                if not libraries:
                    raise FileNotFoundError(f"No shared library found for lib{name} in {lib_dir}")
                for library in libraries:
                    destination = Path("build/ffmpeg/lib") / library.name
                    destination.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(library, destination)
        else:
            run(["brew", "install", "ffmpeg@7"])
            ffmpeg_path = subprocess.check_output(["brew", "--prefix", "ffmpeg@7"], text=True).strip()
            shutil.copytree(f"{ffmpeg_path}/include", "./build/ffmpeg/include", dirs_exist_ok=True)
            shutil.copytree(f"{ffmpeg_path}/lib", "./build/ffmpeg/lib", dirs_exist_ok=True)
    elif platform == "darwin":
        print("Skipping FFmpeg setup on macOS (virtual camera is unsupported).")

def run_desktop():
    build_root = Path("build") / "desktop"
    build_root.mkdir(parents=True, exist_ok=True)
    prepare_desktop_deps()
    if not disable_debug:
        run_conan_install("Debug", build_root / "Debug")
    run_conan_install("Release", build_root / "Release")

def run_android():
    build_dir = Path("build") / "android"
    build_dir.mkdir(parents=True, exist_ok=True)
    if not disable_debug:
        run_conan_install_android("Debug", build_dir)
    run_conan_install_android("Release", build_dir)

if os.environ.get("CLEAN_BUILD", "").strip().lower() in ["1", "true", "yes", "on"]:
    shutil.rmtree("build", ignore_errors=True)
if os.path.exists("CMakeUserPresets.json"):
    os.remove("CMakeUserPresets.json")

if build_for == "Desktop":
    run_desktop()
elif build_for == "Android":
    run_android()
elif build_for == "All":
    run_desktop()
    run_android()
