#include "type_zero_step.hpp"

#include <cstdlib>
#include <iostream>
#include <optional>
#include <string_view>

namespace {

void require(bool condition, std::string_view message) {
    if (!condition) {
        std::cerr << "test failure: " << message << '\n';
        std::exit(1);
    }
}

}  // namespace

int main() {
    using dbgeng_cli::StepKind;
    using dbgeng_cli::TypeZeroEventRoute;
    using dbgeng_cli::type_zero_event_route;

    require(type_zero_event_route(std::nullopt, std::nullopt) == TypeZeroEventRoute::generic_stop,
            "a Type 0 event without a pending step must use generic stop handling");
    require(type_zero_event_route(StepKind::out, std::nullopt) == TypeZeroEventRoute::generic_stop,
            "a Type 0 event for a non-basic step must use generic stop handling");
    require(type_zero_event_route(StepKind::into, std::nullopt) == TypeZeroEventRoute::query_execution_status,
            "a pending basic step must query execution status");
    require(type_zero_event_route(StepKind::into, false) == TypeZeroEventRoute::wait_for_event,
            "a non-BREAK basic step must remain pending");
    require(type_zero_event_route(StepKind::over, true) == TypeZeroEventRoute::complete_step,
            "a BREAK basic step must complete");
    return 0;
}
