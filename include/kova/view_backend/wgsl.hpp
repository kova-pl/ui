#pragma once

#include "kova/view_backend/view_hir.hpp"

#include <array>
#include <cstddef>

namespace kova::view_backend {

inline constexpr size_t kMaxShaderSourceBytes = 64 * 1024;
inline constexpr uint32_t kMaxShaderUniformBytes = 4096;

enum class ShaderType { F32, U32, I32, Vec2f, Vec3f, Vec4f, Mat4x4f };
using ShaderUniformValue = std::variant<float, uint32_t, int32_t, std::array<float, 2>,
                                        std::array<float, 3>, std::array<float, 4>,
                                        std::array<float, 16>>;

struct ShaderUniform {
    std::string name;
    ShaderType type;
    uint32_t offset;
    uint32_t count; // One for a scalar, vector, or matrix.
    uint32_t stride;
    bool array;
};

struct WgslError {
    std::string_view code;
    std::string message;
    size_t offset;
    size_t length;
};

struct WgslValidation {
    bool is_static = true;
    uint32_t uniform_size = 0;
    std::vector<ShaderUniform> uniforms;
    std::optional<WgslError> error;
    explicit operator bool() const noexcept { return !error; }
};

// Validates the ShaderView WGSL subset. The host binds kova and, when
// declared, the user's struct Uniforms as the global variable uniforms.
[[nodiscard]] WgslValidation validate_wgsl(std::string_view source);
[[nodiscard]] uint32_t shader_type_size(ShaderType type) noexcept;
// Writes one element using the validated layout. Returns whether its bytes changed.
bool write_shader_uniform(std::span<const ShaderUniform> layout, std::span<std::byte> bytes,
                          std::string_view name, uint32_t index, const ShaderUniformValue& value);
// ViewHIR carries packed uniform bytes as hexadecimal in the string table.
[[nodiscard]] std::string encode_shader_uniforms(std::span<const std::byte> bytes);
[[nodiscard]] std::vector<std::byte> decode_shader_uniforms(std::string_view text);

// Each entry maps a decoded WGSL byte to its original Kova spelling.
// Include one final entry for the end of the decoded text.
[[nodiscard]] SourceSpan map_wgsl_span(const WgslError& error, std::string file,
                                      std::string_view kova_source,
                                      std::span<const size_t> source_offsets);

} // namespace kova::view_backend
