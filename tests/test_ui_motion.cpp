#include "kova/ui/spring_animator.hpp"

#include <cmath>
#include <iostream>
#include <limits>
#include <source_location>
#include <stdexcept>
#include <string>

namespace {

using namespace kova::ui;

void check(bool condition, std::source_location location = std::source_location::current()) {
    if (!condition) {
        throw std::runtime_error("ui motion assertion failed at line " +
                                 std::to_string(location.line()));
    }
}

void expect_near(double actual, double expected, double tol = 1e-6,
                 std::source_location location = std::source_location::current()) {
    if (std::abs(actual - expected) > tol) {
        std::cerr << "actual=" << actual << " expected=" << expected
                  << " diff=" << std::abs(actual - expected) << '\n';
        check(false, location);
    }
}

void test_framerate_independence_all_regimes() {
    const SpringSpec regimes[] = {
        // Underdamped (zeta < 1)
        SpringSpec{1.0, 260.0, 14.0, 1e-9, 1e-9},
        // Critically damped (zeta == 1)
        SpringSpec{1.0, 256.0, 32.0, 1e-9, 1e-9},
        // Overdamped (zeta == 1.5 > 1)
        SpringSpec{1.0, 100.0, 30.0, 1e-9, 1e-9},
    };

    for (const auto& spec : regimes) {
        SpringScalar fine(0.0, spec);
        SpringScalar coarse(0.0, spec);
        SpringScalar single(0.0, spec);

        fine.set_target(240.0);
        coarse.set_target(240.0);
        single.set_target(240.0);

        for (int i = 0; i < 160; ++i) {
            (void)fine.step(0.001);
        }
        for (int i = 0; i < 10; ++i) {
            (void)coarse.step(0.016);
        }
        (void)single.step(0.160);

        expect_near(fine.value(), single.value(), 1e-9);
        expect_near(coarse.value(), single.value(), 1e-9);
        expect_near(fine.velocity(), single.velocity(), 1e-8);
        expect_near(coarse.velocity(), single.velocity(), 1e-8);

        // Large single jump (e.g. backgrounded tab 30s) must never blow up.
        (void)single.step(30.0);
        check(single.at_rest());
        expect_near(single.value(), 240.0, 0.0);
        expect_near(single.velocity(), 0.0, 0.0);
    }
}

void test_damping_qualitative_invariants() {
    // Underdamped bouncy spring overshoots target 100 from 0.
    SpringScalar bouncy(0.0, SpringSpec::bouncy());
    bouncy.set_target(100.0);
    double max_bouncy = 0.0;
    for (int i = 0; i < 360 && !bouncy.at_rest(); ++i) {
        max_bouncy = std::max(max_bouncy, bouncy.step(1.0 / 120.0));
    }
    check(max_bouncy > 102.0);
    check(bouncy.at_rest());
    expect_near(bouncy.value(), 100.0, 0.0);

    // Critically damped and overdamped springs with v0 == 0 approach monotonically without overshoot.
    for (const SpringSpec& non_oscillating : {
             SpringSpec::critically_damped(256.0, 1.0),
             SpringSpec{1.0, 144.0, 36.0, 0.0005, 0.005},
         }) {
        SpringScalar spring(0.0, non_oscillating);
        spring.set_target(100.0);
        double prev = 0.0;
        for (int i = 0; i < 600 && !spring.at_rest(); ++i) {
            const double cur = spring.step(1.0 / 120.0);
            check(cur >= prev - 1e-12);
            check(cur <= 100.0 + 1e-12);
            prev = cur;
        }
        check(spring.at_rest());
        expect_near(spring.value(), 100.0, 0.0);
    }
}

void test_velocity_preserving_retarget() {
    SpringScalar spring(0.0, SpringSpec::snappy());
    spring.set_target(200.0);
    for (int i = 0; i < 6; ++i) {
        (void)spring.step(0.016);
    }
    const double mid_pos = spring.value();
    const double mid_vel = spring.velocity();
    check(mid_pos > 20.0 && mid_pos < 190.0);
    check(mid_vel > 100.0);

    // Retarget back toward 40 mid-flight: position and forward velocity stay C1-continuous.
    spring.set_target(40.0);
    expect_near(spring.value(), mid_pos, 0.0);
    expect_near(spring.velocity(), mid_vel, 0.0);
    check(!spring.at_rest());

    // Over a tiny 0.5ms slice, inertia continues briefly in the positive velocity direction.
    const double after_micro_step = spring.step(0.0005);
    check(after_micro_step > mid_pos);

    for (int i = 0; i < 300 && !spring.at_rest(); ++i) {
        (void)spring.step(0.016);
    }
    check(spring.at_rest());
    expect_near(spring.value(), 40.0, 0.0);
    expect_near(spring.velocity(), 0.0, 0.0);
}

void test_reduced_motion_policy() {
    LayoutPipeline layout({400, 300});
    NodeSpec root_spec;
    root_spec.style.width = 400;
    root_spec.style.height = 300;
    const NodeId root = layout.create_node(kNoNode, root_spec);

    NodeSpec panel_spec;
    panel_spec.style.width = 160;
    panel_spec.style.height = 120;
    const NodeId panel = layout.create_node(root, panel_spec);
    (void)layout.commit();

    SpringAnimator animator(4, ReducedMotionPolicy::SnapImmediate);
    animator.bind(panel, CompositePose{0.0f, 0.0f, 1.0f, 1.0f, 1.0f});
    check(animator.retarget(panel, CompositePose{120.0f, 24.0f, 0.9f, 0.9f, 0.5f}));

    const size_t changed = animator.tick(layout, 0.016);
    check(changed == 1);
    check(animator.is_quiescent());
    (void)layout.commit();

    const Composite applied = layout.node(panel).style.composite;
    expect_near(applied.tx, 120.0, 1e-5);
    expect_near(applied.ty, 24.0, 1e-5);
    expect_near(applied.a, 0.9, 1e-5);
    expect_near(applied.d, 0.9, 1e-5);
    expect_near(applied.opacity, 0.5, 1e-5);

    // Toggling ReducedMotion on mid-flight immediately snaps active tracks on next tick.
    animator.set_reduced_motion(ReducedMotionPolicy::Animate);
    check(animator.retarget(panel, CompositePose{0.0f, 0.0f, 1.0f, 1.0f, 1.0f}));
    (void)animator.tick(layout, 0.016);
    (void)layout.commit();
    check(!animator.is_quiescent());

    animator.set_reduced_motion(ReducedMotionPolicy::SnapImmediate);
    check(animator.tick(layout, 0.016) == 1);
    check(animator.is_quiescent());
    (void)layout.commit();
    expect_near(layout.node(panel).style.composite.tx, 0.0, 1e-5);
    expect_near(layout.node(panel).style.composite.opacity, 1.0, 1e-5);
}

void test_layout_pipeline_dirty_composite_zero_relayout_repaint_allocs() {
    LayoutPipeline layout({800, 600});

    NodeSpec root_spec;
    root_spec.style.display = Display::Flex;
    root_spec.style.direction = Direction::Row;
    root_spec.style.width = 800;
    root_spec.style.height = 600;
    const NodeId root = layout.create_node(kNoNode, root_spec);

    NodeSpec drawer_spec;
    drawer_spec.style.width = 240;
    drawer_spec.style.height = 600;
    drawer_spec.style.repaint_boundary = true;
    drawer_spec.style.paint.bg = 0x1e293bffU;
    drawer_spec.style.composite.scroll_y = 48.0f;
    const NodeId drawer = layout.create_node(root, drawer_spec);

    NodeSpec label_spec;
    label_spec.primitive = PrimitiveKind::Text;
    label_spec.text = "Animated Navigation Drawer";
    label_spec.style.width = 220;
    label_spec.style.height = 24;
    const NodeId label = layout.create_node(drawer, label_spec);
    (void)label;

    NodeSpec main_spec;
    main_spec.style.flex_grow = 1.0f;
    main_spec.style.height = 600;
    (void)layout.create_node(root, main_spec);

    // Initial commit settles tree creation, layout, text shaping, and initial paint layers.
    (void)layout.commit();
    const Rect initial_bounds = layout.node(drawer).bounds;
    check(initial_bounds.w == 240.0f && initial_bounds.h == 600.0f);

    SpringAnimator animator(8, ReducedMotionPolicy::Animate);
    animator.bind(drawer, CompositePose{-240.0f, 0.0f, 0.96f, 0.96f, 0.0f}, SpringSpec::gentle());
    // Sync initial offscreen pose and commit once before measuring steady-state animation frames.
    (void)animator.tick(layout, 0.0);
    (void)layout.commit();

    check(animator.retarget(drawer, CompositePose{0.0f, 0.0f, 1.0f, 1.0f, 1.0f}));

    size_t animated_frames = 0;
    for (int frame = 0; frame < 60; ++frame) {
        const size_t updated = animator.tick(layout, 1.0 / 60.0);
        const MountBatch batch = layout.commit();
        const FrameTrace& trace = layout.trace();

        check(trace.relayout_nodes == 0);
        check(trace.repaint_layers == 0);
        check(trace.heap_allocs == 0);
        check(!layout.visited_in_last_layout(drawer));

        if (updated > 0) {
            ++animated_frames;
            check(trace.composite_ops == 1);
            check(batch.size() == 1);
            const KovaMountOp op = batch.op(0);
            check(op.opcode == KOVA_MOUNT_SET_COMPOSITE);
            check(op.node_id == drawer);
            // Existing scroll offset must remain intact across composite spring updates.
            expect_near(op.payload.composite.scroll_y, 48.0, 1e-6);
        } else {
            check(trace.composite_ops == 0);
            check(batch.size() == 0);
        }
    }

    check(animated_frames >= 20);
    // Run remaining frames to full quiescence and verify exact resting target.
    for (int frame = 0; frame < 180 && !animator.is_quiescent(); ++frame) {
        (void)animator.tick(layout, 1.0 / 60.0);
        const MountBatch batch = layout.commit();
        (void)batch;
        check(layout.trace().relayout_nodes == 0);
        check(layout.trace().repaint_layers == 0);
        check(layout.trace().heap_allocs == 0);
    }

    check(animator.is_quiescent());
    const Composite final_comp = layout.node(drawer).style.composite;
    expect_near(final_comp.tx, 0.0, 1e-5);
    expect_near(final_comp.ty, 0.0, 1e-5);
    expect_near(final_comp.a, 1.0, 1e-5);
    expect_near(final_comp.d, 1.0, 1e-5);
    expect_near(final_comp.opacity, 1.0, 1e-5);
    expect_near(final_comp.scroll_y, 48.0, 1e-5);
    check(layout.node(drawer).bounds == initial_bounds);

    // Quiescent tick emits zero ops.
    check(animator.tick(layout, 1.0 / 60.0) == 0);
    const MountBatch idle_batch = layout.commit();
    check(idle_batch.size() == 0);
}

void test_validation_and_pruning() {
    bool threw = false;
    try {
        SpringScalar bad(0.0, SpringSpec{0.0, 100.0, 10.0, 0.001, 0.001});
        (void)bad;
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    check(threw);

    threw = false;
    try {
        SpringScalar s(0.0);
        s.set_target(std::numeric_limits<double>::quiet_NaN());
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    check(threw);

    LayoutPipeline layout({200, 200});
    NodeSpec spec;
    spec.style.width = 200;
    spec.style.height = 200;
    const NodeId root = layout.create_node(kNoNode, spec);
    const NodeId child = layout.create_node(root, spec);
    (void)layout.commit();

    SpringAnimator animator;
    animator.bind(child);
    check(animator.size() == 1);
    layout.remove_node(child);
    (void)layout.commit();
    check(animator.tick(layout, 0.016) == 0);
    check(animator.size() == 0);
}

} // namespace

int main() {
    test_framerate_independence_all_regimes();
    test_damping_qualitative_invariants();
    test_velocity_preserving_retarget();
    test_reduced_motion_policy();
    test_layout_pipeline_dirty_composite_zero_relayout_repaint_allocs();
    test_validation_and_pruning();
    return 0;
}
