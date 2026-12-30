#include "tabstrip.hpp"

#include <iostream>
#include <stdexcept>

using namespace bm;

static void check(bool ok) {
    if (!ok) throw std::runtime_error("Tab strip navigation failed");
}

int main() try {
    TabStrip strip;
    for (float w : {800.f, 975.f, 1280.f, 1440.f, 2560.f}) {
        const D2D1_RECT_F bounds{0, Layout::chartTop, w, 720};
        strip.layout(bounds, 0, -1);
        check(strip.hit(w/2, (bounds.top+bounds.bottom)/2+40).action == TabHit::Add);
        for (int count : {1, 2, 5, 8, 39, 50, 3, 1}) {
            for (int active : {0, count-1, count/2, 0}) {
                strip.layout(bounds, count, active);
                bool select = false, close = false, add = false, settings = false, next = false, prev = false;
                for (float x = 0; x < w; ++x) {
                    auto hit = strip.hit(x,110);
                    switch (hit.action) {
                    case TabHit::Select: select |= hit.index == active; break;
                    case TabHit::Close: close |= hit.index == active; break;
                    case TabHit::Add: add = true; break;
                    case TabHit::Settings: settings = true; break;
                    case TabHit::Prev: prev = true; break;
                    case TabHit::Next: next = true; break;
                    default: break;
                    }
                    check(hit.index < count);
                    check(strip.hit(x, Layout::chartTop).action == TabHit::None);
                    check(strip.hit(x, Layout::tabTop-1).action == TabHit::None);
                }
                check(select && close && add && settings && next == (count>1) && prev == next);
            }
        }
    }
    std::cout << "Tab controls accessible at 800 to 2560 DIP, including overflow.\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
