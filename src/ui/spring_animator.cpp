#include "kova/ui/spring_animator.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace kova::ui {

namespace {

constexpr double kRegimeEpsilon = 1e-7;

void require_finite(double value, const char* message) {
    if (!std::isfinite(value)) {
        throw std::invalid_argument(message);
    }
}

void require_finite_pose(const CompositePose& pose) {
    if (!std::isfinite(pose.translate_x) || !std::isfinite(pose.translate_y) ||
        !std::isfinite(pose.scale_x) || !std::isfinite(pose.scale_y) ||
        !std::isfinite(pose.opacity)) {
        throw std::invalid_argument("non-finite CompositePose");
    }
}

float clamp_opacity(double raw) noexcept {
    const double clamped = std::clamp(raw, 0.0, 1.0);
    return static_cast<float>(clamped == 0.0 ? 0.0 : clamped);
}

float clean_float(double raw) noexcept {
    const auto narrowed = static_cast<float>(raw);
    return narrowed == 0.0f ? 0.0f : narrowed;
}

} // namespace

SpringSpec SpringSpec::critically_damped(double stiffness, double mass) {
    if (!std::isfinite(stiffness) || stiffness <= 0.0 || !std::isfinite(mass) || mass <= 0.0) {
        throw std::invalid_argument("invalid critically_damped spring parameters");
    }
    return {mass, stiffness, 2.0 * std::sqrt(stiffness * mass), 0.0005, 0.005};
}

double SpringSpec::natural_frequency() const {
    validate();
    return std::sqrt(stiffness / mass);
}

double SpringSpec::damping_ratio() const {
    validate();
    return damping / (2.0 * std::sqrt(stiffness * mass));
}

void SpringSpec::validate() const {
    if (!std::isfinite(mass) || mass <= 0.0 ||
        !std::isfinite(stiffness) || stiffness <= 0.0 ||
        !std::isfinite(damping) || damping < 0.0 ||
        !std::isfinite(rest_displacement) || rest_displacement < 0.0 ||
        !std::isfinite(rest_velocity) || rest_velocity < 0.0) {
        throw std::invalid_argument("invalid SpringSpec");
    }
}

SpringScalar::SpringScalar(double initial, SpringSpec spec)
    : spec_(spec), value_(initial), velocity_(0.0), target_(initial), at_rest_(true) {
    require_finite(initial, "non-finite initial spring value");
    spec_.validate();
}

void SpringScalar::set_spec(SpringSpec spec) {
    spec.validate();
    spec_ = spec;
    if (within_rest_threshold(value_ - target_, velocity_)) {
        value_ = target_;
        velocity_ = 0.0;
        at_rest_ = true;
    }
}

bool SpringScalar::within_rest_threshold(double displacement, double velocity) const noexcept {
    return std::abs(displacement) <= spec_.rest_displacement &&
           std::abs(velocity) <= spec_.rest_velocity;
}

void SpringScalar::set_target(double next_target, ReducedMotionPolicy policy) {
    require_finite(next_target, "non-finite spring target");
    target_ = next_target;
    if (policy == ReducedMotionPolicy::SnapImmediate) {
        value_ = next_target;
        velocity_ = 0.0;
        at_rest_ = true;
        return;
    }
    if (within_rest_threshold(value_ - target_, velocity_)) {
        value_ = target_;
        velocity_ = 0.0;
        at_rest_ = true;
    } else {
        at_rest_ = false;
    }
}

void SpringScalar::snap_to(double exact_value) {
    require_finite(exact_value, "non-finite spring value");
    value_ = exact_value;
    target_ = exact_value;
    velocity_ = 0.0;
    at_rest_ = true;
}

void SpringScalar::add_impulse(double delta_velocity) {
    require_finite(delta_velocity, "non-finite spring impulse");
    if (delta_velocity == 0.0) return;
    velocity_ += delta_velocity;
    at_rest_ = within_rest_threshold(value_ - target_, velocity_);
    if (at_rest_) {
        value_ = target_;
        velocity_ = 0.0;
    }
}

double SpringScalar::step(double dt_seconds, ReducedMotionPolicy policy) {
    require_finite(dt_seconds, "non-finite spring timestep");
    if (dt_seconds < 0.0) {
        throw std::invalid_argument("negative spring timestep");
    }
    if (policy == ReducedMotionPolicy::SnapImmediate) {
        value_ = target_;
        velocity_ = 0.0;
        at_rest_ = true;
        return value_;
    }
    if (at_rest_ || dt_seconds == 0.0) {
        return value_;
    }

    const double u0 = value_ - target_;
    const double v0 = velocity_;
    const double omega0 = std::sqrt(spec_.stiffness / spec_.mass);
    const double zeta = spec_.damping / (2.0 * std::sqrt(spec_.stiffness * spec_.mass));

    double u = 0.0;
    double v = 0.0;
    if (zeta < 1.0 - kRegimeEpsilon) {
        const double omega_d = omega0 * std::sqrt(1.0 - zeta * zeta);
        const double decay = std::exp(-zeta * omega0 * dt_seconds);
        const double sin_term = std::sin(omega_d * dt_seconds);
        const double cos_term = std::cos(omega_d * dt_seconds);
        const double b = (v0 + zeta * omega0 * u0) / omega_d;
        u = decay * (u0 * cos_term + b * sin_term);
        v = decay * (v0 * cos_term - (u0 * omega_d + zeta * omega0 * b) * sin_term);
    } else if (zeta <= 1.0 + kRegimeEpsilon) {
        const double decay = std::exp(-omega0 * dt_seconds);
        const double b = v0 + omega0 * u0;
        u = decay * (u0 + b * dt_seconds);
        v = decay * (v0 - b * omega0 * dt_seconds);
    } else {
        const double omega_h = omega0 * std::sqrt(zeta * zeta - 1.0);
        const double r1 = -omega0 * zeta + omega_h;
        const double r2 = -omega0 * zeta - omega_h;
        const double c1 = (v0 - r2 * u0) / (2.0 * omega_h);
        const double c2 = u0 - c1;
        const double e1 = std::exp(r1 * dt_seconds);
        const double e2 = std::exp(r2 * dt_seconds);
        u = c1 * e1 + c2 * e2;
        v = c1 * r1 * e1 + c2 * r2 * e2;
    }

    if (within_rest_threshold(u, v)) {
        value_ = target_;
        velocity_ = 0.0;
        at_rest_ = true;
    } else {
        value_ = target_ + u;
        velocity_ = v;
        at_rest_ = false;
    }
    return value_;
}

Composite CompositePose::to_mount_composite(float scroll_x, float scroll_y) const noexcept {
    return Composite{
        scale_x,
        0.0f,
        0.0f,
        scale_y,
        translate_x,
        translate_y,
        clamp_opacity(opacity),
        scroll_x,
        scroll_y,
    };
}

CompositeSpringTrack::CompositeSpringTrack(
    const CompositePose& initial,
    SpringSpec transform_spec,
    SpringSpec opacity_spec)
    : translate_x_(initial.translate_x, transform_spec),
      translate_y_(initial.translate_y, transform_spec),
      scale_x_(initial.scale_x, transform_spec),
      scale_y_(initial.scale_y, transform_spec),
      opacity_(std::clamp(static_cast<double>(initial.opacity), 0.0, 1.0), opacity_spec) {
    require_finite_pose(initial);
}

CompositePose CompositeSpringTrack::pose() const noexcept {
    return CompositePose{
        clean_float(translate_x_.value()),
        clean_float(translate_y_.value()),
        clean_float(scale_x_.value()),
        clean_float(scale_y_.value()),
        clamp_opacity(opacity_.value()),
    };
}

CompositePose CompositeSpringTrack::target() const noexcept {
    return CompositePose{
        clean_float(translate_x_.target()),
        clean_float(translate_y_.target()),
        clean_float(scale_x_.target()),
        clean_float(scale_y_.target()),
        clamp_opacity(opacity_.target()),
    };
}

CompositePose CompositeSpringTrack::velocity() const noexcept {
    return CompositePose{
        clean_float(translate_x_.velocity()),
        clean_float(translate_y_.velocity()),
        clean_float(scale_x_.velocity()),
        clean_float(scale_y_.velocity()),
        clean_float(opacity_.velocity()),
    };
}

bool CompositeSpringTrack::at_rest() const noexcept {
    return translate_x_.at_rest() && translate_y_.at_rest() &&
           scale_x_.at_rest() && scale_y_.at_rest() && opacity_.at_rest();
}

void CompositeSpringTrack::retarget(const CompositePose& next_target, ReducedMotionPolicy policy) {
    require_finite_pose(next_target);
    translate_x_.set_target(next_target.translate_x, policy);
    translate_y_.set_target(next_target.translate_y, policy);
    scale_x_.set_target(next_target.scale_x, policy);
    scale_y_.set_target(next_target.scale_y, policy);
    opacity_.set_target(std::clamp(static_cast<double>(next_target.opacity), 0.0, 1.0), policy);
}

void CompositeSpringTrack::snap_to(const CompositePose& exact_pose) {
    require_finite_pose(exact_pose);
    translate_x_.snap_to(exact_pose.translate_x);
    translate_y_.snap_to(exact_pose.translate_y);
    scale_x_.snap_to(exact_pose.scale_x);
    scale_y_.snap_to(exact_pose.scale_y);
    opacity_.snap_to(std::clamp(static_cast<double>(exact_pose.opacity), 0.0, 1.0));
}

CompositePose CompositeSpringTrack::step(double dt_seconds, ReducedMotionPolicy policy) {
    (void)translate_x_.step(dt_seconds, policy);
    (void)translate_y_.step(dt_seconds, policy);
    (void)scale_x_.step(dt_seconds, policy);
    (void)scale_y_.step(dt_seconds, policy);
    (void)opacity_.step(dt_seconds, policy);
    return pose();
}

bool CompositeSpringTrack::apply_to(LayoutPipeline& pipeline, NodeId node) const {
    if (!pipeline.contains(node)) return false;
    Style style = pipeline.node(node).style;
    const Composite next = pose().to_mount_composite(style.composite.scroll_x, style.composite.scroll_y);
    if (style.composite == next) return false;
    style.composite = next;
    pipeline.set_style(node, std::move(style));
    return true;
}

SpringAnimator::SpringAnimator(size_t initial_capacity, ReducedMotionPolicy policy)
    : policy_(policy) {
    entries_.reserve(initial_capacity);
}

void SpringAnimator::reserve(size_t capacity) {
    entries_.reserve(capacity);
}

void SpringAnimator::set_reduced_motion(ReducedMotionPolicy policy) noexcept {
    policy_ = policy;
    if (policy_ == ReducedMotionPolicy::SnapImmediate) {
        for (auto& entry : entries_) {
            if (!entry.track.at_rest()) {
                entry.track.snap_to(entry.track.target());
                entry.pending_sync = true;
            }
        }
    }
}

SpringAnimator::Entry* SpringAnimator::find_entry(NodeId node) noexcept {
    for (auto& entry : entries_) {
        if (entry.node == node) return &entry;
    }
    return nullptr;
}

const SpringAnimator::Entry* SpringAnimator::find_entry(NodeId node) const noexcept {
    for (const auto& entry : entries_) {
        if (entry.node == node) return &entry;
    }
    return nullptr;
}

void SpringAnimator::bind(NodeId node,
                          const CompositePose& initial,
                          SpringSpec transform_spec,
                          SpringSpec opacity_spec) {
    if (node == kNoNode) {
        throw std::invalid_argument("cannot bind kNoNode to SpringAnimator");
    }
    CompositeSpringTrack track(initial, transform_spec, opacity_spec);
    if (auto* existing = find_entry(node)) {
        existing->track = std::move(track);
        existing->pending_sync = true;
        return;
    }
    entries_.push_back(Entry{node, std::move(track), true});
}

bool SpringAnimator::retarget(NodeId node, const CompositePose& target) {
    auto* entry = find_entry(node);
    if (!entry) return false;
    entry->track.retarget(target, policy_);
    entry->pending_sync = true;
    return true;
}

bool SpringAnimator::snap(NodeId node, const CompositePose& pose) {
    auto* entry = find_entry(node);
    if (!entry) return false;
    entry->track.snap_to(pose);
    entry->pending_sync = true;
    return true;
}

bool SpringAnimator::unbind(NodeId node) noexcept {
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].node == node) {
            entries_[i] = std::move(entries_.back());
            entries_.pop_back();
            return true;
        }
    }
    return false;
}

void SpringAnimator::prune_removed(const LayoutPipeline& pipeline) noexcept {
    size_t write = 0;
    for (size_t read = 0; read < entries_.size(); ++read) {
        if (pipeline.contains(entries_[read].node)) {
            if (write != read) entries_[write] = std::move(entries_[read]);
            ++write;
        }
    }
    entries_.resize(write);
}

size_t SpringAnimator::tick(LayoutPipeline& pipeline, double dt_seconds) {
    require_finite(dt_seconds, "non-finite animator timestep");
    if (dt_seconds < 0.0) {
        throw std::invalid_argument("negative animator timestep");
    }

    size_t updated = 0;
    size_t write = 0;
    for (size_t read = 0; read < entries_.size(); ++read) {
        auto& entry = entries_[read];
        if (!pipeline.contains(entry.node)) {
            continue;
        }
        const bool was_moving = !entry.track.at_rest();
        if (was_moving) {
            (void)entry.track.step(dt_seconds, policy_);
        }
        if (was_moving || entry.pending_sync) {
            if (entry.track.apply_to(pipeline, entry.node)) {
                ++updated;
            }
            entry.pending_sync = !entry.track.at_rest();
        }
        if (write != read) {
            entries_[write] = std::move(entry);
        }
        ++write;
    }
    entries_.resize(write);
    return updated;
}

bool SpringAnimator::is_quiescent() const noexcept {
    return active_count() == 0;
}

size_t SpringAnimator::active_count() const noexcept {
    size_t active = 0;
    for (const auto& entry : entries_) {
        if (!entry.track.at_rest() || entry.pending_sync) {
            ++active;
        }
    }
    return active;
}

const CompositeSpringTrack* SpringAnimator::track(NodeId node) const noexcept {
    const auto* entry = find_entry(node);
    return entry ? &entry->track : nullptr;
}

} // namespace kova::ui
