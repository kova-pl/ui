#pragma once

#include "kova/view_backend/view_hir.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace kova::ui {

struct ChangeMeta;
using CommandScope = uint64_t;
using CommandRegistration = uint64_t;

struct CommandState {
    bool enabled = true;
    view_backend::AgentPolicy policy = view_backend::AgentPolicy::Allow;
    std::string confirmation_prompt;
    bool operator==(const CommandState&) const = default;
};

struct CommandSpec {
    std::string id;
    std::string label;
    std::string shortcut;
    CommandScope scope = 0; // Global.
    // Pure live-state read shared by the human surfaces and the agent bridge.
    std::function<CommandState()> read;
    // Enter the human controller synchronously on the calling UI thread.
    std::function<bool(const ChangeMeta&)> invoke;
};

struct CommandInfo {
    CommandRegistration registration;
    std::string id;
    std::string label;
    std::string shortcut;
    CommandState state;
};

class CommandRegistry {
public:
    CommandRegistration add(CommandSpec command);
    bool remove(CommandRegistration registration);
    // From the root scope to the scope currently holding human focus.
    void set_focus_path(std::span<const CommandScope> path);

    [[nodiscard]] std::optional<CommandInfo> active(CommandRegistration registration) const;
    [[nodiscard]] std::vector<CommandInfo> search(std::string_view text = {}) const;
    // Serialize the live check and controller entry with focus changes.
    // Run on the controller thread and return before waiting for a commit.
    template <class Fn>
    decltype(auto) with_active_command(CommandRegistration registration, Fn&& fn) const {
        const std::lock_guard dispatch_lock(dispatch_mutex_);
        return std::invoke(std::forward<Fn>(fn), active(registration));
    }
    bool dispatch_shortcut(std::string_view shortcut);
    [[nodiscard]] bool palette_open() const;
    void close_palette();
    bool invoke_palette(CommandRegistration registration);

private:
    struct Candidate {
        CommandRegistration registration;
        std::shared_ptr<const CommandSpec> command;
        size_t depth;
    };

    [[nodiscard]] std::vector<Candidate> candidates() const;
    [[nodiscard]] std::optional<Candidate> candidate(CommandRegistration registration) const;
    [[nodiscard]] std::optional<size_t> depth(CommandScope scope) const;
    static std::optional<CommandInfo> read(const Candidate& candidate);
    bool invoke(CommandRegistration registration, const ChangeMeta& change);

    mutable std::mutex mutex_;
    mutable std::recursive_mutex dispatch_mutex_;
    std::map<CommandRegistration, std::shared_ptr<const CommandSpec>> commands_;
    std::vector<CommandScope> focus_path_;
    CommandRegistration next_registration_ = 1;
    bool palette_open_ = false;
};

} // namespace kova::ui
