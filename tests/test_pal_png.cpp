#include "kova/pal/kova_render_pal.h"
#include "kova/pal/kova_sys_pal.h"
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static uint32_t crc32_ieee(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static void append_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

static void append_le32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

static void append_png_chunk(std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& payload) {
    append_be32(out, static_cast<uint32_t>(payload.size()));
    const size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), payload.begin(), payload.end());
    append_be32(out, crc32_ieee(out.data() + start, out.size() - start));
}

static std::vector<uint8_t> make_png_header(uint32_t width, uint32_t height) {
    std::vector<uint8_t> png = {137, 80, 78, 71, 13, 10, 26, 10};
    std::vector<uint8_t> ihdr;
    append_be32(ihdr, width);
    append_be32(ihdr, height);
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0}); // 8-bit RGBA
    append_png_chunk(png, "IHDR", ihdr);
    append_png_chunk(png, "IDAT", {0x78, 0x9C, 0x03, 0x00, 0x00, 0x00, 0x00, 0x01});
    append_png_chunk(png, "IEND", {});
    return png;
}

static std::vector<uint8_t> make_webp_vp8x_header(uint32_t width, uint32_t height) {
    std::vector<uint8_t> webp = {'R', 'I', 'F', 'F'};
    append_le32(webp, 22u);
    webp.insert(webp.end(), {'W', 'E', 'B', 'P', 'V', 'P', '8', 'X'});
    append_le32(webp, 10u);
    append_le32(webp, 0u);
    const uint32_t w1 = width - 1u, h1 = height - 1u;
    webp.push_back(static_cast<uint8_t>(w1 & 0xFFu));
    webp.push_back(static_cast<uint8_t>((w1 >> 8) & 0xFFu));
    webp.push_back(static_cast<uint8_t>((w1 >> 16) & 0xFFu));
    webp.push_back(static_cast<uint8_t>(h1 & 0xFFu));
    webp.push_back(static_cast<uint8_t>((h1 >> 8) & 0xFFu));
    webp.push_back(static_cast<uint8_t>((h1 >> 16) & 0xFFu));
    return webp;
}

static std::vector<uint8_t> make_webp_vp8l_header(uint32_t width, uint32_t height) {
    std::vector<uint8_t> webp = {'R', 'I', 'F', 'F'};
    append_le32(webp, 17u);
    webp.insert(webp.end(), {'W', 'E', 'B', 'P', 'V', 'P', '8', 'L'});
    append_le32(webp, 5u);
    webp.push_back(0x2Fu);
    append_le32(webp, ((width - 1u) & 0x3FFFu) | (((height - 1u) & 0x3FFFu) << 14));
    return webp;
}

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

static bool check_decode_rejected(const std::vector<uint8_t>& bytes, const char* name) {
    uint32_t w = 12345u, h = 67890u;
    auto* decoded = kova_pal_decode_image_rgba(bytes.data(), bytes.size(), &w, &h);
    const bool ok = (decoded == nullptr && w == 0u && h == 0u);
    std::printf("reject decode %s ok=%d (w=%u h=%u)\n", name, ok, w, h);
    kova_pal_free(decoded);
    return ok;
}

static bool check_webp_encode_rejected(uint32_t width, uint32_t height, const char* name) {
    const uint8_t pixel[4] = {1, 2, 3, 255};
    size_t len = 999u;
    auto* encoded = kova_pal_encode_webp_rgba(pixel, width, height, &len);
    const bool ok = (encoded == nullptr && len == 0u);
    std::printf("reject webp encode %s ok=%d (len=%zu)\n", name, ok, len);
    kova_pal_free(encoded);
    return ok;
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

#if KOVA_UI_HAS_WEBP
    {
        size_t webp_len = 0;
        auto* webp = kova_pal_encode_webp_rgba(samples, 5, 1, &webp_len);
        uint32_t w = 0, h = 0;
        auto* decoded = webp ? kova_pal_decode_image_rgba(webp, webp_len, &w, &h) : nullptr;
        const bool webp_exact = decoded && w == 5u && h == 1u && !std::memcmp(decoded, samples, sizeof(samples));
        std::printf("webp lossless roundtrip %zu bytes, exact=%d\n", webp_len, webp_exact);
        kova_pal_free(decoded);
        kova_pal_free(webp);
        ok &= webp_exact;
    }
#endif

    // Oversized PNG / WIC inputs (single-side limit and total pixel/byte budget).
    ok &= check_decode_rejected(make_png_header(16385u, 1u), "png_16385x1");
    ok &= check_decode_rejected(make_png_header(1u, 16385u), "png_1x16385");
    ok &= check_decode_rejected(make_png_header(9000u, 9000u), "png_9000x9000");
    ok &= check_decode_rejected(make_png_header(16384u, 16384u), "png_16384x16384");
    ok &= check_decode_rejected(make_png_header(65536u, 65536u), "png_65536x65536");

    // Oversized WebP inputs (VP8X single-side + pixel budget, VP8L pixel budget).
    ok &= check_decode_rejected(make_webp_vp8x_header(16385u, 1u), "webp_vp8x_16385x1");
    ok &= check_decode_rejected(make_webp_vp8x_header(1u, 16385u), "webp_vp8x_1x16385");
    ok &= check_decode_rejected(make_webp_vp8x_header(16384u, 16384u), "webp_vp8x_16384x16384");
    ok &= check_decode_rejected(make_webp_vp8x_header(100000u, 100000u), "webp_vp8x_100000x100000");
    ok &= check_decode_rejected(make_webp_vp8l_header(9000u, 9000u), "webp_vp8l_9000x9000");
    ok &= check_decode_rejected(make_webp_vp8l_header(16383u, 16383u), "webp_vp8l_16383x16383");

    // Null / short decode inputs must zero out_w/out_h.
    {
        uint32_t w = 77u, h = 88u;
        ok &= (kova_pal_decode_image_rgba(nullptr, 0, &w, &h) == nullptr && w == 0u && h == 0u);
    }

    // WebP encode bounds: WEBP_MAX_DIMENSION (16383), pixel budget, INT_MAX/4 stride, and overflow.
    ok &= check_webp_encode_rejected(0u, 1u, "0x1");
    ok &= check_webp_encode_rejected(1u, 0u, "1x0");
    ok &= check_webp_encode_rejected(16384u, 1u, "16384x1");
    ok &= check_webp_encode_rejected(1u, 16384u, "1x16384");
    ok &= check_webp_encode_rejected(9000u, 9000u, "9000x9000");
    ok &= check_webp_encode_rejected(static_cast<uint32_t>(INT_MAX) / 4u, 1u, "INT_MAX_div_4");
    ok &= check_webp_encode_rejected(static_cast<uint32_t>(INT_MAX) / 4u + 1u, 1u, "INT_MAX_div_4_plus_1");
    ok &= check_webp_encode_rejected(0x40000000u, 1u, "u32_stride_wrap");
    ok &= check_webp_encode_rejected(UINT32_MAX, UINT32_MAX, "UINT32_MAXxUINT32_MAX");

    return !ok;
}
