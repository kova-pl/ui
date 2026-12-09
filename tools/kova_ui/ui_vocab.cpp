#include "ui_vocab.hpp"

#include "generated_vocab.hpp"
#include "kova/obs/agent_stream.hpp"

#include <iostream>

namespace kova::ui_tool {

std::string_view vocab_text() { return generated::kCanonicalVocab; }

int run_vocab(const Arguments& args) {
    constexpr auto usage = "usage: kova-ui vocab [--format=json]\n";
    bool json = false;
    for (const auto& arg : args) {
        if (arg == "--help" || arg == "-h") {
            std::cout << usage;
            return 0;
        }
        if (arg == "--format=json" || arg == "--json") {
            json = true;
            continue;
        }
        std::cerr << "kova-ui: unexpected vocab argument '" << arg << "'\n" << usage;
        return 2;
    }
    if (json) {
        std::cout << "{\"schema\":\"kova.ui.vocab.v1\",\"vocab\":"
                  << obs::json_quote(generated::kCanonicalVocab) << "}\n";
        return 0;
    }
    std::cout << generated::kCanonicalVocab;
    return 0;
}

} // namespace kova::ui_tool
