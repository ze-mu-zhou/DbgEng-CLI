# Breakpoints, Stepping, and Registers Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add isolated software breakpoint management, step-into/step-over/step-out, and read-only register inspection to the existing JSONL debug session.

**Architecture:** Extend the typed session command/reply model and keep all new DbgEng calls on the existing dedicated worker thread. Use `IDebugControl4`/`IDebugBreakpoint2` for user and internal breakpoints, `IDebugRegisters2` for register reads, execution-status APIs for step-into/step-over, and a tracked private return breakpoint for step-out. Preserve the asynchronous `running` to `session.stopped` lifecycle and clear all feature state with the owning session generation.

**Tech Stack:** C++20, Win32, Microsoft DbgEng COM interfaces, strict UTF-8 JSONL, PowerShell integration tests, CMake/CTest, MSVC x64/x86/ARM64 builds.

## Global Constraints

- Do not execute DbgEng text commands or parse debugger text output.
- All new methods require a non-null request ID and a matching `session_id`.
- All new methods are valid only while the session is `stopped`.
- Support software code breakpoints only; no data watchpoints, conditions, commands, pass counts, or thread filters.
- Accept absolute-address and DbgEng symbol expressions, reject U+0000, cap expressions at 4096 UTF-8 bytes, and cap owned user breakpoints at 1024.
- Registers are read-only regular registers; do not add register writes, pseudo-registers, or thread/frame selection.
- Register values are fixed-width hexadecimal bit-pattern strings, never JSON numbers or locale-dependent floats.
- Step-out state and internal breakpoints must never appear in user breakpoint results or leak across a stop, exit, close, failure, shutdown, or new session.
- Keep the existing frontend/worker process isolation, bounded queues, finite event waits, attach-detach cleanup, and launch-terminate cleanup unchanged.
- Add no third-party dependency and do not change the protocol version from `dbgeng-jsonl-v2`.
- Completion requires x64 and x86 tests to pass and ARM64 compilation to succeed.

---

## File Map

- Modify `src/session.hpp`: public typed command, reply, breakpoint, register, step, and stop-event data.
- Modify `src/session.cpp`: DbgEng interface acquisition, breakpoint ownership, register reads, stepping state, event normalization, and cleanup.
- Modify `src/main.cpp`: method validation, parameter conversion, capabilities, and JSON serialization.
- Modify `tests/session_target.cpp`: deterministic exported non-inlined call chain used by breakpoint and step tests.
- Modify `tests/session_integration.ps1`: reusable launch/step helpers plus feature and isolation scenarios.
- Modify `CMakeLists.txt`: register each new integration scenario with CTest.
- Modify `README.md`: advertise capabilities and document method/state/result contracts.
- Do not create a generic JSON value tree or split the existing session implementation merely to support these features.

### Task 1: Software Breakpoint Management

**Files:**
- Modify: `tests/session_target.cpp`
- Modify: `tests/session_integration.ps1:1-25,123-620`
- Modify: `CMakeLists.txt:70-89`
- Modify: `src/session.hpp:20-83`
- Modify: `src/session.cpp:20-260,467-640,883-958`
- Modify: `src/main.cpp:20-120,235-316`

**Interfaces:**
- Consumes: existing `DebugSession::submit`, `SessionSnapshot`, `SessionReply`, `IDebugClient5`, and stopped/running lifecycle.
- Produces: `BreakpointDetails`, breakpoint command enum values, `SessionReply::breakpoint`, `SessionReply::breakpoints`, `SessionReply::breakpoint_id`, and the five `session.breakpoint.*` methods used by later step tests.

- [ ] **Step 1: Establish a clean x64 baseline**

Run:

```powershell
cmake -S . -B build-release-x64 -A x64
cmake --build build-release-x64 --config Release
ctest --test-dir build-release-x64 -C Release --output-on-failure
```

Expected: all current tests pass before feature changes.

- [ ] **Step 2: Add deterministic exported target functions**

Add this call chain above `main` in `tests/session_target.cpp`:

```cpp
#if defined(_M_IX86)
#pragma comment(linker, "/export:dbgeng_cli_breakpoint_nested=_dbgeng_cli_breakpoint_nested")
#pragma comment(linker, "/export:dbgeng_cli_breakpoint_leaf=_dbgeng_cli_breakpoint_leaf")
#pragma comment(linker, "/export:dbgeng_cli_breakpoint_caller=_dbgeng_cli_breakpoint_caller")
#else
#pragma comment(linker, "/export:dbgeng_cli_breakpoint_nested")
#pragma comment(linker, "/export:dbgeng_cli_breakpoint_leaf")
#pragma comment(linker, "/export:dbgeng_cli_breakpoint_caller")
#endif

extern "C" __declspec(noinline) int __cdecl dbgeng_cli_breakpoint_nested(int value) {
    volatile int result = value + 1;
    return result;
}

extern "C" __declspec(noinline) int __cdecl dbgeng_cli_breakpoint_leaf(int value) {
    volatile int result = dbgeng_cli_breakpoint_nested(value);
    return result + 1;
}

extern "C" __declspec(noinline) int __cdecl dbgeng_cli_breakpoint_caller(int value) {
    volatile int result = dbgeng_cli_breakpoint_leaf(value);
    return result + 1;
}
```

Call it after argument parsing and before `Sleep`:

```cpp
volatile int debug_result = dbgeng_cli_breakpoint_caller(exit_code);
UNREFERENCED_PARAMETER(debug_result);
```

- [ ] **Step 3: Add a reusable stopped-session test helper**

Add this helper after `Stop-ProcessObject` in `tests/session_integration.ps1`:

```powershell
function Start-LaunchedStoppedSession {
    param([string]$Arguments = '10000 0')
    $kernel = Start-Kernel
    try {
        $commandLine = '"' + $TargetPath + '" ' + $Arguments
        Send-Request $kernel @{
            id = 'feature-launch'
            method = 'session.launch'
            params = @{ command_line = $commandLine }
        }
        $sessionId = $null
        $launchResponse = $false
        $stopped = $false
        for ($index = 0; $index -lt 20 -and (-not $launchResponse -or -not $stopped); $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'feature-launch') {
                Assert-True $message.ok "feature session.launch failed"
                $sessionId = $message.result.session_id
                $launchResponse = $true
            } elseif ($message.event -eq 'session.stopped') {
                if (-not $sessionId) { $sessionId = $message.session_id }
                $stopped = $true
            }
        }
        Assert-True ($launchResponse -and $stopped -and $sessionId) "feature target did not reach its initial stop"
        return [pscustomobject]@{ Kernel = $kernel; SessionId = $sessionId }
    } catch {
        Stop-Kernel $kernel
        throw
    }
}
```

- [ ] **Step 4: Write the failing breakpoint integration scenario**

Add `breakpoints` to the script `ValidateSet` and switch, then add:

```powershell
function Test-Breakpoints {
    $session = Start-LaunchedStoppedSession
    $kernel = $session.Kernel
    $sessionId = $session.SessionId
    try {
        $module = [System.IO.Path]::GetFileNameWithoutExtension($TargetPath)
        $expression = "$module!dbgeng_cli_breakpoint_leaf"

        Send-Request $kernel @{
            id = 'bp-add'
            method = 'session.breakpoint.add'
            params = @{ session_id = $sessionId; expression = $expression }
        }
        $added = Read-Message $kernel
        Assert-True ($added.id -eq 'bp-add' -and $added.ok) "breakpoint add failed"
        Assert-True ($added.result.breakpoint.expression -eq $expression) "breakpoint expression changed"
        Assert-True $added.result.breakpoint.enabled "new breakpoint was not enabled"
        Assert-True (-not $added.result.breakpoint.deferred) "exported symbol breakpoint stayed deferred"
        Assert-True ($added.result.breakpoint.offset -match '^0x[0-9a-f]+$') "breakpoint offset was not hexadecimal"
        $breakpointId = [uint32]$added.result.breakpoint.id

        Send-Request $kernel @{
            id = 'bp-add-address'
            method = 'session.breakpoint.add'
            params = @{ session_id = $sessionId; expression = $added.result.breakpoint.offset }
        }
        $absolute = Read-Message $kernel
        Assert-True ($absolute.ok -and -not $absolute.result.breakpoint.deferred) "absolute-address breakpoint failed"
        Assert-True ($absolute.result.breakpoint.offset -eq $added.result.breakpoint.offset) "absolute breakpoint resolved to the wrong offset"
        $absoluteId = [uint32]$absolute.result.breakpoint.id

        $deferredExpression = 'dbgeng_cli_missing_module!dbgeng_cli_missing_symbol'
        Send-Request $kernel @{
            id = 'bp-add-deferred'
            method = 'session.breakpoint.add'
            params = @{ session_id = $sessionId; expression = $deferredExpression }
        }
        $deferred = Read-Message $kernel
        Assert-True ($deferred.ok -and $deferred.result.breakpoint.deferred) "unresolved symbol breakpoint was not deferred"
        Assert-True ($null -eq $deferred.result.breakpoint.offset) "deferred breakpoint exposed an offset"
        $deferredId = [uint32]$deferred.result.breakpoint.id

        Send-Request $kernel @{ id = 'bp-list'; method = 'session.breakpoint.list'; params = @{ session_id = $sessionId } }
        $listed = Read-Message $kernel
        Assert-True ($listed.ok -and @($listed.result.breakpoints).Count -eq 3) "breakpoint list did not contain all user breakpoints"
        $listedIds = @($listed.result.breakpoints | ForEach-Object { [uint32]$_.id })
        Assert-True ($listedIds -contains $breakpointId) "breakpoint list omitted the symbol breakpoint"
        Assert-True ($listedIds -contains $absoluteId) "breakpoint list omitted the absolute breakpoint"
        Assert-True ($listedIds -contains $deferredId) "breakpoint list omitted the deferred breakpoint"

        foreach ($temporaryId in @($absoluteId, $deferredId)) {
            Send-Request $kernel @{
                id = "bp-remove-$temporaryId"
                method = 'session.breakpoint.remove'
                params = @{ session_id = $sessionId; breakpoint_id = $temporaryId }
            }
            $temporaryRemoved = Read-Message $kernel
            Assert-True ($temporaryRemoved.ok -and [uint32]$temporaryRemoved.result.breakpoint_id -eq $temporaryId) "temporary breakpoint remove failed"
        }

        Send-Request $kernel @{
            id = 'bp-disable'
            method = 'session.breakpoint.disable'
            params = @{ session_id = $sessionId; breakpoint_id = $breakpointId }
        }
        $disabled = Read-Message $kernel
        Assert-True ($disabled.ok -and -not $disabled.result.breakpoint.enabled) "breakpoint disable failed"

        Send-Request $kernel @{
            id = 'bp-enable'
            method = 'session.breakpoint.enable'
            params = @{ session_id = $sessionId; breakpoint_id = $breakpointId }
        }
        $enabled = Read-Message $kernel
        Assert-True ($enabled.ok -and $enabled.result.breakpoint.enabled) "breakpoint enable failed"

        Send-Request $kernel @{
            id = 'bp-enable-again'
            method = 'session.breakpoint.enable'
            params = @{ session_id = $sessionId; breakpoint_id = $breakpointId }
        }
        $enabledAgain = Read-Message $kernel
        Assert-True ($enabledAgain.ok -and $enabledAgain.result.breakpoint.enabled) "breakpoint enable was not idempotent"

        Send-Request $kernel @{ id = 'bp-continue'; method = 'session.continue'; params = @{ session_id = $sessionId } }
        $continued = $false
        $hit = $false
        for ($index = 0; $index -lt 20 -and (-not $continued -or -not $hit); $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'bp-continue') {
                Assert-True $message.ok "continue to breakpoint failed"
                $continued = $true
            } elseif ($message.event -eq 'session.stopped') {
                Assert-True ($message.data.stop.reason -eq 'breakpoint') "breakpoint hit used the wrong stop reason"
                Assert-True ([uint32]$message.data.stop.breakpoint_id -eq $breakpointId) "wrong breakpoint stopped execution"
                $hit = $true
            }
        }
        Assert-True ($continued -and $hit) "target did not hit the user breakpoint"

        Send-Request $kernel @{
            id = 'bp-remove'
            method = 'session.breakpoint.remove'
            params = @{ session_id = $sessionId; breakpoint_id = $breakpointId }
        }
        $removed = Read-Message $kernel
        Assert-True ($removed.ok -and [uint32]$removed.result.breakpoint_id -eq $breakpointId) "breakpoint remove failed"

        Send-Request $kernel @{ id = 'bp-terminate'; method = 'session.terminate'; params = @{ session_id = $sessionId } }
        do { $terminated = Read-Message $kernel } until ($terminated.id -eq 'bp-terminate')
        Assert-True $terminated.ok "breakpoint target termination failed"
    } finally {
        Stop-Kernel $kernel
    }
}
```

Add `breakpoints` to the CMake `session_scenario` list.

- [ ] **Step 5: Run the new test and verify the red state**

Run:

```powershell
cmake --build build-release-x64 --config Release
ctest --test-dir build-release-x64 -C Release -R session_breakpoints --output-on-failure
```

Expected: FAIL because `session.breakpoint.add` is an unknown method.

- [ ] **Step 6: Add typed breakpoint command and reply data**

Add `<vector>` to `src/session.hpp` and define:

```cpp
struct BreakpointDetails {
    std::uint32_t id = 0;
    std::string expression;
    bool enabled = false;
    bool deferred = false;
    std::optional<std::uint64_t> offset;
};
```

Add these command values:

```cpp
breakpoint_add,
breakpoint_list,
breakpoint_enable,
breakpoint_disable,
breakpoint_remove,
```

Add these command fields:

```cpp
std::string breakpoint_expression;
std::optional<std::uint32_t> breakpoint_id;
```

Add these reply fields:

```cpp
std::optional<BreakpointDetails> breakpoint;
std::optional<std::vector<BreakpointDetails>> breakpoints;
std::optional<std::uint32_t> breakpoint_id;
```

- [ ] **Step 7: Upgrade the engine interfaces and implement owned breakpoint CRUD**

In `src/session.cpp`, add `<set>` and `<string_view>`, then add these constants:

```cpp
constexpr std::size_t kMaximumUserBreakpoints = 1024;
constexpr std::size_t kMaximumBreakpointExpressionBytes = 4096;
```

Change `Engine::control` to `IDebugControl4*`, query `IDebugControl4` in `Engine::load`, and keep `signal_control_` typed as the inherited `IDebugControl*`.

Add this UTF-16 conversion beside `wide_from_utf8`:

```cpp
std::optional<std::string> utf8_from_wide(const std::wstring& value) {
    if (value.empty()) {
        return std::string{};
    }
    const int size = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return std::nullopt;
    }
    std::string output(static_cast<std::size_t>(size), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
                            output.data(), size, nullptr, nullptr) != size) {
        return std::nullopt;
    }
    return output;
}
```

Add this member to `DebugSession::Impl`:

```cpp
std::set<std::uint32_t> user_breakpoint_ids_;
```

Add one stopped-state validator used by all five commands:

```cpp
std::optional<SessionReply> validate_stopped_session(const std::string& session_id,
                                                     std::string_view method) const {
    if (const auto invalid = validate_active_session(session_id); invalid.has_value()) {
        return invalid;
    }
    if (snapshot_.state != SessionState::stopped) {
        return failure("invalid_state", std::string(method) + " requires a stopped session");
    }
    return std::nullopt;
}
```

Implement a `read_breakpoint_details(IDebugBreakpoint2*, BreakpointDetails&, std::string&)` helper that performs these exact operations:

```cpp
DEBUG_BREAKPOINT_PARAMETERS parameters{};
HRESULT result = breakpoint->GetParameters(&parameters);
if (FAILED(result)) {
    error = "GetParameters failed with " + hresult_text(result);
    return false;
}

ULONG expression_size = 0;
result = breakpoint->GetOffsetExpressionWide(nullptr, 0, &expression_size);
if (FAILED(result)) {
    error = "GetOffsetExpressionWide failed with " + hresult_text(result);
    return false;
}
std::wstring expression(expression_size, L'\0');
result = breakpoint->GetOffsetExpressionWide(expression.data(), expression_size, &expression_size);
if (FAILED(result)) {
    error = "GetOffsetExpressionWide failed with " + hresult_text(result);
    return false;
}
if (!expression.empty() && expression.back() == L'\0') {
    expression.pop_back();
}
const auto encoded = utf8_from_wide(expression);
if (!encoded.has_value()) {
    error = "breakpoint expression is not valid UTF-16";
    return false;
}

details.id = parameters.Id;
details.expression = *encoded;
details.enabled = (parameters.Flags & DEBUG_BREAKPOINT_ENABLED) != 0;
details.deferred = (parameters.Flags & DEBUG_BREAKPOINT_DEFERRED) != 0;
details.offset = details.deferred || parameters.Offset == DEBUG_INVALID_OFFSET
                     ? std::nullopt
                     : std::optional<std::uint64_t>(parameters.Offset);
return true;
```

Implement `breakpoint_add`, `breakpoint_list`, `breakpoint_enable`, `breakpoint_disable`, and `breakpoint_remove` with these rules:

```cpp
// Add: validate state and limits, convert expression, then create disabled.
IDebugBreakpoint2* breakpoint = nullptr;
HRESULT result = engine_.control->AddBreakpoint2(DEBUG_BREAKPOINT_CODE, DEBUG_ANY_ID, &breakpoint);
// SetOffsetExpressionWide, AddFlags(DEBUG_BREAKPOINT_ENABLED), GetId, insert ID.
// After AddBreakpoint2 succeeds, on every later failure call RemoveBreakpoint2, immediately discard
// the pointer, and never Release or access it again. If rollback removal fails, fail the active session.

// List: iterate user_breakpoint_ids_ in set order, GetBreakpointById2,
// read each authoritative descriptor, and return an optional vector even when empty.

// Enable/disable: reject IDs absent from user_breakpoint_ids_, GetBreakpointById2,
// AddFlags or RemoveFlags(DEBUG_BREAKPOINT_ENABLED), read back, and Release.

// Remove: reject unowned IDs, GetBreakpointById2, call RemoveBreakpoint2, immediately discard the pointer,
// never Release or access it again, erase only after successful engine removal, and return the removed ID.
```

Use `success("breakpoint_add", snapshot_.session_id)`, `breakpoint_list`, `breakpoint_enable`, `breakpoint_disable`, and `breakpoint_remove` as action names. Clear `user_breakpoint_ids_` in `begin_session`, `reset_session`, process-exit cleanup, failure cleanup, and shutdown cleanup.

- [ ] **Step 8: Add breakpoint request validation and JSON output**

In `src/main.cpp`, add a `breakpoint_json` serializer:

```cpp
std::string breakpoint_json(const dbgeng_cli::BreakpointDetails& breakpoint) {
    std::string json = "{\"id\":" + std::to_string(breakpoint.id);
    json += ",\"expression\":" + dbgeng_cli::json_escape(breakpoint.expression);
    json += ",\"enabled\":" + std::string(breakpoint.enabled ? "true" : "false");
    json += ",\"deferred\":" + std::string(breakpoint.deferred ? "true" : "false");
    json += ",\"offset\":" +
            (breakpoint.offset.has_value() ? hex_address(*breakpoint.offset) : std::string("null"));
    json += '}';
    return json;
}
```

Extend `session_response` to emit `breakpoint`, `breakpoints`, and `breakpoint_id` only when their optionals are engaged. Serialize an engaged empty breakpoint vector as `"breakpoints":[]`.

Add method-specific validation before the generic session-control branch:

```cpp
// session.breakpoint.add: only session_id and expression; both non-empty strings;
// reject U+0000 and expression.size() > 4096.
// session.breakpoint.list: only session_id.
// enable/disable/remove: only session_id and breakpoint_id;
// breakpoint_id must be an integer from 0 through UINT32_MAX.
```

Add all five methods to `is_known_session_method` and map them to the new enum values.

- [ ] **Step 9: Build and run breakpoint plus regression tests**

Run:

```powershell
cmake --build build-release-x64 --config Release
ctest --test-dir build-release-x64 -C Release -R "protocol_tests|session_breakpoints|session_isolation|session_cleanup-isolation" --output-on-failure
```

Expected: all selected tests pass.

- [ ] **Step 10: Commit breakpoint management**

```powershell
git add src/session.hpp src/session.cpp src/main.cpp tests/session_target.cpp tests/session_integration.ps1 CMakeLists.txt
git commit -m "feat: add software breakpoint management"
```

### Task 2: Read-Only Register Inspection

**Files:**
- Modify: `tests/session_integration.ps1`
- Modify: `CMakeLists.txt`
- Modify: `src/session.hpp`
- Modify: `src/session.cpp`
- Modify: `src/main.cpp`

**Interfaces:**
- Consumes: Task 1 stopped-session validation, typed reply serialization pattern, worker-owned engine, and integration launch helper.
- Produces: `RegisterDetails`, `SessionCommandType::registers_read`, `SessionReply::registers`, `session.registers.read`, and `select_stopped_thread()` reused by stepping tasks.

- [ ] **Step 1: Write the failing register integration scenario**

Add `registers` to the script `ValidateSet` and switch, add it to CMake, and add:

```powershell
function Test-Registers {
    $session = Start-LaunchedStoppedSession
    $kernel = $session.Kernel
    $sessionId = $session.SessionId
    try {
        Send-Request $kernel @{ id = 'registers-all'; method = 'session.registers.read'; params = @{ session_id = $sessionId } }
        $all = Read-Message $kernel
        Assert-True ($all.id -eq 'registers-all' -and $all.ok) "reading all registers failed"
        $registers = @($all.result.registers)
        Assert-True ($registers.Count -gt 0) "register result was empty"
        foreach ($register in $registers) {
            Assert-True ($register.name -is [string] -and $register.name.Length -gt 0) "register name was empty"
            Assert-True ($register.type -match '^(int8|int16|int32|int64|float32|float64|float80|float82|float128|vector64|vector128)$') "register type was invalid"
            Assert-True ($register.value -match '^0x[0-9a-f]+$') "register value was not hexadecimal"
        }

        $selected = $registers[0]
        Send-Request $kernel @{
            id = 'register-one'
            method = 'session.registers.read'
            params = @{ session_id = $sessionId; name = $selected.name }
        }
        $one = Read-Message $kernel
        Assert-True ($one.ok -and @($one.result.registers).Count -eq 1) "named register read did not return one item"
        Assert-True ([uint32]$one.result.registers[0].index -eq [uint32]$selected.index) "named register returned the wrong index"
        Assert-True ($one.result.registers[0].value -eq $selected.value) "named register value changed while stopped"

        Send-Request $kernel @{
            id = 'register-missing'
            method = 'session.registers.read'
            params = @{ session_id = $sessionId; name = '__dbgeng_cli_missing_register__' }
        }
        $missing = Read-Message $kernel
        Assert-True (-not $missing.ok -and $missing.error.code -eq 'register_not_found') "unknown register returned the wrong error"

        Send-Request $kernel @{ id = 'register-terminate'; method = 'session.terminate'; params = @{ session_id = $sessionId } }
        do { $terminated = Read-Message $kernel } until ($terminated.id -eq 'register-terminate')
        Assert-True $terminated.ok "register target termination failed"
    } finally {
        Stop-Kernel $kernel
    }
}
```

- [ ] **Step 2: Run the register scenario and verify the red state**

Run:

```powershell
cmake --build build-release-x64 --config Release
ctest --test-dir build-release-x64 -C Release -R session_registers --output-on-failure
```

Expected: FAIL because `session.registers.read` is unknown.

- [ ] **Step 3: Add register command and reply types**

In `src/session.hpp`, add:

```cpp
struct RegisterDetails {
    std::uint32_t index = 0;
    std::string name;
    std::string type;
    std::string value;
};
```

Add `registers_read` to `SessionCommandType`, add this command field:

```cpp
std::optional<std::string> register_name;
```

Add this reply field:

```cpp
std::optional<std::vector<RegisterDetails>> registers;
```

- [ ] **Step 4: Acquire `IDebugRegisters2` and add deterministic value formatting**

Add `IDebugRegisters2* registers = nullptr;` to `Engine`, query it in `load`, require it with the other interfaces, and release it before `control` in `reset`.

Add this type table and formatter in `src/session.cpp`:

```cpp
struct DebugValueFormat {
    const char* name;
    std::size_t byte_count;
};

std::optional<DebugValueFormat> debug_value_format(ULONG type) {
    switch (type) {
    case DEBUG_VALUE_INT8: return DebugValueFormat{"int8", 1};
    case DEBUG_VALUE_INT16: return DebugValueFormat{"int16", 2};
    case DEBUG_VALUE_INT32: return DebugValueFormat{"int32", 4};
    case DEBUG_VALUE_INT64: return DebugValueFormat{"int64", 8};
    case DEBUG_VALUE_FLOAT32: return DebugValueFormat{"float32", 4};
    case DEBUG_VALUE_FLOAT64: return DebugValueFormat{"float64", 8};
    case DEBUG_VALUE_FLOAT80: return DebugValueFormat{"float80", 10};
    case DEBUG_VALUE_FLOAT82: return DebugValueFormat{"float82", 11};
    case DEBUG_VALUE_FLOAT128: return DebugValueFormat{"float128", 16};
    case DEBUG_VALUE_VECTOR64: return DebugValueFormat{"vector64", 8};
    case DEBUG_VALUE_VECTOR128: return DebugValueFormat{"vector128", 16};
    default: return std::nullopt;
    }
}

std::string debug_value_hex(const DEBUG_VALUE& value, std::size_t byte_count) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string output = "0x";
    output.reserve(2 + byte_count * 2);
    for (std::size_t index = byte_count; index > 0; --index) {
        const unsigned char byte = value.RawBytes[index - 1];
        output.push_back(digits[byte >> 4]);
        output.push_back(digits[byte & 0x0f]);
    }
    return output;
}
```

- [ ] **Step 5: Implement stopped-thread selection and register reads**

Add this worker helper:

```cpp
std::optional<SessionReply> select_stopped_thread() const {
    if (!snapshot_.last_stop.has_value() ||
        !snapshot_.last_stop->engine_thread_id.has_value()) {
        return failure("invalid_state", "the stopped event has no current thread");
    }
    const HRESULT result =
        engine_.system_objects->SetCurrentThreadId(*snapshot_.last_stop->engine_thread_id);
    if (FAILED(result)) {
        return failure("dbgeng_error", "SetCurrentThreadId failed with " + hresult_text(result));
    }
    return std::nullopt;
}
```

Implement `read_register_details(ULONG index, const DEBUG_VALUE&, RegisterDetails&, std::string&)` by calling `GetDescriptionWide` once for the required size and once for the name, mapping `description.Type` through `debug_value_format`, converting the name with `utf8_from_wide`, and formatting `value` with `debug_value_hex`.

Implement `registers_read` with this flow:

```cpp
// validate_stopped_session, then select_stopped_thread.
// Named request: convert UTF-8 name, GetIndexByNameWide, GetValue, return one item.
// All request: GetNumberRegisters, allocate index/value vectors, call GetValues once,
// describe each value, and return an engaged vector even when the count is zero.
// Treat an invalid named lookup as register_not_found; do not return partial arrays.
```

Return `success("registers_read", snapshot_.session_id)` with the populated optional vector.

- [ ] **Step 6: Add request validation and register JSON**

Add `session.registers.read` validation in `src/main.cpp`: allow only `session_id` and optional `name`; require a non-empty string when `name` is present; reject U+0000.

Add:

```cpp
std::string register_json(const dbgeng_cli::RegisterDetails& value) {
    std::string json = "{\"index\":" + std::to_string(value.index);
    json += ",\"name\":" + dbgeng_cli::json_escape(value.name);
    json += ",\"type\":" + dbgeng_cli::json_escape(value.type);
    json += ",\"value\":" + dbgeng_cli::json_escape(value.value);
    json += '}';
    return json;
}
```

Serialize an engaged `SessionReply::registers` as a JSON array and add the method to `is_known_session_method`.

- [ ] **Step 7: Build and run register plus regression tests**

Run:

```powershell
cmake --build build-release-x64 --config Release
ctest --test-dir build-release-x64 -C Release -R "session_registers|session_breakpoints|protocol_tests" --output-on-failure
```

Expected: all selected tests pass.

- [ ] **Step 8: Commit register inspection**

```powershell
git add src/session.hpp src/session.cpp src/main.cpp tests/session_integration.ps1 CMakeLists.txt
git commit -m "feat: add read-only register inspection"
```

### Task 3: Step-Into and Step-Over

**Files:**
- Modify: `tests/session_integration.ps1`
- Modify: `CMakeLists.txt`
- Modify: `src/session.hpp`
- Modify: `src/session.cpp`
- Modify: `src/main.cpp`

**Interfaces:**
- Consumes: Task 1 breakpoint hit support and Task 2 stopped-thread selection.
- Produces: `StepKind`, nullable `StopDetails::step_kind`, pending-step state, `session.step_into`, `session.step_over`, and the reusable step-test helper.

- [ ] **Step 1: Add a step request helper and failing scenario**

Add this helper to `tests/session_integration.ps1`:

```powershell
function Invoke-StepAndWait {
    param(
        [System.Diagnostics.Process]$Kernel,
        [string]$SessionId,
        [string]$Method,
        [string]$ExpectedKind
    )
    $requestId = "step-$ExpectedKind"
    Send-Request $Kernel @{ id = $requestId; method = $Method; params = @{ session_id = $SessionId } }
    $acknowledged = $false
    $stop = $null
    for ($index = 0; $index -lt 20 -and (-not $acknowledged -or $null -eq $stop); $index++) {
        $message = Read-Message $Kernel
        if ($message.id -eq $requestId) {
            Assert-True $message.ok "$Method failed"
            Assert-True ($message.result.session.state -eq 'running') "$Method did not publish running state"
            $acknowledged = $true
        } elseif ($message.event -eq 'session.stopped') {
            $stop = $message
        }
    }
    Assert-True ($acknowledged -and $null -ne $stop) "$Method did not complete"
    Assert-True ($stop.data.stop.reason -eq 'step') "$Method used the wrong stop reason"
    Assert-True ($stop.data.stop.step_kind -eq $ExpectedKind) "$Method used the wrong step kind"
    return $stop
}
```

Add `step-basic` to the script and CMake, then add a scenario that:

```powershell
function Test-StepBasic {
    $session = Start-LaunchedStoppedSession
    $kernel = $session.Kernel
    $sessionId = $session.SessionId
    try {
        $module = [System.IO.Path]::GetFileNameWithoutExtension($TargetPath)
        Send-Request $kernel @{
            id = 'step-bp-add'
            method = 'session.breakpoint.add'
            params = @{ session_id = $sessionId; expression = "$module!dbgeng_cli_breakpoint_leaf" }
        }
        $added = Read-Message $kernel
        Assert-True $added.ok "step breakpoint add failed"

        Send-Request $kernel @{ id = 'step-continue'; method = 'session.continue'; params = @{ session_id = $sessionId } }
        $hit = $false
        for ($index = 0; $index -lt 20 -and -not $hit; $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'step-continue') {
                Assert-True $message.ok "step continue failed"
            } elseif ($message.event -eq 'session.stopped') {
                Assert-True ($message.data.stop.reason -eq 'breakpoint') "step setup did not hit the breakpoint"
                $hit = $true
            }
        }
        Assert-True $hit "step setup breakpoint was not hit"

        $null = Invoke-StepAndWait $kernel $sessionId 'session.step_into' 'into'
        $null = Invoke-StepAndWait $kernel $sessionId 'session.step_over' 'over'

        Send-Request $kernel @{ id = 'step-terminate'; method = 'session.terminate'; params = @{ session_id = $sessionId } }
        do { $terminated = Read-Message $kernel } until ($terminated.id -eq 'step-terminate')
        Assert-True $terminated.ok "step target termination failed"
    } finally {
        Stop-Kernel $kernel
    }
}
```

- [ ] **Step 2: Run the basic step scenario and verify the red state**

Run:

```powershell
cmake --build build-release-x64 --config Release
ctest --test-dir build-release-x64 -C Release -R session_step-basic --output-on-failure
```

Expected: FAIL because `session.step_into` is unknown.

- [ ] **Step 3: Add step types and stop-event serialization**

In `src/session.hpp`, add:

```cpp
enum class StepKind {
    into,
    over,
    out,
};

const char* step_kind_name(StepKind kind);
```

Add `std::optional<StepKind> step_kind;` to `StopDetails`, and add `step_into`, `step_over`, and `step_out` to `SessionCommandType` now so the enum remains grouped.

Implement:

```cpp
const char* step_kind_name(StepKind kind) {
    switch (kind) {
    case StepKind::into: return "into";
    case StepKind::over: return "over";
    case StepKind::out: return "out";
    }
    return "into";
}
```

Add a nullable `step_kind` property to every `stop_json` result.

- [ ] **Step 4: Implement pending step-into and step-over**

Add this member:

```cpp
std::optional<StepKind> pending_step_;
```

Implement:

```cpp
CommandOutcome start_basic_step(const SessionCommand& command, StepKind kind, ULONG status,
                                std::string_view method, std::string action) {
    if (const auto invalid = validate_stopped_session(command.session_id, method); invalid.has_value()) {
        return CommandOutcome{*invalid, std::nullopt};
    }
    if (const auto invalid = select_stopped_thread(); invalid.has_value()) {
        return CommandOutcome{*invalid, std::nullopt};
    }
    const HRESULT result = engine_.control->SetExecutionStatus(status);
    if (FAILED(result)) {
        return CommandOutcome{
            failure("dbgeng_error", "SetExecutionStatus failed with " + hresult_text(result)), std::nullopt};
    }
    pending_step_ = kind;
    snapshot_.state = SessionState::running;
    publish_state();
    return CommandOutcome{success(std::move(action), snapshot_.session_id), std::nullopt};
}
```

Dispatch step-into with `DEBUG_STATUS_STEP_INTO` and step-over with `DEBUG_STATUS_STEP_OVER`.

After exception details are decoded in `process_last_event`, normalize an expected single-step exception. DbgEng may
instead report a successful `WaitForEvent` with `event_type == 0`; only with a pending `into` or `over` and a
successful `GetExecutionStatus() == DEBUG_STATUS_BREAK` may that no-target-event result become a `step` stop. It
uses null breakpoint/exception fields, preserves the prior stopped process/thread context, and clears the pending
step only after accepting completion. A failed status query fails the active session; any other Type 0 result leaves
pending state unchanged.

```cpp
if (pending_step_.has_value()) {
    const StepKind completed = *pending_step_;
    pending_step_.reset();
    if ((completed == StepKind::into || completed == StepKind::over) &&
        event_type == DEBUG_EVENT_EXCEPTION &&
        stop.exception_code_value == EXCEPTION_SINGLE_STEP) {
        stop.reason = "step";
        stop.step_kind = completed;
    }
}
```

Clear `pending_step_` on process exit and in every common session-feature reset path.

- [ ] **Step 5: Validate the two methods in `main.cpp`**

Both methods accept only `session_id`, use the existing required string validation, map to their command enum values, and are added to `is_known_session_method`. Do not advertise the broad `session.stepping` capability until step-out is complete.

- [ ] **Step 6: Build and run step plus regression tests**

Run:

```powershell
cmake --build build-release-x64 --config Release
ctest --test-dir build-release-x64 -C Release -R "session_step-basic|session_breakpoints|session_registers|session_interrupt-terminate" --output-on-failure
```

Expected: all selected tests pass.

- [ ] **Step 7: Commit basic stepping**

```powershell
git add src/session.hpp src/session.cpp src/main.cpp tests/session_integration.ps1 CMakeLists.txt
git commit -m "feat: add step into and step over"
```

### Task 4: Isolated Step-Out

**Files:**
- Modify: `tests/session_integration.ps1`
- Modify: `CMakeLists.txt`
- Modify: `src/session.cpp`
- Modify: `src/main.cpp`

**Interfaces:**
- Consumes: Task 1 private breakpoint API access, Task 2 thread selection, Task 3 `StepKind::out` and pending-step event handling.
- Produces: `session.step_out`, a private internal breakpoint ID, cleanup on unrelated stops, and normal `step_kind: out` completion.

Microsoft's [`RemoveBreakpoint2` contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/dbgeng/nf-dbgeng-idebugcontrol4-removebreakpoint2) says breakpoint lifetime is not controlled by `IUnknown` and the object must not be used after removal. The [`DEBUG_BREAKPOINT_ONE_SHOT` contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/debugger/controlling-breakpoint-flags-and-parameters) says the breakpoint removes itself on first trigger. Task 4 must therefore persist only the internal ID: never `Release` or dereference a pointer after `RemoveBreakpoint2`, and never touch an old pointer after a one-shot completion event.

- [ ] **Step 1: Write the failing interrupted-and-normal step-out scenario**

Add `step-out` to the script and CMake. The scenario must place user breakpoints on both `leaf` and `nested`, begin step-out from `leaf`, verify the nested user breakpoint interrupts it, disable the nested breakpoint, step out normally from `nested`, then continue to process exit without an extra hidden stop:

```powershell
function Test-StepOut {
    $session = Start-LaunchedStoppedSession '0 0'
    $kernel = $session.Kernel
    $sessionId = $session.SessionId
    try {
        Send-Request $kernel @{ id = 'out-unavailable'; method = 'session.step_out'; params = @{ session_id = $sessionId } }
        $unavailable = Read-Message $kernel
        Assert-True (-not $unavailable.ok -and $unavailable.error.code -eq 'step_not_available') "initial step-out was not rejected"

        Send-Request $kernel @{ id = 'out-status'; method = 'session.status'; params = @{} }
        $status = Read-Message $kernel
        Assert-True ($status.ok -and $status.result.session.state -eq 'stopped') "failed step-out changed session state"

        $module = [System.IO.Path]::GetFileNameWithoutExtension($TargetPath)
        $ids = @{}
        foreach ($name in @('leaf', 'nested')) {
            Send-Request $kernel @{
                id = "out-add-$name"
                method = 'session.breakpoint.add'
                params = @{ session_id = $sessionId; expression = "$module!dbgeng_cli_breakpoint_$name" }
            }
            $added = Read-Message $kernel
            Assert-True $added.ok "step-out breakpoint add failed for $name"
            $ids[$name] = [uint32]$added.result.breakpoint.id
        }

        Send-Request $kernel @{ id = 'out-continue'; method = 'session.continue'; params = @{ session_id = $sessionId } }
        $leafHit = $false
        for ($index = 0; $index -lt 20 -and -not $leafHit; $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'out-continue') {
                Assert-True $message.ok "continue to leaf failed"
            } elseif ($message.event -eq 'session.stopped') {
                Assert-True ([uint32]$message.data.stop.breakpoint_id -eq $ids.leaf) "leaf breakpoint was not first"
                $leafHit = $true
            }
        }
        Assert-True $leafHit "leaf breakpoint was not hit"

        Send-Request $kernel @{ id = 'out-interrupted'; method = 'session.step_out'; params = @{ session_id = $sessionId } }
        $acknowledged = $false
        $nestedHit = $false
        $nestedStop = $null
        for ($index = 0; $index -lt 20 -and (-not $acknowledged -or -not $nestedHit); $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'out-interrupted') {
                Assert-True $message.ok "interrupted step-out request failed"
                $acknowledged = $true
            } elseif ($message.event -eq 'session.stopped') {
                Assert-True ($message.data.stop.reason -eq 'breakpoint') "nested breakpoint reason was hidden by step-out"
                Assert-True ($null -eq $message.data.stop.step_kind) "interrupted step-out reported completion"
                Assert-True ([uint32]$message.data.stop.breakpoint_id -eq $ids.nested) "nested breakpoint did not interrupt step-out"
                $nestedStop = $message
                $nestedHit = $true
            }
        }
        Assert-True ($acknowledged -and $nestedHit) "nested breakpoint did not interrupt step-out"

        Send-Request $kernel @{ id = 'out-list'; method = 'session.breakpoint.list'; params = @{ session_id = $sessionId } }
        $listed = Read-Message $kernel
        Assert-True ($listed.ok -and @($listed.result.breakpoints).Count -eq 2) "internal step-out breakpoint was exposed"

        Send-Request $kernel @{
            id = 'out-disable-nested'
            method = 'session.breakpoint.disable'
            params = @{ session_id = $sessionId; breakpoint_id = $ids.nested }
        }
        $disabled = Read-Message $kernel
        Assert-True ($disabled.ok -and -not $disabled.result.breakpoint.enabled) "nested breakpoint disable failed"

        $null = Invoke-StepAndWait $kernel $sessionId 'session.step_out' 'out' $nestedStop

        Send-Request $kernel @{ id = 'out-list-after'; method = 'session.breakpoint.list'; params = @{ session_id = $sessionId } }
        $listedAfter = Read-Message $kernel
        Assert-True ($listedAfter.ok -and @($listedAfter.result.breakpoints).Count -eq 2) "completed step-out exposed an internal breakpoint"

        Send-Request $kernel @{ id = 'out-finish'; method = 'session.continue'; params = @{ session_id = $sessionId } }
        $finishAck = $false
        $exited = $false
        for ($index = 0; $index -lt 30 -and (-not $finishAck -or -not $exited); $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'out-finish') {
                Assert-True $message.ok "final continue failed"
                $finishAck = $true
            } elseif ($message.event -eq 'session.stopped') {
                throw "a hidden step-out breakpoint stopped later execution"
            } elseif ($message.event -eq 'session.exited') {
                $exited = $true
            }
        }
        Assert-True ($finishAck -and $exited) "step-out target did not exit cleanly"

        Send-Request $kernel @{ id = 'out-close'; method = 'session.close'; params = @{ session_id = $sessionId } }
        do { $closed = Read-Message $kernel } until ($closed.id -eq 'out-close')
        Assert-True $closed.ok "step-out session close failed"
    } finally {
        Stop-Kernel $kernel
    }
}
```

- [ ] **Step 2: Run the step-out scenario and verify the red state**

Run:

```powershell
cmake --build build-release-x64 --config Release
ctest --test-dir build-release-x64 -C Release -R session_step-out --output-on-failure
```

Expected: FAIL because `session.step_out` is not implemented.

- [ ] **Step 3: Add ID-only internal breakpoint state**

Add these members to `DebugSession::Impl`:

```cpp
std::optional<std::uint32_t> step_out_breakpoint_id_;
```

Add a tracking-only helper used after completion, cancellation, and immediately before engine reset:

```cpp
void clear_step_out_tracking() {
    step_out_breakpoint_id_.reset();
    if (pending_step_ == StepKind::out) {
        pending_step_.reset();
    }
}
```

Call it inside `end_engine` and `clear_engine_and_publish` before `engine_.reset()`. Exit, `EndSession`, reset, and shutdown paths clear tracking only; they do not attempt to query, remove, or release a possibly engine-deleted breakpoint object.

- [ ] **Step 4: Implement step-out setup with full rollback**

Implement `step_out` as follows:

```cpp
CommandOutcome step_out(const SessionCommand& command) {
    if (const auto invalid = validate_stopped_session(command.session_id, "session.step_out"); invalid.has_value()) {
        return CommandOutcome{*invalid, std::nullopt};
    }
    if (const auto invalid = select_stopped_thread(); invalid.has_value()) {
        return CommandOutcome{*invalid, std::nullopt};
    }

    ULONG64 return_offset = DEBUG_INVALID_OFFSET;
    HRESULT result = engine_.control->GetReturnOffset(&return_offset);
    if (FAILED(result) || return_offset == 0 || return_offset == DEBUG_INVALID_OFFSET) {
        return CommandOutcome{
            failure("step_not_available", "the current frame has no usable return offset"), std::nullopt};
    }

    IDebugBreakpoint2* breakpoint = nullptr;
    result = engine_.control->AddBreakpoint2(DEBUG_BREAKPOINT_CODE, DEBUG_ANY_ID, &breakpoint);
    if (FAILED(result) || breakpoint == nullptr) {
        if (breakpoint != nullptr) {
            const HRESULT cleanup_result = engine_.control->RemoveBreakpoint2(breakpoint);
            breakpoint = nullptr;
            if (FAILED(cleanup_result)) {
                fail_active_session("failed to remove the internal step-out breakpoint after AddBreakpoint2: " +
                                    hresult_text(cleanup_result));
            }
        }
        return CommandOutcome{
            failure("dbgeng_error", "AddBreakpoint2 failed with " + hresult_text(result)), std::nullopt};
    }

    ULONG breakpoint_id = DEBUG_ANY_ID;
    result = breakpoint->SetOffset(return_offset);
    if (SUCCEEDED(result)) {
        result = breakpoint->AddFlags(
            DEBUG_BREAKPOINT_ADDER_ONLY | DEBUG_BREAKPOINT_ONE_SHOT | DEBUG_BREAKPOINT_ENABLED);
    }
    if (SUCCEEDED(result)) {
        result = breakpoint->GetId(&breakpoint_id);
    }
    if (FAILED(result)) {
        const HRESULT cleanup_result = engine_.control->RemoveBreakpoint2(breakpoint);
        breakpoint = nullptr;
        if (FAILED(cleanup_result)) {
            fail_active_session("failed to remove the internal step-out breakpoint after setup failure: " +
                                hresult_text(cleanup_result));
        }
        return CommandOutcome{
            failure("dbgeng_error", "step-out breakpoint setup failed with " + hresult_text(result)), std::nullopt};
    }

    result = engine_.control->SetExecutionStatus(DEBUG_STATUS_GO);
    if (FAILED(result)) {
        const HRESULT cleanup_result = engine_.control->RemoveBreakpoint2(breakpoint);
        breakpoint = nullptr;
        if (FAILED(cleanup_result)) {
            fail_active_session("failed to remove the internal step-out breakpoint after SetExecutionStatus: " +
                                hresult_text(cleanup_result));
        }
        return CommandOutcome{
            failure("dbgeng_error", "SetExecutionStatus failed with " + hresult_text(result)), std::nullopt};
    }

    release_interface(breakpoint);
    step_out_breakpoint_id_ = breakpoint_id;
    pending_step_ = StepKind::out;
    snapshot_.state = SessionState::running;
    publish_state();
    return CommandOutcome{success("step_out", snapshot_.session_id), std::nullopt};
}
```

- [ ] **Step 5: Finalize or cancel the internal breakpoint on every stop**

Replace the basic pending-step event block with a `finish_pending_step(ULONG event_type, StopDetails&)` helper. Its step-out branch must use this order:

```cpp
const bool completed = event_type == DEBUG_EVENT_BREAKPOINT &&
                       step_out_breakpoint_id_.has_value() &&
                       stop.breakpoint_id == step_out_breakpoint_id_;
if (completed) {
    clear_step_out_tracking();
    stop.reason = "step";
    stop.step_kind = StepKind::out;
    stop.breakpoint_id.reset();
    return true;
}

IDebugBreakpoint2* breakpoint = nullptr;
const HRESULT lookup_result =
    engine_.control->GetBreakpointById2(*step_out_breakpoint_id_, &breakpoint);
if (FAILED(lookup_result) || breakpoint == nullptr) {
    clear_step_out_tracking();
    fail_active_session("failed to find the internal step-out breakpoint: " +
                        hresult_text(lookup_result));
    return false;
}
const HRESULT cleanup_result = engine_.control->RemoveBreakpoint2(breakpoint);
breakpoint = nullptr;
clear_step_out_tracking();
if (FAILED(cleanup_result)) {
    fail_active_session("failed to remove the internal step-out breakpoint: " +
                        hresult_text(cleanup_result));
    return false;
}
return true;
```

The into/over branch keeps Task 3 behavior. Call the helper before publishing the stopped snapshot; return immediately if it fails the active session. The completed one-shot branch only clears the ID and pending state. The unrelated-stop branch reacquires the active breakpoint on the same client by ID, calls `RemoveBreakpoint2`, immediately discards the pointer without `Release`, and fails the active session if lookup or removal leaves cleanup uncertain.

- [ ] **Step 6: Enable the protocol method**

Map `session.step_out` to `SessionCommandType::step_out`, accept only `session_id`, add it to `is_known_session_method`, and dispatch it from `DebugSession::Impl::execute`.

- [ ] **Step 7: Build and run step-out plus cleanup regressions**

Run:

```powershell
cmake --build build-release-x64 --config Release
ctest --test-dir build-release-x64 -C Release -R "session_step-out|session_step-basic|session_cleanup-isolation|session_interrupt-terminate" --output-on-failure
```

Expected: all selected tests pass and the step-out scenario reaches process exit without an unexpected stopped event.

- [ ] **Step 8: Commit isolated step-out**

```powershell
git add src/session.cpp src/main.cpp tests/session_integration.ps1 CMakeLists.txt
git commit -m "feat: add isolated step out"
```

### Task 5: Validation, Cross-Session Isolation, Capabilities, and Documentation

**Files:**
- Modify: `tests/session_integration.ps1`
- Modify: `CMakeLists.txt`
- Modify: `src/main.cpp`
- Modify: `README.md`

**Interfaces:**
- Consumes: all feature methods from Tasks 1 through 4.
- Produces: boundary-validation coverage, cross-session leak coverage, final probe capability advertisement, and user-facing protocol documentation.

- [ ] **Step 1: Extend failing input-boundary coverage**

Add these requests to `Test-InputValidation` before its assertions:

```powershell
$kernel.StandardInput.WriteLine('{"id":"nul-breakpoint","method":"session.breakpoint.add","params":{"session_id":"unused","expression":"\u0000"}}')
$kernel.StandardInput.Flush()
$nulBreakpoint = Read-Message $kernel

$longExpression = 'a' * 4097
Send-Request $kernel @{
    id = 'long-breakpoint'
    method = 'session.breakpoint.add'
    params = @{ session_id = 'unused'; expression = $longExpression }
}
$longBreakpoint = Read-Message $kernel

Send-Request $kernel @{
    id = 'negative-breakpoint-id'
    method = 'session.breakpoint.remove'
    params = @{ session_id = 'unused'; breakpoint_id = -1 }
}
$negativeBreakpointId = Read-Message $kernel

Send-Request $kernel @{
    id = 'large-breakpoint-id'
    method = 'session.breakpoint.remove'
    params = @{ session_id = 'unused'; breakpoint_id = 4294967296 }
}
$largeBreakpointId = Read-Message $kernel
```

Assert all four responses use `invalid_params`.

- [ ] **Step 2: Add a cross-session feature-isolation scenario**

Add `debug-feature-isolation` to the script and CMake, then add this complete scenario:

```powershell
function Test-DebugFeatureIsolation {
    $first = Start-LaunchedStoppedSession
    $kernel = $first.Kernel
    $firstSessionId = $first.SessionId
    try {
        Send-Request $kernel @{ id = 'feature-probe'; method = 'probe'; params = @{} }
        $probe = Read-Message $kernel
        Assert-True $probe.ok "feature probe failed"
        Assert-True ($probe.result.capabilities -contains 'session.breakpoints') "breakpoint capability was missing"
        Assert-True ($probe.result.capabilities -contains 'session.stepping') "stepping capability was missing"
        Assert-True ($probe.result.capabilities -contains 'session.registers') "register capability was missing"

        $module = [System.IO.Path]::GetFileNameWithoutExtension($TargetPath)
        Send-Request $kernel @{
            id = 'feature-first-add'
            method = 'session.breakpoint.add'
            params = @{ session_id = $firstSessionId; expression = "$module!dbgeng_cli_breakpoint_leaf" }
        }
        $firstAdded = Read-Message $kernel
        Assert-True $firstAdded.ok "first-session breakpoint add failed"
        $firstBreakpointId = [uint32]$firstAdded.result.breakpoint.id

        Send-Request $kernel @{
            id = 'feature-first-terminate'
            method = 'session.terminate'
            params = @{ session_id = $firstSessionId }
        }
        do { $firstTerminated = Read-Message $kernel } until ($firstTerminated.id -eq 'feature-first-terminate')
        Assert-True $firstTerminated.ok "first feature session termination failed"

        $commandLine = '"' + $TargetPath + '" 10000 0'
        Send-Request $kernel @{
            id = 'feature-second-launch'
            method = 'session.launch'
            params = @{ command_line = $commandLine }
        }
        $secondSessionId = $null
        $secondLaunch = $false
        $secondStopped = $false
        for ($index = 0; $index -lt 20 -and (-not $secondLaunch -or -not $secondStopped); $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'feature-second-launch') {
                Assert-True $message.ok "second feature session launch failed"
                $secondSessionId = $message.result.session_id
                $secondLaunch = $true
            } elseif ($message.event -eq 'session.stopped') {
                if (-not $secondSessionId) { $secondSessionId = $message.session_id }
                $secondStopped = $true
            }
        }
        Assert-True ($secondLaunch -and $secondStopped -and $secondSessionId) "second feature session did not stop"

        Send-Request $kernel @{
            id = 'feature-second-list'
            method = 'session.breakpoint.list'
            params = @{ session_id = $secondSessionId }
        }
        $secondList = Read-Message $kernel
        Assert-True ($secondList.ok -and @($secondList.result.breakpoints).Count -eq 0) "breakpoints leaked into the second session"

        Send-Request $kernel @{
            id = 'feature-stale-session'
            method = 'session.breakpoint.list'
            params = @{ session_id = $firstSessionId }
        }
        $staleSession = Read-Message $kernel
        Assert-True (-not $staleSession.ok -and $staleSession.error.code -eq 'session_mismatch') "stale session ID returned the wrong error"

        Send-Request $kernel @{
            id = 'feature-stale-breakpoint'
            method = 'session.breakpoint.enable'
            params = @{ session_id = $secondSessionId; breakpoint_id = $firstBreakpointId }
        }
        $staleBreakpoint = Read-Message $kernel
        Assert-True (-not $staleBreakpoint.ok -and $staleBreakpoint.error.code -eq 'breakpoint_not_found') "old breakpoint ID affected the second session"

        Send-Request $kernel @{
            id = 'feature-zero-breakpoint'
            method = 'session.breakpoint.enable'
            params = @{ session_id = $secondSessionId; breakpoint_id = 0 }
        }
        $zeroBreakpoint = Read-Message $kernel
        Assert-True (-not $zeroBreakpoint.ok -and $zeroBreakpoint.error.code -eq 'breakpoint_not_found') "breakpoint ID zero was rejected by parameter validation"

        Send-Request $kernel @{
            id = 'feature-missing-register'
            method = 'session.registers.read'
            params = @{ session_id = $secondSessionId; name = '__dbgeng_cli_missing_register__' }
        }
        $missingRegister = Read-Message $kernel
        Assert-True (-not $missingRegister.ok -and $missingRegister.error.code -eq 'register_not_found') "missing register returned the wrong error"

        Send-Request $kernel @{ id = 'feature-status'; method = 'session.status'; params = @{} }
        $status = Read-Message $kernel
        Assert-True ($status.ok -and $status.result.session.state -eq 'stopped') "failed feature request corrupted stopped state"

        Send-Request $kernel @{
            id = 'feature-running'
            method = 'session.continue'
            params = @{ session_id = $secondSessionId }
        }
        do { $running = Read-Message $kernel } until ($running.id -eq 'feature-running')
        Assert-True ($running.ok -and $running.result.session.state -eq 'running') "second feature session did not start running"

        $runningRequests = @(
            @{ id = 'running-breakpoints'; method = 'session.breakpoint.list'; params = @{ session_id = $secondSessionId } },
            @{ id = 'running-registers'; method = 'session.registers.read'; params = @{ session_id = $secondSessionId } },
            @{ id = 'running-step-into'; method = 'session.step_into'; params = @{ session_id = $secondSessionId } },
            @{ id = 'running-step-over'; method = 'session.step_over'; params = @{ session_id = $secondSessionId } },
            @{ id = 'running-step-out'; method = 'session.step_out'; params = @{ session_id = $secondSessionId } }
        )
        foreach ($request in $runningRequests) {
            Send-Request $kernel $request
            $response = Read-Message $kernel
            Assert-True ($response.id -eq $request.id) "running-state response ordering changed unexpectedly"
            Assert-True (-not $response.ok -and $response.error.code -eq 'invalid_state') "$($request.method) accepted a running session"
        }

        Send-Request $kernel @{
            id = 'feature-interrupt'
            method = 'session.interrupt'
            params = @{ session_id = $secondSessionId }
        }
        $interruptAck = $false
        $interruptStop = $false
        for ($index = 0; $index -lt 20 -and (-not $interruptAck -or -not $interruptStop); $index++) {
            $message = Read-Message $kernel
            if ($message.id -eq 'feature-interrupt') {
                Assert-True $message.ok "feature interrupt failed"
                $interruptAck = $true
            } elseif ($message.event -eq 'session.stopped') {
                $interruptStop = $true
            }
        }
        Assert-True ($interruptAck -and $interruptStop) "feature interrupt did not return to stopped state"

        Send-Request $kernel @{
            id = 'feature-second-terminate'
            method = 'session.terminate'
            params = @{ session_id = $secondSessionId }
        }
        do { $secondTerminated = Read-Message $kernel } until ($secondTerminated.id -eq 'feature-second-terminate')
        Assert-True $secondTerminated.ok "second feature session termination failed"
    } finally {
        Stop-Kernel $kernel
    }
}
```

- [ ] **Step 3: Run new validation tests and verify any uncovered red state**

Run:

```powershell
cmake --build build-release-x64 --config Release
ctest --test-dir build-release-x64 -C Release -R "session_input-validation|session_debug-feature-isolation" --output-on-failure
```

Expected before final fixes: any missing size, ID-range, stale-session, or running-state guard fails with a precise assertion.

- [ ] **Step 4: Make validation behavior match the design exactly**

In `src/main.cpp`, ensure:

```cpp
// expression: non-empty string, no U+0000, at most 4096 UTF-8 bytes.
// breakpoint_id: integer in [0, UINT32_MAX].
// register name: absent/null for all, otherwise non-empty string without U+0000.
// every method rejects unknown parameters before submitting a command.
```

In `src/session.cpp`, ensure every new command calls `validate_stopped_session` before accessing feature-specific state, and ensure common cleanup clears the owned breakpoint set, pending step, internal breakpoint ID, and register-free engine interfaces before a new session starts. Never persist a breakpoint interface pointer for step-out.

- [ ] **Step 5: Advertise only completed capabilities**

Change the probe capability array in `src/main.cpp` to include:

```json
"session.breakpoints","session.stepping","session.registers"
```

Keep all existing capability entries and `dbgeng-jsonl-v2` unchanged.

- [ ] **Step 6: Update README status and protocol tables**

Move user-defined breakpoints, stepping, and registers into the implemented list. Keep memory, modules, and symbols in the not-implemented list.

Add method rows with exact stopped-state requirements and parameters:

```markdown
| `session.breakpoint.add` | `session_id`, `expression` | `stopped` |
| `session.breakpoint.list` | `session_id` | `stopped` |
| `session.breakpoint.enable` | `session_id`, `breakpoint_id` | `stopped` |
| `session.breakpoint.disable` | `session_id`, `breakpoint_id` | `stopped` |
| `session.breakpoint.remove` | `session_id`, `breakpoint_id` | `stopped` |
| `session.step_into` | `session_id` | `stopped` |
| `session.step_over` | `session_id` | `stopped` |
| `session.step_out` | `session_id` | `stopped` |
| `session.registers.read` | `session_id`, optional `name` | `stopped` |
```

Document breakpoint result fields, the nullable `step_kind`, asynchronous step completion, hexadecimal register bit patterns, and the 4096-expression/1024-breakpoint bounds.

- [ ] **Step 7: Run the complete x64 suite**

Run:

```powershell
cmake --build build-release-x64 --config Release
ctest --test-dir build-release-x64 -C Release --output-on-failure
```

Expected: every x64 test passes.

- [ ] **Step 8: Commit validation and documentation**

```powershell
git add src/main.cpp src/session.cpp tests/session_integration.ps1 CMakeLists.txt README.md
git commit -m "test: harden debug feature isolation"
```

### Task 6: Cross-Architecture Verification and Final Review

**Files:**
- Inspect only unless verification exposes a defect in a file already listed above.

**Interfaces:**
- Consumes: the completed feature branch.
- Produces: evidence that x64/x86 behavior and ARM64 compilation satisfy the specification without regressions.

- [ ] **Step 1: Configure, build, and test x86**

Run:

```powershell
cmake -S . -B build-release-x86 -A Win32
cmake --build build-release-x86 --config Release
ctest --test-dir build-release-x86 -C Release --output-on-failure
```

Expected: all x86 tests pass, including symbol breakpoint resolution and register formatting.

- [ ] **Step 2: Configure and build ARM64**

Run:

```powershell
cmake -S . -B build-release-arm64 -A ARM64
cmake --build build-release-arm64 --config Release
```

Expected: ARM64 builds successfully with no interface, export, integer-width, or warning errors.

- [ ] **Step 3: Re-run focused isolation and cleanup tests on x64**

Run:

```powershell
ctest --test-dir build-release-x64 -C Release -R "session_(cleanup-isolation|isolation|debug-feature-isolation|step-out|event-fairness|host-protection)" --output-on-failure
```

Expected: all focused stability tests pass.

- [ ] **Step 4: Inspect the final diff for scope and cleanup correctness**

Run:

```powershell
git diff --check HEAD~5..HEAD
git status --short
git log --oneline -6
```

Confirm every changed line maps to the approved design, there are no generated build artifacts staged, and the worktree is clean.

- [ ] **Step 5: Request code review before integration**

Use the `requesting-code-review` skill against the complete implementation diff. Resolve only findings that are demonstrably in scope, rerun the affected targeted tests, then rerun the complete x64 suite.
