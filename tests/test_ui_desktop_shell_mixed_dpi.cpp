#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#ifdef _WIN32
#include <thread>
#endif

extern "C" {
struct kova_raw_win32_display_c_t {
    uint64_t display_id;
    int64_t left;
    int64_t top;
    int64_t right;
    int64_t bottom;
    int64_t work_left;
    int64_t work_top;
    int64_t work_right;
    int64_t work_bottom;
    float scale_factor;
    uint32_t primary;
};

struct kova_display_metrics_c_t {
    uint64_t display_id;
    float x;
    float y;
    float w;
    float h;
    float work_x;
    float work_y;
    float work_w;
    float work_h;
    float scale_factor;
    uint32_t primary;
    uint32_t _pad;
};

size_t kova_desktop_shell_test_normalize_displays(
    const kova_raw_win32_display_c_t* raw_displays,
    size_t raw_count,
    kova_display_metrics_c_t* out_displays,
    size_t capacity);
int32_t kova_desktop_shell_start_appearance_watch(void (*cb)(uint32_t, void*), void* user_data);
void kova_desktop_shell_stop_appearance_watch(void);
}

namespace {

void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << message << '\n';
        std::abort();
    }
}

void test_primary_one_x_secondary_two_x() {
    const kova_raw_win32_display_c_t raw[] = {
        {101, 0, 0, 1920, 1080, 0, 0, 1920, 1040, 1.0f, 1},
        {102, 1920, 0, 5760, 2160, 1920, 0, 5760, 2080, 2.0f, 0},
    };
    kova_display_metrics_c_t normalized[2]{};

    check(kova_desktop_shell_test_normalize_displays(raw, 2, normalized, 2) == 2,
          "production normalizer returned the wrong display count");
    check(normalized[0].x == 0.0f && normalized[0].w == 1920.0f,
          "production normalizer changed the primary bounds");
    check(normalized[1].x == 1920.0f && normalized[1].w == 3840.0f,
          "production normalizer did not preserve the secondary boundary");
    check(normalized[0].x + normalized[0].w == normalized[1].x,
          "production normalizer introduced a gap or overlap");
    check(normalized[1].scale_factor == 2.0f && normalized[1].primary == 0,
          "production normalizer lost the secondary content scale");
    check(normalized[1].work_x == 1920.0f && normalized[1].work_w == 3840.0f,
          "production normalizer changed the secondary work area");
}

void test_invalid_work_area_falls_back_to_monitor() {
    const kova_raw_win32_display_c_t raw[] = {
        {7, -1280, -100, 0, 900, 4, 4, 3, 3, NAN, 1},
    };
    kova_display_metrics_c_t normalized{};

    check(kova_desktop_shell_test_normalize_displays(raw, 1, &normalized, 1) == 1,
          "production normalizer rejected a valid monitor");
    check(normalized.work_x == normalized.x && normalized.work_y == normalized.y &&
              normalized.work_w == normalized.w && normalized.work_h == normalized.h,
          "production normalizer did not fall back to monitor work bounds");
    check(normalized.scale_factor == 1.0f,
          "production normalizer did not sanitize an invalid scale");
}

} // namespace

int main() {
    test_primary_one_x_secondary_two_x();
    test_invalid_work_area_falls_back_to_monitor();
#ifdef _WIN32
    auto noop = +[](uint32_t, void*) { kova_desktop_shell_stop_appearance_watch(); };
    std::thread t1([&]() { for (int i = 0; i < 100; ++i) { kova_desktop_shell_start_appearance_watch(noop, nullptr); kova_desktop_shell_stop_appearance_watch(); } });
    std::thread t2([&]() { for (int i = 0; i < 100; ++i) { kova_desktop_shell_start_appearance_watch(noop, nullptr); kova_desktop_shell_stop_appearance_watch(); } });
    t1.join(); t2.join(); kova_desktop_shell_stop_appearance_watch();
#endif
    return 0;
}
