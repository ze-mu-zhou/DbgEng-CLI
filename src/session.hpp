#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace dbgeng_cli {

enum class SessionState {
    empty,
    initializing,
    stopped,
    running,
    exited,
    failed,
};

enum class SessionKind {
    none,
    launch,
    attach,
};

enum class StepKind {
    into,
    over,
    out,
};

enum class TypeZeroStepDisposition {
    fall_through,
    wait_for_event,
    complete_step,
};

struct StopDetails {
    std::string reason;
    std::optional<std::uint32_t> process_id;
    std::optional<std::uint32_t> engine_process_id;
    std::optional<std::uint32_t> engine_thread_id;
    std::optional<std::uint32_t> breakpoint_id;
    std::optional<std::uint32_t> exception_code_value;
    std::optional<std::uint64_t> exception_address;
    std::optional<bool> first_chance;
    std::optional<std::uint32_t> system_error;
    std::optional<StepKind> step_kind;
};

struct SessionSnapshot {
    SessionState state = SessionState::empty;
    SessionKind kind = SessionKind::none;
    std::optional<std::string> session_id;
    std::optional<std::uint32_t> process_id;
    std::optional<std::uint32_t> exit_code;
    std::optional<StopDetails> last_stop;
};

struct BreakpointDetails {
    std::uint32_t id = 0;
    std::string expression;
    bool enabled = false;
    bool deferred = false;
    std::optional<std::uint64_t> offset;
};

struct RegisterDetails {
    std::uint32_t index = 0;
    std::string name;
    std::string type;
    std::string value;
};

struct SessionReply {
    bool ok = false;
    std::string code;
    std::string message;
    std::string action;
    std::optional<std::string> affected_session_id;
    SessionSnapshot snapshot;
    std::optional<BreakpointDetails> breakpoint;
    std::optional<std::vector<BreakpointDetails>> breakpoints;
    std::optional<std::uint32_t> breakpoint_id;
    std::optional<std::vector<RegisterDetails>> registers;
};

struct SessionEvent {
    std::string name;
    std::uint64_t sequence = 0;
    std::string session_id;
    std::string action;
    std::string message;
    SessionSnapshot snapshot;
    std::optional<StopDetails> stop;
};

enum class SessionCommandType {
    launch,
    attach,
    status,
    continue_execution,
    interrupt,
    detach,
    terminate,
    close,
    breakpoint_add,
    breakpoint_list,
    breakpoint_enable,
    breakpoint_disable,
    breakpoint_remove,
    registers_read,
    step_into,
    step_over,
    step_out,
};

struct SessionCommand {
    SessionCommandType type = SessionCommandType::status;
    std::string session_id;
    std::string command_line;
    std::optional<std::string> initial_directory;
    std::uint32_t process_id = 0;
    std::string breakpoint_expression;
    std::optional<std::uint32_t> breakpoint_id;
    std::optional<std::string> register_name;
};

const char* session_state_name(SessionState state);
const char* session_kind_name(SessionKind kind);
const char* step_kind_name(StepKind kind);
TypeZeroStepDisposition type_zero_step_disposition(const std::optional<StepKind>& pending_step,
                                                   bool execution_is_break);

class DebugSession final {
public:
    using ReplyHandler = std::function<void(SessionReply)>;
    using EventHandler = std::function<void(SessionEvent)>;

    DebugSession(EventHandler event_handler, std::uint32_t protected_process_id);
    ~DebugSession();

    DebugSession(const DebugSession&) = delete;
    DebugSession& operator=(const DebugSession&) = delete;

    void submit(SessionCommand command, ReplyHandler reply_handler);
    void shutdown();

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace dbgeng_cli
