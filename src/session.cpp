#include "session.hpp"

#include "backend.hpp"
#include "breakpoint_rollback.hpp"
#include "type_zero_step.hpp"

#include <Windows.h>
#include <DbgEng.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <exception>
#include <iomanip>
#include <mutex>
#include <new>
#include <numeric>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>
#include <utility>

namespace dbgeng_cli {
namespace {

using DebugCreateFunction = HRESULT(WINAPI*)(REFIID interface_id, void** interface_pointer);

constexpr ULONG kDebugEventWaitTimeoutMilliseconds = 50;
constexpr std::size_t kMaximumPendingCommands = 256;
constexpr std::size_t kMaximumUserBreakpoints = 1024;
constexpr std::size_t kMaximumBreakpointExpressionBytes = 4096;

std::optional<std::wstring> wide_from_utf8(const std::string& value) {
    if (value.empty()) {
        return std::wstring{};
    }
    const int size = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (size <= 0) {
        return std::nullopt;
    }
    std::wstring output(static_cast<std::size_t>(size), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
                            output.data(), size) != size) {
        return std::nullopt;
    }
    return output;
}

std::optional<std::string> utf8_from_wide(const std::wstring& value) {
    if (value.empty()) {
        return std::string{};
    }
    const int size = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return std::nullopt;
    }
    std::string output(static_cast<std::size_t>(size), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
                            output.data(), size, nullptr, nullptr) != size) {
        return std::nullopt;
    }
    return output;
}

std::string hresult_text(HRESULT result) {
    std::ostringstream stream;
    stream << "HRESULT 0x" << std::uppercase << std::hex << std::setfill('0') << std::setw(8)
           << static_cast<unsigned long>(result);
    return stream.str();
}

struct DebugValueFormat {
    const char* name;
    std::size_t byte_count;
};

std::optional<DebugValueFormat> debug_value_format(ULONG type) {
    switch (type) {
    case DEBUG_VALUE_INT8: return DebugValueFormat{"int8", 1};
    case DEBUG_VALUE_INT16: return DebugValueFormat{"int16", 2};
    case DEBUG_VALUE_INT32: return DebugValueFormat{"int32", 4};
    case DEBUG_VALUE_INT64: return DebugValueFormat{"int64", 8};
    case DEBUG_VALUE_FLOAT32: return DebugValueFormat{"float32", 4};
    case DEBUG_VALUE_FLOAT64: return DebugValueFormat{"float64", 8};
    case DEBUG_VALUE_FLOAT80: return DebugValueFormat{"float80", 10};
    case DEBUG_VALUE_FLOAT82: return DebugValueFormat{"float82", 11};
    case DEBUG_VALUE_FLOAT128: return DebugValueFormat{"float128", 16};
    case DEBUG_VALUE_VECTOR64: return DebugValueFormat{"vector64", 8};
    case DEBUG_VALUE_VECTOR128: return DebugValueFormat{"vector128", 16};
    default: return std::nullopt;
    }
}

std::string debug_value_hex(const DEBUG_VALUE& value, std::size_t byte_count) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string output = "0x";
    output.reserve(2 + byte_count * 2);
    for (std::size_t index = byte_count; index > 0; --index) {
        const unsigned char byte = value.RawBytes[index - 1];
        output.push_back(digits[byte >> 4]);
        output.push_back(digits[byte & 0x0f]);
    }
    return output;
}

template <typename Interface>
void release_interface(Interface*& interface_pointer) {
    if (interface_pointer != nullptr) {
        interface_pointer->Release();
        interface_pointer = nullptr;
    }
}

class SessionEventCallbacks final : public DebugBaseEventCallbacks {
public:
    STDMETHOD_(ULONG, AddRef)() override { return ++references_; }

    STDMETHOD_(ULONG, Release)() override {
        const ULONG references = --references_;
        if (references == 0) {
            delete this;
        }
        return references;
    }

    STDMETHOD(GetInterestMask)(PULONG mask) override {
        if (mask == nullptr) {
            return E_INVALIDARG;
        }
        *mask = DEBUG_EVENT_BREAKPOINT | DEBUG_EVENT_EXCEPTION | DEBUG_EVENT_CREATE_PROCESS |
                DEBUG_EVENT_EXIT_PROCESS | DEBUG_EVENT_SYSTEM_ERROR;
        return S_OK;
    }

    STDMETHOD(Breakpoint)(PDEBUG_BREAKPOINT breakpoint) override {
        UNREFERENCED_PARAMETER(breakpoint);
        return DEBUG_STATUS_BREAK;
    }

    STDMETHOD(Exception)(PEXCEPTION_RECORD64 exception, ULONG first_chance) override {
        UNREFERENCED_PARAMETER(exception);
        UNREFERENCED_PARAMETER(first_chance);
        return DEBUG_STATUS_BREAK;
    }

    STDMETHOD(CreateProcess)(ULONG64 image_file_handle, ULONG64 handle, ULONG64 base_offset, ULONG module_size,
                             PCSTR module_name, PCSTR image_name, ULONG checksum, ULONG timestamp,
                             ULONG64 initial_thread_handle, ULONG64 thread_data_offset,
                             ULONG64 start_offset) override {
        UNREFERENCED_PARAMETER(image_file_handle);
        UNREFERENCED_PARAMETER(handle);
        UNREFERENCED_PARAMETER(base_offset);
        UNREFERENCED_PARAMETER(module_size);
        UNREFERENCED_PARAMETER(module_name);
        UNREFERENCED_PARAMETER(image_name);
        UNREFERENCED_PARAMETER(checksum);
        UNREFERENCED_PARAMETER(timestamp);
        UNREFERENCED_PARAMETER(initial_thread_handle);
        UNREFERENCED_PARAMETER(thread_data_offset);
        UNREFERENCED_PARAMETER(start_offset);
        return DEBUG_STATUS_BREAK;
    }

    STDMETHOD(ExitProcess)(ULONG exit_code) override {
        UNREFERENCED_PARAMETER(exit_code);
        return DEBUG_STATUS_BREAK;
    }

    STDMETHOD(SystemError)(ULONG error, ULONG level) override {
        UNREFERENCED_PARAMETER(error);
        UNREFERENCED_PARAMETER(level);
        return DEBUG_STATUS_BREAK;
    }

private:
    std::atomic<ULONG> references_{1};
};

class Engine final {
public:
    ~Engine() { reset(); }

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    Engine() = default;

    bool load(std::string& error) {
        reset();
        const BackendProbe probe = probe_backend();
        if (!probe.available) {
            error = probe.error;
            return false;
        }

        const auto path = wide_from_utf8(probe.dll_path);
        if (!path.has_value()) {
            error = "DbgEng runtime path is not valid UTF-8";
            return false;
        }

        module_ = LoadLibraryExW(path->c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (module_ == nullptr) {
            error = "failed to load the verified DbgEng runtime";
            return false;
        }

        const auto debug_create = reinterpret_cast<DebugCreateFunction>(GetProcAddress(module_, "DebugCreate"));
        if (debug_create == nullptr) {
            error = "DebugCreate export not found";
            reset();
            return false;
        }

        IDebugClient* base_client = nullptr;
        HRESULT result = debug_create(__uuidof(IDebugClient), reinterpret_cast<void**>(&base_client));
        if (FAILED(result) || base_client == nullptr) {
            error = "DebugCreate failed with " + hresult_text(result);
            reset();
            return false;
        }

        result = base_client->QueryInterface(__uuidof(IDebugClient5), reinterpret_cast<void**>(&client));
        if (SUCCEEDED(result)) {
            result = base_client->QueryInterface(__uuidof(IDebugControl4), reinterpret_cast<void**>(&control));
        }
        if (SUCCEEDED(result)) {
            result = base_client->QueryInterface(__uuidof(IDebugControl), reinterpret_cast<void**>(&signal_control));
        }
        if (SUCCEEDED(result)) {
            result = base_client->QueryInterface(__uuidof(IDebugSystemObjects), reinterpret_cast<void**>(&system_objects));
        }
        if (SUCCEEDED(result)) {
            result = base_client->QueryInterface(__uuidof(IDebugRegisters2), reinterpret_cast<void**>(&registers));
        }
        base_client->Release();

        if (FAILED(result) || client == nullptr || control == nullptr || signal_control == nullptr ||
            system_objects == nullptr || registers == nullptr) {
            error = "required DbgEng session interfaces are unavailable: " + hresult_text(result);
            reset();
            return false;
        }

        auto* callbacks = new (std::nothrow) SessionEventCallbacks();
        if (callbacks == nullptr) {
            error = "failed to allocate DbgEng event callbacks";
            reset();
            return false;
        }
        result = client->SetEventCallbacks(callbacks);
        callbacks->Release();
        if (FAILED(result)) {
            error = "failed to register DbgEng event callbacks: " + hresult_text(result);
            reset();
            return false;
        }
        result = control->SetInterruptTimeout(2);
        if (FAILED(result)) {
            error = "failed to configure the DbgEng interrupt timeout: " + hresult_text(result);
            reset();
            return false;
        }

        return true;
    }

    void reset() {
        if (client != nullptr) {
            client->SetEventCallbacks(nullptr);
        }
        release_interface(system_objects);
        release_interface(registers);
        release_interface(signal_control);
        release_interface(control);
        release_interface(client);
        if (module_ != nullptr) {
            FreeLibrary(module_);
            module_ = nullptr;
        }
    }

    bool loaded() const { return client != nullptr; }

    IDebugClient5* client = nullptr;
    IDebugControl4* control = nullptr;
    IDebugControl* signal_control = nullptr;
    IDebugSystemObjects* system_objects = nullptr;
    IDebugRegisters2* registers = nullptr;

private:
    HMODULE module_ = nullptr;
};

std::string event_reason(ULONG event_type) {
    switch (event_type) {
    case DEBUG_EVENT_BREAKPOINT: return "breakpoint";
    case DEBUG_EVENT_EXCEPTION: return "exception";
    case DEBUG_EVENT_CREATE_THREAD: return "create_thread";
    case DEBUG_EVENT_EXIT_THREAD: return "exit_thread";
    case DEBUG_EVENT_CREATE_PROCESS: return "create_process";
    case DEBUG_EVENT_LOAD_MODULE: return "load_module";
    case DEBUG_EVENT_UNLOAD_MODULE: return "unload_module";
    case DEBUG_EVENT_SYSTEM_ERROR: return "system_error";
    case DEBUG_EVENT_SESSION_STATUS: return "session_status";
    case DEBUG_EVENT_CHANGE_DEBUGGEE_STATE: return "debuggee_state";
    case DEBUG_EVENT_CHANGE_ENGINE_STATE: return "engine_state";
    case DEBUG_EVENT_CHANGE_SYMBOL_STATE: return "symbol_state";
    case DEBUG_EVENT_SERVICE_EXCEPTION: return "service_exception";
    default: return "event";
    }
}

template <typename EventInformation>
std::optional<EventInformation> read_event_information(const std::array<std::byte, 1024>& buffer,
                                                       ULONG bytes_used) {
    if (bytes_used < sizeof(EventInformation)) {
        return std::nullopt;
    }
    EventInformation information{};
    std::memcpy(&information, buffer.data(), sizeof(information));
    return information;
}

}  // namespace

const char* session_state_name(SessionState state) {
    switch (state) {
    case SessionState::empty: return "empty";
    case SessionState::initializing: return "initializing";
    case SessionState::stopped: return "stopped";
    case SessionState::running: return "running";
    case SessionState::exited: return "exited";
    case SessionState::failed: return "failed";
    }
    return "failed";
}

const char* session_kind_name(SessionKind kind) {
    switch (kind) {
    case SessionKind::none: return "none";
    case SessionKind::launch: return "launch";
    case SessionKind::attach: return "attach";
    }
    return "none";
}

const char* step_kind_name(StepKind kind) {
    switch (kind) {
    case StepKind::into: return "into";
    case StepKind::over: return "over";
    case StepKind::out: return "out";
    }
    return "into";
}

class DebugSession::Impl final {
public:
    Impl(EventHandler event_handler, std::uint32_t protected_process_id)
        : event_handler_(std::move(event_handler)), protected_process_id_(protected_process_id) {
        worker_ = std::thread([this] { run(); });
    }

    ~Impl() { shutdown(); }

    void submit(SessionCommand command, ReplyHandler reply_handler) {
        if (command.type == SessionCommandType::interrupt) {
            std::unique_lock signal_lock(signal_mutex_);
            if (published_snapshot_.state == SessionState::running &&
                published_snapshot_.session_id.has_value() &&
                *published_snapshot_.session_id == command.session_id && signal_control_ != nullptr) {
                wait_state_changed_.wait_for(signal_lock, std::chrono::seconds(2), [this, &command] {
                    return wait_active_ || published_snapshot_.state != SessionState::running ||
                           !published_snapshot_.session_id.has_value() ||
                           *published_snapshot_.session_id != command.session_id || signal_control_ == nullptr;
                });
                if (wait_active_) {
                    const auto interrupt_ready = wait_started_ + std::chrono::milliseconds(100);
                    wait_state_changed_.wait_until(signal_lock, interrupt_ready, [this, &command] {
                        return !wait_active_ || published_snapshot_.state != SessionState::running ||
                               !published_snapshot_.session_id.has_value() ||
                               *published_snapshot_.session_id != command.session_id || signal_control_ == nullptr;
                    });
                }
            }
            if (published_snapshot_.state == SessionState::running &&
                published_snapshot_.session_id.has_value() &&
                *published_snapshot_.session_id == command.session_id && signal_control_ != nullptr) {
                SessionReply reply;
                reply.snapshot = published_snapshot_;
                bool interrupt_requested = false;
                DWORD debug_break_error = ERROR_INVALID_STATE;
                if (published_snapshot_.process_id.has_value()) {
                    HANDLE process = OpenProcess(PROCESS_ALL_ACCESS, FALSE, *published_snapshot_.process_id);
                    if (process != nullptr) {
                        interrupt_requested = DebugBreakProcess(process) != FALSE;
                        if (!interrupt_requested) {
                            debug_break_error = GetLastError();
                        }
                        CloseHandle(process);
                    } else {
                        debug_break_error = GetLastError();
                    }
                }

                const HRESULT result = interrupt_requested ? S_OK : signal_control_->SetInterrupt(DEBUG_INTERRUPT_ACTIVE);
                if (FAILED(result)) {
                    reply.code = "dbgeng_error";
                    reply.message = "DebugBreakProcess failed with Win32 error " +
                                    std::to_string(debug_break_error) + "; SetInterrupt failed with " +
                                    hresult_text(result);
                } else {
                    reply.ok = true;
                    reply.action = "interrupt_requested";
                    reply.affected_session_id = command.session_id;
                }
                signal_lock.unlock();
                invoke_reply(reply_handler, std::move(reply));
                return;
            }
        }

        SessionReply immediate_reply;
        bool reply_immediately = false;
        {
            std::lock_guard lock(queue_mutex_);
            if (!accepting_) {
                immediate_reply.code = "host_shutting_down";
                immediate_reply.message = "the session worker is shutting down";
                reply_immediately = true;
            } else if (queue_.size() >= kMaximumPendingCommands) {
                immediate_reply.code = "session_queue_full";
                immediate_reply.message = "the session command queue is full";
                reply_immediately = true;
            } else {
                queue_.push_back(PendingCommand{std::move(command), std::move(reply_handler)});
            }
        }
        if (reply_immediately) {
            invoke_reply(reply_handler, std::move(immediate_reply));
            return;
        }
        queue_changed_.notify_one();
        wake_running_wait();
    }

    void shutdown() {
        {
            std::lock_guard lock(queue_mutex_);
            accepting_ = false;
            stop_requested_ = true;
        }
        queue_changed_.notify_one();
        wake_running_wait();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

private:
    struct PendingCommand {
        SessionCommand command;
        ReplyHandler reply_handler;
    };

    struct CommandOutcome {
        SessionReply reply;
        std::optional<SessionEvent> event;
    };

    void run() {
        const HRESULT com_result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(com_result)) {
            fail_worker("failed to initialize the session COM apartment: " + hresult_text(com_result));
            reject_pending_commands();
            return;
        }
        try {
            run_loop();
        } catch (const std::exception& error) {
            fail_worker(std::string("session worker failed: ") + error.what());
        } catch (...) {
            fail_worker("session worker failed with an unknown error");
        }
        cleanup_for_shutdown();
        reject_pending_commands();
        CoUninitialize();
    }

    void run_loop() {
        while (true) {
            std::optional<PendingCommand> pending;
            {
                std::unique_lock lock(queue_mutex_);
                if (!waits_for_debug_event()) {
                    queue_changed_.wait(lock, [this] { return stop_requested_ || !queue_.empty(); });
                }
                if (!queue_.empty()) {
                    pending.emplace(std::move(queue_.front()));
                    queue_.pop_front();
                } else if (stop_requested_) {
                    break;
                }
            }

            if (pending.has_value()) {
                CommandOutcome outcome = execute(pending->command);
                invoke_reply(pending->reply_handler, std::move(outcome.reply));
                if (outcome.event.has_value()) {
                    emit(std::move(*outcome.event));
                }
            }

            if (waits_for_debug_event()) {
                ULONG timeout = 0;
                {
                    std::unique_lock queue_lock(queue_mutex_);
                    if (stop_requested_) {
                        continue;
                    }
                    if (queue_.empty()) {
                        timeout = kDebugEventWaitTimeoutMilliseconds;
                        std::lock_guard signal_lock(signal_mutex_);
                        wait_active_ = true;
                        wait_started_ = std::chrono::steady_clock::now();
                        wait_state_changed_.notify_all();
                    }
                }
                poll_debug_event(timeout);
            }
        }
    }

    bool waits_for_debug_event() const {
        return snapshot_.state == SessionState::initializing || snapshot_.state == SessionState::running;
    }

    CommandOutcome execute(const SessionCommand& command) {
        switch (command.type) {
        case SessionCommandType::launch: return launch(command);
        case SessionCommandType::attach: return attach(command);
        case SessionCommandType::status:
            return CommandOutcome{success("status", snapshot_.session_id), std::nullopt};
        case SessionCommandType::continue_execution: return continue_execution(command);
        case SessionCommandType::interrupt: return interrupt(command);
        case SessionCommandType::detach: return end_session(command, "detach", DEBUG_END_ACTIVE_DETACH);
        case SessionCommandType::terminate: return end_session(command, "terminate", DEBUG_END_ACTIVE_TERMINATE);
        case SessionCommandType::close: return close(command);
        case SessionCommandType::breakpoint_add: return breakpoint_add(command);
        case SessionCommandType::breakpoint_list: return breakpoint_list(command);
        case SessionCommandType::breakpoint_enable: return breakpoint_set_enabled(command, true);
        case SessionCommandType::breakpoint_disable: return breakpoint_set_enabled(command, false);
        case SessionCommandType::breakpoint_remove: return breakpoint_remove(command);
        case SessionCommandType::registers_read: return registers_read(command);
        case SessionCommandType::step_into:
            return start_basic_step(command, StepKind::into, DEBUG_STATUS_STEP_INTO, "session.step_into", "step_into");
        case SessionCommandType::step_over:
            return start_basic_step(command, StepKind::over, DEBUG_STATUS_STEP_OVER, "session.step_over", "step_over");
        case SessionCommandType::step_out: return step_out(command);
        }
        return CommandOutcome{failure("internal_error", "unknown session command"), std::nullopt};
    }

    CommandOutcome launch(const SessionCommand& command) {
        if (snapshot_.state != SessionState::empty) {
            return CommandOutcome{failure("session_busy", "close the current session before launching another target"),
                                  std::nullopt};
        }
        const auto command_line = wide_from_utf8(command.command_line);
        const auto initial_directory = command.initial_directory.has_value()
                                           ? wide_from_utf8(*command.initial_directory)
                                           : std::optional<std::wstring>(std::wstring{});
        if (!command_line.has_value() || !initial_directory.has_value()) {
            return CommandOutcome{failure("invalid_encoding", "launch strings must be valid UTF-8"), std::nullopt};
        }

        std::string load_error;
        if (!engine_.load(load_error)) {
            return CommandOutcome{failure("backend_unavailable", load_error), std::nullopt};
        }

        DEBUG_CREATE_PROCESS_OPTIONS options{};
        options.CreateFlags = DEBUG_ONLY_THIS_PROCESS | CREATE_NO_WINDOW;
        std::wstring mutable_command_line = *command_line;
        const wchar_t* directory = command.initial_directory.has_value() ? initial_directory->c_str() : nullptr;
        const HRESULT result = engine_.client->CreateProcessAndAttach2Wide(
            0, mutable_command_line.data(), &options, sizeof(options), directory, nullptr, 0, DEBUG_ATTACH_DEFAULT);
        if (FAILED(result)) {
            engine_.client->EndSession(DEBUG_END_ACTIVE_TERMINATE);
            engine_.reset();
            return CommandOutcome{
                failure("dbgeng_error", "CreateProcessAndAttach2Wide failed with " + hresult_text(result)),
                std::nullopt};
        }
        begin_session(SessionKind::launch, std::nullopt);
        return CommandOutcome{success("launch", snapshot_.session_id), std::nullopt};
    }

    CommandOutcome attach(const SessionCommand& command) {
        if (snapshot_.state != SessionState::empty) {
            return CommandOutcome{failure("session_busy", "close the current session before attaching another target"),
                                  std::nullopt};
        }
        if (command.process_id == GetCurrentProcessId() || command.process_id == protected_process_id_) {
            return CommandOutcome{
                failure("invalid_target", "dbgeng-host cannot attach to its own processes"), std::nullopt};
        }

        std::string load_error;
        if (!engine_.load(load_error)) {
            return CommandOutcome{failure("backend_unavailable", load_error), std::nullopt};
        }
        const HRESULT result = engine_.client->AttachProcess(0, command.process_id, DEBUG_ATTACH_DEFAULT);
        if (FAILED(result)) {
            engine_.client->EndSession(DEBUG_END_ACTIVE_DETACH);
            engine_.reset();
            return CommandOutcome{failure("dbgeng_error", "AttachProcess failed with " + hresult_text(result)),
                                  std::nullopt};
        }
        begin_session(SessionKind::attach, command.process_id);
        return CommandOutcome{success("attach", snapshot_.session_id), std::nullopt};
    }

    void begin_session(SessionKind kind, std::optional<std::uint32_t> process_id) {
        user_breakpoint_ids_.clear();
        pending_step_.reset();
        snapshot_ = SessionSnapshot{};
        snapshot_.state = SessionState::initializing;
        snapshot_.kind = kind;
        snapshot_.session_id =
            "session-" + std::to_string(GetCurrentProcessId()) + '-' + std::to_string(++session_generation_);
        snapshot_.process_id = process_id;
        event_sequence_ = 0;
        isolation_options_pending_ = kind == SessionKind::attach;
        publish_state();
    }

    CommandOutcome continue_execution(const SessionCommand& command) {
        if (const auto invalid = validate_active_session(command.session_id); invalid.has_value()) {
            return CommandOutcome{std::move(*invalid), std::nullopt};
        }
        if (snapshot_.state != SessionState::stopped) {
            return CommandOutcome{failure("invalid_state", "session.continue requires a stopped session"),
                                  std::nullopt};
        }
        const HRESULT result = engine_.control->SetExecutionStatus(DEBUG_STATUS_GO);
        if (FAILED(result)) {
            return CommandOutcome{
                failure("dbgeng_error", "SetExecutionStatus failed with " + hresult_text(result)), std::nullopt};
        }
        snapshot_.state = SessionState::running;
        publish_state();
        return CommandOutcome{success("continue", snapshot_.session_id), std::nullopt};
    }

    CommandOutcome interrupt(const SessionCommand& command) {
        if (const auto invalid = validate_active_session(command.session_id); invalid.has_value()) {
            return CommandOutcome{std::move(*invalid), std::nullopt};
        }
        if (snapshot_.state != SessionState::running) {
            return CommandOutcome{failure("invalid_state", "session.interrupt requires a running session"),
                                  std::nullopt};
        }
        const HRESULT result = engine_.control->SetInterrupt(DEBUG_INTERRUPT_ACTIVE);
        if (FAILED(result)) {
            return CommandOutcome{failure("dbgeng_error", "SetInterrupt failed with " + hresult_text(result)),
                                  std::nullopt};
        }
        return CommandOutcome{success("interrupt_requested", snapshot_.session_id), std::nullopt};
    }

    CommandOutcome start_basic_step(const SessionCommand& command, StepKind kind, ULONG status,
                                    std::string_view method, std::string action) {
        if (const auto invalid = validate_stopped_session(command.session_id, method); invalid.has_value()) {
            return CommandOutcome{std::move(*invalid), std::nullopt};
        }
        if (const auto invalid = select_stopped_thread(); invalid.has_value()) {
            return CommandOutcome{std::move(*invalid), std::nullopt};
        }
        const HRESULT result = engine_.control->SetExecutionStatus(status);
        if (FAILED(result)) {
            return CommandOutcome{
                failure("dbgeng_error", "SetExecutionStatus failed with " + hresult_text(result)), std::nullopt};
        }
        pending_step_ = kind;
        snapshot_.state = SessionState::running;
        publish_state();
        return CommandOutcome{success(std::move(action), snapshot_.session_id), std::nullopt};
    }

    CommandOutcome step_out(const SessionCommand& command) {
        if (const auto invalid = validate_stopped_session(command.session_id, "session.step_out"); invalid.has_value()) {
            return CommandOutcome{std::move(*invalid), std::nullopt};
        }
        if (const auto invalid = select_stopped_thread(); invalid.has_value()) {
            return CommandOutcome{std::move(*invalid), std::nullopt};
        }

        ULONG64 return_offset = DEBUG_INVALID_OFFSET;
        HRESULT result = engine_.control->GetReturnOffset(&return_offset);
        if (FAILED(result) || return_offset == 0 || return_offset == DEBUG_INVALID_OFFSET) {
            return CommandOutcome{
                failure("step_not_available", "the current frame has no usable return offset"), std::nullopt};
        }

        IDebugBreakpoint2* breakpoint = nullptr;
        result = engine_.control->AddBreakpoint2(DEBUG_BREAKPOINT_CODE, DEBUG_ANY_ID, &breakpoint);
        if (FAILED(result) || breakpoint == nullptr) {
            if (breakpoint != nullptr) {
                const HRESULT cleanup_result = engine_.control->RemoveBreakpoint2(breakpoint);
                breakpoint = nullptr;
                if (FAILED(cleanup_result)) {
                    fail_active_session("failed to remove the internal step-out breakpoint after AddBreakpoint2: " +
                                        hresult_text(cleanup_result));
                }
            }
            return CommandOutcome{
                failure("dbgeng_error", "AddBreakpoint2 failed with " + hresult_text(result)), std::nullopt};
        }

        ULONG breakpoint_id = DEBUG_ANY_ID;
        result = breakpoint->SetOffset(return_offset);
        if (SUCCEEDED(result)) {
            result = breakpoint->AddFlags(
                DEBUG_BREAKPOINT_ADDER_ONLY | DEBUG_BREAKPOINT_ONE_SHOT | DEBUG_BREAKPOINT_ENABLED);
        }
        if (SUCCEEDED(result)) {
            result = breakpoint->GetId(&breakpoint_id);
        }
        if (FAILED(result)) {
            const HRESULT cleanup_result = engine_.control->RemoveBreakpoint2(breakpoint);
            breakpoint = nullptr;
            if (FAILED(cleanup_result)) {
                fail_active_session("failed to remove the internal step-out breakpoint after setup failure: " +
                                    hresult_text(cleanup_result));
            }
            return CommandOutcome{
                failure("dbgeng_error", "step-out breakpoint setup failed with " + hresult_text(result)),
                std::nullopt};
        }

        result = engine_.control->SetExecutionStatus(DEBUG_STATUS_GO);
        if (FAILED(result)) {
            const HRESULT cleanup_result = engine_.control->RemoveBreakpoint2(breakpoint);
            breakpoint = nullptr;
            if (FAILED(cleanup_result)) {
                fail_active_session("failed to remove the internal step-out breakpoint after SetExecutionStatus: " +
                                    hresult_text(cleanup_result));
            }
            return CommandOutcome{
                failure("dbgeng_error", "SetExecutionStatus failed with " + hresult_text(result)), std::nullopt};
        }

        release_interface(breakpoint);
        step_out_breakpoint_id_ = breakpoint_id;
        pending_step_ = StepKind::out;
        snapshot_.state = SessionState::running;
        publish_state();
        return CommandOutcome{success("step_out", snapshot_.session_id), std::nullopt};
    }

    std::optional<SessionReply> validate_stopped_session(const std::string& session_id,
                                                         std::string_view method) const {
        if (const auto invalid = validate_active_session(session_id); invalid.has_value()) {
            return invalid;
        }
        if (snapshot_.state != SessionState::stopped) {
            return failure("invalid_state", std::string(method) + " requires a stopped session");
        }
        return std::nullopt;
    }

    std::optional<SessionReply> select_stopped_thread() const {
        if (!snapshot_.last_stop.has_value() || !snapshot_.last_stop->engine_thread_id.has_value()) {
            return failure("invalid_state", "the stopped event has no current thread");
        }
        const HRESULT result = engine_.system_objects->SetCurrentThreadId(*snapshot_.last_stop->engine_thread_id);
        if (FAILED(result)) {
            return failure("dbgeng_error", "SetCurrentThreadId failed with " + hresult_text(result));
        }
        return std::nullopt;
    }

    bool read_register_details(ULONG index, const DEBUG_VALUE& value, RegisterDetails& details,
                               std::string& error) const {
        ULONG name_size = 0;
        DEBUG_REGISTER_DESCRIPTION description{};
        HRESULT result = engine_.registers->GetDescriptionWide(index, nullptr, 0, &name_size, &description);
        if (FAILED(result)) {
            error = "GetDescriptionWide failed with " + hresult_text(result);
            return false;
        }
        std::wstring name(name_size, L'\0');
        result = engine_.registers->GetDescriptionWide(index, name.data(), name_size, &name_size, &description);
        if (FAILED(result)) {
            error = "GetDescriptionWide failed with " + hresult_text(result);
            return false;
        }
        if (!name.empty() && name.back() == L'\0') {
            name.pop_back();
        }
        const auto encoded_name = utf8_from_wide(name);
        if (!encoded_name.has_value()) {
            error = "register name is not valid UTF-16";
            return false;
        }
        const auto format = debug_value_format(description.Type);
        if (!format.has_value()) {
            error = "register has an unsupported value type";
            return false;
        }
        details.index = index;
        details.name = *encoded_name;
        details.type = format->name;
        details.value = debug_value_hex(value, format->byte_count);
        return true;
    }

    CommandOutcome registers_read(const SessionCommand& command) {
        if (const auto invalid = validate_stopped_session(command.session_id, "session.registers.read"); invalid.has_value()) {
            return CommandOutcome{std::move(*invalid), std::nullopt};
        }
        if (const auto invalid = select_stopped_thread(); invalid.has_value()) {
            return CommandOutcome{std::move(*invalid), std::nullopt};
        }

        std::vector<RegisterDetails> registers;
        if (command.register_name.has_value()) {
            const auto name = wide_from_utf8(*command.register_name);
            if (!name.has_value()) {
                return CommandOutcome{failure("invalid_encoding", "register name must be valid UTF-8"), std::nullopt};
            }
            ULONG index = 0;
            const HRESULT index_result = engine_.registers->GetIndexByNameWide(name->c_str(), &index);
            if (FAILED(index_result)) {
                return CommandOutcome{failure("register_not_found", "register name was not found"), std::nullopt};
            }
            DEBUG_VALUE value{};
            const HRESULT value_result = engine_.registers->GetValue(index, &value);
            if (FAILED(value_result)) {
                return CommandOutcome{failure("dbgeng_error", "GetValue failed with " + hresult_text(value_result)),
                                      std::nullopt};
            }
            RegisterDetails details;
            std::string error;
            if (!read_register_details(index, value, details, error)) {
                return CommandOutcome{failure("dbgeng_error", std::move(error)), std::nullopt};
            }
            registers.push_back(std::move(details));
        } else {
            ULONG count = 0;
            const HRESULT count_result = engine_.registers->GetNumberRegisters(&count);
            if (FAILED(count_result)) {
                return CommandOutcome{failure("dbgeng_error", "GetNumberRegisters failed with " + hresult_text(count_result)),
                                      std::nullopt};
            }
            std::vector<ULONG> indices(count);
            std::iota(indices.begin(), indices.end(), 0);
            std::vector<DEBUG_VALUE> values(count);
            const HRESULT values_result = engine_.registers->GetValues(count, indices.data(), 0, values.data());
            if (FAILED(values_result)) {
                return CommandOutcome{failure("dbgeng_error", "GetValues failed with " + hresult_text(values_result)),
                                      std::nullopt};
            }
            registers.reserve(count);
            for (ULONG index = 0; index < count; ++index) {
                RegisterDetails details;
                std::string error;
                if (!read_register_details(indices[index], values[index], details, error)) {
                    return CommandOutcome{failure("dbgeng_error", std::move(error)), std::nullopt};
                }
                registers.push_back(std::move(details));
            }
        }
        SessionReply reply = success("registers_read", snapshot_.session_id);
        reply.registers = std::move(registers);
        return CommandOutcome{std::move(reply), std::nullopt};
    }

    bool read_breakpoint_details(IDebugBreakpoint2* breakpoint, BreakpointDetails& details, std::string& error) const {
        DEBUG_BREAKPOINT_PARAMETERS parameters{};
        HRESULT result = breakpoint->GetParameters(&parameters);
        if (FAILED(result)) {
            error = "GetParameters failed with " + hresult_text(result);
            return false;
        }

        ULONG expression_size = 0;
        result = breakpoint->GetOffsetExpressionWide(nullptr, 0, &expression_size);
        if (FAILED(result)) {
            error = "GetOffsetExpressionWide failed with " + hresult_text(result);
            return false;
        }
        std::wstring expression(expression_size, L'\0');
        result = breakpoint->GetOffsetExpressionWide(expression.data(), expression_size, &expression_size);
        if (FAILED(result)) {
            error = "GetOffsetExpressionWide failed with " + hresult_text(result);
            return false;
        }
        if (!expression.empty() && expression.back() == L'\0') {
            expression.pop_back();
        }
        const auto encoded = utf8_from_wide(expression);
        if (!encoded.has_value()) {
            error = "breakpoint expression is not valid UTF-16";
            return false;
        }

        details.id = parameters.Id;
        details.expression = *encoded;
        details.enabled = (parameters.Flags & DEBUG_BREAKPOINT_ENABLED) != 0;
        details.deferred = (parameters.Flags & DEBUG_BREAKPOINT_DEFERRED) != 0;
        details.offset = details.deferred || parameters.Offset == DEBUG_INVALID_OFFSET
                             ? std::nullopt
                             : std::optional<std::uint64_t>(parameters.Offset);
        return true;
    }

    CommandOutcome breakpoint_add(const SessionCommand& command) {
        if (const auto invalid = validate_stopped_session(command.session_id, "session.breakpoint.add"); invalid.has_value()) {
            return CommandOutcome{std::move(*invalid), std::nullopt};
        }
        if (command.breakpoint_expression.empty() ||
            command.breakpoint_expression.size() > kMaximumBreakpointExpressionBytes) {
            return CommandOutcome{failure("invalid_breakpoint", "breakpoint expression is invalid"), std::nullopt};
        }
        if (user_breakpoint_ids_.size() >= kMaximumUserBreakpoints) {
            return CommandOutcome{failure("breakpoint_limit", "maximum user breakpoint count exceeded"), std::nullopt};
        }
        const auto expression = wide_from_utf8(command.breakpoint_expression);
        if (!expression.has_value()) {
            return CommandOutcome{failure("invalid_encoding", "breakpoint expression must be valid UTF-8"), std::nullopt};
        }

        IDebugBreakpoint2* breakpoint = nullptr;
        HRESULT result = engine_.control->AddBreakpoint2(DEBUG_BREAKPOINT_CODE, DEBUG_ANY_ID, &breakpoint);
        if (FAILED(result) || breakpoint == nullptr) {
            return CommandOutcome{failure("dbgeng_error", "AddBreakpoint2 failed with " + hresult_text(result)),
                                  std::nullopt};
        }
        const auto rollback = [this, &breakpoint](std::string_view context) {
            detail::rollback_breakpoint_or_fail_session(
                breakpoint,
                [this](IDebugBreakpoint2* candidate) {
                    return engine_.control->RemoveBreakpoint2(candidate);
                },
                [this, context](HRESULT cleanup_result) {
                    fail_active_session("failed to remove the user breakpoint " + std::string(context) + ": " +
                                        hresult_text(cleanup_result));
                });
        };
        result = breakpoint->SetOffsetExpressionWide(expression->c_str());
        if (FAILED(result)) {
            rollback("after SetOffsetExpressionWide failure");
            return CommandOutcome{failure("dbgeng_error", "SetOffsetExpressionWide failed with " + hresult_text(result)),
                                  std::nullopt};
        }
        result = breakpoint->AddFlags(DEBUG_BREAKPOINT_ENABLED);
        if (FAILED(result)) {
            rollback("after AddFlags failure");
            return CommandOutcome{failure("dbgeng_error", "AddFlags failed with " + hresult_text(result)), std::nullopt};
        }
        ULONG id = 0;
        result = breakpoint->GetId(&id);
        if (FAILED(result)) {
            rollback("after GetId failure");
            return CommandOutcome{failure("dbgeng_error", "GetId failed with " + hresult_text(result)), std::nullopt};
        }
        BreakpointDetails details;
        std::string error;
        if (!read_breakpoint_details(breakpoint, details, error)) {
            rollback("after breakpoint readback failure");
            return CommandOutcome{failure("dbgeng_error", std::move(error)), std::nullopt};
        }
        release_interface(breakpoint);
        user_breakpoint_ids_.insert(id);
        SessionReply reply = success("breakpoint_add", snapshot_.session_id);
        reply.breakpoint = std::move(details);
        return CommandOutcome{std::move(reply), std::nullopt};
    }

    CommandOutcome breakpoint_list(const SessionCommand& command) {
        if (const auto invalid = validate_stopped_session(command.session_id, "session.breakpoint.list"); invalid.has_value()) {
            return CommandOutcome{std::move(*invalid), std::nullopt};
        }
        std::vector<BreakpointDetails> breakpoints;
        breakpoints.reserve(user_breakpoint_ids_.size());
        for (const std::uint32_t id : user_breakpoint_ids_) {
            IDebugBreakpoint2* breakpoint = nullptr;
            const HRESULT result = engine_.control->GetBreakpointById2(id, &breakpoint);
            if (FAILED(result) || breakpoint == nullptr) {
                return CommandOutcome{failure("dbgeng_error", "GetBreakpointById2 failed with " + hresult_text(result)),
                                      std::nullopt};
            }
            BreakpointDetails details;
            std::string error;
            const bool read = read_breakpoint_details(breakpoint, details, error);
            release_interface(breakpoint);
            if (!read) {
                return CommandOutcome{failure("dbgeng_error", std::move(error)), std::nullopt};
            }
            breakpoints.push_back(std::move(details));
        }
        SessionReply reply = success("breakpoint_list", snapshot_.session_id);
        reply.breakpoints = std::move(breakpoints);
        return CommandOutcome{std::move(reply), std::nullopt};
    }

    CommandOutcome breakpoint_set_enabled(const SessionCommand& command, bool enabled) {
        const std::string_view method = enabled ? "session.breakpoint.enable" : "session.breakpoint.disable";
        if (const auto invalid = validate_stopped_session(command.session_id, method); invalid.has_value()) {
            return CommandOutcome{std::move(*invalid), std::nullopt};
        }
        if (!command.breakpoint_id.has_value() || !user_breakpoint_ids_.contains(*command.breakpoint_id)) {
            return CommandOutcome{failure("breakpoint_not_found", "breakpoint_id is not owned by this session"), std::nullopt};
        }
        IDebugBreakpoint2* breakpoint = nullptr;
        HRESULT result = engine_.control->GetBreakpointById2(*command.breakpoint_id, &breakpoint);
        if (FAILED(result) || breakpoint == nullptr) {
            return CommandOutcome{failure("dbgeng_error", "GetBreakpointById2 failed with " + hresult_text(result)),
                                  std::nullopt};
        }
        result = enabled ? breakpoint->AddFlags(DEBUG_BREAKPOINT_ENABLED)
                         : breakpoint->RemoveFlags(DEBUG_BREAKPOINT_ENABLED);
        if (FAILED(result)) {
            release_interface(breakpoint);
            return CommandOutcome{failure("dbgeng_error", std::string(enabled ? "AddFlags" : "RemoveFlags") +
                                                         " failed with " + hresult_text(result)),
                                  std::nullopt};
        }
        BreakpointDetails details;
        std::string error;
        const bool read = read_breakpoint_details(breakpoint, details, error);
        release_interface(breakpoint);
        if (!read) {
            return CommandOutcome{failure("dbgeng_error", std::move(error)), std::nullopt};
        }
        SessionReply reply = success(enabled ? "breakpoint_enable" : "breakpoint_disable", snapshot_.session_id);
        reply.breakpoint = std::move(details);
        return CommandOutcome{std::move(reply), std::nullopt};
    }

    CommandOutcome breakpoint_remove(const SessionCommand& command) {
        if (const auto invalid = validate_stopped_session(command.session_id, "session.breakpoint.remove"); invalid.has_value()) {
            return CommandOutcome{std::move(*invalid), std::nullopt};
        }
        if (!command.breakpoint_id.has_value() || !user_breakpoint_ids_.contains(*command.breakpoint_id)) {
            return CommandOutcome{failure("breakpoint_not_found", "breakpoint_id is not owned by this session"), std::nullopt};
        }
        IDebugBreakpoint2* breakpoint = nullptr;
        HRESULT result = engine_.control->GetBreakpointById2(*command.breakpoint_id, &breakpoint);
        if (FAILED(result) || breakpoint == nullptr) {
            return CommandOutcome{failure("dbgeng_error", "GetBreakpointById2 failed with " + hresult_text(result)),
                                  std::nullopt};
        }
        result = engine_.control->RemoveBreakpoint2(breakpoint);
        breakpoint = nullptr;
        if (FAILED(result)) {
            return CommandOutcome{failure("dbgeng_error", "RemoveBreakpoint2 failed with " + hresult_text(result)),
                                  std::nullopt};
        }
        const std::uint32_t id = *command.breakpoint_id;
        user_breakpoint_ids_.erase(id);
        SessionReply reply = success("breakpoint_remove", snapshot_.session_id);
        reply.breakpoint_id = id;
        return CommandOutcome{std::move(reply), std::nullopt};
    }

    CommandOutcome close(const SessionCommand& command) {
        if (snapshot_.state == SessionState::empty) {
            return CommandOutcome{failure("session_not_found", "there is no session to close"), std::nullopt};
        }
        if (!matches_session(command.session_id)) {
            return CommandOutcome{failure("session_mismatch", "session_id does not match the active session"),
                                  std::nullopt};
        }
        if (!engine_.loaded()) {
            return reset_session("close", S_OK);
        }
        const ULONG end_flag = snapshot_.kind == SessionKind::launch ? DEBUG_END_ACTIVE_TERMINATE
                                                                     : DEBUG_END_ACTIVE_DETACH;
        return end_session(command, "close", end_flag);
    }

    CommandOutcome end_session(const SessionCommand& command, std::string action, ULONG end_flag) {
        if (const auto invalid = validate_active_session(command.session_id); invalid.has_value()) {
            return CommandOutcome{std::move(*invalid), std::nullopt};
        }
        const HRESULT result = end_engine(end_flag);
        return reset_session(std::move(action), result);
    }

    CommandOutcome reset_session(std::string action, HRESULT cleanup_result) {
        const std::string session_id = snapshot_.session_id.value_or("");
        user_breakpoint_ids_.clear();
        pending_step_.reset();
        snapshot_ = SessionSnapshot{};
        isolation_options_pending_ = false;
        clear_engine_and_publish();

        SessionEvent event;
        event.name = "session.closed";
        event.sequence = ++event_sequence_;
        event.session_id = session_id;
        event.action = action;
        event.snapshot = snapshot_;

        SessionReply reply;
        if (FAILED(cleanup_result)) {
            reply = failure("cleanup_failed", "DbgEng cleanup failed with " + hresult_text(cleanup_result));
            event.message = reply.message;
        } else {
            reply = success(action, session_id);
        }
        reply.affected_session_id = session_id;
        return CommandOutcome{std::move(reply), std::move(event)};
    }

    std::optional<SessionReply> validate_active_session(const std::string& session_id) const {
        if (snapshot_.state == SessionState::empty) {
            return failure("session_not_found", "there is no active session");
        }
        if (!matches_session(session_id)) {
            return failure("session_mismatch", "session_id does not match the active session");
        }
        if (snapshot_.state == SessionState::exited || snapshot_.state == SessionState::failed) {
            return failure("invalid_state", "use session.close for a completed session");
        }
        if (!engine_.loaded()) {
            return failure("invalid_state", "the session has no active DbgEng engine");
        }
        return std::nullopt;
    }

    bool matches_session(const std::string& session_id) const {
        return snapshot_.session_id.has_value() && *snapshot_.session_id == session_id;
    }

    void poll_debug_event(ULONG timeout) {
        const HRESULT result = engine_.control->WaitForEvent(DEBUG_WAIT_DEFAULT, timeout);
        {
            std::lock_guard signal_lock(signal_mutex_);
            wait_active_ = false;
            wait_state_changed_.notify_all();
        }
        if (result == S_FALSE) {
            return;
        }
        if (result == E_PENDING) {
            return;
        }
        if (FAILED(result)) {
            fail_active_session("WaitForEvent failed with " + hresult_text(result));
            return;
        }
        process_last_event();
    }

    void process_last_event() {
        if (isolation_options_pending_) {
            const HRESULT options_result = engine_.client->AddProcessOptions(DEBUG_PROCESS_DETACH_ON_EXIT);
            if (FAILED(options_result)) {
                fail_active_session("failed to apply detach-on-exit isolation: " + hresult_text(options_result));
                return;
            }
            isolation_options_pending_ = false;
        }

        ULONG event_type = 0;
        ULONG engine_process_id = 0;
        ULONG engine_thread_id = 0;
        ULONG extra_used = 0;
        std::array<std::byte, 1024> extra{};
        const HRESULT result = engine_.control->GetLastEventInformation(
            &event_type, &engine_process_id, &engine_thread_id, extra.data(), static_cast<ULONG>(extra.size()),
            &extra_used, nullptr, 0, nullptr);
        if (FAILED(result)) {
            fail_active_session("GetLastEventInformation failed with " + hresult_text(result));
            return;
        }
        if (event_type == 0 &&
            type_zero_event_route(pending_step_, std::nullopt) == TypeZeroEventRoute::query_execution_status) {
            ULONG execution_status = 0;
            const HRESULT status_result = engine_.control->GetExecutionStatus(&execution_status);
            if (FAILED(status_result)) {
                fail_active_session("GetExecutionStatus failed with " + hresult_text(status_result));
                return;
            }
            if (type_zero_event_route(pending_step_, execution_status == DEBUG_STATUS_BREAK) !=
                TypeZeroEventRoute::complete_step) {
                return;
            }

            StopDetails stop;
            if (snapshot_.last_stop.has_value()) {
                stop.process_id = snapshot_.last_stop->process_id;
                stop.engine_process_id = snapshot_.last_stop->engine_process_id;
                stop.engine_thread_id = snapshot_.last_stop->engine_thread_id;
            } else {
                stop.process_id = snapshot_.process_id;
            }
            stop.reason = "step";
            stop.step_kind = *pending_step_;
            pending_step_.reset();

            snapshot_.state = SessionState::stopped;
            snapshot_.last_stop = stop;
            clear_interrupt_and_publish_state();

            SessionEvent event;
            event.name = "session.stopped";
            event.sequence = ++event_sequence_;
            event.session_id = snapshot_.session_id.value_or("");
            event.snapshot = snapshot_;
            event.stop = std::move(stop);
            emit(std::move(event));
            return;
        }

        ULONG system_process_id = 0;
        if (SUCCEEDED(engine_.system_objects->GetCurrentProcessSystemId(&system_process_id))) {
            snapshot_.process_id = system_process_id;
        }

        if (event_type == DEBUG_EVENT_EXIT_PROCESS) {
            ULONG exit_code = 0;
            if (const auto information =
                    read_event_information<DEBUG_LAST_EVENT_INFO_EXIT_PROCESS>(extra, extra_used);
                information.has_value()) {
                exit_code = information->ExitCode;
            } else {
                engine_.client->GetExitCode(&exit_code);
            }
            snapshot_.state = SessionState::exited;
            snapshot_.exit_code = exit_code;
            snapshot_.last_stop.reset();
            user_breakpoint_ids_.clear();
            pending_step_.reset();

            SessionEvent event;
            event.name = "session.exited";
            event.sequence = ++event_sequence_;
            event.session_id = snapshot_.session_id.value_or("");
            event.snapshot = snapshot_;
            end_engine(DEBUG_END_PASSIVE);
            publish_state();
            emit(std::move(event));
            return;
        }

        StopDetails stop;
        stop.reason = event_reason(event_type);
        stop.process_id = snapshot_.process_id;
        stop.engine_process_id = engine_process_id;
        stop.engine_thread_id = engine_thread_id;

        if (event_type == DEBUG_EVENT_BREAKPOINT) {
            const auto information = read_event_information<DEBUG_LAST_EVENT_INFO_BREAKPOINT>(extra, extra_used);
            if (information.has_value()) {
                stop.breakpoint_id = information->Id;
            }
        } else if (event_type == DEBUG_EVENT_EXCEPTION) {
            const auto exception = read_event_information<DEBUG_LAST_EVENT_INFO_EXCEPTION>(extra, extra_used);
            if (exception.has_value()) {
                stop.exception_code_value = exception->ExceptionRecord.ExceptionCode;
                stop.exception_address = exception->ExceptionRecord.ExceptionAddress;
                stop.first_chance = exception->FirstChance != 0;
            }
            if (exception.has_value() && exception->ExceptionRecord.ExceptionCode == EXCEPTION_BREAKPOINT) {
                stop.reason = "breakpoint";
            }
        } else if (event_type == DEBUG_EVENT_SYSTEM_ERROR) {
            const auto information = read_event_information<DEBUG_LAST_EVENT_INFO_SYSTEM_ERROR>(extra, extra_used);
            if (information.has_value()) {
                stop.system_error = information->Error;
            }
        }

        if (!finish_pending_step(event_type, stop)) {
            return;
        }

        snapshot_.state = SessionState::stopped;
        snapshot_.last_stop = stop;
        clear_interrupt_and_publish_state();

        SessionEvent event;
        event.name = "session.stopped";
        event.sequence = ++event_sequence_;
        event.session_id = snapshot_.session_id.value_or("");
        event.snapshot = snapshot_;
        event.stop = std::move(stop);
        emit(std::move(event));
    }

    bool finish_pending_step(ULONG event_type, StopDetails& stop) {
        if (!pending_step_.has_value()) {
            return true;
        }

        const StepKind completed = *pending_step_;
        if (completed != StepKind::out) {
            pending_step_.reset();
            if ((completed == StepKind::into || completed == StepKind::over) &&
                event_type == DEBUG_EVENT_EXCEPTION && stop.exception_code_value == EXCEPTION_SINGLE_STEP) {
                stop.reason = "step";
                stop.step_kind = completed;
            }
            return true;
        }

        const bool internal_breakpoint_hit = event_type == DEBUG_EVENT_BREAKPOINT &&
                                             step_out_breakpoint_id_.has_value() &&
                                             stop.breakpoint_id == step_out_breakpoint_id_;
        if (!internal_breakpoint_hit) {
            IDebugBreakpoint2* breakpoint = nullptr;
            const HRESULT lookup_result = engine_.control->GetBreakpointById2(*step_out_breakpoint_id_, &breakpoint);
            if (FAILED(lookup_result) || breakpoint == nullptr) {
                clear_step_out_tracking();
                fail_active_session("failed to find the internal step-out breakpoint: " +
                                    hresult_text(lookup_result));
                return false;
            }
            const HRESULT cleanup_result = engine_.control->RemoveBreakpoint2(breakpoint);
            breakpoint = nullptr;
            clear_step_out_tracking();
            if (FAILED(cleanup_result)) {
                fail_active_session("failed to remove the internal step-out breakpoint: " +
                                    hresult_text(cleanup_result));
                return false;
            }
            return true;
        }

        clear_step_out_tracking();
        stop.reason = "step";
        stop.step_kind = StepKind::out;
        stop.breakpoint_id.reset();
        return true;
    }

    void clear_step_out_tracking() {
        step_out_breakpoint_id_.reset();
        if (pending_step_ == StepKind::out) {
            pending_step_.reset();
        }
    }

    void fail_active_session(std::string message) {
        const SessionKind kind = snapshot_.kind;
        if (engine_.loaded()) {
            const ULONG end_flag = kind == SessionKind::launch ? DEBUG_END_ACTIVE_TERMINATE
                                                               : DEBUG_END_ACTIVE_DETACH;
            end_engine(end_flag);
        }
        snapshot_.state = SessionState::failed;
        isolation_options_pending_ = false;
        user_breakpoint_ids_.clear();
        pending_step_.reset();
        publish_state();

        SessionEvent event;
        event.name = "session.error";
        event.sequence = ++event_sequence_;
        event.session_id = snapshot_.session_id.value_or("");
        event.message = std::move(message);
        event.snapshot = snapshot_;
        emit(std::move(event));
    }

    void cleanup_for_shutdown() {
        user_breakpoint_ids_.clear();
        pending_step_.reset();
        if (snapshot_.state == SessionState::empty) {
            if (engine_.loaded()) {
                clear_engine_and_publish();
            }
            return;
        }
        const std::string session_id = snapshot_.session_id.value_or("");
        std::string action = "close";
        HRESULT result = S_OK;
        if (engine_.loaded()) {
            const ULONG end_flag = snapshot_.kind == SessionKind::launch ? DEBUG_END_ACTIVE_TERMINATE
                                                                         : DEBUG_END_ACTIVE_DETACH;
            action = snapshot_.kind == SessionKind::launch ? "terminate" : "detach";
            result = end_engine(end_flag);
        }
        snapshot_ = SessionSnapshot{};
        isolation_options_pending_ = false;
        user_breakpoint_ids_.clear();
        publish_state();

        SessionEvent event;
        event.name = "session.closed";
        event.sequence = ++event_sequence_;
        event.session_id = session_id;
        event.action = "host_shutdown_" + action;
        if (FAILED(result)) {
            event.message = "DbgEng cleanup failed with " + hresult_text(result);
        }
        event.snapshot = snapshot_;
        emit(std::move(event));
    }

    void fail_worker(const std::string& message) {
        {
            std::lock_guard lock(queue_mutex_);
            accepting_ = false;
            stop_requested_ = true;
        }
        if (snapshot_.state != SessionState::empty) {
            fail_active_session(message);
        }
    }

    void reject_pending_commands() {
        std::deque<PendingCommand> pending;
        {
            std::lock_guard lock(queue_mutex_);
            pending.swap(queue_);
        }
        for (auto& command : pending) {
            invoke_reply(command.reply_handler, failure("session_worker_stopped", "the session worker stopped"));
        }
    }

    SessionReply success(std::string action, std::optional<std::string> affected_session_id = std::nullopt) const {
        SessionReply reply;
        reply.ok = true;
        reply.action = std::move(action);
        reply.affected_session_id = std::move(affected_session_id);
        reply.snapshot = snapshot_;
        return reply;
    }

    SessionReply failure(std::string code, std::string message) const {
        SessionReply reply;
        reply.code = std::move(code);
        reply.message = std::move(message);
        reply.snapshot = snapshot_;
        return reply;
    }

    HRESULT end_engine(ULONG end_flag) {
        std::lock_guard signal_lock(signal_mutex_);
        signal_control_ = nullptr;
        wait_active_ = false;
        HRESULT result = S_OK;
        if (engine_.loaded()) {
            if (end_flag == DEBUG_END_ACTIVE_DETACH) {
                result = engine_.client->DetachProcesses();
                if (SUCCEEDED(result)) {
                    result = engine_.client->EndSession(DEBUG_END_PASSIVE);
                } else {
                    result = engine_.client->EndSession(DEBUG_END_ACTIVE_DETACH);
                }
            } else {
                result = engine_.client->EndSession(end_flag);
            }
            clear_step_out_tracking();
            engine_.reset();
        }
        published_snapshot_ = snapshot_;
        wait_state_changed_.notify_all();
        return result;
    }

    void clear_engine_and_publish() {
        std::lock_guard signal_lock(signal_mutex_);
        signal_control_ = nullptr;
        wait_active_ = false;
        clear_step_out_tracking();
        engine_.reset();
        published_snapshot_ = snapshot_;
        wait_state_changed_.notify_all();
    }

    void publish_state() {
        std::lock_guard signal_lock(signal_mutex_);
        published_snapshot_ = snapshot_;
        signal_control_ = engine_.loaded() ? engine_.signal_control : nullptr;
        wait_state_changed_.notify_all();
    }

    void clear_interrupt_and_publish_state() {
        std::lock_guard signal_lock(signal_mutex_);
        if (engine_.loaded()) {
            engine_.control->GetInterrupt();
        }
        published_snapshot_ = snapshot_;
        signal_control_ = engine_.loaded() ? engine_.signal_control : nullptr;
        wait_state_changed_.notify_all();
    }

    void wake_running_wait() {
        std::lock_guard signal_lock(signal_mutex_);
        if (published_snapshot_.state == SessionState::running && signal_control_ != nullptr && wait_active_) {
            signal_control_->SetInterrupt(DEBUG_INTERRUPT_EXIT);
        }
    }

    void emit(SessionEvent event) const {
        if (!event_handler_) {
            return;
        }
        try {
            event_handler_(std::move(event));
        } catch (...) {
        }
    }

    static void invoke_reply(const ReplyHandler& handler, SessionReply reply) {
        if (!handler) {
            return;
        }
        try {
            handler(std::move(reply));
        } catch (...) {
        }
    }

    EventHandler event_handler_;
    std::uint32_t protected_process_id_ = 0;
    mutable std::mutex queue_mutex_;
    std::condition_variable queue_changed_;
    std::deque<PendingCommand> queue_;
    bool accepting_ = true;
    bool stop_requested_ = false;
    std::thread worker_;

    std::mutex signal_mutex_;
    std::condition_variable wait_state_changed_;
    IDebugControl* signal_control_ = nullptr;
    SessionSnapshot published_snapshot_;
    bool wait_active_ = false;
    std::chrono::steady_clock::time_point wait_started_{};

    Engine engine_;
    SessionSnapshot snapshot_;
    std::set<std::uint32_t> user_breakpoint_ids_;
    std::optional<StepKind> pending_step_;
    std::optional<std::uint32_t> step_out_breakpoint_id_;
    std::uint64_t session_generation_ = 0;
    std::uint64_t event_sequence_ = 0;
    bool isolation_options_pending_ = false;
};

DebugSession::DebugSession(EventHandler event_handler, std::uint32_t protected_process_id)
    : impl_(std::make_unique<Impl>(std::move(event_handler), protected_process_id)) {}

DebugSession::~DebugSession() = default;

void DebugSession::submit(SessionCommand command, ReplyHandler reply_handler) {
    impl_->submit(std::move(command), std::move(reply_handler));
}

void DebugSession::shutdown() {
    impl_->shutdown();
}

}  // namespace dbgeng_cli
