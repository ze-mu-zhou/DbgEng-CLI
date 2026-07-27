#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dbgeng_cli {

struct JsonValue {
    enum class Type {
        null,
        boolean,
        integer,
        string,
    };

    Type type = Type::null;
    bool boolean_value = false;
    std::int64_t integer_value = 0;
    std::string string_value;
};

struct Request {
    std::optional<std::string> id;
    std::string method;
    std::vector<std::pair<std::string, JsonValue>> params;
};

struct ParseResult {
    std::optional<Request> request;
    std::string error;
};

ParseResult parse_request(std::string_view line);
const JsonValue* find_parameter(const Request& request, std::string_view name);
std::string json_escape(std::string_view value);

}  // namespace dbgeng_cli
