#include "protocol.hpp"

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
        const auto parsed = dbgeng_cli::parse_request(R"({"id":"x"})");
        require(!parsed.request.has_value(), "missing method must fail");
    }
    {
        const auto parsed = dbgeng_cli::parse_request(R"({"method":"probe","method":"probe"})");
        require(!parsed.request.has_value(), "duplicate method must fail");
    }
    {
        const auto parsed = dbgeng_cli::parse_request(R"({"method":"probe","params":{}})");
        require(!parsed.request.has_value(), "unknown field must fail");
    }
    {
        const auto parsed = dbgeng_cli::parse_request(R"({"method":"probe"} trailing)");
        require(!parsed.request.has_value(), "trailing content must fail");
    }
    require(dbgeng_cli::json_escape("a\n\"b") == R"("a\n\"b")", "JSON escaping must be deterministic");
    return 0;
}
