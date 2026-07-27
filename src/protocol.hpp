#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace dbgeng_cli {

struct Request {
    std::optional<std::string> id;
    std::string method;
};

struct ParseResult {
    std::optional<Request> request;
    std::string error;
};

ParseResult parse_request(std::string_view line);
std::string json_escape(std::string_view value);

}  // namespace dbgeng_cli
