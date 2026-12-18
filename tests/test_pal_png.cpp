#include "kova/pal/kova_render_pal.h"
#include "kova/pal/kova_sys_pal.h"
#include <cstdio>
#include <cstring>
#include <vector>

static bool check(const uint8_t* pixels, unsigned width, unsigned height, const char* name) {
    size_t size = 0;
    auto png = kova_pal_encode_png_rgba(pixels, width, height, &size);
    if (!png) return false;
    uint32_t w = 0, h = 0;
    auto decoded = kova_pal_decode_image_rgba(png, size, &w, &h);
    bool exact = decoded && w == width && h == height && !std::memcmp(decoded, pixels, w*h*4);
    std::printf("%s %zu bytes, exact=%d\n", name, size, exact);
    kova_pal_free(decoded);
    kova_pal_free(png);
    return exact && (width != 128 || size < 16384);
}

int main() {
    std::vector<uint8_t> image(128*128*4);
    bool ok = true;
    for (int gradient : {0, 1}) {
        for (int y = 0; y < 128; ++y) {
            for (int x = 0; x < 128; ++x) {
                auto p = &image[4*(128*y+x)];
                p[0] = gradient ? 2*x : 200;
                p[1] = gradient ? 2*y : 100;
                p[2] = gradient ? x+y : 50;
                p[3] = 255;
            }
        }
        ok &= check(image.data(), 128, 128, gradient ? "gradient" : "solid");
    }
    const uint8_t samples[] = {42,17,99,255, 0,0,0,0, 200,100,50,128, 13,241,77,1, 255,128,64,200};
    ok &= check(samples, 5, 1, "alpha");
    return !ok;
}
