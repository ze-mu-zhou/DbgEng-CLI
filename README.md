<div align="center">

# DbgEng-CLI

**AI-only JSONL debugger kernel powered by Microsoft DbgEng**

</div>

DbgEng-CLI is a portable Windows-native debugger backend for AI agents. It exposes Microsoft DbgEng through a strict, persistent stdin/stdout JSONL protocol without requiring the WinDbg GUI or any installation on the target machine.

The project is intentionally small. Its core is an isolated, single-target debugging session; breakpoints, registers, memory, modules, and symbols are added on top of that lifecycle.

## Current status

Implemented:

- Native C++ `dbgeng-host.exe`
- Strict request/response JSONL framing with asynchronous event lines
- `probe` request
- DbgEng runtime discovery
- Launch and invasive attach
- Continue, asynchronous interrupt, detach, terminate, status, and close
- User-defined software breakpoints
- Step into, step over, and step out
- Read-only register inspection
- Create-process, breakpoint, exception, system-error, and process-exit events
- Supervising frontend process with a private DbgEng worker process
- Dedicated DbgEng worker thread and bounded command/output queues
- Session IDs that reject stale cross-session commands
- CMake protocol and real-process integration tests

Not implemented yet:

- Memory, modules, and symbols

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
{"id":"probe","ok":true,"result":{"protocol":"dbgeng-jsonl-v2","platform":"windows","architecture":"x64","capabilities":["probe","session.launch","session.attach","session.control","session.events","session.breakpoints","session.stepping","session.registers"],"dbgeng":{"available":true,"dll_path":"C:\\DbgEng-CLI\\runtime\\x64\\dbgeng.dll","file_version":"10.0.26100.7705","error":null}}}
```

## Protocol

Each input line must be one UTF-8 JSON object using only JSON-defined whitespace. Top-level fields are `id`, `method`, and optional `params`; unknown and duplicate fields are rejected. Parameter values are strings, integers, booleans, or `null`.

`probe` permits an optional string or `null` request ID. Session methods require a non-null string request ID because responses and asynchronous events can interleave.

Only one session can exist in a host process. `session.launch` and `session.attach` return a unique `session_id`; all control methods require that ID, so delayed commands cannot affect a later target.

`command_line` and `initial_directory` must not contain U+0000 because the underlying Win32 APIs use NUL-terminated strings.

| Method | Parameters | Valid state |
| --- | --- | --- |
| `session.launch` | `command_line`, optional `initial_directory` | `empty` |
| `session.attach` | `pid` | `empty` |
| `session.status` | none | any |
| `session.continue` | `session_id` | `stopped` |
| `session.breakpoint.add` | `session_id`, `expression` | `stopped` |
| `session.breakpoint.list` | `session_id` | `stopped` |
| `session.breakpoint.enable` | `session_id`, `breakpoint_id` | `stopped` |
| `session.breakpoint.disable` | `session_id`, `breakpoint_id` | `stopped` |
| `session.breakpoint.remove` | `session_id`, `breakpoint_id` | `stopped` |
| `session.step_into` | `session_id` | `stopped` |
| `session.step_over` | `session_id` | `stopped` |
| `session.step_out` | `session_id` | `stopped` |
| `session.registers.read` | `session_id`, optional `name` | `stopped` |
| `session.interrupt` | `session_id` | `running` |
| `session.detach` | `session_id` | active session |
| `session.terminate` | `session_id` | active session |
| `session.close` | `session_id` | any non-empty session |

Launch example:

```json
{"id":"launch-1","method":"session.launch","params":{"command_line":"C:\\tools\\target.exe --flag","initial_directory":"C:\\tools"}}
```

The launch response initially reports `initializing`. The first debug event then stops the target. Relevant fields are shown below; actual session and stop objects include all documented nullable fields.

```json
{"id":"launch-1","ok":true,"result":{"action":"launch","session_id":"session-1234-1","session":{"state":"initializing","kind":"launch","session_id":"session-1234-1","process_id":null,"exit_code":null,"last_stop":null}}}
{"event":"session.stopped","seq":1,"session_id":"session-1234-1","data":{"session":{"state":"stopped"},"stop":{"reason":"create_process"}}}
```

Event lines use `event`, `seq`, `session_id`, and `data` instead of a request `id`. Supported events are `session.stopped`, `session.exited`, `session.error`, and `session.closed`. Consumers must distinguish response lines by `id` and event lines by `event`; relative ordering between independently generated responses and events is not guaranteed.

Every accepted non-empty input line produces exactly one response. Event lines are additional output. Input lines are capped at 1 MiB, and command/output queues are bounded to prevent unbounded memory growth.

### Breakpoints

`session.breakpoint.add` accepts a non-empty UTF-8 expression of at most 4096 bytes with no U+0000. A session can own at most 1024 user breakpoints. Breakpoint IDs are unsigned 32-bit integers and are valid only for the session that created them.

Breakpoint objects contain:

- `id`: the DbgEng breakpoint ID.
- `expression`: the address, symbol, or other DbgEng offset expression.
- `enabled`: whether the breakpoint is enabled.
- `deferred`: whether DbgEng is waiting for the expression to resolve.
- `offset`: the resolved address as a hexadecimal string, or `null` while deferred or unavailable.

`session.breakpoint.add`, `session.breakpoint.enable`, and `session.breakpoint.disable` return a `breakpoint` object. `session.breakpoint.list` returns only the session's user-owned breakpoints in `breakpoints`; internal step-out breakpoints are never exposed. `session.breakpoint.remove` returns the removed `breakpoint_id`.

### Stepping

Step requests complete asynchronously. An accepted `session.step_into`, `session.step_over`, or `session.step_out` response reports the session as `running`; completion arrives later as a `session.stopped` event. Consumers must continue distinguishing response lines from event lines instead of assuming their relative order.

The stop object's nullable `step_kind` is `"into"`, `"over"`, or `"out"` only when the corresponding step completes. It is `null` for ordinary stops and when another event, such as a user breakpoint, interrupts a pending step. Step-out requires a usable return address and otherwise returns `step_not_available` without changing the stopped state.

### Registers

`session.registers.read` returns all registers when `name` is absent or `null`, or one register for a non-empty name. An unknown name returns `register_not_found`.

Each register object contains `index`, `name`, `type`, and `value`. `value` is the register's raw bit pattern as a lowercase, fixed-width hexadecimal string with a `0x` prefix: exactly two hexadecimal digits per byte described by `type`. It is not a decimal or floating-point interpretation.

## Session isolation and cleanup

- Normal JSONL mode starts a private worker process. If the frontend exits or is terminated, the worker observes pipe EOF and still performs session cleanup.
- The worker probes DbgEng once before starting its session thread and serves that immutable result for later `probe` requests.
- Inside that process, all session-owned DbgEng interfaces are created, used, and released on one dedicated worker thread. The documented reentrant `SetInterrupt` path is the only cross-thread engine call.
- The public supervisor PID and private worker PID are both rejected as attach targets.
- DbgEng waits use finite intervals, and queued commands are interleaved with non-blocking event polls so shutdown cannot depend on interrupt delivery and events cannot be starved by request traffic.
- Launched targets use `DEBUG_ONLY_THIS_PROCESS`, do not inherit handles through DbgEng, and start without a console window so target output cannot corrupt stdout JSONL.
- Launched targets retain DbgEng's terminate-on-engine-exit default so an engine failure cannot leave a stopped orphan process.
- Attached targets receive `DEBUG_PROCESS_DETACH_ON_EXIT` after the first event as a last-resort safeguard, and normal cleanup uses `DetachProcesses` to resume their threads.
- On stdin EOF or frontend shutdown, a launched target is terminated and an attached target is detached.
- `session.close` uses the same default: terminate a launched target, detach an attached target, or clear an exited/failed session.
- `session.detach` and `session.terminate` provide explicit alternatives.
