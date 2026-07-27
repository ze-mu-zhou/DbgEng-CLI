<div align="center">

# DbgEng-CLI

**AI-only JSONL debugger kernel powered by Microsoft DbgEng**

</div>

DbgEng-CLI is a portable Windows-native debugger backend for AI agents. It exposes Microsoft DbgEng through a strict, persistent stdin/stdout JSONL protocol without requiring the WinDbg GUI or any installation on the target machine.

The project is intentionally small. The first milestone establishes the protocol and proves that a real DbgEng client can be created; process control, breakpoints, registers, and memory APIs will be added on top of this lifecycle.

## Current status

Implemented:

- Native C++ `dbgeng-host.exe`
- Strict one-request/one-response JSONL framing
- `probe` request
- DbgEng runtime discovery
- `DebugCreate` and `IDebugControl` capability probe
- CMake and protocol tests

Not implemented yet:

- Launch or attach
- Debug-event loop
- Breakpoints and execution control
- Registers, memory, modules, and symbols

## Portability contract

Official release archives must run on a clean, supported Windows 10 or Windows 11 installation. They therefore:

- Link the Microsoft C/C++ runtime statically (`/MT`)
- Bundle the required Microsoft Debugging Tools DLLs
- Load DbgEng only from the release archive's runtime directory
- Require no Windows SDK, Debugging Tools, Python, or VC Runtime installation

Runtime lookup order:

1. `DBGENG_CLI_RUNTIME_DIR`, for development and tests
2. `runtime\x64`, `runtime\x86`, or `runtime\arm64` next to `dbgeng-host.exe`

Release archives are architecture-specific. Use the x64 archive on x64 Windows, the x86 archive on 32-bit Windows, and the ARM64 archive on ARM64 Windows.

The release process stages the redistribution-allowed files listed by Microsoft: `dbgeng.dll`, `dbgcore.dll`, `dbgmodel.dll`, `dbghelp.dll`, `srcsrv.dll`, `symsrv.dll`, and `WindowsPerformanceRecorderControl.dll`. See the official [Windows SDK REDIST list](https://learn.microsoft.com/en-us/legal/windows-sdk/redist#debugging-tools-for-windows).

The files are not committed to source control. They are copied, unmodified, into release archives by `scripts/package.ps1` from a licensed Windows SDK installation on the build machine.

## Build

Requirements:

- Windows 10 or later
- Visual Studio Build Tools with C++
- Windows SDK containing `DbgEng.h`, **Debugging Tools for Windows**, and **Windows Performance Toolkit**
- CMake 3.24+

For development builds, from a Visual Studio developer shell:

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Create an x64 portable directory from a regular PowerShell session:

```powershell
.\scripts\package.ps1 -Architecture x64
```

x86 and ARM64 packaging extracts the matching WPT redistributable at build time and must run from an elevated PowerShell session. Alternatively, pass the already extracted DLL with `-WprSource`.

The resulting directory under `out` contains the executable and all runtime DLLs required by the target machine.

## Run

One-shot backend probe:

```powershell
.\out\DbgEng-CLI-win-x64\dbgeng-host.exe --probe
```

Persistent JSONL mode:

```powershell
'{"id":"probe","method":"probe"}' | .\out\DbgEng-CLI-win-x64\dbgeng-host.exe
```

Example response:

```json
{"id":"probe","ok":true,"result":{"protocol":"dbgeng-jsonl-v1","platform":"windows","architecture":"x64","dbgeng":{"available":true,"dll_path":"C:\\DbgEng-CLI\\runtime\\x64\\dbgeng.dll","file_version":"10.0.26100.7705","error":null}}}
```

## Protocol

Each input line must be one JSON object containing:

```json
{"id":"request-id","method":"probe"}
```

`id` is optional and must be a JSON string or `null`. Unknown and duplicate fields are rejected. Every non-empty input line produces exactly one JSON response line on stdout.
