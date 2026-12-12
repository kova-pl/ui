#include "kova/pal/detail/render_tape.hpp"
#include <array>
#include <vector>
using namespace kova::pal::tape;
int main() {
    const auto f = [](float v) { return std::bit_cast<uint32_t>(v); };
    uint32_t bitmap[]{28 | 4 << 8,0,0,f(8),f(8),1,1,0xff0000ff};
    Reader reader{reinterpret_cast<const uint8_t*>(bitmap),sizeof(bitmap)};
    float args[7]{}; unsigned op, flags;
    if (!reader.command(op,flags,args,nullptr,0) || op != 28 || args[2] != 8 || reader.left != 12) return 1;
    Reader short_read{reinterpret_cast<const uint8_t*>(bitmap),19};
    if (short_read.command(op,flags,args,nullptr,0)) return 2;
    uint8_t red[]{255,0,0,128}, out[12]{};
    uint32_t pixels[]{0xffffffff,premul(red)};
    kova_ui_rect_c_t clip{1,0,1,1};
    write_damage(out,2,1,12,pixels,&clip,1);
    if (out[3] || std::memcmp(red,out+4,4) || out[8]) return 3;
#if defined(KOVA_UI_CANVAS_D2D)
    std::array<uint8_t,64*32*4> image{};
    auto draw = [&](const void* data, size_t len, bool clipped = false) {
        image.fill(0);
        return kova_pal_render_tape_replay_rgba(image.data(),64,32,256,static_cast<const uint8_t*>(data),len,
            nullptr,0,clipped ? &clip : nullptr,clipped ? 1 : 0,true);
    };
    auto visible = [&] { for (size_t i=3;i<image.size();i+=4) if (image[i]) return true; return false; };
    if (!draw(bitmap,sizeof(bitmap),true) || image[3] || image[4]!=255 || image[7]!=255 || image[11]) return 4;
    if (draw(bitmap,sizeof(bitmap)-1)) return 5;
    uint32_t text[]{26 | 3 << 8, f(2),f(22),f(16),1,0,'A'};
    if (!draw(text,sizeof(text)-3) || !visible()) return 6;
    uint32_t style[]{0,1,0,f(16),400,0};
    kova_pal_shaped_paragraph_c_t shaped{};
    if (!kova_pal_shape_paragraph(reinterpret_cast<const uint8_t*>("O"),1,
        reinterpret_cast<const uint8_t*>(style),1,nullptr,0,64,0,&shaped)) return 7;
    if (!shaped.outline_bytes || shaped.outline_byte_len < 9) return 8;
    uint32_t header[]{27 | 6 << 8,f(1),f(1),0,f(1),0,f(1),shaped.outline_byte_len-8};
    std::vector<uint8_t> path(sizeof(header));
    std::memcpy(path.data(),header,sizeof(header));
    path.insert(path.end(),shaped.outline_bytes+8,shaped.outline_bytes+shaped.outline_byte_len);
    kova_pal_shaped_paragraph_free(&shaped);
    if (path.size() <= sizeof(header)+28 || !draw(path.data(),path.size()) || !visible()) return 9;
    if (draw(path.data(),path.size()-1)) return 10;
#endif
}
