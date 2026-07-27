#include "backend.hpp"
#include "protocol.hpp"
#include "session.hpp"
#include "supervisor.hpp"

#include <charconv>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <iomanip>
#include <iostream>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace {

constexpr std::size_t kMaximumInputLineBytes = 1024 * 1024;
constexpr std::size_t kMaximumPendingOutputLines = 1024;

std::string response_id(const std::optional<std::string>& id) {
    return id.has_value() ? dbgeng_cli::json_escape(*id) : "null";
}

std::string optional_string(const std::optional<std::string>& value) {
    return value.has_value() ? dbgeng_cli::json_escape(*value) : "null";
}

template <typename Integer>
std::string optional_integer(const std::optional<Integer>& value) {
    return value.has_value() ? std::to_string(*value) : "null";
}

std::string hex_address(std::uint64_t value) {
    std::ostringstream stream;
    stream << "0x" << std::hex << value;
    return dbgeng_cli::json_escape(stream.str());
}

std::string error_response(const std::optional<std::string>& id, std::string_view code, std::string_view message) {
    return "{\"id\":" + response_id(id) + ",\"ok\":false,\"error\":{\"code\":" +
           dbgeng_cli::json_escape(code) + ",\"message\":" + dbgeng_cli::json_escape(message) + "}}";
}

std::string probe_response(const std::optional<std::string>& id, const dbgeng_cli::BackendProbe& probe) {
    std::string response = "{\"id\":" + response_id(id) +
                           ",\"ok\":true,\"result\":{\"protocol\":\"dbgeng-jsonl-v2\",\"platform\":\"windows\",";
    response += "\"architecture\":" + dbgeng_cli::json_escape(probe.architecture) + ",\"capabilities\":[";
    response += "\"probe\",\"session.launch\",\"session.attach\",\"session.control\",\"session.events\"],";
    response += "\"dbgeng\":{\"available\":";
    response += probe.available ? "true" : "false";
    response += ",\"dll_path\":" +
                (probe.dll_path.empty() ? std::string("null") : dbgeng_cli::json_escape(probe.dll_path));
    response += ",\"file_version\":" +
                (probe.file_version.empty() ? std::string("null") : dbgeng_cli::json_escape(probe.file_version));
    response += ",\"error\":" + (probe.error.empty() ? std::string("null") : dbgeng_cli::json_escape(probe.error));
    response += "}}}";
    return response;
}

std::string stop_json(const dbgeng_cli::StopDetails& stop) {
    std::string json = "{\"reason\":" + dbgeng_cli::json_escape(stop.reason);
    json += ",\"process_id\":" + optional_integer(stop.process_id);
    json += ",\"engine_process_id\":" + optional_integer(stop.engine_process_id);
    json += ",\"engine_thread_id\":" + optional_integer(stop.engine_thread_id);
    json += ",\"breakpoint_id\":" + optional_integer(stop.breakpoint_id);
    json += ",\"exception_code\":" + optional_integer(stop.exception_code_value);
    json += ",\"exception_address\":" +
            (stop.exception_address.has_value() ? hex_address(*stop.exception_address) : std::string("null"));
    json += ",\"first_chance\":";
    json += stop.first_chance.has_value() ? (*stop.first_chance ? "true" : "false") : "null";
    json += ",\"system_error\":" + optional_integer(stop.system_error);
    json += ",\"step_kind\":" +
            (stop.step_kind.has_value() ? dbgeng_cli::json_escape(dbgeng_cli::step_kind_name(*stop.step_kind))
                                        : std::string("null"));
    json += '}';
    return json;
}

std::string snapshot_json(const dbgeng_cli::SessionSnapshot& snapshot) {
    std::string json = "{\"state\":" + dbgeng_cli::json_escape(dbgeng_cli::session_state_name(snapshot.state));
    json += ",\"kind\":" + dbgeng_cli::json_escape(dbgeng_cli::session_kind_name(snapshot.kind));
    json += ",\"session_id\":" + optional_string(snapshot.session_id);
    json += ",\"process_id\":" + optional_integer(snapshot.process_id);
    json += ",\"exit_code\":" + optional_integer(snapshot.exit_code);
    json += ",\"last_stop\":" +
            (snapshot.last_stop.has_value() ? stop_json(*snapshot.last_stop) : std::string("null"));
    json += '}';
    return json;
}

std::string breakpoint_json(const dbgeng_cli::BreakpointDetails& breakpoint) {
    std::string json = "{\"id\":" + std::to_string(breakpoint.id);
    json += ",\"expression\":" + dbgeng_cli::json_escape(breakpoint.expression);
    json += ",\"enabled\":" + std::string(breakpoint.enabled ? "true" : "false");
    json += ",\"deferred\":" + std::string(breakpoint.deferred ? "true" : "false");
    json += ",\"offset\":" +
            (breakpoint.offset.has_value() ? hex_address(*breakpoint.offset) : std::string("null"));
    json += '}';
    return json;
}

std::string register_json(const dbgeng_cli::RegisterDetails& value) {
    std::string json = "{\"index\":" + std::to_string(value.index);
    json += ",\"name\":" + dbgeng_cli::json_escape(value.name);
    json += ",\"type\":" + dbgeng_cli::json_escape(value.type);
    json += ",\"value\":" + dbgeng_cli::json_escape(value.value);
    json += '}';
    return json;
}

std::string session_response(const std::optional<std::string>& id, const dbgeng_cli::SessionReply& reply) {
    if (!reply.ok) {
        return error_response(id, reply.code, reply.message);
    }
    std::string response = "{\"id\":" + response_id(id) + ",\"ok\":true,\"result\":{\"action\":" +
                           dbgeng_cli::json_escape(reply.action);
    response += ",\"session_id\":" + optional_string(reply.affected_session_id);
    response += ",\"session\":" + snapshot_json(reply.snapshot);
    if (reply.breakpoint.has_value()) {
        response += ",\"breakpoint\":" + breakpoint_json(*reply.breakpoint);
    }
    if (reply.breakpoints.has_value()) {
        response += ",\"breakpoints\":[";
        for (std::size_t index = 0; index < reply.breakpoints->size(); ++index) {
            if (index != 0) {
                response += ',';
            }
            response += breakpoint_json((*reply.breakpoints)[index]);
        }
        response += ']';
    }
    if (reply.breakpoint_id.has_value()) {
        response += ",\"breakpoint_id\":" + std::to_string(*reply.breakpoint_id);
    }
    if (reply.registers.has_value()) {
        response += ",\"registers\":[";
        for (std::size_t index = 0; index < reply.registers->size(); ++index) {
            if (index != 0) {
                response += ',';
            }
            response += register_json((*reply.registers)[index]);
        }
        response += ']';
    }
    response += "}}";
    return response;
}

std::string session_event(const dbgeng_cli::SessionEvent& event) {
    std::string json = "{\"event\":" + dbgeng_cli::json_escape(event.name) + ",\"seq\":" +
                       std::to_string(event.sequence) + ",\"session_id\":" +
                       dbgeng_cli::json_escape(event.session_id) + ",\"data\":{\"session\":" +
                       snapshot_json(event.snapshot);
    if (!event.action.empty()) {
        json += ",\"action\":" + dbgeng_cli::json_escape(event.action);
    }
    if (!event.message.empty()) {
        json += ",\"message\":" + dbgeng_cli::json_escape(event.message);
    }
    if (event.stop.has_value()) {
        json += ",\"stop\":" + stop_json(*event.stop);
    }
    json += "}}";
    return json;
}

class JsonlWriter final {
public:
    JsonlWriter() : thread_([this] { run(); }) {}
    ~JsonlWriter() { close(); }

    JsonlWriter(const JsonlWriter&) = delete;
    JsonlWriter& operator=(const JsonlWriter&) = delete;

    void write(std::string line) {
        std::unique_lock lock(mutex_);
        space_available_.wait(lock, [this] { return closing_ || failed_ || lines_.size() < kMaximumPendingOutputLines; });
        if (closing_ || failed_) {
            return;
        }
        lines_.push_back(std::move(line));
        line_available_.notify_one();
    }

    void close() {
        {
            std::lock_guard lock(mutex_);
            closing_ = true;
        }
        line_available_.notify_one();
        space_available_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    void run() {
        while (true) {
            std::string line;
            {
                std::unique_lock lock(mutex_);
                line_available_.wait(lock, [this] { return closing_ || !lines_.empty(); });
                if (lines_.empty()) {
                    break;
                }
                line = std::move(lines_.front());
                lines_.pop_front();
                space_available_.notify_one();
            }
            std::cout << line << '\n' << std::flush;
            if (!std::cout) {
                std::lock_guard lock(mutex_);
                failed_ = true;
                lines_.clear();
                space_available_.notify_all();
                return;
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable line_available_;
    std::condition_variable space_available_;
    std::deque<std::string> lines_;
    bool closing_ = false;
    bool failed_ = false;
    std::thread thread_;
};

bool has_only_parameters(const dbgeng_cli::Request& request, std::initializer_list<std::string_view> allowed,
                         std::string& error) {
    for (const auto& parameter : request.params) {
        bool recognized = false;
        for (const std::string_view name : allowed) {
            if (parameter.first == name) {
                recognized = true;
                break;
            }
        }
        if (!recognized) {
            error = "unknown parameter: " + parameter.first;
            return false;
        }
    }
    return true;
}

bool require_string_parameter(const dbgeng_cli::Request& request, std::string_view name, std::string& value,
                              std::string& error) {
    const auto* parameter = dbgeng_cli::find_parameter(request, name);
    if (parameter == nullptr) {
        error = "missing required parameter: " + std::string(name);
        return false;
    }
    if (parameter->type != dbgeng_cli::JsonValue::Type::string || parameter->string_value.empty()) {
        error = "parameter " + std::string(name) + " must be a non-empty string";
        return false;
    }
    value = parameter->string_value;
    return true;
}

bool optional_string_parameter(const dbgeng_cli::Request& request, std::string_view name,
                               std::optional<std::string>& value, std::string& error) {
    const auto* parameter = dbgeng_cli::find_parameter(request, name);
    if (parameter == nullptr || parameter->type == dbgeng_cli::JsonValue::Type::null) {
        value.reset();
        return true;
    }
    if (parameter->type != dbgeng_cli::JsonValue::Type::string || parameter->string_value.empty()) {
        error = "parameter " + std::string(name) + " must be a non-empty string or null";
        return false;
    }
    value = parameter->string_value;
    return true;
}

bool build_session_command(const dbgeng_cli::Request& request, dbgeng_cli::SessionCommand& command,
                           std::string& error) {
    if (!request.id.has_value()) {
        error = "session methods require a non-null string request id";
        return false;
    }

    if (request.method == "session.launch") {
        if (!has_only_parameters(request, {"command_line", "initial_directory"}, error) ||
            !require_string_parameter(request, "command_line", command.command_line, error) ||
            !optional_string_parameter(request, "initial_directory", command.initial_directory, error)) {
            return false;
        }
        if (command.command_line.find('\0') != std::string::npos) {
            error = "parameter command_line must not contain U+0000";
            return false;
        }
        if (command.initial_directory.has_value() &&
            command.initial_directory->find('\0') != std::string::npos) {
            error = "parameter initial_directory must not contain U+0000";
            return false;
        }
        command.type = dbgeng_cli::SessionCommandType::launch;
        return true;
    }
    if (request.method == "session.attach") {
        if (!has_only_parameters(request, {"pid"}, error)) {
            return false;
        }
        const auto* pid = dbgeng_cli::find_parameter(request, "pid");
        if (pid == nullptr || pid->type != dbgeng_cli::JsonValue::Type::integer || pid->integer_value <= 0 ||
            pid->integer_value > std::numeric_limits<std::uint32_t>::max()) {
            error = "parameter pid must be an integer between 1 and 4294967295";
            return false;
        }
        command.type = dbgeng_cli::SessionCommandType::attach;
        command.process_id = static_cast<std::uint32_t>(pid->integer_value);
        return true;
    }
    if (request.method == "session.status") {
        if (!has_only_parameters(request, {}, error)) {
            return false;
        }
        command.type = dbgeng_cli::SessionCommandType::status;
        return true;
    }

    if (request.method == "session.breakpoint.add") {
        if (!has_only_parameters(request, {"session_id", "expression"}, error) ||
            !require_string_parameter(request, "session_id", command.session_id, error) ||
            !require_string_parameter(request, "expression", command.breakpoint_expression, error)) {
            return false;
        }
        if (command.breakpoint_expression.find('\0') != std::string::npos) {
            error = "parameter expression must not contain U+0000";
            return false;
        }
        if (command.breakpoint_expression.size() > 4096) {
            error = "parameter expression exceeds 4096 bytes";
            return false;
        }
        command.type = dbgeng_cli::SessionCommandType::breakpoint_add;
        return true;
    }
    if (request.method == "session.breakpoint.list") {
        if (!has_only_parameters(request, {"session_id"}, error) ||
            !require_string_parameter(request, "session_id", command.session_id, error)) {
            return false;
        }
        command.type = dbgeng_cli::SessionCommandType::breakpoint_list;
        return true;
    }
    if (request.method == "session.breakpoint.enable" || request.method == "session.breakpoint.disable" ||
        request.method == "session.breakpoint.remove") {
        if (!has_only_parameters(request, {"session_id", "breakpoint_id"}, error) ||
            !require_string_parameter(request, "session_id", command.session_id, error)) {
            return false;
        }
        const auto* breakpoint_id = dbgeng_cli::find_parameter(request, "breakpoint_id");
        if (breakpoint_id == nullptr || breakpoint_id->type != dbgeng_cli::JsonValue::Type::integer ||
            breakpoint_id->integer_value < 0 ||
            breakpoint_id->integer_value > std::numeric_limits<std::uint32_t>::max()) {
            error = "parameter breakpoint_id must be an integer between 0 and 4294967295";
            return false;
        }
        command.breakpoint_id = static_cast<std::uint32_t>(breakpoint_id->integer_value);
        if (request.method == "session.breakpoint.enable") {
            command.type = dbgeng_cli::SessionCommandType::breakpoint_enable;
        } else if (request.method == "session.breakpoint.disable") {
            command.type = dbgeng_cli::SessionCommandType::breakpoint_disable;
        } else {
            command.type = dbgeng_cli::SessionCommandType::breakpoint_remove;
        }
        return true;
    }

    if (request.method == "session.registers.read") {
        if (!has_only_parameters(request, {"session_id", "name"}, error) ||
            !require_string_parameter(request, "session_id", command.session_id, error)) {
            return false;
        }
        const auto* name = dbgeng_cli::find_parameter(request, "name");
        if (name != nullptr) {
            if (name->type != dbgeng_cli::JsonValue::Type::string || name->string_value.empty()) {
                error = "parameter name must be a non-empty string";
                return false;
            }
            if (name->string_value.find('\0') != std::string::npos) {
                error = "parameter name must not contain U+0000";
                return false;
            }
            command.register_name = name->string_value;
        }
        command.type = dbgeng_cli::SessionCommandType::registers_read;
        return true;
    }

    if (!has_only_parameters(request, {"session_id"}, error) ||
        !require_string_parameter(request, "session_id", command.session_id, error)) {
        return false;
    }
    if (request.method == "session.continue") {
        command.type = dbgeng_cli::SessionCommandType::continue_execution;
    } else if (request.method == "session.step_into") {
        command.type = dbgeng_cli::SessionCommandType::step_into;
    } else if (request.method == "session.step_over") {
        command.type = dbgeng_cli::SessionCommandType::step_over;
    } else if (request.method == "session.step_out") {
        command.type = dbgeng_cli::SessionCommandType::step_out;
    } else if (request.method == "session.interrupt") {
        command.type = dbgeng_cli::SessionCommandType::interrupt;
    } else if (request.method == "session.detach") {
        command.type = dbgeng_cli::SessionCommandType::detach;
    } else if (request.method == "session.terminate") {
        command.type = dbgeng_cli::SessionCommandType::terminate;
    } else if (request.method == "session.close") {
        command.type = dbgeng_cli::SessionCommandType::close;
    } else {
        error = "unsupported method: " + request.method;
        return false;
    }
    return true;
}

bool is_session_method(std::string_view method) {
    return method.size() > std::string_view("session.").size() && method.starts_with("session.");
}

bool is_known_session_method(std::string_view method) {
    return method == "session.launch" || method == "session.attach" || method == "session.status" ||
           method == "session.continue" || method == "session.interrupt" || method == "session.detach" ||
           method == "session.terminate" || method == "session.close" || method == "session.step_into" ||
           method == "session.step_over" || method == "session.step_out" || method == "session.breakpoint.add" ||
           method == "session.breakpoint.list" || method == "session.breakpoint.enable" ||
           method == "session.breakpoint.disable" || method == "session.breakpoint.remove" ||
           method == "session.registers.read";
}

enum class ReadLineResult {
    line,
    too_large,
    end,
};

ReadLineResult read_line(std::istream& input, std::string& line) {
    line.clear();
    bool too_large = false;
    char byte = 0;
    while (input.get(byte)) {
        if (byte == '\n') {
            return too_large ? ReadLineResult::too_large : ReadLineResult::line;
        }
        if (!too_large) {
            if (line.size() == kMaximumInputLineBytes) {
                too_large = true;
                line.clear();
            } else {
                line.push_back(byte);
            }
        }
    }
    if (too_large) {
        return ReadLineResult::too_large;
    }
    return line.empty() ? ReadLineResult::end : ReadLineResult::line;
}

int run_session_worker(std::uint32_t supervisor_process_id) {
    const dbgeng_cli::BackendProbe startup_probe = dbgeng_cli::probe_backend();
    JsonlWriter writer;
    dbgeng_cli::DebugSession session(
        [&writer](dbgeng_cli::SessionEvent event) { writer.write(session_event(event)); }, supervisor_process_id);

    std::string line;
    while (true) {
        const ReadLineResult read_result = read_line(std::cin, line);
        if (read_result == ReadLineResult::end) {
            break;
        }
        if (read_result == ReadLineResult::too_large) {
            writer.write(error_response(std::nullopt, "request_too_large", "input line exceeds 1048576 bytes"));
            continue;
        }
        if (line.empty()) {
            continue;
        }

        const dbgeng_cli::ParseResult parsed = dbgeng_cli::parse_request(line);
        if (!parsed.request.has_value()) {
            writer.write(error_response(std::nullopt, "invalid_request", parsed.error));
            continue;
        }
        const dbgeng_cli::Request& request = *parsed.request;
        if (request.method == "probe") {
            std::string parameter_error;
            if (!has_only_parameters(request, {}, parameter_error)) {
                writer.write(error_response(request.id, "invalid_params", parameter_error));
            } else {
                writer.write(probe_response(request.id, startup_probe));
            }
            continue;
        }
        if (!is_session_method(request.method)) {
            writer.write(error_response(request.id, "unknown_method", "unsupported method: " + request.method));
            continue;
        }
        if (!is_known_session_method(request.method)) {
            writer.write(error_response(request.id, "unknown_method", "unsupported method: " + request.method));
            continue;
        }

        dbgeng_cli::SessionCommand command;
        std::string parameter_error;
        if (!build_session_command(request, command, parameter_error)) {
            writer.write(error_response(request.id, "invalid_params", parameter_error));
            continue;
        }
        const std::optional<std::string> id = request.id;
        session.submit(std::move(command), [&writer, id](dbgeng_cli::SessionReply reply) {
            writer.write(session_response(id, reply));
        });
    }

    session.shutdown();
    writer.close();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::ios::sync_with_stdio(false);

    if (argc == 2 && std::string_view(argv[1]) == "--probe") {
        std::cout << probe_response(std::nullopt, dbgeng_cli::probe_backend()) << '\n';
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--internal-session-worker") {
        std::uint32_t supervisor_process_id = 0;
        const std::string_view value(argv[2]);
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), supervisor_process_id);
        if (parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size() && supervisor_process_id != 0) {
            return run_session_worker(supervisor_process_id);
        }
    }
    if (argc == 1) {
        return dbgeng_cli::run_supervisor();
    }
    std::cerr << "usage: dbgeng-host [--probe]\n";
    return 2;
}
