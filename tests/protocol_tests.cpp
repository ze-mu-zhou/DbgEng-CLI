#include "protocol.hpp"
#include "session.hpp"

#include <array>
#include <cstdlib>
#include <iostream>
#include <string>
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
    {
        const auto parsed = dbgeng_cli::parse_request(R"({"id":"probe","method":"probe"})");
        require(parsed.request.has_value(), "valid request must parse");
        require(parsed.request->id == "probe", "id must be preserved");
        require(parsed.request->method == "probe", "method must be preserved");
    }
    {
        const auto parsed = dbgeng_cli::parse_request(R"({ "method" : "pr\u006fbe", "id" : null })");
        require(parsed.request.has_value(), "unicode escape must parse");
        require(!parsed.request->id.has_value(), "null id must be accepted");
        require(parsed.request->method == "probe", "unicode escape must decode");
    }
    {
        const auto parsed = dbgeng_cli::parse_request(
            R"({"id":"launch","method":"session.launch","params":{"command_line":"target.exe","pid":42,"safe":true,"cwd":null}})");
        require(parsed.request.has_value(), "request parameters must parse");
        const auto* command_line = dbgeng_cli::find_parameter(*parsed.request, "command_line");
        const auto* pid = dbgeng_cli::find_parameter(*parsed.request, "pid");
        const auto* safe = dbgeng_cli::find_parameter(*parsed.request, "safe");
        const auto* cwd = dbgeng_cli::find_parameter(*parsed.request, "cwd");
        require(command_line != nullptr && command_line->type == dbgeng_cli::JsonValue::Type::string &&
                    command_line->string_value == "target.exe",
                "string parameter must be preserved");
        require(pid != nullptr && pid->type == dbgeng_cli::JsonValue::Type::integer && pid->integer_value == 42,
                "integer parameter must be preserved");
        require(safe != nullptr && safe->type == dbgeng_cli::JsonValue::Type::boolean && safe->boolean_value,
                "boolean parameter must be preserved");
        require(cwd != nullptr && cwd->type == dbgeng_cli::JsonValue::Type::null,
                "null parameter must be preserved");
    }
    {
        const auto parsed = dbgeng_cli::parse_request(R"({"id":"x"})");
        require(!parsed.request.has_value(), "missing method must fail");
    }
    {
        const auto parsed = dbgeng_cli::parse_request(R"({"method":"probe","method":"probe"})");
        require(!parsed.request.has_value(), "duplicate method must fail");
    }
    {
        const auto parsed = dbgeng_cli::parse_request(R"({"method":"probe","params":{}})");
        require(parsed.request.has_value(), "params field must be accepted");
    }
    {
        const auto parsed = dbgeng_cli::parse_request(R"({"method":"probe","params":{"pid":1,"pid":2}})");
        require(!parsed.request.has_value(), "duplicate parameter must fail");
    }
    {
        const auto parsed = dbgeng_cli::parse_request(R"({"method":"probe","params":{"pid":1.5}})");
        require(!parsed.request.has_value(), "non-integer number parameter must fail");
    }
    {
        const auto parsed = dbgeng_cli::parse_request(R"({"method":"probe","extra":true})");
        require(!parsed.request.has_value(), "unknown top-level field must fail");
    }
    {
        const auto parsed = dbgeng_cli::parse_request(R"({"method":"probe"} trailing)");
        require(!parsed.request.has_value(), "trailing content must fail");
    }
    {
        const std::array<std::string, 5> malformed_utf8{
            std::string(1, static_cast<char>(0x80)),
            std::string("\xC0\xAF", 2),
            std::string("\xE2\x82", 2),
            std::string("\xED\xA0\x80", 3),
            std::string("\xF4\x90\x80\x80", 4),
        };
        for (const std::string& invalid : malformed_utf8) {
            const auto parsed = dbgeng_cli::parse_request(
                std::string("{\"id\":\"") + invalid + "\",\"method\":\"probe\"}");
            require(!parsed.request.has_value(), "malformed raw UTF-8 must fail");
        }
    }
    {
        const auto vertical_tab = dbgeng_cli::parse_request(std::string("{\v\"method\":\"probe\"}"));
        const auto form_feed = dbgeng_cli::parse_request(std::string("{\f\"method\":\"probe\"}"));
        require(!vertical_tab.request.has_value(), "vertical tab is not JSON whitespace");
        require(!form_feed.request.has_value(), "form feed is not JSON whitespace");
    }
    require(dbgeng_cli::json_escape("a\n\"b") == R"("a\n\"b")", "JSON escaping must be deterministic");
    require(dbgeng_cli::type_zero_step_disposition(std::nullopt, true) ==
                dbgeng_cli::TypeZeroStepDisposition::fall_through,
            "a Type 0 event without a pending basic step must use the generic event path");
    require(dbgeng_cli::type_zero_step_disposition(dbgeng_cli::StepKind::out, true) ==
                dbgeng_cli::TypeZeroStepDisposition::fall_through,
            "a Type 0 event for a non-basic step must use the generic event path");
    require(dbgeng_cli::type_zero_step_disposition(dbgeng_cli::StepKind::into, false) ==
                dbgeng_cli::TypeZeroStepDisposition::wait_for_event,
            "a pending basic step with non-BREAK status must remain pending");
    require(dbgeng_cli::type_zero_step_disposition(dbgeng_cli::StepKind::over, true) ==
                dbgeng_cli::TypeZeroStepDisposition::complete_step,
            "a pending basic step with BREAK status must complete");
    return 0;
}
