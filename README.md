# cppautogui 0.3.2

A C++20 desktop automation CLI and binary SDK based on [rsautogui](https://github.com/urtiger101-tw/rsautogui). The Windows CLI provides a native Win32 backend for mouse, keyboard and screen operations. The Linux build provides a simulated desktop through FakeBackend. Both packages include a local MCP server that communicates over standard input and output.

**Free for personal, non-commercial use. Commercial use requires a separate paid license.** See the [license](https://github.com/urfox101/cppautogui/blob/v0.3.2/LICENSE.txt). [Request commercial terms](https://github.com/urfox101/cppautogui/issues/new). Issues are public, so omit private business details from your initial inquiry.

## Install

Download the [Windows x64 installer](https://github.com/urfox101/cppautogui/releases/download/v0.3.2/cppautogui-v0.3.2-windows-x86_64-setup.exe) and run it under your Windows account. Setup displays the license and installs into `%LOCALAPPDATA%\Programs\cppautogui` by default. Open **cppautogui command-line help** from the Start menu to use the CLI. In PowerShell, you can also use its full path:

```powershell
$cli = "$env:LOCALAPPDATA\Programs\cppautogui\bin\cppautogui-control.exe"
& $cli --version
& $cli doctor
```

To configure an MCP client, use the absolute path to the CLI as the command and pass the single argument `mcp`. The server uses stdio. To uninstall, open **Settings → Apps → Installed apps → cppautogui → Uninstall**.

For portable use, download the [Windows and Linux SDK ZIP](https://github.com/urfox101/cppautogui/releases/download/v0.3.2/cppautogui-v0.3.2-sdk.zip). The [release checksums](https://github.com/urfox101/cppautogui/releases/download/v0.3.2/SHA256SUMS.txt) cover both downloads. On Windows, use `Get-FileHash -Algorithm SHA256 <file>` to compare a download. On Linux, extract the ZIP and run:

```sh
cd cppautogui-v0.3.2
sha256sum -c SHA256SUMS.txt
./linux-x86_64/cppautogui-control --version
./linux-x86_64/cppautogui-control doctor
```

## C++ SDK

The portable archive contains 20 public headers under `include/autogui` and a static `libautogui.a` for each platform. The installer places Windows binaries in `bin`, the archive in `lib`, and headers in `include`. The Windows library was compiled with GCC 12 POSIX (MinGW-w64). The Linux CLI requires x86-64, glibc 2.34 or later and libstdc++ providing GLIBCXX_3.4.29.

The [C++ example](https://github.com/urfox101/cppautogui/blob/v0.3.2/tests/sdk_consumer.cpp) exercises the simulated backend without interacting with your desktop. The Linux static archive contains GCC 12 LTO bytecode. Install g++-12 for the SDK example. GCC 13 fails at link time with an incompatible LTO version. From the repository root:

```sh
g++-12 -std=c++20 -I include tests/sdk_consumer.cpp linux-x86_64/libautogui.a -pthread -o sdk-consumer
./sdk-consumer
```

On Windows, the tested example links with MinGW-w64 GCC 16.2 UCRT using `windows-x86_64/libautogui.a -lgdi32 -luser32` and `-static`. Code using `action_log.hpp` can fail to link with that compiler because the supplied archive references an older libstdc++ codecvt ABI. The prebuilt Windows executables run independently of the SDK consumer's compiler. Native UI Automation (UIA) is unavailable in this MinGW build.

## Build the installer

This distribution repository contains the v0.3.2 binaries and packaging sources. To rebuild the installer on Windows with Inno Setup 6.3 or later:

```powershell
.\packaging\build-windows-installer.ps1 -Version 0.3.2
```

The setup executable is written to `dist`. Use `-CompilerPath` to select ISCC.exe and `-OutputDirectory` to change the destination. The installer uses the SDK files shipped in this repository. The matching C++ implementation and its original CMake/CTest suite are unavailable in this distribution.

[Release notes](https://github.com/urfox101/cppautogui/blob/v0.3.2/docs/releases/v0.3.2.md) · [Third-party notices](https://github.com/urfox101/cppautogui/blob/v0.3.2/THIRD-PARTY-NOTICES.txt)
