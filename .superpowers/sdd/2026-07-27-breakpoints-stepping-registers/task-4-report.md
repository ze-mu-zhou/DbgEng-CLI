# Task 4 Report: Isolated Step-Out

## Outcome

Implemented `session.step_out` with an internal one-shot return breakpoint that is isolated from user breakpoint ownership. The implementation persists only the internal breakpoint ID, cleans it on unrelated stops, normalizes its own one-shot hit to `reason: "step"` / `step_kind: "out"`, and fails the active session if hidden-breakpoint cleanup becomes uncertain.

## Lifecycle contract applied

- Microsoft documents that breakpoint lifetime is not controlled through `IUnknown` and that a breakpoint object must not be used after [`RemoveBreakpoint2`](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/dbgeng/nf-dbgeng-idebugcontrol4-removebreakpoint2).
- Microsoft documents that [`DEBUG_BREAKPOINT_ONE_SHOT`](https://learn.microsoft.com/en-us/windows-hardware/drivers/debugger/controlling-breakpoint-flags-and-parameters) removes itself the first time it triggers.
- Setup keeps `IDebugBreakpoint2*` local. Any rollback calls `RemoveBreakpoint2`, immediately nulls the pointer, and never calls `Release` afterward.
- Successful setup relinquishes the still-active local interface reference and persists only the breakpoint ID.
- A one-shot completion event only clears the stored ID/pending state and normalizes the public stop. It never queries, removes, releases, or dereferences the old object.
- An unrelated stop reacquires the active breakpoint by ID on the same client, removes it, immediately discards the pointer, and preserves the real stop reason.
- Exit, EndSession, reset, and shutdown clear tracking state only.

The design and Task 4 implementation plan were corrected to state this contract and remove the invalid persistent-pointer / post-remove `Release` pseudocode. README and Task 5 were not changed.

## TDD evidence

### RED

Test changes were made first in `tests/session_integration.ps1` and `CMakeLists.txt`. The real scenario adds user breakpoints at `leaf` and `nested`, starts step-out at `leaf`, requires the nested user breakpoint to interrupt it, checks the internal breakpoint never appears in list results, disables the nested breakpoint, completes step-out from `nested`, and continues to exit without another stopped event.

Commands:

```powershell
cmake --build build-release-x64 --config Release
ctest --test-dir build-release-x64 -C Release -R session_step-out --output-on-failure
```

Observed output:

```text
Build succeeded.
Start 16: session_step-out
1/1 Test #16: session_step-out .................***Failed    0.69 sec
... session_integration.ps1 : interrupted step-out request failed
0% tests passed, 1 tests failed out of 1
The following tests FAILED:
    16 - session_step-out (Failed)
```

The failure was expected because `session.step_out` was not yet exposed by the protocol/session dispatcher.

### First GREEN attempt and root-cause correction

After the minimal production implementation, the focused group produced:

```text
1/4 session_interrupt-terminate ...... Passed
2/4 session_cleanup-isolation ........ Passed
3/4 session_step-basic ............... Passed
4/4 session_step-out ................. Failed
... session.step_out changed the stopped process
75% tests passed, 1 tests failed out of 4
```

The production stop carried the expected context. The failure came from the Task 4 pseudocode calling `Invoke-StepAndWait` without its required `ExpectedStop` argument, so the helper compared the real process/thread fields against null. The test was corrected to retain the nested stop event and pass it to the helper; production code was unchanged for this correction.

The scenario also gained a real setup-failure check at the initial `CREATE_PROCESS` stop: `GetReturnOffset` is unavailable, `session.step_out` returns `step_not_available`, and a following `session.status` remains `stopped`.

### Isolated GREEN

Commands:

```powershell
cmake --build build-release-x64 --config Release
ctest --test-dir build-release-x64 -C Release -R session_step-out --output-on-failure
```

Observed output:

```text
1/1 Test #16: session_step-out ................. Passed    0.59 sec
100% tests passed, 0 tests failed out of 1
```

### Final focused regression

Commands:

```powershell
cmake --build build-release-x64 --config Release
ctest --test-dir build-release-x64 -C Release -R "session_step-out|session_step-basic|session_cleanup-isolation|session_interrupt-terminate" --output-on-failure
```

Observed output:

```text
1/4 session_interrupt-terminate ...... Passed    0.71 sec
2/4 session_cleanup-isolation ........ Passed   14.08 sec
3/4 session_step-basic ............... Passed    0.87 sec
4/4 session_step-out ................. Passed    0.68 sec
100% tests passed, 0 tests failed out of 4
Total Test time (real) = 16.35 sec
```

### Full x64 suite

Command:

```powershell
ctest --test-dir build-release-x64 -C Release --output-on-failure
```

Observed output:

```text
1/16  protocol_tests ................... Passed
2/16  type_zero_step_tests ............. Passed
3/16  backend_probe .................... Passed
4/16  session_launch-exit .............. Passed
5/16  session_interrupt-terminate ...... Passed
6/16  session_attach-detach ............ Passed
7/16  session_isolation ................ Passed
8/16  session_cleanup-isolation ........ Passed
9/16  session_probe-isolation .......... Passed
10/16 session_host-protection .......... Passed
11/16 session_event-fairness ........... Passed
12/16 session_input-validation ......... Passed
13/16 session_breakpoints .............. Passed
14/16 session_registers ................ Passed
15/16 session_step-basic ............... Passed
16/16 session_step-out ................. Passed
100% tests passed, 0 tests failed out of 16
Total Test time (real) = 23.24 sec
```

## Files changed

- `src/session.cpp`: ID-only step-out setup, rollback, stop normalization/cancellation, and engine-reset tracking cleanup.
- `src/main.cpp`: protocol recognition and command mapping for `session.step_out`.
- `tests/session_integration.ps1`: setup-failure, interrupted step-out, private-list isolation, normal completion, and no-delayed-stop coverage.
- `CMakeLists.txt`: `session_step-out` registration.
- `docs/superpowers/specs/2026-07-27-breakpoints-stepping-registers-design.md`: corrected DbgEng breakpoint lifetime design.
- `docs/superpowers/plans/2026-07-27-breakpoints-stepping-registers.md`: corrected Task 4 lifecycle text and pseudocode.

## Self-review

- No internal breakpoint ID is inserted into `user_breakpoint_ids_`; user list/mutation behavior remains scoped to user-owned IDs.
- No breakpoint interface pointer is stored as session state.
- Every `RemoveBreakpoint2` added by Task 4 is followed immediately by pointer invalidation and no subsequent dereference or `Release`.
- The one-shot completion path performs no breakpoint-object operation.
- Cleanup failure uses the existing `session.error` fail-closed path.
- All DbgEng calls remain on the worker thread; interrupt remains the only existing cross-thread exception.
- Changes are limited to Task 4 implementation, tests, registration, report, and the required Task 4/design lifecycle corrections.

## Concerns

The real integration suite exercises `GetReturnOffset` unavailability, unrelated-stop cleanup, one-shot completion, and absence of delayed hidden stops. It does not inject synthetic failures into `AddBreakpoint2`, breakpoint flag setup, `GetBreakpointById2`, or `RemoveBreakpoint2`; those fail-closed branches are covered by direct control flow review rather than a DbgEng fault-injection harness.
