#include "kova/ui/gpu_batch.hpp"

#include <cstdlib>

using namespace kova::ui;
using Kind = GpuPrimitiveKind;
static void check(bool ok) { if (!ok) std::abort(); }

static GpuBatchInstance item(Kind kind, BatchRect rect, uint32_t color = 0xffffffff) {
    return {rect, {}, {0,0,1,1}, kind, 0, color, 0xffffffff, 1, 0, {}};
}

static void batching() {
    GpuBatchEncoder e;
    e.push(item(Kind::Border, {0,0,1,1}));
    e.push(item(Kind::RoundedRect, {1,0,1,1}));
    e.push(item(Kind::Border, {2,0,1,1}));
    check(e.finish(4,4,false).draw_call_count == 3);
    auto b = e.finish(4,4);
    check(b.draw_call_count == 2 && b.pipeline_switches == 1 && b.instance_count == 3);
    check(b.instances[0].kind == Kind::RoundedRect && b.commands[1].count == 2);
    e.clear();
    e.push(item(Kind::ClipPush, {1,1,3,3}));
    e.push(item(Kind::ClipPush, {0,0,2,2}));
    e.push(item(Kind::ImageQuad, {0,0,4,4}));
    e.push(item(Kind::RoundedRect, {0,0,4,4}));
    e.push(item(Kind::ClipPop, {}));
    e.push(item(Kind::RoundedRect, {0,0,4,4}));
    unsigned draws = 0;
    e.dispatch(e.finish(4,4), [&](auto& cmd, auto instances) {
        check(instances.size() == 1 && cmd.scissor.left == 1);
        check(cmd.scissor.bottom == (draws == 2 ? 4 : 2));
        check(cmd.kind == (draws == 0 ? Kind::ImageQuad : Kind::RoundedRect));
        ++draws;
    });
    check(draws == 3);
}

int main() {
    batching();
}
