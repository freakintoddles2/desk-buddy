// Living sky's live weather: rain streaks, drops running down the glass, and snow, moving at
// ~30 fps over the painted sky (which leaves them out: skywx::Frame::liveRain).
//
// They're drawn straight into the panel's framebuffer from Home's tick, like the fast travel
// tray, not through LVGL: redrawing small LVGL areas re-composes the background and text under
// each one, and 28 streaks cost 45 ms a frame that way. Here 70 streaks and 12 drips take
// ~9 ms, and 200 flakes ~5 ms.
//   - Streaks are taken out and drawn again every frame: the pixels under them are saved
//     (saved[]) and put back, in reverse, before the next frame. They move fast, so the few ms
//     they're gone don't show.
//   - Drops on the glass and snowflakes move slowly, so that gap flickered: each one is
//     replaced in place instead (a drop is drawn in a scratch grid, then only changed pixels
//     are written; a flake is taken out and put back microseconds apart).
//   - Stars on a clear night stay put and are replaced in place too, a few pixels each.
//   - A drop's trail stays: each row is drawn once as the drop passes, with the pixels under it
//     kept per drip and row, and put back when the trail dries from the top.
// LVGL never sees any of it. Just before LVGL renders, onRender takes the rain out of the areas
// it's about to redraw (their saved pixels would go stale), and the next frame draws it again.
// Frames are skipped while LVGL is still flushing and while the tray is open.
#pragma GCC optimize("O2,fast-math")  // float math without library calls for every divide

#include "skylive.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <lvgl.h>
#include <math.h>
#include <string.h>

#include <vector>

#include "board.h"
#include "src/display/lv_display_private.h"  // LVGL's list of areas about to be redrawn
#include "tray.h"

#define SKYLIVE_LOG 0  // 1: frame timing on serial every 5 s

namespace skylive {
namespace {

int streakCount = 70;  // rain streaks on screen; 0 turns live weather off (serial R<n>)

struct Live {
  struct Drop {
    float x, y, v;  // head (bottom end), px; speed, px per frame
    float len;
    uint8_t opa;
  };
  static constexpr int TRAIL_PX = 16;
  struct TrailRow {
    int16_t x0 = 0;
    uint8_t n = 0;       // pixels saved (0: not drawn)
    uint16_t px[TRAIL_PX];
  };
  struct Drip {
    float x0, ph;          // column and wobble phase
    float y, v, r, len;    // head y (bottom of the drop), px per frame, radius, trail length
    float hold, grow, wait;
    int top, bot;          // trail rows [top, bot)
    bool on, leaving;
    float cx(float yy) const { return x0 + 2.2f * sinf(yy / 23 + ph) + 1.2f * sinf(yy / 9 + ph * 2); }
  };
  static constexpr uint32_t RAIN_FRAME_MS = 33;
  static constexpr int RAIN_SAVE = 24000;  // pixels saved under streaks and drops (PSRAM)
  static constexpr int MAX_DRIPS = 20;
  skywx::Rain rain;
  std::vector<Drop> drops;
  Drip drips[MAX_DRIPS];
  int nDrips = 0;
  TrailRow *trail = nullptr;  // MAX_DRIPS x 480 rows (PSRAM)
  uint64_t *saved = nullptr;  // framebuffer index << 16 | the pixel that was there
  int nSaved = 0;
  uint32_t lastRain = 0, rainStatAt = 0, rainSteps = 0, rainStepUs = 0, rainSkips = 0, rainMaxUs = 0, renders = 0;
  int sig = 0;

  static float rnd() { return (esp_random() & 0xFFFF) / 65536.0f; }

  void spawn(Drop &d, bool anywhere) {
    d.len = rain.len * (.6f + .4f * rnd());
    d.v = (rain.drizzle ? 9 : 20 + 12 * rain.density) * (.8f + .4f * rnd());
    d.y = anywhere ? rnd() * 520 : -rnd() * 140;
    d.x = rnd() * (480 + rain.slant * 520) - 10;  // falls leftward: start some to the right
    d.opa = (uint8_t)lroundf(255 * rain.alpha * (.45f + .55f * rnd()));
  }

  void spawnDrip(int i) {
    Drip &d = drips[i];
    float x = 0;
    for (int tries = 0; tries < 12; tries++) {  // keep away from the other drips' columns
      x = 30 + rnd() * 420;
      bool clear = true;
      for (int j = 0; j < nDrips; j++)
        if (j != i && drips[j].on && fabsf(drips[j].x0 - x) < 30) clear = false;
      if (clear) break;
    }
    d.x0 = x;
    d.ph = rnd() * 6.28f;
    d.r = rain.dripR0 + (rain.dripR1 - rain.dripR0) * rnd();
    d.len = rain.dripLen * (.5f + .7f * rnd());
    d.y = 20 + rnd() * 300;
    d.v = 0;
    d.hold = 20 + rnd() * 60;
    d.grow = 0;
    d.top = d.bot = (int)floorf(d.y - d.r * 2.4f) - 1;
    headR[i] = 0;
    d.on = true;
    d.leaving = false;
    d.wait = 0;
  }

  void set(const skywx::Rain &r, int code) {
    rain = r;
    const int want = rain.on && streakCount > 0 ? (int)lroundf(streakCount * rain.streakScale) : 0;
    const int s = want ? (code + 1) * 1000 + want : 0;  // a new code starts over
    if (s != sig) {
      if (lit) lv_obj_invalidate_area(lv_screen_active(), &litBox);
      lit = false;
      nextStrike = pulsesLeft = 0;
      eraseAll();
      sig = s;
      drops.resize(want);
      for (Drop &d : drops) spawn(d, true);
      nDrips = want && trail ? min(MAX_DRIPS, rain.drips) : 0;
      nFlakes = 0;
      if (rain.snow) drops.clear();
      if ((rain.snow || rain.hail) && want && snowBuffers()) {
        nFlakes = min(MAX_FLAKES, rain.nearN + rain.farN);
        for (int i = 0; i < nFlakes; i++) spawnFlake(flakes[i], i < rain.nearN, true);
      }
      for (int i = 0; i < nDrips; i++) drips[i].on = false, headR[i] = 0, hs[i].drawn = false;
      for (int i = 0; i < nDrips; i++) {
        spawnDrip(i);
        drips[i].grow = 1;  // already there
      }
    }
  }

  // ---- pixels ----
  struct C3 { int r, g, b; };
  static inline C3 un(uint16_t p) { return {(p >> 11) << 3, ((p >> 5) & 63) << 2, (p & 31) << 3}; }
  static inline uint16_t pk(C3 c) {
    c.r = constrain(c.r, 0, 255); c.g = constrain(c.g, 0, 255); c.b = constrain(c.b, 0, 255);
    return (uint16_t)((c.r >> 3) << 11 | (c.g >> 2) << 5 | (c.b >> 3));
  }
  static inline C3 mix(C3 a, C3 b, float t) {
    return {a.r + (int)((b.r - a.r) * t), a.g + (int)((b.g - a.g) * t), a.b + (int)((b.b - a.b) * t)};
  }
  static inline bool onGlass(int x, int y) {
    const int dx = x - 240, dy = y - 240;
    return x >= 0 && x < 480 && y >= 0 && y < 480 && dx * dx + dy * dy <= 240 * 240;
  }
  // Calmer over the clock and date, like the painted rain (0.35 inside .. 1 outside).
  static float calmAt(float x, float y, float strength) {
    const float ox = (x - 240) / 175, oy = (y - 245) / 92, o = ox * ox + oy * oy;
    const float t = fminf(1, fmaxf(0, (o - .75f) / .4f));
    return 1 - strength * (1 - t * t * (3 - 2 * t));
  }

  void put(uint16_t *fb, int x, int y, uint16_t c) {  // a transient pixel, saving what's under it
    if (nSaved >= RAIN_SAVE) return;
    const uint32_t i = y * 480 + x;
    saved[nSaved++] = (uint64_t)i << 16 | fb[i];
    fb[i] = c;
  }

  // Put back what was under the streaks and drops (in reverse: they can overlap).
  void eraseTransient() {
    uint16_t *fb = board::framebuffer();
    for (int i = nSaved - 1; i >= 0; i--)
      if (saved[i] != UINT64_MAX) fb[(uint32_t)(saved[i] >> 16)] = (uint16_t)saved[i];
    nSaved = 0;
  }
  // Only the streak pixels inside an area (the rest stay up: no flicker away from it).
  void eraseTransientIn(const lv_area_t &ar) {
    uint16_t *fb = board::framebuffer();
    for (int i = nSaved - 1; i >= 0; i--) {
      if (saved[i] == UINT64_MAX) continue;
      const uint32_t idx = (uint32_t)(saved[i] >> 16);
      const int x = idx % 480, y = idx / 480;
      if (x < ar.x1 || x > ar.x2 || y < ar.y1 || y > ar.y2) continue;
      fb[idx] = (uint16_t)saved[i];
      saved[i] = UINT64_MAX;
    }
  }
  void eraseRow(uint16_t *fb, int di, int y) {
    TrailRow &t = trail[di * 480 + y];
    for (int k = 0; k < t.n; k++) fb[y * 480 + t.x0 + k] = t.px[k];
    t.n = 0;
  }
  void eraseAll() {
    if (!saved) return;
    eraseTransient();
    uint16_t *fb = board::framebuffer();
    for (int i = 0; i < nFlakes; i++) flakeOut(fb, i);
    for (int i = 0; i < nStars; i++) eraseStar(fb, i);
    for (int i = 0; i < nDrips; i++) {
      eraseHead(fb, i);
      for (int y = max(0, drips[i].top); y < min(480, drips[i].bot); y++) eraseRow(fb, i, y);
    }
    board::framebufferDone();
  }

  // LVGL is about to redraw some areas. It doesn't read the framebuffer, but it will overwrite
  // them, and pixels saved under the rain there would go stale: take the rain out of those
  // areas only. Streaks go first (they sit on top); if a drop or a trail row has to come out,
  // all streaks do, since a streak's saved pixel may be a drop or trail pixel.
  static void onRender(lv_event_t *e) {
    Live *h = self;
    if (!h || !h->saved) return;
    h->renders++;
    lv_display_t *disp = (lv_display_t *)lv_event_get_target(e);
    uint16_t *fb = board::framebuffer();
    auto hits = [](const lv_area_t &ar, int x0, int y0, int x1, int y1) {
      return x0 <= ar.x2 && x1 >= ar.x1 && y0 <= ar.y2 && y1 >= ar.y1;
    };
    bool all = false;
    for (uint32_t a = 0; a < disp->inv_p && !all; a++) {
      if (disp->inv_area_joined[a]) continue;
      const lv_area_t &ar = disp->inv_areas[a];
      for (int i = 0; i < h->nDrips && !all; i++) {
        const HeadSave &hs = h->hs[i];
        const Drip &d = h->drips[i];
        if (hs.drawn && hits(ar, hs.x0, hs.y0, hs.x1, hs.y1)) all = true;
        if (d.bot > d.top && hits(ar, (int)d.x0 - 16, d.top, (int)d.x0 + 16, d.bot)) all = true;
      }
    }
    // Hail pellets sit under the streaks too.
    for (uint32_t a = 0; a < disp->inv_p && !all && h->nFlakes && !h->drops.empty(); a++) {
      if (disp->inv_area_joined[a]) continue;
      for (int i = 0; i < h->nFlakes && !all; i++) {
        const Flake &f = h->flakes[i];
        if (f.n && hits(disp->inv_areas[a], (int)(f.dx - f.r) - 1, (int)(f.dy - f.r) - 1, (int)(f.dx + f.r) + 1, (int)(f.dy + f.r) + 1))
          all = true;
      }
    }
    if (all) h->eraseTransient();
    for (uint32_t a = 0; a < disp->inv_p; a++) {
      if (disp->inv_area_joined[a]) continue;
      const lv_area_t &ar = disp->inv_areas[a];
      if (!all) h->eraseTransientIn(ar);
      for (int i = 0; i < h->nFlakes; i++) {
        const Flake &f = h->flakes[i];
        if (f.n && hits(ar, (int)(f.dx - f.r) - 1, (int)(f.dy - f.r) - 1, (int)(f.dx + f.r) + 1, (int)(f.dy + f.r) + 1))
          h->flakeOut(fb, i);
      }
      for (int i = 0; i < h->nStars; i++) {
        const skywx::Star &st = h->stars[i].s;
        if (h->stars[i].drawn && hits(ar, st.x - 1, st.y - 1, st.x + 1, st.y + 1)) h->eraseStar(fb, i);
      }
      for (int i = 0; i < h->nDrips; i++) {
        const HeadSave &hs = h->hs[i];
        if (hs.drawn && hits(ar, hs.x0, hs.y0, hs.x1, hs.y1)) h->eraseHead(fb, i);
        const Drip &d = h->drips[i];
        for (int y = max(max(0, d.top), (int)ar.y1); y < min(min(480, d.bot), (int)ar.y2 + 1); y++) {
          TrailRow &t = h->trail[i * 480 + y];
          if (t.n && t.x0 <= ar.x2 && t.x0 + t.n > ar.x1) h->eraseRow(fb, i, y);
        }
      }
    }
    board::framebufferDone();
  }

  // ---- streaks ----
  void drawDrop(uint16_t *fb, const Drop &d) {
    const float base = d.opa * calmAt(d.x, d.y - d.len / 2, .65f) / 255;
    const C3 col{(int)(rain.rgb >> 16), (int)((rain.rgb >> 8) & 255), (int)(rain.rgb & 255)};
    const int y0 = max(0, (int)ceilf(d.y - d.len)), y1 = min(479, (int)floorf(d.y));
    auto plot = [&](int x, int y, float a) {
      if (a < .01f || !onGlass(x, y)) return;
      put(fb, x, y, pk(mix(un(fb[y * 480 + x]), col, a)));
    };
    for (int y = y0; y <= y1; y++) {
      const float p = 1 - (d.y - y) / d.len;  // 0 tail .. 1 head
      const float a = base * p * sqrtf(p);
      const float x = d.x + rain.slant * (d.y - y);
      const int xi = (int)floorf(x);
      const float fr = x - xi;
      if (rain.drizzle) {
        plot(xi, y, a * (1 - fr));
        plot(xi + 1, y, a * fr);
      } else {
        plot(xi - 1, y, a * (1 - fr));
        plot(xi, y, a);
        plot(xi + 1, y, a * fr);
      }
    }
  }

  // ---- drips ----
  // One trail row: a thin wet streak, lighter in the middle and darker at its edges.
  void drawRow(uint16_t *fb, int di, int y) {
    const Drip &d = drips[di];
    TrailRow &t = trail[di * 480 + y];
    if (t.n) return;
    const float cx = d.cx(y), tw = d.r * .42f, calm = calmAt(cx, y, .45f);
    const int x0 = max(0, (int)floorf(cx - tw - 1)), x1 = min(479, (int)ceilf(cx + tw + 1));
    if (x1 < x0 || x1 - x0 + 1 > TRAIL_PX) return;
    t.x0 = x0;
    t.n = x1 - x0 + 1;
    for (int x = x0; x <= x1; x++) {
      uint16_t &p = fb[y * 480 + x];
      t.px[x - x0] = p;
      if (!onGlass(x, y)) continue;
      const float e = fabsf(x - cx) / tw, a = fminf(1, fmaxf(0, tw + .8f - fabsf(x - cx))) * calm;
      if (a <= 0) continue;
      C3 c = un(p), tc = mix(c, {255, 255, 255}, (.12f + .1f * rain.day) * fmaxf(0, 1 - e));
      const float edge = fminf(1, fmaxf(0, (e - .45f) / .55f));
      tc = mix(tc, {0, 0, 0}, .22f * edge * edge * (3 - 2 * edge));
      p = pk(mix(c, tc, a));
    }
  }

  // The drop: round at the bottom, drawn out toward the top, showing the screen behind it
  // flipped (a lens), with a darker rim, light gathered at the bottom and a glint. Its shape is
  // worked out once per size (HeadPx: where to look through the lens and how much white and
  // shade), so a frame only does integer mixes.
  struct HeadPx {
    int8_t dx, dy;
    int16_t look;     // rows up to the pixel the lens shows
    uint8_t m, w, a;  // after the lens: keep m/255 of it, add w/255 white; cover a/255
  };
  static constexpr int HEAD_MAX = 700;
  HeadPx *headPx[MAX_DRIPS] = {};
  int headN[MAX_DRIPS] = {};
  float headR[MAX_DRIPS] = {};

  void shapeHead(int i, float r) {
    if (!headPx[i]) headPx[i] = (HeadPx *)heap_caps_malloc(HEAD_MAX * sizeof(HeadPx), MALLOC_CAP_SPIRAM);
    if (!headPx[i]) return;
    headR[i] = r;
    int n = 0;
    const int R = (int)ceilf(r) + 1, top = (int)ceilf(r * 1.4f) + 1;
    for (int dy = -top; dy <= R; dy++)
      for (int dx = -R; dx <= R; dx++) {
        const float u0 = dx / r, v = dy / r;
        const float w = v < 0 ? 1 - .5f * fminf(1, -v / 1.4f) : 1;
        const float u = u0 / w, vv = v < 0 ? v / 1.4f : v, dd = sqrtf(u * u + vv * vv);
        if (dd >= 1 || n >= HEAD_MAX) continue;
        // Mixing toward white keeps (1 - t) and adds t white; toward black keeps (1 - t).
        float m = 1, wh = 0;
        auto toWhite = [&](float t) { m *= 1 - t; wh = wh * (1 - t) + t; };
        auto toBlack = [&](float t) { m *= 1 - t; wh *= 1 - t; };
        toWhite(.14f + .14f * rain.day);
        const float rim = fminf(1, fmaxf(0, (dd - .55f) / .45f));
        toBlack(rim * rim * (3 - 2 * rim) * (vv < .2f ? .45f : .18f));
        const float cau = sqrtf(u * u + (vv - .45f) * (vv - .45f));
        if (cau < .45f) toWhite((1 - cau / .45f) * .35f);
        const float gl = sqrtf((u + .32f) * (u + .32f) + (vv + .42f) * (vv + .42f));
        if (gl < .18f) toWhite((1 - gl / .18f) * .8f);
        headPx[i][n++] = {(int8_t)dx, (int8_t)dy, (int16_t)lroundf(vv * 60), (uint8_t)lroundf(m * 255),
                          (uint8_t)lroundf(wh * 255), (uint8_t)lroundf(fminf(1, (1 - dd) * r * 1.4f) * 255)};
      }
    headN[i] = n;
  }

  // What's under each drop now (to put back), and where it is.
  struct HeadSave {
    uint32_t *idx = nullptr;
    uint16_t *px = nullptr;
    int n = 0, x0 = 0, y0 = 0, x1 = -1, y1 = -1, hx = 0, hy = 0;
    float r = 0;
    bool drawn = false;
  };
  HeadSave hs[MAX_DRIPS];
  static constexpr int GRID = 64;
  // Scratch for updateHead (PSRAM; internal RAM is tight).
  uint16_t *gClean = nullptr, *gWant = nullptr, *nPx = nullptr;
  uint8_t *gMark = nullptr;
  uint32_t *nIdx = nullptr;

  void eraseHead(uint16_t *fb, int i) {
    HeadSave &h = hs[i];
    if (!h.drawn) return;
    for (int k = 0; k < h.n; k++) fb[h.idx[k]] = h.px[k];
    h.n = 0;
    h.drawn = false;
  }

  // Move a drop without it ever leaving the screen: work out the clean pixels under where it
  // was and where it goes, draw it in a scratch grid, then write only the pixels that change.
  void updateHead(uint16_t *fb, int i) {
    const Drip &d = drips[i];
    HeadSave &h = hs[i];
    if (!gClean) {
      gClean = (uint16_t *)heap_caps_malloc(GRID * GRID * 2, MALLOC_CAP_SPIRAM);
      gWant = (uint16_t *)heap_caps_malloc(GRID * GRID * 2, MALLOC_CAP_SPIRAM);
      gMark = (uint8_t *)heap_caps_malloc(GRID * GRID, MALLOC_CAP_SPIRAM);
      nIdx = (uint32_t *)heap_caps_malloc(HEAD_MAX * 4, MALLOC_CAP_SPIRAM);
      nPx = (uint16_t *)heap_caps_malloc(HEAD_MAX * 2, MALLOC_CAP_SPIRAM);
      if (!gClean || !gWant || !gMark || !nIdx || !nPx) { free(gClean); gClean = nullptr; return; }
    }
    if (!h.idx) {
      h.idx = (uint32_t *)heap_caps_malloc(HEAD_MAX * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
      h.px = (uint16_t *)heap_caps_malloc(HEAD_MAX * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
      if (!h.idx || !h.px) return;
    }
    const float r = d.r * (.3f + .7f * d.grow);
    if (fabsf(r - headR[i]) > .25f || !headPx[i]) shapeHead(i, r);
    if (!headPx[i]) return;
    const int hx = (int)lroundf(d.cx(d.y - r)), hy = (int)lroundf(d.y - r);  // center of the round part
    if (h.drawn && h.hx == hx && h.hy == hy && h.r == headR[i]) return;  // hasn't moved
    const int R = (int)ceilf(headR[i]) + 1, T = (int)ceilf(headR[i] * 1.4f) + 1;
    int x0 = hx - R, y0 = hy - T, x1 = hx + R, y1 = hy + R;
    const int nx0 = x0, ny0 = y0, nx1 = x1, ny1 = y1;
    if (h.drawn) x0 = min(x0, h.x0), y0 = min(y0, h.y0), x1 = max(x1, h.x1), y1 = max(y1, h.y1);
    x0 = max(0, x0), y0 = max(0, y0), x1 = min(479, x1), y1 = min(479, y1);
    const int gw = x1 - x0 + 1, gh = y1 - y0 + 1;
    if (gw > GRID || gh > GRID || gw <= 0 || gh <= 0) {  // jumped far (not expected): out, then in
      eraseHead(fb, i);
      if (gw > GRID || gh > GRID) return;
    }
    for (int y = 0; y < gh; y++) memcpy(gClean + y * gw, fb + (y0 + y) * 480 + x0, gw * 2);
    if (h.drawn)
      for (int k = 0; k < h.n; k++) {
        const int x = h.idx[k] % 480 - x0, y = h.idx[k] / 480 - y0;
        gClean[y * gw + x] = h.px[k];
      }
    memset(gMark, 0, gw * gh);
    const int calm = (int)(calmAt(hx, hy, .45f) * 256);
    int n = 0;
    for (int k = 0; k < headN[i]; k++) {
      const HeadPx &p = headPx[i][k];
      const int x = hx + p.dx, y = hy + p.dy;
      if (!onGlass(x, y)) continue;
      const int sy = constrain(y - p.look, 0, 479);
      const int g = (y - y0) * gw + (x - x0);
      const uint16_t under = gClean[g];
      const uint16_t look = sy >= y0 && sy <= y1 ? gClean[(sy - y0) * gw + (x - x0)] : fb[sy * 480 + x];
      const C3 b = un(under), l = un(look);
      const int a = p.a * calm >> 8, wh = p.w * 255;
      auto ch = [&](int bv, int lv) {
        const int lens = (bv * 141 + lv * 115) >> 8;  // .55 base + .45 what the lens shows
        const int wc = (lens * p.m + wh) / 255;
        return bv + ((wc - bv) * a) / 255;
      };
      gWant[g] = pk({ch(b.r, l.r), ch(b.g, l.g), ch(b.b, l.b)});
      gMark[g] = 1;
      nIdx[n] = y * 480 + x;
      nPx[n] = under;
      n++;
    }
    for (int y = 0; y < gh; y++)
      for (int x = 0; x < gw; x++) {
        const int g = y * gw + x;
        const uint16_t want = gMark[g] ? gWant[g] : gClean[g];
        uint16_t &f = fb[(y0 + y) * 480 + x0 + x];
        if (f != want) f = want;
      }
    memcpy(h.idx, nIdx, n * sizeof(uint32_t));
    memcpy(h.px, nPx, n * sizeof(uint16_t));
    h.n = n;
    h.x0 = nx0, h.y0 = ny0, h.x1 = nx1, h.y1 = ny1;
    h.hx = hx, h.hy = hy, h.r = headR[i];
    h.drawn = true;
  }

  // Real drips hang, slide, slow on dry glass and stop again.
  void moveDrip(uint16_t *fb, int i, float k) {
    Drip &d = drips[i];
    if (!d.on) {
      d.wait -= k;
      if (d.wait <= 0) spawnDrip(i);
      return;
    }
    if (!d.leaving) {
      d.grow = fminf(1, d.grow + .04f * k);
      if (d.hold > 0) {
        d.hold -= k;
        d.v = 0;
      } else {
        d.v = fminf(2.6f + d.r * .15f, d.v + .06f * k);
        if (rnd() < .012f * k) d.hold = 10 + rnd() * 80;  // caught on the glass
      }
      d.y += d.v * k;
      if (d.y - d.r * 2.4f > 480) d.leaving = true;
    }
    if (d.leaving) {
      eraseHead(fb, i);
      d.y += 3 * k;  // gone: the trail dries off the top
    }
    if (!d.leaving) updateHead(fb, i);
    // The trail runs up from the drop's top (never under it); rows above len dry.
    const int bot = min(480, (int)floorf(d.y - d.r * 2.4f) - 1);
    for (int y = max(d.bot, 0); y < bot; y++) drawRow(fb, i, y);
    d.bot = max(d.bot, bot);
    const int top = (int)floorf(d.y - d.r - d.len);
    for (int y = max(d.top, 0); y < min(top, min(480, d.bot)); y++) eraseRow(fb, i, y);
    d.top = max(d.top, top);
    if (d.leaving && d.top >= d.bot) {
      d.on = false;
      d.wait = 15 + rnd() * 90;
    }
  }

  // ---- snow ----
  // Flakes fall slowly, so the streaks' erase-then-redraw would show as flicker: each flake is
  // taken out and put back one at a time (microseconds apart). Flakes never draw over each
  // other (owned: a bit per pixel), so each one's saved pixels are clean whatever the order.
  struct Flake {
    float x0, y, v, ph, w, amp, r;
    float dx, dy;  // where it's drawn
    uint8_t opa, n;
    bool near;
  };
  static constexpr int MAX_FLAKES = 360, FLAKE_PX = 64;
  Flake *flakes = nullptr;
  int nFlakes = 0;
  uint32_t *flIdx = nullptr;  // MAX_FLAKES x FLAKE_PX
  uint16_t *flPx = nullptr;
  uint8_t *owned = nullptr;   // 480 x 480 bits

  bool snowBuffers() {
    if (flakes) return true;
    flakes = (Flake *)heap_caps_calloc(MAX_FLAKES, sizeof(Flake), MALLOC_CAP_SPIRAM);
    flIdx = (uint32_t *)heap_caps_malloc(MAX_FLAKES * FLAKE_PX * 4, MALLOC_CAP_SPIRAM);
    flPx = (uint16_t *)heap_caps_malloc(MAX_FLAKES * FLAKE_PX * 2, MALLOC_CAP_SPIRAM);
    owned = (uint8_t *)heap_caps_calloc(480 * 480 / 8, 1, MALLOC_CAP_SPIRAM);
    if (flakes && flIdx && flPx && owned) return true;
    free(flakes), free(flIdx), free(flPx), free(owned);
    flakes = nullptr;
    return false;
  }

  void spawnFlake(Flake &f, bool near, bool anywhere) {
    const float heavy = 1 + .35f * rain.density;
    f.near = near;
    f.r = (near ? rain.nearR : rain.farR) * (.8f + .4f * rnd());
    f.opa = (uint8_t)lroundf(255 * (near ? rain.nearA : rain.farA) * (.6f + .4f * rnd()));
    f.v = (near ? 1.0f + .6f * rnd() : .45f + .35f * rnd()) * heavy;
    f.amp = near ? 5 + 6 * rnd() : 2 + 3 * rnd();
    if (rain.hail) {  // hail drops fast and straight
      f.v = 9 + 5 * rnd();
      f.amp = 0;
    }
    f.w = .025f + .03f * rnd();
    f.ph = rnd() * 6.28f;
    f.x0 = rnd() * 500 - 10;
    f.y = anywhere ? rnd() * 480 : -rnd() * 30 - 4;
    f.n = 0;
  }

  void flakeOut(uint16_t *fb, int i) {
    Flake &f = flakes[i];
    const uint32_t *idx = flIdx + i * FLAKE_PX;
    const uint16_t *px = flPx + i * FLAKE_PX;
    for (int k = f.n - 1; k >= 0; k--) {
      fb[idx[k]] = px[k];
      owned[idx[k] >> 3] &= ~(1 << (idx[k] & 7));
    }
    f.n = 0;
  }

  void flakeIn(uint16_t *fb, int i) {
    Flake &f = flakes[i];
    const float x = f.x0 + f.amp * sinf(f.ph), y = f.y;
    f.dx = x, f.dy = y;
    const float a0 = f.opa * calmAt(x, y, .65f);
    const C3 col = rain.hail ? C3{237, 245, 255}
                             : C3{(int)(rain.rgb >> 16), (int)((rain.rgb >> 8) & 255), (int)(rain.rgb & 255)};
    const float R = f.r + .5f;
    const int x0 = max(0, (int)floorf(x - R)), x1 = min(479, (int)ceilf(x + R));
    const int y0 = max(0, (int)floorf(y - R)), y1 = min(479, (int)ceilf(y + R));
    uint32_t *idx = flIdx + i * FLAKE_PX;
    uint16_t *px = flPx + i * FLAKE_PX;
    int n = 0;
    for (int yy = y0; yy <= y1; yy++)
      for (int xx = x0; xx <= x1; xx++) {
        const float ddx = xx - x, ddy = yy - y, d2 = ddx * ddx + ddy * ddy;
        if (d2 >= R * R || n >= FLAKE_PX || !onGlass(xx, yy)) continue;
        const float a = fminf(1, R - sqrtf(d2)) * a0;
        if (a < 3) continue;
        const uint32_t k = yy * 480 + xx;
        if (owned[k >> 3] & (1 << (k & 7))) continue;  // another flake is here
        owned[k >> 3] |= 1 << (k & 7);
        idx[n] = k;
        px[n] = fb[k];
        n++;
        fb[k] = pk(mix(un(fb[k]), col, a / 255));
      }
    f.n = n;
  }

  void stepSnow(uint16_t *fb, float k) {
    for (int i = 0; i < nFlakes; i++) {
      Flake &f = flakes[i];
      flakeOut(fb, i);  // first: a flake that falls off the bottom starts over at the top
      f.y += f.v * k;
      f.ph += f.w * k;
      if (rain.hail) f.x0 -= f.v * k * rain.slant * .5f;  // with the wind, a little
      if (f.y - f.r > 482) spawnFlake(f, f.near, false);
      flakeIn(fb, i);
    }
  }

  // ---- stars ----
  // Fixed spots from skywx::stars; each twinkles (two slow waves) and fades toward how much it
  // should show this minute (clouds drift over). One pixel, or a small cross for the bright few.
  struct LiveStar {
    skywx::Star s;
    float show, ph, ph2, w, w2;
    uint16_t under[5], cur[5];
    bool drawn;
  };
  LiveStar *stars = nullptr;  // skywx::STARS (PSRAM)
  int nStars = 0;             // 0: none to draw or take out
  int starY0 = 480, starY1 = -1;

  static int starPx(const skywx::Star &s, int16_t xs[5], int16_t ys[5], float ws[5]) {
    xs[0] = s.x, ys[0] = s.y, ws[0] = 1;
    if (!s.big) return 1;
    static const int8_t DX[4] = {-1, 1, 0, 0}, DY[4] = {0, 0, -1, 1};
    for (int k = 0; k < 4; k++) xs[k + 1] = s.x + DX[k], ys[k + 1] = s.y + DY[k], ws[k + 1] = .4f;
    return 5;
  }
  void eraseStar(uint16_t *fb, int i) {
    LiveStar &t = stars[i];
    if (!t.drawn) return;
    int16_t xs[5], ys[5];
    float ws[5];
    const int n = starPx(t.s, xs, ys, ws);
    for (int k = 0; k < n; k++) fb[ys[k] * 480 + xs[k]] = t.under[k];
    t.drawn = false;
  }
  void drawStar(uint16_t *fb, int i, float a) {
    LiveStar &t = stars[i];
    if (a < .02f) { eraseStar(fb, i); return; }
    static const C3 TINT[3] = {{255, 255, 255}, {205, 222, 255}, {255, 236, 205}};
    int16_t xs[5], ys[5];
    float ws[5];
    const int n = starPx(t.s, xs, ys, ws);
    for (int k = 0; k < n; k++) {
      uint16_t &p = fb[ys[k] * 480 + xs[k]];
      if (!t.drawn) t.under[k] = p;
      const uint16_t c = pk(mix(un(t.under[k]), TINT[t.s.tint], fminf(1, a * ws[k])));
      if (t.drawn && c == t.cur[k]) continue;
      p = t.cur[k] = c;
      starY0 = min(starY0, (int)ys[k]);
      starY1 = max(starY1, (int)ys[k]);
    }
    t.drawn = true;
  }
  void eraseStars() {
    if (!stars) return;
    uint16_t *fb = board::framebuffer();
    for (int i = 0; i < nStars; i++) eraseStar(fb, i);
    board::framebufferDone();
  }
  void setStars(const skywx::Frame *f) {
    if (!stars && f) {
      stars = (LiveStar *)heap_caps_calloc(1, skywx::STARS * (sizeof(LiveStar) + sizeof(skywx::Star)), MALLOC_CAP_SPIRAM);
      if (!stars) return;
      for (int i = 0; i < skywx::STARS; i++) {
        LiveStar &t = stars[i];
        t.ph = rnd() * 6.28f;
        t.ph2 = rnd() * 6.28f;
        t.w = .035f + .07f * rnd();   // radians per frame: a few seconds a wave
        t.w2 = .09f + .12f * rnd();
        t.show = -1;                  // first minute: no fade in
      }
    }
    if (!stars) return;
    bool any = false;
    if (f && streakCount > 0) {
      skywx::Star *fresh = (skywx::Star *)(stars + skywx::STARS);  // scratch after the stars
      skywx::stars(*f, fresh);
      for (int i = 0; i < skywx::STARS; i++) {
        LiveStar &t = stars[i];
        t.s = fresh[i];
        if (t.show < 0) t.show = fresh[i].vis;
        any |= fresh[i].vis > 0;
      }
    }
    if (!any) {  // none tonight (day, rain, overcast, another face): gone at once
      eraseStars();
      for (int i = 0; i < skywx::STARS; i++) stars[i].show = -1;
      nStars = 0;
      return;
    }
    nStars = skywx::STARS;
  }
  void stepStars(uint16_t *fb, float k) {
    for (int i = 0; i < nStars; i++) {
      LiveStar &t = stars[i];
      t.show += (t.s.vis - t.show) * fminf(1, .025f * k);
      t.ph += t.w * k;
      t.ph2 += t.w2 * k;
      if (t.ph > 6.2832f) t.ph -= 6.2832f;
      if (t.ph2 > 6.2832f) t.ph2 -= 6.2832f;
      const float tw = .64f + .36f * (.6f * sinf(t.ph) + .4f * sinf(t.ph2));
      drawStar(fb, i, t.show * t.s.base * tw);
    }
  }

  // ---- lightning ----
  // Every 8-25 s a strike: the bolt and its light blended straight onto the screen, held for a
  // moment, then LVGL redraws that area clean (onRender takes the rain out of it first). About
  // half the strikes flicker a second, weaker time. While it's lit the rain holds still.
  uint32_t nextStrike = 0, litUntil = 0, strikeSeed = 1;
  int pulsesLeft = 0;
  bool lit = false;
  lv_area_t litBox{};

  // true while lightning has the screen (no rain frame).
  bool lightning(uint32_t now) {
    if (lit) {
      if ((int32_t)(now - litUntil) < 0) return true;
      lit = false;
      lv_obj_invalidate_area(lv_screen_active(), &litBox);  // back to the clean sky
      nextStrike = pulsesLeft > 0 ? now + 70 + (uint32_t)(rnd() * 110) : now + 8000 + (uint32_t)(rnd() * 17000);
      return false;
    }
    if (!nextStrike) nextStrike = now + 2500 + (uint32_t)(rnd() * 5000);
    if ((int32_t)(now - nextStrike) < 0) return false;
    float strength;
    if (pulsesLeft > 0) {
      pulsesLeft--;
      strength = .55f + .2f * rnd();
    } else {
      strikeSeed = esp_random() | 2;
      pulsesLeft = rnd() < .5f ? 1 : 0;
      strength = .85f + .15f * rnd();
    }
    int b[4];
    skywx::flash(board::framebuffer(), rain.day, strength, strikeSeed, b);
    board::framebufferDone(b[1], b[3] + 1);
    litBox = {b[0], b[1], b[2], b[3]};
    lit = true;
    litUntil = now + 60 + (uint32_t)(rnd() * 60);
    return true;
  }

  void stepRain() {
    if ((drops.empty() && !nDrips && !nFlakes && !nStars) || !saved) return;
    const uint32_t now = millis();
    if (now - lastRain < RAIN_FRAME_MS) return;
    // Only between LVGL frames, and never under the tray (it draws into the framebuffer too).
    if (tray::live() || board::flushing()) { rainSkips++; return; }
    if (rain.storm && lightning(now)) return;
    const float k = lastRain ? fminf(3, (now - lastRain) / (float)RAIN_FRAME_MS) : 1;
    lastRain = now;
    const uint32_t t0 = micros();
    uint16_t *fb = board::framebuffer();
    eraseTransient();
    if (nStars) {  // under everything (they don't share the sky with rain or snow)
      starY0 = 480, starY1 = -1;
      stepStars(fb, k);
    }
    // Hail with drips: pellets come out before the drops move, or a drop would keep a pellet's
    // pixels as what's under it and put them back after the pellet has gone.
    if (nDrips)
      for (int i = nFlakes - 1; i >= 0; i--) flakeOut(fb, i);
    for (int i = 0; i < nDrips; i++) {
      Drip &d = drips[i];
      if (d.on) // trail rows LVGL redrew over: draw them again
        for (int y = max(0, d.top); y < min(480, d.bot); y++)
          if (!trail[i * 480 + y].n) drawRow(fb, i, y);
      moveDrip(fb, i, k);
    }
    if (nFlakes) stepSnow(fb, k);
    for (Drop &d : drops) {
      d.y += d.v * k;
      d.x -= d.v * k * rain.slant;
      if (d.y - d.len > 482 || d.x < -40) spawn(d, false);
      drawDrop(fb, d);
    }
    if (drops.empty() && !nDrips && !nFlakes) board::framebufferDone(max(0, starY0), starY1 + 1);  // stars only
    else board::framebufferDone();
    const uint32_t us = micros() - t0;
    rainSteps++;
    rainStepUs += us;
    rainMaxUs = max(rainMaxUs, us);
    if (SKYLIVE_LOG && now - rainStatAt >= 5000) {
      if (rainStatAt)
        Serial.printf("[skylive] %d flakes, %d drops, %d drips, %.1f steps/s, step avg %.2f max %.2f ms, %lu skipped, %lu renders, %d px\n",
                      nFlakes, (int)drops.size(), nDrips, rainSteps * 1000.0f / (now - rainStatAt),
                      rainStepUs / 1000.0f / max((uint32_t)1, rainSteps), rainMaxUs / 1000.0f,
                      (unsigned long)rainSkips, (unsigned long)renders, nSaved);
      rainStatAt = now;
      rainSteps = rainStepUs = rainSkips = rainMaxUs = renders = 0;
    }
  }


  void begin() {
    if (!saved) saved = (uint64_t *)heap_caps_malloc(RAIN_SAVE * sizeof(uint64_t), MALLOC_CAP_SPIRAM);
    if (!trail) trail = (TrailRow *)heap_caps_calloc(MAX_DRIPS * 480, sizeof(TrailRow), MALLOC_CAP_SPIRAM);
    self = this;
    if (!hooked && saved) {
      lv_display_add_event_cb(lv_display_get_default(), onRender, LV_EVENT_RENDER_START, nullptr);
      hooked = true;
    }
  }
  bool hooked = false;
  inline static Live *self = nullptr;
};

Live L;

}  // namespace

void set(const skywx::Rain &r, int code) {
  if (!r.on && !L.saved) return;  // nothing falling, nothing allocated yet
  L.begin();
  if (!L.saved) return;  // no PSRAM: the painted rain and snow stay
  L.set(r, code);
}

void setStars(const skywx::Frame *f) {
  if (!f && !L.stars) return;
  L.begin();
  if (!L.saved) return;
  L.setStars(f);
}

void step() { L.stepRain(); }

bool enabled() { return streakCount > 0; }

void setStreaks(int n) {
  streakCount = constrain(n, 0, 400);
  L.set(L.rain, -2);  // start over with the new count (the code is set again on Home's next minute)
}

}  // namespace skylive
