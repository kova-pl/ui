#include "web_publish.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace fs = std::filesystem;
using kova::ui_tool::publish_web_artifacts;
using kova::ui_tool::WebPublishArtifact;

void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

std::string read_file(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void write_file(const fs::path& path, std::string_view contents) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    output.close();
    if (!output) throw std::runtime_error("cannot write " + path.string());
}

struct Fixture {
    Fixture() {
        std::random_device random;
        for (int attempt = 0; attempt < 32; ++attempt) {
            root = fs::temp_directory_path() /
                   ("kova-ui-web-publish-" + std::to_string(random()) + "-" + std::to_string(random()));
            if (fs::create_directory(root)) break;
        }
        if (root.empty() || !fs::is_directory(root))
            throw std::runtime_error("cannot create web publish fixture");
        staging = root / "staging";
        output = root / "output";
        fs::create_directory(staging);
        fs::create_directory(output);
    }
    ~Fixture() {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }

    fs::path root, staging, output;
};

void expect_publish_failure(std::span<const WebPublishArtifact> artifacts, const fs::path& staging,
                            const fs::path& output) {
    try {
        publish_web_artifacts(staging, output, artifacts);
    } catch (const std::exception&) {
        return;
    }
    throw std::runtime_error("web publish unexpectedly succeeded");
}

void does_not_publish_a_sidecar_without_its_module() {
    Fixture fixture;
    write_file(fixture.staging / "7.agent.v1.json", "new sidecar");

    const std::vector artifacts{WebPublishArtifact{"7.kview", "7.agent.v1.json", true}};
    expect_publish_failure(artifacts, fixture.staging, fixture.output);

    require(!fs::exists(fixture.output / "7.kview"), "failed publish left an orphan module");
    require(!fs::exists(fixture.output / "7.agent.v1.json"), "failed publish left a stray sidecar");
}

void preserves_previous_output_after_a_later_failure() {
    Fixture fixture;
    write_file(fixture.output / "1.kview", "old module");
    write_file(fixture.output / "1.agent.v1.json", "old sidecar");
    write_file(fixture.staging / "1.kview", "new module");
    write_file(fixture.staging / "1.agent.v1.json", "new sidecar");
    write_file(fixture.staging / "2.agent.v1.json", "orphan sidecar");

    const std::vector artifacts{
        WebPublishArtifact{"1.kview", "1.agent.v1.json", true},
        WebPublishArtifact{"2.kview", "2.agent.v1.json", true},
    };
    expect_publish_failure(artifacts, fixture.staging, fixture.output);

    require(read_file(fixture.output / "1.kview") == "old module", "failed publish replaced a module");
    require(read_file(fixture.output / "1.agent.v1.json") == "old sidecar",
            "failed publish replaced a sidecar");
    require(!fs::exists(fixture.output / "2.kview"), "failed publish left a later module");
    require(!fs::exists(fixture.output / "2.agent.v1.json"), "failed publish left a later sidecar");
}

void removes_a_sidecar_when_the_new_module_has_none() {
    Fixture fixture;
    write_file(fixture.output / "3.kview", "old module");
    write_file(fixture.output / "3.agent.v1.json", "old sidecar");
    write_file(fixture.staging / "3.kview", "new module");

    const std::vector artifacts{WebPublishArtifact{"3.kview", "3.agent.v1.json", false}};
    publish_web_artifacts(fixture.staging, fixture.output, artifacts);

    require(read_file(fixture.output / "3.kview") == "new module", "module was not published");
    require(!fs::exists(fixture.output / "3.agent.v1.json"), "stale sidecar was not removed");
}

} // namespace

int main() {
    try {
        does_not_publish_a_sidecar_without_its_module();
        preserves_previous_output_after_a_later_failure();
        removes_a_sidecar_when_the_new_module_has_none();
        std::cout << "web publish tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
