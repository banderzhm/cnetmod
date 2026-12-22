/// cnetmod.protocol.openai:agent — Tool-calling agent state machine

module;

#include <cnetmod/config.hpp>

export module cnetmod.protocol.openai:agent;

import std;
import cnetmod.coro.task;
import cnetmod.io.io_context;
import :foundation;
import :tool_contracts;
import :messages;
import :chat;
import :run;
import :model;
import :memory;
import :tools;
import :tool_search;

namespace cnetmod::openai {

export enum class tool_error_action
{
    return_to_model,
    fail_invocation
};

export struct tool_error_resolution
{
    tool_error_action action = tool_error_action::return_to_model;
    std::string message;
};

export using tool_error_handler = std::function<task<tool_error_resolution>(
    const tool_call& call, const tool_error& error,
    const run_config& config)>;

/// Limits for detecting a tool loop without treating legitimate retries as
/// success. Thresholds follow OpenHands' stuck detector defaults.
export struct agent_loop_guard_options
{
    /// Number of identical successful action/observation pairs that stop a run.
    std::size_t repeated_action_observation = 4;
    /// Number of identical failing actions that stop a run. One nudge is sent
    /// when the streak first reaches this value.
    std::size_t repeated_action_error = 3;
    /// Number of alternating action/observation pairs that stop a run.
    std::size_t alternating_action_observation = 6;
};

/**
 * Observable lifecycle of one tool call. Applications use this signal for
 * progress UI and audit streams without parsing model prose or retaining the
 * hidden reasoning state.
 */
export enum class agent_tool_event_phase
{
    started,
    completed
};

/**
 * One tool lifecycle event. `sequence` is one-based across the whole agent run;
 * `iteration` identifies the model turn that requested the tool.
 */
export struct agent_tool_event
{
    agent_tool_event_phase phase = agent_tool_event_phase::started;
    std::size_t iteration = 0;
    std::size_t sequence = 0;
    tool_call call;
    std::string observation;
    bool successful = false;
};

/**
 * Receives every tool start and completion in model order. Returning false
 * stops the agent before the next tool side effect or model turn.
 */
export using agent_tool_event_handler = std::function<task<bool>(
    const agent_tool_event&, const run_config&)>;

export struct agent_options
{
    std::size_t max_iterations = 8;
    bool continue_on_tool_error = true;
    bool return_intermediate_steps = true;
    std::string system_prompt;
    tool_error_handler handle_tool_error;
    agent_loop_guard_options loop_guard;
    agent_tool_event_handler on_tool_event;
};

export struct agent_step
{
    tool_call call;
    std::string observation;
    bool successful = false;
};

export struct agent_result
{
    message output;
    std::vector<agent_step> intermediate_steps;
    std::vector<message> transcript;
    usage token_usage;
    std::size_t iterations = 0;
};

/// State pattern: model -> zero or more tool commands -> final answer.
export class agent_executor
{
public:
    agent_executor(chat_model& model, tool_registry& tools,
        chat_memory* memory = nullptr, agent_options options = {});
    agent_executor(chat_model& model, tool_provider& provider,
        chat_memory* memory = nullptr, agent_options options = {});
    agent_executor(chat_model& model, tool_registry& tools,
        tool_provider& provider, chat_memory* memory = nullptr,
        agent_options options = {});

    auto invoke(std::string input, chat_request defaults = {},
        const run_config& config = {})
        -> task<std::expected<agent_result, std::string>>;
    auto invoke(std::vector<message> input, chat_request defaults = {},
        const run_config& config = {})
        -> task<std::expected<agent_result, std::string>>;
    auto stream(std::string input, chat_model::stream_handler handler,
        chat_request defaults = {}, const run_config& config = {})
        -> task<std::expected<agent_result, std::string>>;
    auto stream(std::vector<message> input, chat_model::stream_handler handler,
        chat_request defaults = {}, const run_config& config = {})
        -> task<std::expected<agent_result, std::string>>;
    auto with_tool_search(tool_search_strategy& strategy,
        std::string command_name = "find_tools") -> agent_executor&;
    auto with_parallel_tool_execution(io_context& context) noexcept
        -> agent_executor&;

private:
    auto execute(std::vector<message> input,
        chat_model::stream_handler stream_handler, chat_request defaults,
        const run_config& config)
        -> task<std::expected<agent_result, std::string>>;

    chat_model& model_;
    tool_registry* tools_ = nullptr;
    tool_provider* provider_ = nullptr;
    tool_search_strategy* tool_search_ = nullptr;
    std::string tool_search_command_ = "find_tools";
    io_context* parallel_context_ = nullptr;
    chat_memory* memory_;
    agent_options options_;
};

} // namespace cnetmod::openai
