#include "protocol.hpp"

#include <cctype>
#include <charconv>
#include <cstdint>
#include <stdexcept>

namespace dbgeng_cli {
namespace {

class ParseError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

bool is_valid_utf8(std::string_view input) {
    std::size_t position = 0;
    while (position < input.size()) {
        const auto lead = static_cast<unsigned char>(input[position]);
        if (lead <= 0x7F) {
            ++position;
            continue;
        }

        std::size_t length = 0;
        unsigned char second_minimum = 0x80;
        unsigned char second_maximum = 0xBF;
        if (lead >= 0xC2 && lead <= 0xDF) {
            length = 2;
        } else if (lead >= 0xE0 && lead <= 0xEF) {
            length = 3;
            if (lead == 0xE0) {
                second_minimum = 0xA0;
            } else if (lead == 0xED) {
                second_maximum = 0x9F;
            }
        } else if (lead >= 0xF0 && lead <= 0xF4) {
            length = 4;
            if (lead == 0xF0) {
                second_minimum = 0x90;
            } else if (lead == 0xF4) {
                second_maximum = 0x8F;
            }
        } else {
            return false;
        }

        if (input.size() - position < length) {
            return false;
        }
        const auto second = static_cast<unsigned char>(input[position + 1]);
        if (second < second_minimum || second > second_maximum) {
            return false;
        }
        for (std::size_t offset = 2; offset < length; ++offset) {
            const auto continuation = static_cast<unsigned char>(input[position + offset]);
            if (continuation < 0x80 || continuation > 0xBF) {
                return false;
            }
        }
        position += length;
    }
    return true;
}

class Cursor {
public:
    explicit Cursor(std::string_view input) : input_(input) {}

    Request parse_request() {
        if (!is_valid_utf8(input_)) {
            throw ParseError("request must be valid UTF-8");
        }
        Request request;
        bool has_id = false;
        bool has_method = false;
        bool has_params = false;

        skip_space();
        expect('{');
        skip_space();

        if (consume('}')) {
            throw ParseError("missing required field: method");
        }

        while (true) {
            const std::string key = parse_string();
            skip_space();
            expect(':');
            skip_space();

            if (key == "id") {
                if (has_id) {
                    throw ParseError("duplicate field: id");
                }
                has_id = true;
                if (consume_literal("null")) {
                    request.id.reset();
                } else {
                    request.id = parse_string();
                }
            } else if (key == "method") {
                if (has_method) {
                    throw ParseError("duplicate field: method");
                }
                has_method = true;
                request.method = parse_string();
                if (request.method.empty()) {
                    throw ParseError("field method must not be empty");
                }
            } else if (key == "params") {
                if (has_params) {
                    throw ParseError("duplicate field: params");
                }
                has_params = true;
                request.params = parse_parameters();
            } else {
                throw ParseError("unknown field: " + key);
            }

            skip_space();
            if (consume('}')) {
                break;
            }
            expect(',');
            skip_space();
        }

        skip_space();
        if (!at_end()) {
            throw ParseError("trailing content after request object");
        }
        if (!has_method) {
            throw ParseError("missing required field: method");
        }
        return request;
    }

private:
    bool at_end() const { return position_ == input_.size(); }

    void skip_space() {
        while (!at_end() && (input_[position_] == ' ' || input_[position_] == '\t' ||
                             input_[position_] == '\r' || input_[position_] == '\n')) {
            ++position_;
        }
    }

    bool consume(char expected) {
        if (!at_end() && input_[position_] == expected) {
            ++position_;
            return true;
        }
        return false;
    }

    bool consume_literal(std::string_view literal) {
        if (input_.substr(position_, literal.size()) == literal) {
            position_ += literal.size();
            return true;
        }
        return false;
    }

    void expect(char expected) {
        if (!consume(expected)) {
            throw ParseError(std::string("expected '") + expected + "'");
        }
    }

    std::string parse_string() {
        expect('"');
        std::string output;

        while (!at_end()) {
            const unsigned char byte = static_cast<unsigned char>(input_[position_++]);
            if (byte == '"') {
                return output;
            }
            if (byte < 0x20) {
                throw ParseError("unescaped control character in string");
            }
            if (byte != '\\') {
                output.push_back(static_cast<char>(byte));
                continue;
            }

            if (at_end()) {
                throw ParseError("unterminated escape sequence");
            }
            const char escaped = input_[position_++];
            switch (escaped) {
            case '"': output.push_back('"'); break;
            case '\\': output.push_back('\\'); break;
            case '/': output.push_back('/'); break;
            case 'b': output.push_back('\b'); break;
            case 'f': output.push_back('\f'); break;
            case 'n': output.push_back('\n'); break;
            case 'r': output.push_back('\r'); break;
            case 't': output.push_back('\t'); break;
            case 'u': append_unicode_escape(output); break;
            default: throw ParseError("invalid escape sequence");
            }
        }
        throw ParseError("unterminated string");
    }

    std::vector<std::pair<std::string, JsonValue>> parse_parameters() {
        std::vector<std::pair<std::string, JsonValue>> parameters;
        expect('{');
        skip_space();
        if (consume('}')) {
            return parameters;
        }

        while (true) {
            const std::string key = parse_string();
            for (const auto& parameter : parameters) {
                if (parameter.first == key) {
                    throw ParseError("duplicate parameter: " + key);
                }
            }

            skip_space();
            expect(':');
            skip_space();
            parameters.emplace_back(key, parse_parameter_value());
            skip_space();
            if (consume('}')) {
                return parameters;
            }
            expect(',');
            skip_space();
        }
    }

    JsonValue parse_parameter_value() {
        JsonValue value;
        if (!at_end() && input_[position_] == '"') {
            value.type = JsonValue::Type::string;
            value.string_value = parse_string();
            return value;
        }
        if (consume_literal("null")) {
            value.type = JsonValue::Type::null;
            return value;
        }
        if (consume_literal("true")) {
            value.type = JsonValue::Type::boolean;
            value.boolean_value = true;
            return value;
        }
        if (consume_literal("false")) {
            value.type = JsonValue::Type::boolean;
            value.boolean_value = false;
            return value;
        }

        value.type = JsonValue::Type::integer;
        value.integer_value = parse_integer();
        return value;
    }

    std::int64_t parse_integer() {
        const std::size_t start = position_;
        if (consume('-') && at_end()) {
            throw ParseError("invalid integer parameter");
        }
        if (at_end() || !std::isdigit(static_cast<unsigned char>(input_[position_]))) {
            throw ParseError("parameter values must be strings, integers, booleans, or null");
        }
        if (input_[position_] == '0') {
            ++position_;
            if (!at_end() && std::isdigit(static_cast<unsigned char>(input_[position_]))) {
                throw ParseError("integer parameter must not contain a leading zero");
            }
        } else {
            while (!at_end() && std::isdigit(static_cast<unsigned char>(input_[position_]))) {
                ++position_;
            }
        }
        if (!at_end() && (input_[position_] == '.' || input_[position_] == 'e' || input_[position_] == 'E')) {
            throw ParseError("parameter numbers must be integers");
        }

        std::int64_t value = 0;
        const char* first = input_.data() + start;
        const char* last = input_.data() + position_;
        const auto parsed = std::from_chars(first, last, value);
        if (parsed.ec != std::errc{} || parsed.ptr != last) {
            throw ParseError("integer parameter is out of range");
        }
        return value;
    }

    std::uint32_t parse_hex_quad() {
        if (input_.size() - position_ < 4) {
            throw ParseError("incomplete unicode escape");
        }
        std::uint32_t value = 0;
        for (int index = 0; index < 4; ++index) {
            const char digit = input_[position_++];
            value <<= 4;
            if (digit >= '0' && digit <= '9') {
                value += static_cast<std::uint32_t>(digit - '0');
            } else if (digit >= 'a' && digit <= 'f') {
                value += static_cast<std::uint32_t>(digit - 'a' + 10);
            } else if (digit >= 'A' && digit <= 'F') {
                value += static_cast<std::uint32_t>(digit - 'A' + 10);
            } else {
                throw ParseError("invalid unicode escape");
            }
        }
        return value;
    }

    void append_unicode_escape(std::string& output) {
        std::uint32_t code_point = parse_hex_quad();
        if (code_point >= 0xD800 && code_point <= 0xDBFF) {
            if (input_.size() - position_ < 6 || input_[position_] != '\\' || input_[position_ + 1] != 'u') {
                throw ParseError("high surrogate without low surrogate");
            }
            position_ += 2;
            const std::uint32_t low = parse_hex_quad();
            if (low < 0xDC00 || low > 0xDFFF) {
                throw ParseError("invalid low surrogate");
            }
            code_point = 0x10000 + ((code_point - 0xD800) << 10) + (low - 0xDC00);
        } else if (code_point >= 0xDC00 && code_point <= 0xDFFF) {
            throw ParseError("low surrogate without high surrogate");
        }
        append_utf8(output, code_point);
    }

    static void append_utf8(std::string& output, std::uint32_t code_point) {
        if (code_point <= 0x7F) {
            output.push_back(static_cast<char>(code_point));
        } else if (code_point <= 0x7FF) {
            output.push_back(static_cast<char>(0xC0 | (code_point >> 6)));
            output.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
        } else if (code_point <= 0xFFFF) {
            output.push_back(static_cast<char>(0xE0 | (code_point >> 12)));
            output.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
            output.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
        } else {
            output.push_back(static_cast<char>(0xF0 | (code_point >> 18)));
            output.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
            output.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
            output.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
        }
    }

    std::string_view input_;
    std::size_t position_ = 0;
};

}  // namespace

ParseResult parse_request(std::string_view line) {
    try {
        return ParseResult{Cursor(line).parse_request(), {}};
    } catch (const ParseError& error) {
        return ParseResult{std::nullopt, error.what()};
    }
}

const JsonValue* find_parameter(const Request& request, std::string_view name) {
    for (const auto& parameter : request.params) {
        if (parameter.first == name) {
            return &parameter.second;
        }
    }
    return nullptr;
}

std::string json_escape(std::string_view value) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string output;
    output.reserve(value.size() + 2);
    output.push_back('"');
    for (const unsigned char byte : value) {
        switch (byte) {
        case '"': output += "\\\""; break;
        case '\\': output += "\\\\"; break;
        case '\b': output += "\\b"; break;
        case '\f': output += "\\f"; break;
        case '\n': output += "\\n"; break;
        case '\r': output += "\\r"; break;
        case '\t': output += "\\t"; break;
        default:
            if (byte < 0x20) {
                output += "\\u00";
                output.push_back(hex[byte >> 4]);
                output.push_back(hex[byte & 0x0F]);
            } else {
                output.push_back(static_cast<char>(byte));
            }
        }
    }
    output.push_back('"');
    return output;
}

}  // namespace dbgeng_cli
