// Layout maths for keeping the HUD at its 16:9 shape at 16:10 (src/hud_fit.h). Run alone: no game or SDK types.
#include "hud_fit.h"

#include <cmath>
#include <cstdio>

namespace {
int failures = 0;
void Check(bool ok, const char* what) {
  if (!ok) std::printf("FAIL: %s\n", what), ++failures;
}
bool Near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

// Row-vector transform of (x, y) by m.
void Map(const float (&m)[16], float x, float y, float& ox, float& oy) {
  ox = x * m[0] + y * m[4] + m[12];
  oy = x * m[1] + y * m[5] + m[13];
}
}  // namespace

int main() {
  using namespace bots::hudfit;
  Check(Near(Factor(720), 1.0f), "16:9 is untouched");
  Check(Near(Factor(548), 1.0f), "21:9 (shorter buffer) is untouched");
  Check(Near(Factor(360), 1.0f), "32:9 is untouched");
  Check(Near(Factor(800), 0.9f), "16:10 squeezes to 0.9");

  // Identity canvas: canvas pixels are screen pixels at 1280x800.
  float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  SqueezeY(m, Factor(800), 400.0f);
  float x, y;
  Map(m, 0, 0, x, y);
  Check(Near(x, 0) && Near(y, 40), "top edge lands 40 lines down (16:9 area)");
  Map(m, 1280, 800, x, y);
  Check(Near(x, 1280) && Near(y, 760), "bottom edge lands 40 lines up");
  Map(m, 640, 400, x, y);
  Check(Near(x, 640) && Near(y, 400), "the middle stays put");
  // A UI circle laid out in fractions of 1280x800 is an 11% tall oval (r 100 wide, 111.1 tall); after the squeeze it is round.
  float x0, y0, x1, y1;
  Map(m, 640, 400 - 111.111f, x0, y0);
  Map(m, 640, 400 + 111.111f, x1, y1);
  Check(std::fabs((y1 - y0) / 2 - 100.0f) < 1e-3f, "oval height 111.1 -> 100 (round again)");

  // A canvas whose projection already scales and shifts (e.g. a split-screen viewport): the squeeze stays in canvas space.
  float p[16] = {0.5f, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1, 0, 10, 20, 0, 1};
  SqueezeY(p, 0.9f, 400.0f);
  Map(p, 100, 400, x, y);
  Check(Near(x, 60) && Near(y, 820), "projection keeps its own scale and offset");
  Map(p, 100, 0, x, y);
  Check(Near(y, 2 * 40 + 20), "canvas y 0 maps through the squeezed y");

  Check(FullFrameScreen("FE_TitleScreen"), "front-end title screen is full frame");
  Check(FullFrameScreen("FE_BKG"), "front-end backdrop is full frame");
  Check(!FullFrameScreen("FE_Menu_MainAttract"), "front-end menus follow their backdrop, not their name");
  Check(!FullFrameScreen("FE_MessageBox"), "a message box opens over the game too: squeezed with it");
  Check(!FullFrameScreen("fcTutorialScene"), "tutorial hints are squeezed");
  Check(FullFrameScreen("DeathMenu_Server"), "death menu is full frame");
  Check(!FullFrameScreen("fcHUD3"), "the HUD is squeezed");
  Check(!FullFrameScreen("PauseMenuHost"), "the pause menu is squeezed");
  Check(!FullFrameScreen("MusicPlayerFEScene"), "the pause menu's Music Player (named FE...) is squeezed");
  Check(!FullFrameScreen("ButtonBar"), "button bars are squeezed with their frame");
  Check(!FullFrameScreen(""), "no name is full frame");
  Check(FullFrameOverlay("fcTeleport"), "the teleport scene is an overlay");
  Check(!FullFrameOverlay("fcHUD3"), "the HUD is not an overlay");

  Check(Fixed720Layout("MusicPlayerFEScene"), "the Music Player keeps its 720-line layout");
  Check(!Fixed720Layout("PauseMenuHost"), "the pause menu is fractional");
  Check(Near(CenterShift(800), 40.0f) && Near(CenterShift(720), 0.0f) && Near(CenterShift(548), 0.0f), "centre shift");
  float q[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  ShiftY(q, CenterShift(800));
  Map(q, 100, 0, x, y);
  Check(Near(x, 100) && Near(y, 40), "shift moves the top edge down 40 lines");
  Map(q, 100, 720, x, y);
  Check(Near(y, 760), "shift keeps the size: 720 lines end 40 above the bottom");

  // Pointer: the middle stays the middle; the 16:9 area's top edge (y 40 of 800) is the layout's top (0), its bottom edge 1.
  Check(Near(PointerSqueezed(0.5f, 800), 0.5f), "squeezed pointer: middle");
  Check(Near(PointerSqueezed(0.05f, 800), 0.0f) && Near(PointerSqueezed(0.95f, 800), 1.0f), "squeezed pointer: 16:9 area edges");
  Check(Near(PointerSqueezed(0.0f, 800), 0.0f) && Near(PointerSqueezed(1.0f, 800), 1.0f), "squeezed pointer: bars clamp");
  Check(Near(PointerSqueezed(0.3f, 720), 0.3f), "16:9: pointer untouched");
  Check(Near(PointerCentred(0.05f, 800), 0.0f) && Near(PointerCentred(0.5f, 800), 0.45f), "centred pointer: 40 lines off");
  Check(Near(PointerCentred(0.3f, 720), 0.3f), "16:9: centred pointer untouched");

  if (failures == 0) std::puts("hud_fit_test: ok");
  return failures ? 1 : 0;
}
