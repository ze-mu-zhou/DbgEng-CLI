#include "breakpoint_rollback.hpp"

#include <Windows.h>

#include <cstdlib>
#include <iostream>
#include <string_view>

namespace {

void require(bool condition, std::string_view message) {
    if (!condition) {
        std::cerr << "test failure: " << message << '\n';
        std::exit(1);
    }
}

struct FakeBreakpoint {};

}  // namespace

int main() {
    {
        FakeBreakpoint object;
        FakeBreakpoint* breakpoint = &object;
        bool cleanup_called = false;
        bool session_failed = false;
        bool pointer_cleared_before_failure = false;

        dbgeng_cli::detail::rollback_breakpoint_or_fail_session(
            breakpoint,
            [&](FakeBreakpoint* candidate) {
                cleanup_called = candidate == &object;
                return E_FAIL;
            },
            [&](HRESULT cleanup_result) {
                session_failed = cleanup_result == E_FAIL;
                pointer_cleared_before_failure = breakpoint == nullptr;
            });

        require(cleanup_called, "rollback must attempt breakpoint removal");
        require(breakpoint == nullptr, "rollback must discard the removed breakpoint pointer");
        require(session_failed, "rollback removal failure must fail the active session");
        require(pointer_cleared_before_failure,
                "rollback must discard the breakpoint pointer before failing the active session");
    }
    {
        FakeBreakpoint object;
        FakeBreakpoint* breakpoint = &object;
        bool session_failed = false;

        dbgeng_cli::detail::rollback_breakpoint_or_fail_session(
            breakpoint,
            [](FakeBreakpoint*) { return S_OK; },
            [&](HRESULT) { session_failed = true; });

        require(breakpoint == nullptr, "successful rollback must discard the breakpoint pointer");
        require(!session_failed, "successful rollback must not fail the active session");
    }
    return 0;
}
