#include "backend.hpp"
#include "protocol.hpp"

#include <iostream>
#include <optional>
#include <string>
#include <string_view>

namespace {

std::string response_id(const std::optional<std::string>& id) {
    return id.has_value() ? dbgeng_cli::json_escape(*id) : "null";
}

std::string error_response(const std::optional<std::string>& id, std::string_view code, std::string_view message) {
    return "{\"id\":" + response_id(id) + ",\"ok\":false,\"error\":{\"code\":" +
           dbgeng_cli::json_escape(code) + ",\"message\":" + dbgeng_cli::json_escape(message) + "}}";
}

std::string probe_response(const std::optional<std::string>& id) {
    const dbgeng_cli::BackendProbe probe = dbgeng_cli::probe_backend();
    std::string response = "{\"id\":" + response_id(id) +
                           ",\"ok\":true,\"result\":{\"protocol\":\"dbgeng-jsonl-v1\",\"platform\":\"windows\",";
    response += "\"architecture\":" + dbgeng_cli::json_escape(probe.architecture) + ",\"dbgeng\":{\"available\":";
    response += probe.available ? "true" : "false";
    response += ",\"dll_path\":" +
                (probe.dll_path.empty() ? std::string("null") : dbgeng_cli::json_escape(probe.dll_path));
    response += ",\"file_version\":" +
                (probe.file_version.empty() ? std::string("null") : dbgeng_cli::json_escape(probe.file_version));
    response += ",\"error\":" + (probe.error.empty() ? std::string("null") : dbgeng_cli::json_escape(probe.error));
    response += "}}}";
    return response;
}

std::string handle_line(std::string_view line) {
    const dbgeng_cli::ParseResult parsed = dbgeng_cli::parse_request(line);
    if (!parsed.request.has_value()) {
        return error_response(std::nullopt, "invalid_request", parsed.error);
    }
    if (parsed.request->method == "probe") {
        return probe_response(parsed.request->id);
    }
    return error_response(parsed.request->id, "unknown_method", "unsupported method: " + parsed.request->method);
}

}  // namespace

int main(int argc, char** argv) {
    std::ios::sync_with_stdio(false);

    if (argc == 2 && std::string_view(argv[1]) == "--probe") {
        std::cout << probe_response(std::nullopt) << '\n';
        return 0;
    }
    if (argc != 1) {
        std::cerr << "usage: dbgeng-host [--probe]\n";
        return 2;
    }

    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) {
            continue;
        }
        std::cout << handle_line(line) << '\n' << std::flush;
    }
    return 0;
}
