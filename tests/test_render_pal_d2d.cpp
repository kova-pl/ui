#include "kova/pal/kova_render_pal.h"
#include <bit>
#include <cstdio>
#include <cmath>
#include <initializer_list>
#include <vector>

// Standalone Windows pixel test. Link kova_ui.lib, d2d1, dwrite, windowscodecs and ole32.
// From a VS developer prompt in the checkout root (Release, static CRT):
// cl /std:c++20 /EHsc /MT /Iinclude tests/test_render_pal_d2d.cpp build/window/kova_ui.lib d2d1.lib dwrite.lib windowscodecs.lib ole32.lib
namespace {
constexpr int width = 128, height = 80;
std::vector<uint8_t> tape, pixels(width * height * 4);
void word(uint32_t n) {
    for (int i = 0; i < 4; ++i) tape.push_back(uint8_t(n >> (8*i)));
}
void op(unsigned code, std::initializer_list<float> args = {}, unsigned flags = 0) {
    word(code | (unsigned(args.size()) << 8) | (flags << 24));
    for (float f : args) word(std::bit_cast<uint32_t>(f));
}
bool replay() {
    return kova_pal_render_tape_replay_rgba(pixels.data(), width, height, width*4,
        tape.data(), tape.size(), nullptr, 0, nullptr, 0, true);
}
uint8_t* at(int x, int y) { return pixels.data() + (y*width+x)*4; }
bool repeat_frame(const char* name) {
    auto first = pixels;
    if (!replay() || first != pixels) return false;
    uint64_t hash = 14695981039346656037ull;
    for (auto b : pixels) hash = (hash ^ b) * 1099511628211ull;
    std::printf("%s 128x80 RGBA fnv1a=%016llx\n",name,static_cast<unsigned long long>(hash));
    return true;
}
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
}

int main() {
    op(0); op(1,{4,20}); op(2,{20,4}); op(2,{36,20});
    op(17,{1,0,0,1}); op(18,{3}); op(25);
    op(0); op(1,{44,30}); op(3,{54,0,64,14}); op(4,{72,22,76,0,84,12});
    op(2,{84,34}); op(2,{44,34}); op(9); op(16,{0,1,0,1}); op(24,{0});
    op(10); op(0); op(7,{96,6,12,16}); op(23,{0});
    op(0); op(7,{90,0,36,30}); op(16,{0,0,1,1}); op(24,{0}); op(11);
    op(16,{1,1,1,1}); op(26,{4,65,22}); word(2); word(0);
    tape.push_back('H'); tape.push_back('i');
    CHECK(replay());
    CHECK(at(12,12)[0] > 240 && at(28,12)[3] > 240 && !at(20,18)[3]);
    CHECK(at(60,20)[1] > 240 && at(80,24)[1] > 240 && !at(60,2)[3]);
    CHECK(at(100,10)[2] > 240 && !at(94,10)[3] && !at(109,10)[3]);
    int ink = 0;
    for (int y=40; y<70; ++y) for (int x=0; x<40; ++x) ink += at(x,y)[3] > 100;
    CHECK(ink > 20);
    const auto frame = pixels;
    CHECK(replay() && pixels == frame);
    std::printf("chart 128x80, text ink = %d pixels\n", ink);

    tape.clear();
    op(10); op(0); op(8,{4,4,32,32,14}); op(23,{0});
    op(10); op(0); op(7,{0,0,20,40}); op(23,{0});
    op(0); op(7,{0,0,50,50}); op(16,{1,0,0,1}); op(24,{0}); op(11);
    op(0); op(7,{24,0,26,50}); op(16,{0,1,0,1}); op(24,{0}); op(11);
    op(0); op(7,{52,4,32,32}); op(7,{60,12,16,16}); op(24,{0},1);
    op(10); op(12,{40,0}); op(0); op(7,{52,4,32,32}); op(7,{60,12,16,16});
    op(11); op(24,{0});
    CHECK(replay());
    CHECK(!at(5,5)[3] && at(12,18)[0] && !at(22,18)[3]);
    CHECK(at(26,18)[1] && !at(40,18)[3]);
    CHECK(at(54,8)[3] && !at(66,18)[3] && at(106,18)[3]);

    tape.clear();
    op(10); op(0); op(1,{4,4}); op(2,{60,4}); op(2,{4,60}); op(9);
    op(7,{12,12,8,8}); op(23,{1});
    op(0); op(7,{0,0,64,64}); op(24,{0}); op(11);
    CHECK(replay());
    CHECK(at(8,8)[3] && !at(14,14)[3] && !at(44,44)[3]);

    tape.clear();
    op(19,{0,0,0,40,0}); op(21,{0,1,0,0,1}); op(21,{1,0,0,1,1});
    op(0); op(7,{0,0,40,30}); op(24,{0});
    op(20,{0,60,15,3,60,15,15}); op(21,{0,0,1,0,1}); op(21,{1,1,0,0,1});
    op(0); op(7,{40,0,40,30}); op(24,{0});
    op(29,{80,0,120,0}); op(21,{0,1,1,1,0}); op(21,{1,1,1,1,1});
    op(16,{0,1,1,.5f}); op(0); op(7,{80,0,40,30}); op(24,{0}); op(30);
    CHECK(replay());
    CHECK(at(2,10)[0] > 210 && at(37,10)[2] > 210);
    CHECK(at(61,15)[1] > 230 && at(74,15)[0] > 210);
    CHECK(at(82,10)[3] < 20 && at(118,10)[3] > 105 && at(118,10)[3] < 135);

    tape.clear();
    op(0); op(1,{4,20}); op(6,{16,16,0,0,1,36,20}); op(6,{16,16,0,0,1,4,20});
    op(9); op(24,{0});
    op(0); op(1,{44,4}); op(5,{72,4,72,32,14}); op(2,{72,32});
    op(19,{1,44,0,72,0}); op(21,{0,1,0,0,1}); op(21,{1,0,0,1,1});
    op(18,{3}); op(25);
    op(22,{1,0,0,.5f,12,0,0}); op(0); op(7,{84,8,10,10}); op(24,{0});
    CHECK(replay());
    CHECK(at(20,8)[3] && at(20,32)[3] && !at(6,6)[3]);
    CHECK(at(46,4)[0] > 200 && !at(71,4)[3] && at(68,8)[2] > 190);
    CHECK(at(100,12)[0] > 240 && at(100,12)[3] >= 126 && at(100,12)[3] <= 130);
    tape.clear();
    op(22,{0,0,1,1,24,0,6}); op(0); op(8,{8,8,16,16,3}); op(24,{0});
    CHECK(replay());
    CHECK(at(40,16)[2] > 245 && at(40,16)[3] > 245);
    CHECK(at(30,16)[3] > 10 && at(30,16)[3] < 120 && !at(25,16)[3]);
    const auto saved = pixels;
    op(0); op(8,{0,0,32,32,8}); op(23,{0}); op(29,{0,0,10,0}); op(10); op(30);
    CHECK(!replay() && pixels == saved);
    tape.clear(); op(21,{0,1,1,1,1});
    CHECK(!replay() && pixels == saved);
    tape.clear(); op(0); op(7,{0,0,8,8}); op(24,{0});
    CHECK(replay() && at(4,4)[3] && !at(20,20)[3]);
    // Cover the remaining legacy transform, paragraph outline and bitmap commands.
    tape.clear();
    op(10); op(13,{0}); op(14,{2,2}); op(15,{1,0,0,1,4,4});
    op(28,{0,0,8,8}); word(1); word(1); word(0xff00ff00);
    op(11);
    op(27,{32,8,1,0,0,1}); word(28);
    auto vertex = [](unsigned verb, float x, float y) {
        tape.push_back(uint8_t(verb));
        word(std::bit_cast<uint32_t>(x)); word(std::bit_cast<uint32_t>(y));
    };
    vertex(0,0,0); vertex(1,16,0); vertex(1,0,16); tape.push_back(3);
    CHECK(replay() && at(18,18)[1]==255 && !at(4,4)[3] && at(35,11)[0]==255);

    float first = 0;
    for (int digit : {'1','8'}) {
        tape.clear();
        op(16,{1,1,1,1}); op(26,{0,45,24},1); word(6); word(0);
        for (int i=0; i<6; ++i) tape.push_back(i==3 ? '.' : digit);
        float advance, asc, desc;
        CHECK(kova_pal_measure_canvas_text(tape.data()+tape.size()-6,6,nullptr,0,24,1,&advance,&asc,&desc));
        if (digit == '1') first = advance;
        CHECK(advance > 0 && advance == first && replay());
        const uint32_t span[]{0,6,0,std::bit_cast<uint32_t>(24.f),400,4};
        kova_pal_shaped_paragraph_c_t shaped{};
        CHECK(kova_pal_shape_paragraph(tape.data()+tape.size()-6,6,
            reinterpret_cast<const uint8_t*>(span),1,nullptr,0,width,0,&shaped));
        const float shapedWidth = shaped.bounds_w;
        kova_pal_shaped_paragraph_free(&shaped);
        CHECK(std::abs(shapedWidth-advance)<.01f);
        std::printf("tnum %c: %.4f px\n", digit, advance);
    }

    tape.clear();
    for (int x=0; x<width; x+=4) {
        float c = (x/4)%2;
        op(16,{c,c,c,1}); op(0); op(7,{float(x),0,4,height}); op(24,{0});
    }
    op(32,{16,8,96,64,16,4}); word(0);
    CHECK(replay());
    std::printf("blur: %u %u outside %u %u\n",at(62,40)[0],at(66,40)[0],at(6,40)[0],at(10,40)[0]);
    for (int x=24; x<104; ++x) CHECK(at(x,40)[0]>110 && at(x,40)[0]<145);
    CHECK(at(6,40)[0]==255 && !at(10,40)[0] && !at(16,8)[0]);
    CHECK(repeat_frame("blur"));
    op(10); op(0); op(8,{0,0,32,32,6}); op(23,{0});
    op(32,{0,0,32,32,0,2}); word(0xff000080); op(11);
    CHECK(replay());
    CHECK(at(8,12)[0]>at(8,12)[1]+120);

    tape.clear();
    op(16,{1,1,1,1}); op(0); op(7,{0,0,width,height}); op(24,{0});
    op(33,{16,8,96,64,12,0,3}); word(std::bit_cast<uint32_t>(4.f)); word(0x000000ff);
    CHECK(replay());
    std::printf("inner: %u %u center %u outside %u\n",at(64,9)[0],at(64,15)[0],at(64,40)[0],at(64,7)[0]);
    CHECK(at(64,9)[0]<120 && at(64,15)[0]>150 && at(64,40)[0]==255);
    CHECK(at(64,7)[0]==255 && at(16,8)[0]==255 && at(15,40)[0]==255);
    CHECK(repeat_frame("inner"));

    tape.clear();
    op(34,{64,40,0}); word(3);
    word(0); word(0xff0000ff);
    word(std::bit_cast<uint32_t>(.5f)); word(0x0000ffff);
    word(std::bit_cast<uint32_t>(1.f)); word(0xff0000ff);
    CHECK(replay());
    std::printf("conic red: %u %u %u\n",at(96,40)[0],at(64,72)[0],at(32,40)[0]);
    CHECK(at(96,40)[0]>245 && at(32,40)[2]>245 && at(64,72)[0]>120 && at(64,72)[0]<136);
    for (int x=1; x<width; ++x) {
        CHECK(at(x,60)[3]==255 && std::abs(int(at(x,60)[0])-at(x-1,60)[0])<8);
    }
    CHECK(repeat_frame("conic"));
    auto sweep = pixels;
    tape.pop_back();
    CHECK(!replay() && pixels==sweep);
    tape.clear(); op(32,{0,0,1,1,0,-1}); word(0);
    CHECK(!replay() && pixels==sweep);
    tape.clear(); op(33,{0,0,20,20,0,1,1}); word(0x7fc00000); word(0xff);
    CHECK(!replay() && pixels==sweep);
    tape.clear(); op(34,{0,0,0}); word(0xffffffff);
    CHECK(!replay() && pixels==sweep);
    // 2x1 24-bit BMP: red and blue, padded to a DWORD.
    const uint8_t bmp[] = {
        'B','M',62,0,0,0,0,0,0,0,54,0,0,0,40,0,0,0,2,0,0,0,1,0,0,0,
        1,0,24,0,0,0,0,0,8,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
        0,0,255,255,0,0,0,0
    };
    uint32_t w=0,h=0;
    CHECK(!kova_pal_image_register_bytes(bmp,8,&w,&h));
    auto id = kova_pal_image_register_bytes(bmp,sizeof bmp,&w,&h);
    CHECK(id && w == 2 && h == 1);
    tape.clear();
    for (int i=0; i<3; ++i) {
        op(35,{float(i*40),0,40,40,i==0 ? .5f : 1.f,float(i),i==2 ? 12.f : 0.f});
        word(uint32_t(id)); word(uint32_t(id>>32));
    }
    CHECK(replay());
    CHECK(at(8,4)[0]>245 && std::abs(at(8,4)[3]-128)<=1);
    CHECK(!at(48,9)[3] && !at(48,30)[3] && at(48,15)[0]>245 && at(72,15)[2]>245);
    CHECK(!at(80,0)[3] && at(100,3)[3]>245 && at(100,20)[0]>90 && at(100,20)[2]>90);
    CHECK(repeat_frame("registered-image"));
    kova_pal_image_release(id);
    CHECK(!replay());

    const char mixed[] = "\xe4\xb8\xad\xe6\x96\x87" "Ab";
    KovaTextRunC runs[] = {{0,6,22,700,0,1,0,0,0,"Microsoft YaHei"}, {6,2,12,400,1,0,1,0,0,"Arial"}};
    float tw,th,x,y,ch,prev=-1;
    uint32_t lines,offset;
    int32_t trailing;
    CHECK(kova_dwrite_rich_measure(mixed,8,runs,2,400,1,&tw,&th,&lines));
    CHECK(tw>50 && th>22 && lines==1);
    for (uint32_t byte : {0u,3u,6u,7u,8u}) {
        CHECK(kova_dwrite_rich_caret_rect(mixed,8,runs,2,400,byte,&x,&y,&ch));
        CHECK(x>prev && ch>0);
        prev=x;
    }
    CHECK(kova_dwrite_rich_hittest_point(mixed,8,runs,2,400,tw/2,th/2,&offset,&trailing));
    CHECK(offset==3 && (trailing==0 || trailing==1));
    CHECK(!kova_dwrite_rich_caret_rect(mixed,8,runs,2,400,1,&x,&y,&ch));
    CHECK(kova_dwrite_rich_measure(mixed,8,runs,2,40,1.5f,&tw,&ch,&lines) && lines>1 && ch>th);
    CHECK(kova_dwrite_rich_caret_rect("\xf0\x9f\x98\x80" "a",5,nullptr,0,400,4,&x,&y,&ch) && x>0);
    runs[0].byte_len=5;
    CHECK(!kova_dwrite_rich_measure(mixed,8,runs,2,400,1,&tw,&th,&lines));

    // BCP-47 locale Han-variant RenderTape + rich measure checks.
    {
        struct ScopedLocaleReset {
            ~ScopedLocaleReset() { kova_pal_text_set_locale("", 0); }
        } reset_loc;
        const char han[] = "\xe7\x9b\xb4\xe9\xaa\xa8\xe6\xb5\xb7\xe5\xa4\x8d"; // 直骨海复
        const size_t han_len = sizeof(han) - 1;
        for (const char* tag : {"zh-CN", "ja-JP"}) {
            kova_pal_text_set_locale(tag, 5);
            tape.clear();
            op(16,{1,1,1,1}); op(26,{4,40,20}); word(uint32_t(han_len)); word(0);
            for (size_t i = 0; i < han_len; ++i) tape.push_back(uint8_t(han[i]));
            CHECK(replay());
            int han_ink = 0;
            for (int py = 10; py < 60; ++py)
                for (int px = 0; px < width; ++px)
                    han_ink += at(px, py)[3] > 64;
            CHECK(han_ink > 30);
            float hw = 0, hh = 0;
            uint32_t hlines = 0;
            CHECK(kova_dwrite_rich_measure(han, han_len, nullptr, 0, 400, 1, &hw, &hh, &hlines));
            CHECK(hw > 40.f && hh > 12.f && hlines == 1);
        }
    }
    std::puts("Direct2D RGBA checks passed");
}
