#include "../src/vf_hud.h"
#include <cassert>
#include <cstdio>
#include <cstring>

int main() {
    using namespace vfhud;

    // 1. FilmBox LIVE per-frame HTTP metadata header parser
    Metadata hud;
    assert(!hud.notice[0] && hud.battery == -1);
    hud.parse("X-FilmBox-Notice: EV +0.3");
    hud.parse("X-FilmBox-Battery: 20");
    assert(!strcmp(hud.notice, "EV +0.3") && hud.battery == 20);

    hud = {};
    hud.parse("X-FilmBox-Notice: FUJI CLASSIC CHROME");
    hud.parse("X-FilmBox-Battery: 21");
    assert(!strcmp(hud.notice, "FUJI CLASSIC CHROME") && hud.battery == -1);

    hud = {};
    hud.parse("X-FilmBox-Notice: ABD\r\nINJECT");
    hud.parse("X-FilmBox-Notice: ABCDEFGHIJKLMNOPQRSTUVWXYZ1");
    hud.parse("X-FilmBox-Battery: -1");
    hud.parse("X-FilmBox-Battery: 1a");
    assert(!hud.notice[0] && hud.battery == -1);

    hud.parse("X-FilmBox-Battery: 0");
    hud.parse("X-FilmBox-Notice: ABCDEFGHIJKLMNOPQRSTUVWXYZ");
    assert(strlen(hud.notice) == 26 && hud.battery == 0);

    // 2. KEY1 instant-press shutter button (debounced, ignores held button at boot)
    ShutterButton k1;
    assert(!k1.sample(true, 0));    // held at boot -> ignored
    assert(!k1.sample(true, 100));
    assert(!k1.sample(false, 120)); // armed on release
    assert(!k1.sample(true, 200));  // bounce start
    assert(!k1.sample(false, 210)); // released before 25 ms debounce
    assert(!k1.sample(true, 300));
    assert(!k1.sample(true, 324));
    assert(k1.sample(true, 325));   // triggers immediately on press edge!
    assert(!k1.sample(true, 500));  // never re-triggers while held
    assert(!k1.sample(false, 520));
    assert(!k1.sample(false, 550)); // release debounced
    assert(!k1.sample(true, 600));
    assert(k1.sample(true, 625));   // second shot fires cleanly

    // 3. KEY2 side utility button (short press = level, long press >= 550 ms = clean HUD)
    SideButton k2;
    assert(k2.sample(true, 100) == SideAction::None);   // held at boot -> ignored
    assert(k2.sample(true, 900) == SideAction::None);
    assert(k2.sample(false, 950) == SideAction::None);  // armed

    // Glitch < 35 ms ignored
    assert(k2.sample(true, 1000) == SideAction::None);
    assert(k2.sample(false, 1020) == SideAction::None);

    // Short press (120 ms) -> ToggleLevel on release
    assert(k2.sample(true, 1100) == SideAction::None);
    assert(k2.sample(true, 1180) == SideAction::None);
    assert(k2.sample(false, 1220) == SideAction::ToggleLevel);
    assert(k2.sample(false, 1250) == SideAction::None);

    // Long press (>= 550 ms) -> ToggleClean immediately at threshold; release does NOT toggle level
    assert(k2.sample(true, 2000) == SideAction::None);
    assert(k2.sample(true, 2549) == SideAction::None);
    assert(k2.sample(true, 2550) == SideAction::ToggleClean);
    assert(k2.sample(true, 3000) == SideAction::None);
    assert(k2.sample(false, 3050) == SideAction::None);

    // Unsigned 32-bit millis() wrap-around safety
    assert(k2.sample(true, UINT32_MAX - 60) == SideAction::None);
    assert(k2.sample(false, 40) == SideAction::ToggleLevel);

    // 4. ComboHold (KEY1 + KEY2 held 1.5 s enters wireless pairing)
    ComboHold combo;
    assert(!combo.sample(false, 100));
    assert(!combo.sample(true, 1000));
    assert(!combo.sample(true, 2499));
    assert(combo.sample(true, 2500));   // fires once at 1.5 s
    assert(!combo.sample(true, 4000));  // never repeats while held
    assert(!combo.sample(false, 4050));
    assert(!combo.sample(true, 5000));
    assert(combo.sample(true, 6500));   // re-arms cleanly

    std::puts("vf_hud_test PASSED");
    return 0;
}
