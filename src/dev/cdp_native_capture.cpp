#include "kova/dev/cdp_native_capture.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace kova::dev {

std::string_view to_string(CaptureEvidenceKind kind) noexcept {
    switch (kind) {
    case CaptureEvidenceKind::SimSemanticOnly: return "sim_semantic_only";
    case CaptureEvidenceKind::SoftwareReference: return "software_reference";
    case CaptureEvidenceKind::GpuOffscreen: return "gpu_offscreen";
    case CaptureEvidenceKind::RealNativeWindow: return "real_native_window";
    }
    return "software_reference";
}

CapturePixelToleranceReport evaluate_capture_pixel_tolerance(
    const std::vector<uint8_t>& baseline_rgba,
    const std::vector<uint8_t>& candidate_rgba,
    uint32_t max_allowed_channel_diff,
    double max_allowed_rmse) {
    CapturePixelToleranceReport rep;
    if (baseline_rgba.empty() || baseline_rgba.size() != candidate_rgba.size()) {
        rep.ok = false;
        rep.detail = "empty_or_mismatched_rgba_buffer_length";
        return rep;
    }
    uint32_t max_diff = 0;
    double sq_sum = 0.0;
    for (size_t i = 0; i < baseline_rgba.size(); ++i) {
        const uint32_t a = baseline_rgba[i];
        const uint32_t b = candidate_rgba[i];
        const uint32_t d = (a >= b) ? (a - b) : (b - a);
        if (d > max_diff) max_diff = d;
        sq_sum += static_cast<double>(d) * static_cast<double>(d);
    }
    rep.ok = true;
    rep.max_channel_diff = max_diff;
    rep.rmse = std::sqrt(sq_sum / static_cast<double>(baseline_rgba.size()));
    rep.within_tolerance =
        (rep.max_channel_diff <= max_allowed_channel_diff) && (rep.rmse <= max_allowed_rmse);
    rep.detail = rep.within_tolerance ? "within_declared_tolerance" : "exceeded_declared_tolerance";
    return rep;
}

namespace {

constexpr int kCdpErrInvalidRequest = -32600;
constexpr int kCdpErrMethodNotSupported = -32601;
constexpr int kCdpErrCapabilityUnsupported = -32001;
constexpr int kCdpErrStaleTargetOrSession = -32002;
constexpr int kCdpErrCoordinateOutOfClip = -32003;
constexpr int kCdpErrCaptureBackendFailed = -32004;
constexpr int kCdpErrRequestCancelled = -32007;

void append_json_escaped(std::string& out, std::string_view text) {
    out.push_back('"');
    for (unsigned char ch : text) {
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (ch < 0x20) {
                char buf[7];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                out += buf;
            } else {
                out.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
    out.push_back('"');
}

std::string json_quote(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    append_json_escaped(out, s);
    return out;
}

std::string format_num(double v) {
    if (std::fabs(v - std::round(v)) < 1e-6) {
        return std::to_string(static_cast<long long>(std::llround(v)));
    }
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.4f", v);
    return std::string(buf);
}

std::string base64_encode_bytes(const uint8_t* data, size_t len) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2u) / 3u) * 4u);
    for (size_t i = 0; i < len; i += 3u) {
        const uint32_t b0 = data[i];
        const uint32_t b1 = (i + 1u < len) ? data[i + 1u] : 0u;
        const uint32_t b2 = (i + 2u < len) ? data[i + 2u] : 0u;
        const uint32_t triple = (b0 << 16u) | (b1 << 8u) | b2;
        out.push_back(kTable[(triple >> 18u) & 0x3Fu]);
        out.push_back(kTable[(triple >> 12u) & 0x3Fu]);
        out.push_back((i + 1u < len) ? kTable[(triple >> 6u) & 0x3Fu] : '=');
        out.push_back((i + 2u < len) ? kTable[triple & 0x3Fu] : '=');
    }
    return out;
}

// Self-contained FIPS 180-4 SHA-256 for deterministic content_sha256 across Linux & macOS.
uint32_t rotr32(uint32_t x, unsigned n) noexcept {
    return (x >> n) | (x << (32u - n));
}

std::string sha256_hex(const uint8_t* data, size_t len) {
    static constexpr uint32_t kK[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };

    const uint64_t bit_len = static_cast<uint64_t>(len) * 8ULL;
    std::vector<uint8_t> msg(data, data + len);
    msg.push_back(0x80u);
    while ((msg.size() % 64u) != 56u) msg.push_back(0x00u);
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFu));
    }

    for (size_t off = 0; off < msg.size(); off += 64u) {
        uint32_t w[64];
        for (size_t i = 0; i < 16u; ++i) {
            w[i] = (static_cast<uint32_t>(msg[off + i * 4u]) << 24u) |
                   (static_cast<uint32_t>(msg[off + i * 4u + 1u]) << 16u) |
                   (static_cast<uint32_t>(msg[off + i * 4u + 2u]) << 8u) |
                   static_cast<uint32_t>(msg[off + i * 4u + 3u]);
        }
        for (size_t i = 16u; i < 64u; ++i) {
            const uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
            const uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
            w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (size_t i = 0; i < 64u; ++i) {
            const uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = hh + S1 + ch + kK[i] + w[i];
            const uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = S0 + maj;
            hh = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    char hex[65];
    for (int i = 0; i < 8; ++i) {
        std::snprintf(hex + i * 8, 9, "%08x", h[i]);
    }
    return std::string(hex, 64);
}

// IEEE 802.3 CRC-32 & Adler-32 for standards-compliant RFC 2083 PNG encoding.
uint32_t png_crc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1u) ? ((crc >> 1u) ^ 0xEDB88320u) : (crc >> 1u);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

uint32_t zlib_adler32(const uint8_t* data, size_t len) {
    uint32_t a = 1u;
    uint32_t b = 0u;
    for (size_t i = 0; i < len; ++i) {
        a = (a + data[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16u) | a;
}

void push_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24u) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16u) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void write_png_chunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* payload, size_t len) {
    push_be32(out, static_cast<uint32_t>(len));
    const size_t crc_start = out.size();
    out.insert(out.end(), reinterpret_cast<const uint8_t*>(type), reinterpret_cast<const uint8_t*>(type) + 4);
    if (len > 0 && payload != nullptr) {
        out.insert(out.end(), payload, payload + len);
    }
    const uint32_t crc = png_crc32(out.data() + crc_start, 4u + len);
    push_be32(out, crc);
}

std::vector<uint8_t> encode_rgba_png(const uint8_t* rgba, uint32_t width, uint32_t height) {
    const size_t row_bytes = static_cast<size_t>(width) * 4u;
    std::vector<uint8_t> raw;
    raw.reserve(static_cast<size_t>(height) * (1u + row_bytes));
    for (uint32_t y = 0; y < height; ++y) {
        raw.push_back(0x00u); // Filter type 0 (None)
        const uint8_t* row = rgba + static_cast<size_t>(y) * row_bytes;
        raw.insert(raw.end(), row, row + row_bytes);
    }

    std::vector<uint8_t> zstream;
    zstream.reserve(raw.size() + (raw.size() / 32768u + 2u) * 5u + 6u);
    zstream.push_back(0x78u);
    zstream.push_back(0x01u);

    size_t pos = 0;
    while (pos < raw.size() || raw.empty()) {
        const size_t chunk = std::min<size_t>(32768u, raw.size() - pos);
        const bool is_final = (pos + chunk >= raw.size());
        zstream.push_back(is_final ? 0x01u : 0x00u);
        const uint16_t len16 = static_cast<uint16_t>(chunk);
        const uint16_t nlen16 = static_cast<uint16_t>(~len16);
        zstream.push_back(static_cast<uint8_t>(len16 & 0xFFu));
        zstream.push_back(static_cast<uint8_t>((len16 >> 8u) & 0xFFu));
        zstream.push_back(static_cast<uint8_t>(nlen16 & 0xFFu));
        zstream.push_back(static_cast<uint8_t>((nlen16 >> 8u) & 0xFFu));
        if (chunk > 0) {
            zstream.insert(zstream.end(), raw.data() + pos, raw.data() + pos + chunk);
        }
        pos += chunk;
        if (raw.empty()) break;
    }
    push_be32(zstream, zlib_adler32(raw.data(), raw.size()));

    std::vector<uint8_t> png = {137u, 80u, 78u, 71u, 13u, 10u, 26u, 10u};
    uint8_t ihdr[13];
    ihdr[0] = static_cast<uint8_t>((width >> 24u) & 0xFFu);
    ihdr[1] = static_cast<uint8_t>((width >> 16u) & 0xFFu);
    ihdr[2] = static_cast<uint8_t>((width >> 8u) & 0xFFu);
    ihdr[3] = static_cast<uint8_t>(width & 0xFFu);
    ihdr[4] = static_cast<uint8_t>((height >> 24u) & 0xFFu);
    ihdr[5] = static_cast<uint8_t>((height >> 16u) & 0xFFu);
    ihdr[6] = static_cast<uint8_t>((height >> 8u) & 0xFFu);
    ihdr[7] = static_cast<uint8_t>(height & 0xFFu);
    ihdr[8] = 8u;  // 8-bit
    ihdr[9] = 6u;  // RGBA truecolor with alpha
    ihdr[10] = 0u;
    ihdr[11] = 0u;
    ihdr[12] = 0u;
    write_png_chunk(png, "IHDR", ihdr, sizeof(ihdr));
    write_png_chunk(png, "IDAT", zstream.data(), zstream.size());
    write_png_chunk(png, "IEND", nullptr, 0u);
    return png;
}

struct RgbaColor {
    uint8_t r = 0, g = 0, b = 0, a = 255;
};

void fill_rect_rgba(std::vector<uint8_t>& buf,
                    int img_w,
                    int img_h,
                    int x0,
                    int y0,
                    int x1,
                    int y1,
                    RgbaColor c) {
    const int cx0 = std::clamp(x0, 0, img_w);
    const int cy0 = std::clamp(y0, 0, img_h);
    const int cx1 = std::clamp(x1, 0, img_w);
    const int cy1 = std::clamp(y1, 0, img_h);
    for (int y = cy0; y < cy1; ++y) {
        uint8_t* row = buf.data() + (static_cast<size_t>(y) * static_cast<size_t>(img_w)) * 4u;
        for (int x = cx0; x < cx1; ++x) {
            row[x * 4 + 0] = c.r;
            row[x * 4 + 1] = c.g;
            row[x * 4 + 2] = c.b;
            row[x * 4 + 3] = c.a;
        }
    }
}

void stamp_text_glyphs(std::vector<uint8_t>& buf,
                       int img_w,
                       int img_h,
                       int box_x0,
                       int box_y0,
                       int box_x1,
                       int box_y1,
                       std::string_view text,
                       double scale,
                       RgbaColor fg) {
    const int cell_w = std::max(1, static_cast<int>(std::round(5.0 * scale)));
    const int cell_h = std::max(1, static_cast<int>(std::round(8.0 * scale)));
    const int pad = std::max(1, static_cast<int>(std::round(4.0 * scale)));
    int pen_x = box_x0 + pad;
    const int pen_y = box_y0 + pad;
    if (pen_y + cell_h > box_y1) return;

    for (unsigned char ch : text) {
        if (pen_x + cell_w > box_x1) break;
        if (ch != ' ') {
            const uint32_t bits = (static_cast<uint32_t>(ch) * 2654435761u) | 0x8001u;
            for (int gy = 0; gy < 4; ++gy) {
                for (int gx = 0; gx < 4; ++gx) {
                    if ((bits >> (gy * 4 + gx)) & 1u) {
                        const int px0 = pen_x + (gx * cell_w) / 4;
                        const int py0 = pen_y + (gy * cell_h) / 4;
                        const int px1 = std::min(box_x1, px0 + std::max(1, cell_w / 4));
                        const int py1 = std::min(box_y1, py0 + std::max(1, cell_h / 4));
                        fill_rect_rgba(buf, img_w, img_h, px0, py0, px1, py1, fg);
                    }
                }
            }
        }
        pen_x += cell_w + std::max(1, static_cast<int>(std::round(1.0 * scale)));
    }
}

void blit_drawn_surface_rgba(std::vector<uint8_t>& dst,
                             uint32_t dst_w,
                             uint32_t dst_h,
                             double clip_x0,
                             double clip_y0,
                             double eff_scale,
                             const HeadlessCaptureConfig& hcfg) {
    if (!hcfg.has_drawn_surface || hcfg.drawn_width == 0 || hcfg.drawn_height == 0) return;
    const size_t expected =
        static_cast<size_t>(hcfg.drawn_width) * static_cast<size_t>(hcfg.drawn_height) * 4u;
    if (hcfg.drawn_rgba.size() < expected) return;

    for (uint32_t sy = 0; sy < hcfg.drawn_height; ++sy) {
        const double ly0 = static_cast<double>(hcfg.drawn_y + sy);
        const double ly1 = ly0 + 1.0;
        const int py0 = std::clamp(static_cast<int>(std::floor((ly0 - clip_y0) * eff_scale)),
                                   0, static_cast<int>(dst_h));
        const int py1 = std::clamp(static_cast<int>(std::ceil((ly1 - clip_y0) * eff_scale)),
                                   0, static_cast<int>(dst_h));
        if (py1 <= py0) continue;
        for (uint32_t sx = 0; sx < hcfg.drawn_width; ++sx) {
            const double lx0 = static_cast<double>(hcfg.drawn_x + sx);
            const double lx1 = lx0 + 1.0;
            const int px0 = std::clamp(static_cast<int>(std::floor((lx0 - clip_x0) * eff_scale)),
                                       0, static_cast<int>(dst_w));
            const int px1 = std::clamp(static_cast<int>(std::ceil((lx1 - clip_x0) * eff_scale)),
                                       0, static_cast<int>(dst_w));
            if (px1 <= px0) continue;
            const size_t sidx = (static_cast<size_t>(sy) * hcfg.drawn_width + sx) * 4u;
            const RgbaColor c{hcfg.drawn_rgba[sidx + 0], hcfg.drawn_rgba[sidx + 1],
                              hcfg.drawn_rgba[sidx + 2], hcfg.drawn_rgba[sidx + 3]};
            fill_rect_rgba(dst, static_cast<int>(dst_w), static_cast<int>(dst_h),
                           px0, py0, px1, py1, c);
        }
    }
}

void rasterize_scene_rgba(const std::vector<DevSceneNodeSnapshot>& nodes,
                          const MinimalDevAppSnapshot& snap,
                          double clip_x0,
                          double clip_y0,
                          double eff_scale,
                          uint32_t out_w,
                          uint32_t out_h,
                          const HeadlessCaptureConfig& hcfg,
                          std::vector<uint8_t>& out_rgba) {
    out_rgba.assign(static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * 4u, 0u);
    const int iw = static_cast<int>(out_w);
    const int ih = static_cast<int>(out_h);

    // Base background canvas (#F8FAFC)
    fill_rect_rgba(out_rgba, iw, ih, 0, 0, iw, ih, RgbaColor{248, 250, 252, 255});

    std::unordered_map<int64_t, const DevSceneNodeSnapshot*> by_id;
    by_id.reserve(nodes.size());
    for (const auto& n : nodes) by_id.emplace(n.backend_node_id, &n);

    auto paint_pass = [&](bool overlay_pass) {
        for (const auto& target : nodes) {
            bool inside_overlay = false;
            std::vector<const DevSceneNodeSnapshot*> chain;
            const DevSceneNodeSnapshot* cur = &target;
            while (cur != nullptr) {
                if (cur->primitive == "OVERLAY" || cur->role == "dialog") inside_overlay = true;
                chain.push_back(cur);
                if (cur->parent_backend_node_id == 0) break;
                auto it = by_id.find(cur->parent_backend_node_id);
                cur = (it != by_id.end()) ? it->second : nullptr;
            }
            if (inside_overlay != overlay_pass) continue;
            if (inside_overlay && !snap.popup_open) continue;
            std::reverse(chain.begin(), chain.end());

            double origin_x = 0.0;
            double origin_y = 0.0;
            double anc_x0 = -1e9;
            double anc_y0 = -1e9;
            double anc_x1 = 1e9;
            double anc_y1 = 1e9;

            for (size_t i = 0; i < chain.size(); ++i) {
                const auto* n = chain[i];
                double nx = origin_x + static_cast<double>(n->local_x);
                double ny = origin_y + static_cast<double>(n->local_y);
                double nw = static_cast<double>(n->width);
                double nh = static_cast<double>(n->height);

                if (n->primitive == "OVERLAY" || n->role == "dialog") {
                    nx = 0.0;
                    ny = 0.0;
                    nw = std::max(nw, 320.0);
                    nh = std::max(nh, 160.0);
                }

                if (i + 1 == chain.size()) {
                    const double vx0 = std::max(nx, anc_x0);
                    const double vy0 = std::max(ny, anc_y0);
                    const double vx1 = std::min(nx + nw, anc_x1);
                    const double vy1 = std::min(ny + nh, anc_y1);
                    if (vx1 <= vx0 || vy1 <= vy0) break;

                    const int px0 = static_cast<int>(std::floor((vx0 - clip_x0) * eff_scale));
                    const int py0 = static_cast<int>(std::floor((vy0 - clip_y0) * eff_scale));
                    const int px1 = static_cast<int>(std::ceil((vx1 - clip_x0) * eff_scale));
                    const int py1 = static_cast<int>(std::ceil((vy1 - clip_y0) * eff_scale));

                    // Hybrid offscreen honesty (KOV-970): if host does not composite native peer islands,
                    // leave the native peer hole unrendered rather than faking a native widget picture!
                    if (!hcfg.host_composites_native_islands && !target.native_peer_id.empty()) {
                        fill_rect_rgba(out_rgba, iw, ih, px0, py0, px1, py1,
                                       RgbaColor{226, 232, 240, 255});
                        break;
                    }

                    if (target.role == "button") {
                        const RgbaColor bg = target.enabled ? RgbaColor{37, 99, 235, 255}
                                                            : RgbaColor{148, 163, 184, 255};
                        fill_rect_rgba(out_rgba, iw, ih, px0, py0, px1, py1, bg);
                    } else if (target.role == "textbox" || target.primitive == "INPUT") {
                        const RgbaColor border = target.focused ? RgbaColor{37, 99, 235, 255}
                                                                : RgbaColor{203, 213, 225, 255};
                        fill_rect_rgba(out_rgba, iw, ih, px0, py0, px1, py1, border);
                        fill_rect_rgba(out_rgba, iw, ih, px0 + 2, py0 + 2, px1 - 2, py1 - 2,
                                       RgbaColor{255, 255, 255, 255});
                        stamp_text_glyphs(out_rgba, iw, ih, px0 + 2, py0 + 2, px1 - 2, py1 - 2,
                                          target.value, eff_scale, RgbaColor{15, 23, 42, 255});
                    } else if (target.primitive == "SCROLL") {
                        fill_rect_rgba(out_rgba, iw, ih, px0, py0, px1, py1,
                                       RgbaColor{241, 245, 249, 255});
                    } else if (target.role == "listitem") {
                        fill_rect_rgba(out_rgba, iw, ih, px0, py0, px1, py1 - 1,
                                       RgbaColor{255, 255, 255, 255});
                    } else if (target.primitive == "OVERLAY" || target.role == "dialog") {
                        fill_rect_rgba(out_rgba, iw, ih, px0, py0, px1, py1,
                                       RgbaColor{30, 41, 59, 255});
                    } else if (target.primitive == "TEXT" && !target.value.empty()) {
                        const RgbaColor fg = inside_overlay ? RgbaColor{255, 255, 255, 255}
                                                            : RgbaColor{15, 23, 42, 255};
                        stamp_text_glyphs(out_rgba, iw, ih, px0, py0, px1, py1,
                                          target.value, eff_scale, fg);
                    }
                    break;
                }

                if (n->clips_children) {
                    anc_x0 = std::max(anc_x0, nx);
                    anc_y0 = std::max(anc_y0, ny);
                    anc_x1 = std::min(anc_x1, nx + nw);
                    anc_y1 = std::min(anc_y1, ny + nh);
                }
                origin_x = nx - static_cast<double>(n->scroll_x);
                origin_y = ny - static_cast<double>(n->scroll_y);
            }
        }
    };

    paint_pass(false);
    blit_drawn_surface_rgba(out_rgba, out_w, out_h, clip_x0, clip_y0, eff_scale, hcfg);
    paint_pass(true);
}

std::string format_capture_receipt_json(const NativeCaptureFrame& f) {
    std::string out = "{";
    out += "\"ok\":" + std::string(f.ok ? "true" : "false");
    out += ",\"cdp_error_code\":" + std::to_string(f.cdp_error_code);
    out += ",\"error_code\":" + json_quote(f.error_code);
    out += ",\"diagnostic\":" + json_quote(f.diagnostic);
    out += ",\"capture_kind\":" + json_quote(to_string(f.capture_kind));
    out += ",\"software_fallback_used\":" + std::string(f.software_fallback_used ? "true" : "false");
    out += ",\"ui_clock_ms\":" + std::to_string(f.ui_clock_ms);
    out += ",\"build_epoch\":" + std::to_string(f.build_epoch);
    out += ",\"gpu_device_generation\":" + std::to_string(f.gpu_device_generation);
    out += ",\"gpu_device_lost_recovered\":" +
           std::string(f.gpu_device_lost_recovered ? "true" : "false");
    out += ",\"worktree_id\":" + json_quote(f.worktree_id);
    out += ",\"application_run_id\":" + json_quote(f.application_run_id);
    out += ",\"source_revision\":" + json_quote(f.source_revision);
    out += ",\"build_identity\":" + json_quote(f.build_identity);
    out += ",\"target_id\":" + json_quote(f.target_id);
    out += ",\"cdp_session_id\":" + json_quote(f.cdp_session_id);
    out += ",\"code_epoch\":" + std::to_string(f.code_epoch);
    out += ",\"state_revision\":" + std::to_string(f.state_revision);
    out += ",\"frame_id\":" + std::to_string(f.frame_id);
    out += ",\"encoded_width\":" + std::to_string(f.encoded_width);
    out += ",\"encoded_height\":" + std::to_string(f.encoded_height);
    out += ",\"damage_rect\":{\"x\":" + std::to_string(f.damage_x) +
           ",\"y\":" + std::to_string(f.damage_y) +
           ",\"width\":" + std::to_string(f.damage_width) +
           ",\"height\":" + std::to_string(f.damage_height) + "}";
    out += ",\"content_sha256\":" + json_quote(f.png_sha256);
    out += ",\"rgba_sha256\":" + json_quote(f.rgba_sha256);
    out += ",\"coherence_mode\":\"atomic\"";
    out += ",\"unrendered_native_islands\":[";
    for (size_t i = 0; i < f.unrendered_native_islands.size(); ++i) {
        if (i > 0) out += ",";
        const auto& h = f.unrendered_native_islands[i];
        out += "{\"backend_node_id\":" + std::to_string(h.backend_node_id) +
               ",\"native_peer_id\":" + json_quote(h.native_peer_id) +
               ",\"x\":" + format_num(h.x) +
               ",\"y\":" + format_num(h.y) +
               ",\"width\":" + format_num(h.width) +
               ",\"height\":" + format_num(h.height) + "}";
    }
    out += "]";
    out += ",\"occlusion_regions\":[";
    for (size_t i = 0; i < f.occlusion_regions.size(); ++i) {
        if (i > 0) out += ",";
        const auto& oc = f.occlusion_regions[i];
        out += "{\"x\":" + format_num(oc.x) +
               ",\"y\":" + format_num(oc.y) +
               ",\"width\":" + format_num(oc.width) +
               ",\"height\":" + format_num(oc.height) +
               ",\"reason\":" + json_quote(oc.reason) + "}";
    }
    out += "]";
    out += ",\"missing_system_effects\":[\"system_window_shadow\",\"ime_candidate_window\",\"os_menu_bar\"]";
    out += "}";
    return out;
}

} // namespace

CdpNativeCaptureManager::CdpNativeCaptureManager(DevSession& session) : session_(session) {}

void CdpNativeCaptureManager::set_fault_injection(bool fail_backend, bool stale_texture_reuse) {
    std::lock_guard<std::mutex> lock(mutex_);
    inject_backend_failure_ = fail_backend;
    inject_stale_texture_reuse_ = stale_texture_reuse;
}

void CdpNativeCaptureManager::configure_headless_capture(const HeadlessCaptureConfig& cfg) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto prev_drawn = headless_cfg_.has_drawn_surface;
    auto prev_rgba = std::move(headless_cfg_.drawn_rgba);
    const uint32_t px = headless_cfg_.drawn_x;
    const uint32_t py = headless_cfg_.drawn_y;
    const uint32_t pw = headless_cfg_.drawn_width;
    const uint32_t ph = headless_cfg_.drawn_height;
    headless_cfg_ = cfg;
    if (!cfg.has_drawn_surface && prev_drawn) {
        headless_cfg_.has_drawn_surface = true;
        headless_cfg_.drawn_x = px;
        headless_cfg_.drawn_y = py;
        headless_cfg_.drawn_width = pw;
        headless_cfg_.drawn_height = ph;
        headless_cfg_.drawn_rgba = std::move(prev_rgba);
    }
}

HeadlessCaptureConfig CdpNativeCaptureManager::headless_capture_config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return headless_cfg_;
}

bool CdpNativeCaptureManager::advance_ui_clock_to(uint64_t target_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (target_ms < headless_cfg_.ui_clock_ms) {
        return false;
    }
    headless_cfg_.ui_clock_ms = target_ms;
    ++headless_cfg_.ui_clock_step_seq;
    return true;
}

void CdpNativeCaptureManager::attach_drawn_surface_readback(uint32_t x,
                                                            uint32_t y,
                                                            uint32_t width,
                                                            uint32_t height,
                                                            std::vector<uint8_t> rgba) {
    std::lock_guard<std::mutex> lock(mutex_);
    headless_cfg_.has_drawn_surface = (width > 0 && height > 0 && rgba.size() >= static_cast<size_t>(width) * height * 4u);
    headless_cfg_.drawn_x = x;
    headless_cfg_.drawn_y = y;
    headless_cfg_.drawn_width = width;
    headless_cfg_.drawn_height = height;
    headless_cfg_.drawn_rgba = std::move(rgba);
}

void CdpNativeCaptureManager::set_hybrid_host_evidence(
    std::vector<NativeIslandHoleSpec> native_islands,
    std::vector<OcclusionRegionSpec> occlusions,
    bool host_composites_native_islands) {
    std::lock_guard<std::mutex> lock(mutex_);
    explicit_native_islands_ = std::move(native_islands);
    explicit_occlusions_ = std::move(occlusions);
    headless_cfg_.host_composites_native_islands = host_composites_native_islands;
}

void CdpNativeCaptureManager::inject_gpu_device_loss(bool auto_recover) {
    std::lock_guard<std::mutex> lock(mutex_);
    gpu_device_lost_ = true;
    auto_recover_device_loss_ = auto_recover;
}

uint64_t CdpNativeCaptureManager::gpu_device_generation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return gpu_device_generation_;
}

NativeCaptureFrame CdpNativeCaptureManager::last_receipt() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_receipt_;
}

NativeCaptureFrame CdpNativeCaptureManager::capture_target_frame(
    DevHostProcess& proc,
    std::string_view target_id,
    std::string_view cdp_session_id,
    const CaptureClipSpec& clip) {
    std::lock_guard<std::mutex> lock(mutex_);
    NativeCaptureFrame out;
    out.worktree_id = proc.config().worktree_id;
    out.application_run_id = proc.config().application_run_id;
    out.source_revision = proc.config().source_revision;
    out.build_identity = proc.config().build_identity;
    out.target_id = std::string(target_id);
    out.cdp_session_id = std::string(cdp_session_id);
    out.code_epoch = proc.code_epoch();
    out.build_epoch = proc.code_epoch();
    out.state_revision = proc.state_revision();
    out.ui_clock_ms = headless_cfg_.ui_clock_ms;
    out.gpu_device_generation = gpu_device_generation_;

    // Hard policy (KOV-610 / KOV-946): SimSemanticOnly (headless_cdp_harness) has no pixel surface!
    if (proc.capabilities().backend == "headless_cdp_harness") {
        out.capture_kind = CaptureEvidenceKind::SimSemanticOnly;
        out.ok = false;
        out.cdp_error_code = kCdpErrCaptureBackendFailed;
        out.error_code = "CAPTURE_BACKEND_FAILED";
        out.diagnostic = "headless_cdp_harness is sim_semantic_only and has no mounted pixel surface";
        last_receipt_ = out;
        return out;
    }

    if (inject_backend_failure_) {
        out.ok = false;
        out.cdp_error_code = kCdpErrCaptureBackendFailed;
        out.error_code = "CAPTURE_BACKEND_FAILED";
        out.diagnostic = "native capture backend readback failed (no silent placeholder)";
        last_receipt_ = out;
        return out;
    }

    // Runtime GPU Device Loss handling & automatic barrier recovery (KOV-994):
    if (gpu_device_lost_) {
        if (!auto_recover_device_loss_) {
            out.ok = false;
            out.cdp_error_code = kCdpErrCaptureBackendFailed;
            out.error_code = "GPU_DEVICE_LOST";
            out.diagnostic = "GPU device lost during capture and auto_recover_device_loss is disabled";
            last_receipt_ = out;
            return out;
        }
        gpu_device_lost_ = false;
        ++gpu_device_generation_;
        out.gpu_device_generation = gpu_device_generation_;
        out.gpu_device_lost_recovered = true;
    }

    // Headless GPU -> Software deterministic fallback & GPU-only shader fail-closed gate (KOV-954):
    if (!headless_cfg_.gpu_available && headless_cfg_.has_unsupported_gpu_only_shader) {
        out.capture_kind = CaptureEvidenceKind::SoftwareReference;
        out.software_fallback_used = true;
        out.ok = false;
        out.cdp_error_code = kCdpErrCapabilityUnsupported;
        out.error_code = "UNSUPPORTED_GPU_ONLY_SHADER_IN_SOFTWARE_FALLBACK";
        out.diagnostic = "fail-closed: scene requires GPU-only custom shader on runner without GPU";
        last_receipt_ = out;
        return out;
    }

    const auto nodes = proc.inspect_scene_nodes(target_id);
    if (nodes.empty()) {
        out.ok = false;
        out.cdp_error_code = kCdpErrStaleTargetOrSession;
        out.error_code = "STALE_TARGET_OR_SESSION";
        out.diagnostic = "target window has no live mounted scene";
        last_receipt_ = out;
        return out;
    }

    // Collect unrendered native islands for hybrid/mobile snapshot honesty (KOV-970):
    for (const auto& island : explicit_native_islands_) {
        if (!island.composited_by_host || !headless_cfg_.host_composites_native_islands ||
            headless_cfg_.force_offscreen_mode) {
            NativeIslandHoleSpec hole = island;
            hole.composited_by_host = false;
            out.unrendered_native_islands.push_back(std::move(hole));
        }
    }
    if (!headless_cfg_.host_composites_native_islands) {
        std::unordered_map<int64_t, const DevSceneNodeSnapshot*> by_id;
        for (const auto& n : nodes) by_id.emplace(n.backend_node_id, &n);
        for (const auto& n : nodes) {
            if (n.native_peer_id.empty()) continue;
            bool already_listed = false;
            for (const auto& ex : out.unrendered_native_islands) {
                if (ex.backend_node_id == n.backend_node_id) {
                    already_listed = true;
                    break;
                }
            }
            if (already_listed) continue;
            double ox = 0.0;
            double oy = 0.0;
            const DevSceneNodeSnapshot* cur = &n;
            std::vector<const DevSceneNodeSnapshot*> chain;
            while (cur != nullptr) {
                chain.push_back(cur);
                if (cur->parent_backend_node_id == 0) break;
                auto pit = by_id.find(cur->parent_backend_node_id);
                cur = (pit != by_id.end()) ? pit->second : nullptr;
            }
            std::reverse(chain.begin(), chain.end());
            for (size_t ci = 0; ci + 1 < chain.size(); ++ci) {
                ox += chain[ci]->local_x - chain[ci]->scroll_x;
                oy += chain[ci]->local_y - chain[ci]->scroll_y;
            }
            out.unrendered_native_islands.push_back(NativeIslandHoleSpec{
                .backend_node_id = n.backend_node_id,
                .native_peer_id = n.native_peer_id,
                .x = ox + n.local_x,
                .y = oy + n.local_y,
                .width = n.width,
                .height = n.height,
                .composited_by_host = false,
            });
        }
    }
    out.occlusion_regions = explicit_occlusions_;

    const bool window_server_ok =
        proc.capabilities().graphics_probe.window_server_available &&
        !headless_cfg_.force_offscreen_mode;
    const bool has_unrendered_islands = !out.unrendered_native_islands.empty();

    if (headless_cfg_.require_real_native_window && (!window_server_ok || has_unrendered_islands)) {
        out.ok = false;
        out.cdp_error_code = kCdpErrCapabilityUnsupported;
        out.error_code = has_unrendered_islands
                             ? "HONESTY_VIOLATION_UNRENDERED_NATIVE_ISLANDS"
                             : "WINDOW_SERVER_UNAVAILABLE_FOR_REAL_NATIVE";
        out.diagnostic = has_unrendered_islands
                             ? "refused to label hybrid snapshot with unrendered native islands as RealNativeWindow"
                             : "RealNativeWindow requested without active WindowServer compositor";
        last_receipt_ = out;
        return out;
    }

    if (window_server_ok && !has_unrendered_islands && headless_cfg_.gpu_available) {
        out.capture_kind = CaptureEvidenceKind::RealNativeWindow;
        out.software_fallback_used = false;
    } else if (headless_cfg_.gpu_available) {
        out.capture_kind = CaptureEvidenceKind::GpuOffscreen;
        out.software_fallback_used = false;
    } else {
        out.capture_kind = CaptureEvidenceKind::SoftwareReference;
        out.software_fallback_used = true;
    }

    const double vw = static_cast<double>(
        proc.config().window_width > 0 ? proc.config().window_width : 720);
    const double vh = static_cast<double>(
        proc.config().window_height > 0 ? proc.config().window_height : 520);

    double cx0 = 0.0;
    double cy0 = 0.0;
    double cx1 = vw;
    double cy1 = vh;
    double cscale = (clip.device_scale_factor > 0.0 ? clip.device_scale_factor : 1.0);

    if (clip.has_clip) {
        if (clip.width <= 0.0 || clip.height <= 0.0 || clip.scale <= 0.0) {
            out.ok = false;
            out.cdp_error_code = kCdpErrCoordinateOutOfClip;
            out.error_code = "COORDINATE_OUT_OF_CLIP";
            out.diagnostic = "clip width, height, and scale must be > 0";
            last_receipt_ = out;
            return out;
        }
        cx0 = std::max(0.0, clip.x);
        cy0 = std::max(0.0, clip.y);
        cx1 = std::min(vw, clip.x + clip.width);
        cy1 = std::min(vh, clip.y + clip.height);
        if (cx1 <= cx0 || cy1 <= cy0) {
            out.ok = false;
            out.cdp_error_code = kCdpErrCoordinateOutOfClip;
            out.error_code = "COORDINATE_OUT_OF_CLIP";
            out.diagnostic = "requested clip rect falls completely outside target viewport";
            last_receipt_ = out;
            return out;
        }
        cscale *= clip.scale;
    }

    const uint32_t enc_w =
        std::max<uint32_t>(1u, static_cast<uint32_t>(std::ceil((cx1 - cx0) * cscale)));
    const uint32_t enc_h =
        std::max<uint32_t>(1u, static_cast<uint32_t>(std::ceil((cy1 - cy0) * cscale)));

    const std::string hist_key = proc.config().application_run_id + ":" + std::string(target_id);
    auto hit = history_.find(hist_key);

    if (inject_stale_texture_reuse_ && hit != history_.end() &&
        (out.state_revision > hit->second.state_revision ||
         out.code_epoch > hit->second.code_epoch)) {
        out.ok = false;
        out.cdp_error_code = kCdpErrCaptureBackendFailed;
        out.error_code = "CAPTURE_BACKEND_FAILED";
        out.diagnostic = "STALE_TEXTURE_GUARD: refused old texture under advanced state/code revision";
        last_receipt_ = out;
        return out;
    }

    const auto snap = proc.app_snapshot(target_id);
    rasterize_scene_rgba(nodes, snap, cx0, cy0, cscale, enc_w, enc_h, headless_cfg_, out.rgba_bytes);
    out.encoded_width = enc_w;
    out.encoded_height = enc_h;
    out.rgba_sha256 = sha256_hex(out.rgba_bytes.data(), out.rgba_bytes.size());

    if (hit == history_.end() || hit->second.width != enc_w || hit->second.height != enc_h ||
        hit->second.last_rgba.size() != out.rgba_bytes.size()) {
        out.damage_x = 0;
        out.damage_y = 0;
        out.damage_width = enc_w;
        out.damage_height = enc_h;
    } else if (hit->second.rgba_sha256 == out.rgba_sha256) {
        out.damage_x = 0;
        out.damage_y = 0;
        out.damage_width = 0;
        out.damage_height = 0;
    } else {
        uint32_t min_x = enc_w, min_y = enc_h, max_x = 0, max_y = 0;
        bool any = false;
        for (uint32_t y = 0; y < enc_h; ++y) {
            const size_t roff = static_cast<size_t>(y) * static_cast<size_t>(enc_w) * 4u;
            for (uint32_t x = 0; x < enc_w; ++x) {
                const size_t p = roff + static_cast<size_t>(x) * 4u;
                if (std::memcmp(out.rgba_bytes.data() + p, hit->second.last_rgba.data() + p, 4u) != 0) {
                    any = true;
                    min_x = std::min(min_x, x);
                    min_y = std::min(min_y, y);
                    max_x = std::max(max_x, x);
                    max_y = std::max(max_y, y);
                }
            }
        }
        if (any) {
            out.damage_x = min_x;
            out.damage_y = min_y;
            out.damage_width = (max_x - min_x) + 1u;
            out.damage_height = (max_y - min_y) + 1u;
        }
    }

    uint64_t next_fid = std::max<uint64_t>(1u, proc.frame_id());
    if (hit != history_.end()) {
        if (hit->second.rgba_sha256 == out.rgba_sha256 &&
            hit->second.code_epoch == out.code_epoch &&
            hit->second.state_revision == out.state_revision &&
            !out.gpu_device_lost_recovered) {
            next_fid = hit->second.published_frame_id;
        } else {
            next_fid = std::max(next_fid, hit->second.published_frame_id + 1u);
        }
    }
    out.frame_id = next_fid;

    out.png_bytes = encode_rgba_png(out.rgba_bytes.data(), enc_w, enc_h);
    out.png_sha256 = sha256_hex(out.png_bytes.data(), out.png_bytes.size());
    out.base64_png = base64_encode_bytes(out.png_bytes.data(), out.png_bytes.size());
    out.ok = true;
    out.diagnostic = (out.capture_kind == CaptureEvidenceKind::RealNativeWindow)
                         ? "captured_retained_host_surface"
                         : (out.capture_kind == CaptureEvidenceKind::GpuOffscreen
                                ? "captured_headless_gpu_offscreen_surface"
                                : "captured_headless_software_reference_surface");

    if (!clip.has_clip) {
        history_[hist_key] = TargetTextureHistory{
            .width = enc_w,
            .height = enc_h,
            .code_epoch = out.code_epoch,
            .state_revision = out.state_revision,
            .published_frame_id = out.frame_id,
            .rgba_sha256 = out.rgba_sha256,
            .last_rgba = out.rgba_bytes,
        };
    }

    NativeCaptureFrame receipt_copy = out;
    receipt_copy.rgba_bytes.clear();
    receipt_copy.png_bytes.clear();
    receipt_copy.base64_png.clear();
    last_receipt_ = std::move(receipt_copy);
    return out;
}

CdpDomainHandlerResult CdpNativeCaptureManager::handle_page_command(
    DevSession& session,
    const CdpDomainDispatchContext& ctx) {
    if (ctx.method != "Page.captureScreenshot" && ctx.method != "Page.getLayoutMetrics") {
        return {.handled = false};
    }

    auto* proc = session.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) {
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrStaleTargetOrSession,
                .error_message = "STALE_TARGET_OR_SESSION: no active dev host process"};
    }

    if (ctx.method == "Page.getLayoutMetrics") {
        const uint32_t vw = proc->config().window_width > 0 ? proc->config().window_width : 720u;
        const uint32_t vh = proc->config().window_height > 0 ? proc->config().window_height : 520u;
        const auto snap = proc->app_snapshot(ctx.target_id);
        const uint32_t content_h =
            std::max<uint32_t>(vh, static_cast<uint32_t>(92u + snap.scroll_items.size() * 28u));
        std::string res = "{";
        res += "\"cssLayoutViewport\":{\"pageX\":0,\"pageY\":" +
               std::to_string(static_cast<int>(std::round(snap.scroll_y))) +
               ",\"clientWidth\":" + std::to_string(vw) +
               ",\"clientHeight\":" + std::to_string(vh) + "}";
        res += ",\"cssVisualViewport\":{\"offsetX\":0,\"offsetY\":0,\"pageX\":0,\"pageY\":" +
               std::to_string(static_cast<int>(std::round(snap.scroll_y))) +
               ",\"clientWidth\":" + std::to_string(vw) +
               ",\"clientHeight\":" + std::to_string(vh) + ",\"scale\":1,\"zoom\":1}";
        res += ",\"cssContentSize\":{\"x\":0,\"y\":0,\"width\":" + std::to_string(vw) +
               ",\"height\":" + std::to_string(content_h) + "}";
        res += "}";
        return {.handled = true, .ok = true, .result_json = std::move(res)};
    }

    if (ctx.params.at("cancelRequested").flag()) {
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrRequestCancelled,
                .error_message = "REQUEST_CANCELLED: screenshot capture cancelled by client"};
    }
    const std::string fmt = ctx.params.at("format").text("png");
    if (fmt != "png") {
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrCapabilityUnsupported,
                .error_message = "CAPABILITY_UNSUPPORTED: only format=png is supported in v1"};
    }

    CaptureClipSpec clip;
    clip.device_scale_factor = ctx.params.at("deviceScaleFactor").number<double>().value_or(1.0);
    const auto cobj = ctx.params.at("clip");
    if (cobj.is_object()) {
        clip.has_clip = true;
        clip.x = cobj.at("x").number<double>().value_or(0.0);
        clip.y = cobj.at("y").number<double>().value_or(0.0);
        clip.width = cobj.at("width").number<double>().value_or(0.0);
        clip.height = cobj.at("height").number<double>().value_or(0.0);
        clip.scale = cobj.at("scale").number<double>().value_or(1.0);
    }

    const auto frame = capture_target_frame(*proc, ctx.target_id, ctx.cdp_session_id, clip);
    if (!frame.ok) {
        return {.handled = true,
                .ok = false,
                .error_code = frame.cdp_error_code,
                .error_message = frame.error_code + ": " + frame.diagnostic};
    }

    // Standard CDP response MUST contain ONLY {"data": "<base64>"} with zero custom fields!
    return {.handled = true,
            .ok = true,
            .result_json = "{\"data\":" + json_quote(frame.base64_png) + "}"};
}

CdpDomainHandlerResult CdpNativeCaptureManager::handle_kovadev_command(
    DevSession& /*session*/,
    const CdpDomainDispatchContext& ctx) {
    if (ctx.method == "KovaDev.getLastCaptureReceipt") {
        return {.handled = true,
                .ok = true,
                .result_json = format_capture_receipt_json(last_receipt())};
    }
    if (ctx.method == "KovaDev.setCaptureFaultInjection") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCapabilityUnsupported,
                    .error_message = "CAPABILITY_UNSUPPORTED: controller role required"};
        }
        set_fault_injection(ctx.params.at("failBackend").flag(),
                            ctx.params.at("staleTextureReuse").flag());
        return {.handled = true, .ok = true, .result_json = "{\"ok\":true}"};
    }
    if (ctx.method == "KovaDev.configureHeadlessCapture") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCapabilityUnsupported,
                    .error_message = "CAPABILITY_UNSUPPORTED: controller role required"};
        }
        HeadlessCaptureConfig cfg = headless_capture_config();
        if (ctx.params.at("forceOffscreenMode").is_bool()) {
            cfg.force_offscreen_mode = ctx.params.at("forceOffscreenMode").flag();
        }
        if (ctx.params.at("gpuAvailable").is_bool()) {
            cfg.gpu_available = ctx.params.at("gpuAvailable").flag();
        }
        if (ctx.params.at("hasUnsupportedGpuOnlyShader").is_bool()) {
            cfg.has_unsupported_gpu_only_shader =
                ctx.params.at("hasUnsupportedGpuOnlyShader").flag();
        }
        if (ctx.params.at("requireRealNativeWindow").is_bool()) {
            cfg.require_real_native_window = ctx.params.at("requireRealNativeWindow").flag();
        }
        if (ctx.params.at("hostCompositesNativeIslands").is_bool()) {
            cfg.host_composites_native_islands =
                ctx.params.at("hostCompositesNativeIslands").flag();
        }
        configure_headless_capture(cfg);
        return {.handled = true, .ok = true, .result_json = "{\"ok\":true}"};
    }
    if (ctx.method == "KovaDev.advanceUiClock") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCapabilityUnsupported,
                    .error_message = "CAPABILITY_UNSUPPORTED: controller role required"};
        }
        const int64_t target_ms = ctx.params.at("targetMs").number<int64_t>().value_or(-1);
        if (target_ms < 0 || !advance_ui_clock_to(static_cast<uint64_t>(target_ms))) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrInvalidRequest,
                    .error_message = "INVALID_REQUEST: monotonic non-negative targetMs required"};
        }
        const auto cur = headless_capture_config();
        return {.handled = true,
                .ok = true,
                .result_json = "{\"ok\":true,\"ui_clock_ms\":" + std::to_string(cur.ui_clock_ms) +
                               ",\"step_seq\":" + std::to_string(cur.ui_clock_step_seq) + "}"};
    }
    if (ctx.method == "KovaDev.setHybridHostEvidence") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCapabilityUnsupported,
                    .error_message = "CAPABILITY_UNSUPPORTED: controller role required"};
        }
        const bool host_comp =
            !ctx.params.at("hostCompositesNativeIslands").is_bool() ||
            ctx.params.at("hostCompositesNativeIslands").flag();
        std::vector<NativeIslandHoleSpec> islands;
        if (ctx.params.at("nativeIslands").is_array()) {
            for (const auto item : ctx.params.at("nativeIslands").items()) {
                islands.push_back(NativeIslandHoleSpec{
                    .backend_node_id = item.at("backendNodeId").number<int64_t>().value_or(0),
                    .native_peer_id = item.at("nativePeerId").text("native_peer"),
                    .x = item.at("x").number<double>().value_or(0.0),
                    .y = item.at("y").number<double>().value_or(0.0),
                    .width = item.at("width").number<double>().value_or(0.0),
                    .height = item.at("height").number<double>().value_or(0.0),
                    .composited_by_host =
                        !item.at("compositedByHost").is_bool() || item.at("compositedByHost").flag(),
                });
            }
        }
        std::vector<OcclusionRegionSpec> occlusions;
        if (ctx.params.at("occlusionRegions").is_array()) {
            for (const auto item : ctx.params.at("occlusionRegions").items()) {
                occlusions.push_back(OcclusionRegionSpec{
                    .x = item.at("x").number<double>().value_or(0.0),
                    .y = item.at("y").number<double>().value_or(0.0),
                    .width = item.at("width").number<double>().value_or(0.0),
                    .height = item.at("height").number<double>().value_or(0.0),
                    .reason = item.at("reason").text("system_overlay"),
                });
            }
        }
        set_hybrid_host_evidence(std::move(islands), std::move(occlusions), host_comp);
        return {.handled = true, .ok = true, .result_json = "{\"ok\":true}"};
    }
    if (ctx.method == "KovaDev.injectGpuDeviceLoss") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCapabilityUnsupported,
                    .error_message = "CAPABILITY_UNSUPPORTED: controller role required"};
        }
        const bool auto_rec =
            !ctx.params.at("autoRecover").is_bool() || ctx.params.at("autoRecover").flag();
        inject_gpu_device_loss(auto_rec);
        return {.handled = true,
                .ok = true,
                .result_json = "{\"ok\":true,\"gpu_device_generation\":" +
                               std::to_string(gpu_device_generation()) + "}"};
    }
    return {.handled = false};
}

void install_cdp_native_capture_handlers(CdpRouter& router, CdpNativeCaptureManager& manager) {
    router.register_domain_handler(
        "Page", [&manager](DevSession& s, const CdpDomainDispatchContext& ctx) {
            return manager.handle_page_command(s, ctx);
        });
    router.register_domain_handler(
        "KovaDev", [&manager](DevSession& s, const CdpDomainDispatchContext& ctx) {
            return manager.handle_kovadev_command(s, ctx);
        });
}

} // namespace kova::dev
