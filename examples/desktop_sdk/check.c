#include <kova/ffi/kova_ui_host_abi.h>

int main(void) {
    if (kova_ui_host_abi_version() != KOVA_UI_ABI_VERSION) return 1;
    kova_ui_host_t* host = kova_ui_host_create(320.0f, 160.0f);
    if (!host) return 2;
    kova_ui_node_desc_c_t root = {KOVA_UI_PRIM_VIEW, KOVA_UI_DIR_COLUMN, 1u, 320.0f, 160.0f, 0.0f, 4.0f, 4.0f, false, "root", ""};
    kova_ui_node_desc_c_t input = {KOVA_UI_PRIM_INPUT, KOVA_UI_DIR_ROW, 10u, 300.0f, 32.0f, 0.0f, 0.0f, 0.0f, true, "filter", "init"};
    kova_ui_node_desc_c_t canvas = {KOVA_UI_PRIM_CANVAS, KOVA_UI_DIR_ROW, 6u, 300.0f, 112.0f, 0.0f, 0.0f, 0.0f, false, "grid", ""};
    uint32_t root_id = kova_ui_host_mount_node(host, KOVA_UI_NO_NODE, &root);
    uint32_t input_id = kova_ui_host_mount_node(host, root_id, &input);
    uint32_t canvas_id = kova_ui_host_mount_node(host, root_id, &canvas);
    if (!root_id || !input_id || !canvas_id) { kova_ui_host_destroy(host); return 3; }
    if (kova_ui_host_commit(host) == 0) { kova_ui_host_destroy(host); return 4; }
    if (!kova_ui_host_input_text(host, input_id, "kova", 4)) { kova_ui_host_destroy(host); return 5; }
    kova_ui_rgba_c_t bg = {16, 24, 32, 255};
    kova_ui_draw_bar_c_t bar = {{4.0f, 4.0f, 64.0f, 24.0f}, {32, 160, 192, 255}, 0.0f, "cell-0"};
    if (!kova_ui_host_paint_drawn_bars(host, canvas_id, bg, &bar, 1)) { kova_ui_host_destroy(host); return 6; }
    kova_ui_rgba_c_t sample = {0, 0, 0, 0};
    if (!kova_ui_host_sample_drawn_pixel(host, canvas_id, 10, 10, &sample) || sample.b != 192) {
        kova_ui_host_destroy(host);
        return 7;
    }
    kova_ui_host_destroy(host);
    /* Recreate a second host instance to verify clean teardown & re-initialization. */
    kova_ui_host_t* next = kova_ui_host_create(320.0f, 160.0f);
    if (!next) return 8;
    kova_ui_host_destroy(next);
    return 0;
}
