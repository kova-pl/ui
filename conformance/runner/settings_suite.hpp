#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <cstddef>
#include <vector>

namespace kova::conformance {

struct SettingsCase {
    std::string id;
    bool requires_human_approval = false;
    std::string expected_approval = "not_required";
    std::optional<size_t> max_mounts;
    std::optional<size_t> max_relayouts;
};

// Verified, digest-addressable identity of the cross-platform Settings suite.
// The policy digest is the bridge-contract projection, not a digest of the
// source fixture bytes.
struct SettingsConformance {
    std::string view_digest;
    std::string policy_digest;
    std::string input_digest;
    std::vector<SettingsCase> cases;
    std::vector<std::string> required_hosts;

    [[nodiscard]] std::vector<std::string> case_ids() const;
};

// Reads and cross-checks settings_page.view.json, its agent sidecar, and the
// snapshot, trajectory and platform-parity expectations. Throws
// std::runtime_error with a fail-closed diagnostic on any inconsistency.
[[nodiscard]] SettingsConformance verify_settings_suite(
    const std::filesystem::path& fixtures_directory);

} // namespace kova::conformance
