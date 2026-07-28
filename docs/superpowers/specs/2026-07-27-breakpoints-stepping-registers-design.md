# Breakpoints, Stepping, and Registers Design

Date: 2026-07-27

Status: Approved for implementation planning

## Summary

Add the first complete interactive debugging loop on top of the existing isolated session lifecycle:

1. Create and manage software code breakpoints.
2. Continue to a breakpoint and inspect the stopped thread's registers.
3. Step into, over, or out and receive the result through the existing asynchronous stop event.

The implementation will use typed DbgEng COM interfaces only. It will not execute debugger text commands or parse debugger output.

## Goals

- Support software code breakpoints by absolute-address or DbgEng symbol expression.
- Support add, list, enable, disable, and remove operations.
- Support step-into, step-over, and step-out.
- Support read-only access to all regular registers or one register by name.
- Preserve the current session-ID, worker-thread, cleanup, and process-isolation guarantees.
- Keep responses deterministic and safe for JSON consumers across x86, x64, and ARM64.

## Non-goals

- Data or hardware watchpoints.
- Conditional breakpoints, commands, hit counts, pass counts, or thread filters.
- Register writes.
- Pseudo-registers or explicit thread/frame selection.
- Memory, modules, symbol-path management, stack walking, or reverse execution.

## API choice

The implementation will acquire and use these interfaces with the existing engine lifetime:

- `IDebugControl4` and `IDebugBreakpoint2` for breakpoint management.
- `IDebugRegisters2` for register metadata and values.
- `IDebugControl::SetExecutionStatus` for step-into and step-over.
- `IDebugControl::GetReturnOffset` plus an internal one-shot breakpoint for step-out.

All calls remain on the dedicated session worker thread. The existing reentrant interrupt path remains the only cross-thread DbgEng call.

## Protocol methods

All new methods require a non-null request ID and a matching `session_id`. They are valid only while the session is `stopped`.

| Method | Parameters | Result-specific fields |
| --- | --- | --- |
| `session.breakpoint.add` | `session_id`, `expression` | `breakpoint` |
| `session.breakpoint.list` | `session_id` | `breakpoints` |
| `session.breakpoint.enable` | `session_id`, `breakpoint_id` | `breakpoint` |
| `session.breakpoint.disable` | `session_id`, `breakpoint_id` | `breakpoint` |
| `session.breakpoint.remove` | `session_id`, `breakpoint_id` | `breakpoint_id` |
| `session.step_into` | `session_id` | none |
| `session.step_over` | `session_id` | none |
| `session.step_out` | `session_id` | none |
| `session.registers.read` | `session_id`, optional `name` | `registers` |

Every successful response keeps the existing `action`, `session_id`, and `session` fields. New typed payload fields are added alongside them; the session layer will not construct raw JSON fragments.

The probe capability list gains:

- `session.breakpoints`
- `session.stepping`
- `session.registers`

## Breakpoint model

A user-visible breakpoint has this JSON shape:

```json
{
  "id": 0,
  "expression": "target!function",
  "enabled": true,
  "deferred": false,
  "offset": "0x7ff612341000"
}
```

`offset` is `null` while DbgEng reports the breakpoint as deferred. Deferred symbol expressions are accepted so a breakpoint can resolve after a module loads.

### Ownership and isolation

The session tracks the DbgEng IDs of breakpoints created through this protocol. List and mutation operations expose only that owned set. Engine-created breakpoints and the internal step-out breakpoint are never user-visible or accepted by user mutation commands.

The owned set is reset whenever the engine or session is reset. A breakpoint ID from a previous session therefore cannot affect a new target, even if DbgEng later reuses the numeric ID.

### Add lifecycle

1. Validate a non-empty UTF-8 expression with no U+0000.
2. Reject expressions larger than 4096 UTF-8 bytes.
3. Create a disabled `DEBUG_BREAKPOINT_CODE` breakpoint with `DEBUG_ANY_ID`.
4. Set its wide offset expression.
5. Enable it.
6. Record its ID in the current session's owned set.
7. Read back and return the authoritative DbgEng state.

If any step fails after creation, remove the partially created breakpoint before returning an error.

The session permits at most 1024 owned user breakpoints. This bounds list response size and session-owned engine state.

### List and mutations

Breakpoint lists are returned in ascending numeric ID order. Enable and disable are idempotent. Remove returns `breakpoint_not_found` for an ID not owned by the current session.

## Stepping model

A successful step command immediately changes the snapshot to `running` and returns. Completion remains asynchronous through `session.stopped`, matching `session.continue`.

The session tracks one pending step kind: `into`, `over`, or `out`. It is cleared on the next stop, process exit, session close, engine failure, or worker shutdown.

### Step-into and step-over

- Step-into uses `DEBUG_STATUS_STEP_INTO`.
- Step-over uses `DEBUG_STATUS_STEP_OVER`.
- The stopped event thread is explicitly restored as the current DbgEng thread before execution.

An expected `DEBUG_EVENT_EXCEPTION` with `EXCEPTION_SINGLE_STEP` is normalized to:

```json
{
  "reason": "step",
  "step_kind": "into"
}
```

DbgEng can instead complete a basic step with a successful `WaitForEvent`, `event_type == 0`, and
`GetExecutionStatus() == DEBUG_STATUS_BREAK`. With a pending `into` or `over` only, that exact combination is
also normalized to `reason: "step"` and the pending `step_kind`; its breakpoint and exception fields are null,
and it preserves the most recent stopped process/thread context. A failed status query follows the session-error
path; a non-BREAK status does not complete or clear the pending step.

If a user breakpoint, system error, process exit, or unrelated exception occurs first, its real reason is preserved and `step_kind` is `null`.

### Step-out

Step-out uses an explicit internal breakpoint rather than the DbgEng command interpreter:

1. Restore the stopped event thread as the current DbgEng thread.
2. Obtain the current frame's return offset with `GetReturnOffset`.
3. Create a code breakpoint at that offset.
4. Mark it `DEBUG_BREAKPOINT_ADDER_ONLY`, `DEBUG_BREAKPOINT_ONE_SHOT`, and `DEBUG_BREAKPOINT_ENABLED`.
5. Keep the returned `IDebugBreakpoint2*` local while setup is synchronous, record its ID, and set execution status to `DEBUG_STATUS_GO`.
6. Once execution is armed, relinquish the still-active local interface reference and persist only the internal breakpoint ID.

If no valid return offset exists, return `step_not_available` and leave the session stopped.

Microsoft documents that breakpoint lifetime is not controlled by `IUnknown`, and that a breakpoint object must not be used after [`RemoveBreakpoint2`](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/dbgeng/nf-dbgeng-idebugcontrol4-removebreakpoint2). Microsoft also documents that [`DEBUG_BREAKPOINT_ONE_SHOT`](https://learn.microsoft.com/en-us/windows-hardware/drivers/debugger/controlling-breakpoint-flags-and-parameters) removes itself on its first trigger. Therefore setup rollback calls `RemoveBreakpoint2` through the still-valid local pointer and immediately discards it without `Release`; successful setup retains only the ID.

On every subsequent stop, the stored ID determines whether the internal breakpoint completed the step. If it is the event that stopped execution, the one-shot breakpoint is already removed, so the implementation only clears tracking and normalizes the event to `reason: "step"`, `step_kind: "out"`, and a null public `breakpoint_id`. It never queries, removes, releases, or otherwise dereferences the old pointer. If another event stops execution first, that real event is preserved; the same client reacquires the active breakpoint by internal ID, calls `RemoveBreakpoint2`, immediately discards that pointer, and clears tracking.

If an internal-breakpoint cleanup error makes its state uncertain, the active session is failed and cleaned up rather than allowing a hidden breakpoint to leak into later execution.

## Stop event extension

Every serialized stop object gains a nullable `step_kind` field:

```json
{
  "reason": "step",
  "step_kind": "over",
  "breakpoint_id": null
}
```

Allowed non-null values are `into`, `over`, and `out`. Existing stop fields and event ordering rules remain unchanged.

## Register model

`session.registers.read` reads the regular register set for the thread that caused the most recent stop. The worker explicitly selects that engine thread before reading.

- With no `name`, use `GetNumberRegisters` and a bulk `GetValues` call, then return every regular register.
- With `name`, use the wide name lookup and return a one-element `registers` array.
- Pseudo-registers are not included.
- If any requested metadata or value cannot be read, fail the whole command rather than returning a partially coherent context.

Each register has this shape:

```json
{
  "index": 0,
  "name": "rax",
  "type": "int64",
  "value": "0x0000000000000000"
}
```

Supported type labels mirror `DEBUG_VALUE`: `int8`, `int16`, `int32`, `int64`, `float32`, `float64`, `float80`, `float82`, `float128`, `vector64`, and `vector128`.

`value` is always a fixed-width hexadecimal bit pattern in conventional most-significant-digit-first display order. Using strings avoids JSON's 64-bit integer precision limit, locale-dependent floating-point formatting, and invalid JSON values such as NaN or infinity.

## Errors and state safety

Existing session errors remain unchanged. New operation-specific codes are:

- `breakpoint_not_found`
- `register_not_found`
- `step_not_available`

Invalid parameters use `invalid_params`; invalid lifecycle transitions use `invalid_state`; DbgEng failures use `dbgeng_error` unless internal state can no longer be trusted, in which case the existing asynchronous `session.error` cleanup path is used.

No command changes the published state until all synchronous setup required to start execution succeeds. Failed breakpoint creation and failed step-out setup leave the session stopped.

## Cleanup guarantees

- User breakpoint ownership, pending-step state, and internal breakpoint IDs are scoped to one session generation.
- Close, detach, terminate, process exit, engine failure, and worker shutdown clear all tracking state without touching a breakpoint object the engine may already have deleted.
- Internal step-out state is cleaned before a later continue or step can be accepted.
- Non-breakpoint COM interface references owned by the engine wrapper are released before the DbgEng module is unloaded; breakpoint pointers follow the separate removal contract above.
- Attached-target cleanup continues to detach; launched-target cleanup continues to terminate.

## Verification

Add a deterministic exported, non-inlined target function and an integration scenario that verifies:

1. Add a symbol breakpoint and inspect its returned state.
2. List, disable, re-enable, and remove it.
3. Continue and receive a stopped event for that breakpoint.
4. Read all registers and read one returned register by name.
5. Step into, step over, and step out, checking running-to-stopped transitions and `step_kind`.
6. Confirm the internal step-out breakpoint is never listed or exposed.
7. Confirm invalid state, unknown breakpoint, unknown register, stale session ID, and failed step-out requests do not corrupt the session.
8. Close and create a new session, confirming no breakpoint or pending-step state leaks across the boundary.

Protocol validation tests cover unknown parameters, missing parameters, ID range including breakpoint ID zero, NUL-containing expressions, and expression limits.

Completion requires:

- All existing and new x64 tests passing.
- All existing and new x86 tests passing.
- ARM64 compilation succeeding.
- Existing cleanup, crash-isolation, fairness, and host-protection scenarios remaining green.
- README protocol and capability documentation matching the implementation.
