// Living sky's weather: clouds, rain, snow, fog and storms painted over the sky for the current
// conditions (mockups/weather-sky-mockups.html; display.html paintWeatherSky mirrors this file).
//
// One painter covers every state. Each Open-Meteo weather (WMO) code sets a few numbers in a
// table (cloud cover and darkness, how gray the sky goes, how much of the sun shows, rain or
// snow and how much, fog, lightning), so nothing is stored per state. Clouds come from a 4 KB
// noise table in PSRAM; rain, snow, splashes and drips on the glass from integer hashes.
#pragma once

#include <functional>
#include <stdint.h>

#include "dither.h"

namespace skywx {

// WMO code to use with no weather data: Mainly clear (2026-11-26).
constexpr int NO_DATA = 1;

// Everything the painter needs for one minute; home.cpp fills it from its Scene.
struct Frame {
  dither::RGB top, bot;  // the clear sky's top and horizon colors now (0..255)
  float hour = 12, rise = 6, set = 18;
  bool night = false;
  float bx = 240, by = 240;  // the sun or moon, 480 px coordinates
  float sunR = 22, moonR = 20.4f;
  float glowReach = 0.30f, glowDay = 0.35f, glowNight = 0.025f, glowNightLit = 0.075f;
  uint32_t glowTint = 0xFFF1C8;
  float moonAge = 0;
  bool south = false;
  int code = NO_DATA;  // WMO weather code
  int drift = 0;       // minutes: clouds drift and rain and snow move between paints
  bool liveRain = false;  // live weather (skylive.cpp) animates them: leave out the falling rain,
                          // hail and snow, the drops running down the glass, and the lightning
};

// What the live weather (skylive.cpp) animates for this code. on is false when nothing falls.
struct Rain {
  bool on = false, drizzle = false;
  uint32_t rgb = 0xFFFFFF;  // streak color
  float alpha = 0;          // 0..1, the brightest streak
  float slant = 0;          // x moves left this much per px down
  float len = 0;            // streak length, px
  float density = 0;        // 0..1, how heavy
  float day = 1;            // daylight 0 (night) .. 1
  int drips = 0;            // drops running down the glass
  float dripR0 = 0, dripR1 = 0, dripLen = 0;  // drop radius range, trail length, px
  // Snow (snow = true; rgb is the flake color): near flakes are big and few, far ones small
  // and many; grains are all small.
  bool snow = false;
  bool storm = false;  // lightning (flash())
  bool hail = false;   // nearN pellets of hail (nearR, nearA) with the rain
  float streakScale = 1;  // rain streaks x this
  int nearN = 0, farN = 0;
  float nearR = 0, farR = 0, nearA = 0, farA = 0;
};
Rain rainFor(const Frame &f);

// Stars for a clear night (skylive.cpp twinkles them): the same spots every minute, each with
// how much it shows now. vis is 0 by day, behind clouds, in fog or rain, near the moon and
// under Home's text.
struct Star {
  int16_t x, y;
  float base;     // 0..1 brightness
  uint8_t big;    // 1: a small cross, not one pixel
  uint8_t tint;   // 0 white, 1 blue-white, 2 warm
  float vis;
};
constexpr int STARS = 110;
void stars(const Frame &f, Star out[STARS]);

// Live lightning: the bolt and the light it throws on the clouds, blended over what's on the
// screen (fb: 480x480 RGB565). strength 0..1; seed picks the bolt and its side of the clock.
// box gets the area changed (x0, y0, x1, y1), for LVGL to redraw clean afterwards.
void flash(uint16_t *fb, float day, float strength, uint32_t seed, int box[4]);

// Clouds hide the sun or moon for this code: the painter draws it (dimmed) under the clouds
// and Home hides its sprite. Otherwise the sprite stays and the painter leaves the body out.
bool coversBody(int code);

// Paint an n x n RGB565 buffer (n = 480 for Home, smaller for the customize previews).
// body: paint the sun or moon in (previews, or when coversBody). stop is checked every 8 rows;
// true abandons the paint (returns false). Yields every 8 rows (core 0's watchdog).
bool paint(uint16_t *buf, int n, const Frame &f, bool body, const std::function<bool()> &stop);

}  // namespace skywx
