#pragma once

#include "kova/ui/layout_pipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace kova::ui {

enum class ReducedMotionPolicy : uint8_t {
    Animate = 0,
    SnapImmediate = 1,
};

struct SpringSpec {
    double mass = 1.0;
    double stiffness = 220.0;
    double damping = 26.0;
    double rest_displacement = 0.0005;
    double rest_velocity = 0.005;

    [[nodiscard]] static constexpr SpringSpec gentle() noexcept {
        return {1.0, 140.0, 20.0, 0.0005, 0.005};
    }

    [[nodiscard]] static constexpr SpringSpec snappy() noexcept {
        return {1.0, 320.0, 30.0, 0.0005, 0.005};
    }

    [[nodiscard]] static constexpr SpringSpec bouncy() noexcept {
        return {1.0, 260.0, 14.0, 0.0005, 0.005};
    }

    [[nodiscard]] static SpringSpec critically_damped(double stiffness = 256.0, double mass = 1.0);

    [[nodiscard]] double natural_frequency() const;
    [[nodiscard]] double damping_ratio() const;
    void validate() const;

    bool operator==(const SpringSpec&) const = default;
};

// Closed-form 1D damped harmonic oscillator: m*x'' + c*x' + k*(x - target) = 0.
// Evaluates the analytical solution in IEEE-754 binary64 so arbitrary frame
// intervals (60Hz, 120Hz, variable VSync jitter) remain drift-free and unconditionally stable.
class SpringScalar {
public:
    explicit SpringScalar(double initial = 0.0, SpringSpec spec = SpringSpec::snappy());

    [[nodiscard]] const SpringSpec& spec() const noexcept { return spec_; }
    void set_spec(SpringSpec spec);

    [[nodiscard]] double value() const noexcept { return value_; }
    [[nodiscard]] double velocity() const noexcept { return velocity_; }
    [[nodiscard]] double target() const noexcept { return target_; }
    [[nodiscard]] bool at_rest() const noexcept { return at_rest_; }

    void set_target(double next_target, ReducedMotionPolicy policy = ReducedMotionPolicy::Animate);
    void snap_to(double exact_value);
    void add_impulse(double delta_velocity);
    double step(double dt_seconds, ReducedMotionPolicy policy = ReducedMotionPolicy::Animate);

private:
    bool within_rest_threshold(double displacement, double velocity) const noexcept;

    SpringSpec spec_;
    double value_ = 0.0;
    double velocity_ = 0.0;
    double target_ = 0.0;
    bool at_rest_ = true;
};

struct CompositePose {
    float translate_x = 0.0f;
    float translate_y = 0.0f;
    float scale_x = 1.0f;
    float scale_y = 1.0f;
    float opacity = 1.0f;

    [[nodiscard]] Composite to_mount_composite(float scroll_x = 0.0f,
                                               float scroll_y = 0.0f) const noexcept;
    bool operator==(const CompositePose&) const = default;
};

class CompositeSpringTrack {
public:
    explicit CompositeSpringTrack(
        const CompositePose& initial = {},
        SpringSpec transform_spec = SpringSpec::snappy(),
        SpringSpec opacity_spec = SpringSpec::critically_damped(300.0));

    [[nodiscard]] CompositePose pose() const noexcept;
    [[nodiscard]] CompositePose target() const noexcept;
    [[nodiscard]] CompositePose velocity() const noexcept;
    [[nodiscard]] bool at_rest() const noexcept;

    void retarget(const CompositePose& next_target,
                  ReducedMotionPolicy policy = ReducedMotionPolicy::Animate);
    void snap_to(const CompositePose& exact_pose);
    CompositePose step(double dt_seconds,
                       ReducedMotionPolicy policy = ReducedMotionPolicy::Animate);

    // Mutates only Style::composite on the retained node, preserving existing
    // scroll offsets and avoiding DIRTY_LAYOUT or DIRTY_PAINT invalidation.
    bool apply_to(LayoutPipeline& pipeline, NodeId node) const;

private:
    SpringScalar translate_x_;
    SpringScalar translate_y_;
    SpringScalar scale_x_;
    SpringScalar scale_y_;
    SpringScalar opacity_;
};

// Pre-reservable composite transition scheduler driving multiple LayoutPipeline
// nodes with zero frame-time heap allocations.
class SpringAnimator {
public:
    explicit SpringAnimator(size_t initial_capacity = 16,
                            ReducedMotionPolicy policy = ReducedMotionPolicy::Animate);

    void reserve(size_t capacity);

    [[nodiscard]] ReducedMotionPolicy reduced_motion() const noexcept { return policy_; }
    void set_reduced_motion(ReducedMotionPolicy policy) noexcept;

    void bind(NodeId node,
              const CompositePose& initial = {},
              SpringSpec transform_spec = SpringSpec::snappy(),
              SpringSpec opacity_spec = SpringSpec::critically_damped(300.0));
    bool retarget(NodeId node, const CompositePose& target);
    bool snap(NodeId node, const CompositePose& pose);
    bool unbind(NodeId node) noexcept;
    void prune_removed(const LayoutPipeline& pipeline) noexcept;

    // Steps active tracks and flushes changed KovarMountComposite records into
    // pipeline. Returns the number of nodes updated in this tick.
    size_t tick(LayoutPipeline& pipeline, double dt_seconds);

    [[nodiscard]] bool is_quiescent() const noexcept;
    [[nodiscard]] size_t active_count() const noexcept;
    [[nodiscard]] size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] const CompositeSpringTrack* track(NodeId node) const noexcept;

private:
    struct Entry {
        NodeId node = kNoNode;
        CompositeSpringTrack track;
        bool pending_sync = true;
    };

    Entry* find_entry(NodeId node) noexcept;
    const Entry* find_entry(NodeId node) const noexcept;

    std::vector<Entry> entries_;
    ReducedMotionPolicy policy_ = ReducedMotionPolicy::Animate;
};

} // namespace kova::ui
