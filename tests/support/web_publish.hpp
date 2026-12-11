#pragma once

#include <exception>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace kova::ui_tool {

struct WebPublishArtifact {
    std::filesystem::path module;
    std::filesystem::path sidecar;
    bool has_sidecar = false;
};

// Publishes artifacts already staged inside the output filesystem. Existing
// modules and sidecars are preserved until every artifact is renamed, so a
// failed publish restores the previous complete output.
inline void publish_web_artifacts(const std::filesystem::path& staging,
                                  const std::filesystem::path& output,
                                  std::span<const WebPublishArtifact> artifacts) {
    namespace fs = std::filesystem;

    struct Entry {
        fs::path staged_module, staged_sidecar;
        fs::path module, sidecar;
        bool has_sidecar;
        bool module_published = false;
        bool sidecar_published = false;
    };
    std::vector<Entry> entries;
    entries.reserve(artifacts.size());
    for (const auto& artifact : artifacts) {
        if (artifact.module.empty() || artifact.sidecar.empty())
            throw std::invalid_argument("web artifact names must not be empty");
        entries.push_back({
            staging / artifact.module,
            artifact.has_sidecar ? staging / artifact.sidecar : fs::path{},
            output / artifact.module,
            output / artifact.sidecar,
            artifact.has_sidecar,
        });
    }

    struct Backup {
        fs::path saved, target;
    };
    std::vector<Backup> backups;
    const auto preserve = [&](const fs::path& target) {
        std::error_code error;
        const auto status = fs::symlink_status(target, error);
        if (error && status.type() != fs::file_type::not_found)
            throw std::runtime_error("cannot inspect " + target.string() + ": " + error.message());
        if (status.type() == fs::file_type::not_found || fs::is_directory(status)) return;
        const auto saved = staging / ("kova-ui-backup-" + std::to_string(backups.size()));
        fs::rename(target, saved, error);
        if (error) throw std::runtime_error("cannot preserve " + target.string() + ": " + error.message());
        backups.push_back({saved, target});
    };

    try {
        for (const auto& entry : entries) {
            preserve(entry.module);
            preserve(entry.sidecar);
        }
        for (auto& entry : entries) {
            fs::rename(entry.staged_module, entry.module);
            entry.module_published = true;
        }
        for (auto& entry : entries) {
            if (!entry.has_sidecar) continue;
            fs::rename(entry.staged_sidecar, entry.sidecar);
            entry.sidecar_published = true;
        }
    } catch (...) {
        const auto failure = std::current_exception();
        std::error_code ignored;
        for (const auto& entry : entries) {
            if (entry.module_published) fs::remove(entry.module, ignored);
            if (entry.sidecar_published) fs::remove(entry.sidecar, ignored);
        }
        for (auto backup = backups.rbegin(); backup != backups.rend(); ++backup)
            fs::rename(backup->saved, backup->target, ignored);
        std::rethrow_exception(failure);
    }

    std::error_code ignored;
    for (const auto& backup : backups) fs::remove(backup.saved, ignored);
}

} // namespace kova::ui_tool
