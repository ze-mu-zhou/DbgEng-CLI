#pragma once

#include <Windows.h>

#include <utility>

namespace dbgeng_cli::detail {

template <typename Breakpoint, typename RemoveBreakpoint, typename FailSession>
void rollback_breakpoint_or_fail_session(Breakpoint*& breakpoint,
                                         RemoveBreakpoint&& remove_breakpoint,
                                         FailSession&& fail_session) {
    const HRESULT cleanup_result = std::forward<RemoveBreakpoint>(remove_breakpoint)(breakpoint);
    breakpoint = nullptr;
    if (FAILED(cleanup_result)) {
        std::forward<FailSession>(fail_session)(cleanup_result);
    }
}

}  // namespace dbgeng_cli::detail
