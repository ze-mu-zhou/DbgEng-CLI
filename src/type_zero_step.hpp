#pragma once

#include "session.hpp"

#include <optional>

namespace dbgeng_cli {

enum class TypeZeroEventRoute {
    generic_stop,
    query_execution_status,
    wait_for_event,
    complete_step,
};

constexpr TypeZeroEventRoute type_zero_event_route(const std::optional<StepKind>& pending_step,
                                                    std::optional<bool> execution_is_break) {
    if (!pending_step.has_value() ||
        (*pending_step != StepKind::into && *pending_step != StepKind::over)) {
        return TypeZeroEventRoute::generic_stop;
    }
    if (!execution_is_break.has_value()) {
        return TypeZeroEventRoute::query_execution_status;
    }
    return *execution_is_break ? TypeZeroEventRoute::complete_step : TypeZeroEventRoute::wait_for_event;
}

}  // namespace dbgeng_cli
