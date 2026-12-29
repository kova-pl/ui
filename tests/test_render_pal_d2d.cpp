#include "kova/pal/kova_render_pal.h"
#include <bit>
#include <cstdio>
#include <initializer_list>
#include <vector>

// Standalone Windows pixel test. Link kova_ui.lib, d2d1, dwrite, windowscodecs and ole32.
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
    std::puts("Direct2D RGBA checks passed");
}
