#include "kova/ui/command_registry.hpp"

#include "kova/ui/agent_bridge.hpp"

#include <unicode/unistr.h>

#include <algorithm>
#include <ranges>
#include <stdexcept>

namespace kova::ui {
namespace {

icu::UnicodeString folded(std::string_view text) {
    return icu::UnicodeString::fromUTF8(text).foldCase();
}

} // namespace

CommandRegistration CommandRegistry::add(CommandSpec command) {
    if (command.id.empty() || command.label.empty() || !command.invoke || folded(command.shortcut) == "cmd+k")
        throw std::invalid_argument("invalid command registration");
    const std::lock_guard lock(mutex_);
    if (std::ranges::any_of(commands_, [&](const auto& item) { return item.second->id == command.id; }))
        throw std::invalid_argument("duplicate command id");
    if (next_registration_ == 0) throw std::overflow_error("command registration space exhausted");
    const auto registration = next_registration_++;
    commands_.emplace(registration, std::make_shared<const CommandSpec>(std::move(command)));
    return registration;
}

bool CommandRegistry::remove(CommandRegistration registration) {
    const std::lock_guard lock(mutex_);
    return commands_.erase(registration) != 0;
}

void CommandRegistry::set_focus_path(std::span<const CommandScope> path) {
    const std::lock_guard dispatch_lock(dispatch_mutex_);
    const std::lock_guard lock(mutex_);
    focus_path_.assign(path.begin(), path.end());
}

std::optional<size_t> CommandRegistry::depth(CommandScope scope) const {
    if (scope == 0) return 0;
    const auto found = std::ranges::find(focus_path_, scope);
    if (found == focus_path_.end()) return {};
    return size_t(found - focus_path_.begin()) + 1;
}

std::vector<CommandRegistry::Candidate> CommandRegistry::candidates() const {
    const std::lock_guard lock(mutex_);
    std::vector<Candidate> active;
    for (const auto& [registration, command] : commands_)
        if (const auto level = depth(command->scope)) active.push_back({registration, command, *level});
    return active;
}

std::optional<CommandRegistry::Candidate> CommandRegistry::candidate(CommandRegistration registration) const {
    const std::lock_guard lock(mutex_);
    const auto found = commands_.find(registration);
    if (found == commands_.end()) return {};
    const auto level = depth(found->second->scope);
    if (!level) return {};
    return Candidate{registration, found->second, *level};
}

std::optional<CommandInfo> CommandRegistry::read(const Candidate& candidate) {
    const auto& command = *candidate.command;
    CommandState state;
    try {
        if (command.read) state = command.read();
    } catch (...) {
        return {};
    }
    if (!state.enabled) return {};
    return CommandInfo{candidate.registration, command.id, command.label, command.shortcut, std::move(state)};
}

std::optional<CommandInfo> CommandRegistry::active(CommandRegistration registration) const {
    const auto found = candidate(registration);
    return found ? read(*found) : std::nullopt;
}

std::vector<CommandInfo> CommandRegistry::search(std::string_view text) const {
    const auto needle = folded(text);
    auto active = candidates();
    std::ranges::stable_sort(active, std::greater{}, &Candidate::depth);
    std::vector<CommandInfo> matches;
    for (const auto& item : active) {
        const auto& command = *item.command;
        if (!needle.isEmpty() && folded(command.label).indexOf(needle) < 0 &&
            folded(command.id).indexOf(needle) < 0) continue;
        if (auto info = read(item)) matches.push_back(std::move(*info));
    }
    return matches;
}

bool CommandRegistry::dispatch_shortcut(std::string_view shortcut) {
    if (shortcut.empty()) return false;
    const auto key = folded(shortcut);
    if (key == "cmd+k") {
        const std::lock_guard lock(mutex_);
        palette_open_ = true;
        return true;
    }

    const std::lock_guard dispatch_lock(dispatch_mutex_);
    std::optional<Candidate> best;
    bool ambiguous = false;
    for (const auto& item : candidates()) {
        if (folded(item.command->shortcut) != key || !read(item)) continue;
        if (!best || item.depth > best->depth) {
            best = item;
            ambiguous = false;
        } else if (item.depth == best->depth) {
            ambiguous = true;
        }
    }
    return best && !ambiguous &&
        invoke(best->registration, {ChangeSource::Shortcut, ChangeReason::Shortcut});
}

bool CommandRegistry::palette_open() const {
    const std::lock_guard lock(mutex_);
    return palette_open_;
}

void CommandRegistry::close_palette() {
    const std::lock_guard lock(mutex_);
    palette_open_ = false;
}

bool CommandRegistry::invoke_palette(CommandRegistration registration) {
    const std::lock_guard dispatch_lock(dispatch_mutex_);
    if (!palette_open() || !invoke(registration, {ChangeSource::Keyboard, ChangeReason::CommandPalette}))
        return false;
    close_palette();
    return true;
}

bool CommandRegistry::invoke(CommandRegistration registration, const ChangeMeta& change) {
    const auto found = candidate(registration);
    return found && read(*found) && found->command->invoke(change);
}

} // namespace kova::ui
