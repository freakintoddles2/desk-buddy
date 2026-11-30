// Living sky's live weather: rain streaks, drops running down the glass, snow, lightning and
// twinkling stars, animated
// over the painted sky (skylive.cpp explains how).
#pragma once

#include "skywx.h"

namespace skylive {

// What to animate now (from skywx::rainFor; on = false stops). code is the weather code: a new
// one starts over with fresh drops.
void set(const skywx::Rain &r, int code);
// Stars twinkling on a clear night, for this minute's sky (nullptr: none). Call before set().
void setStars(const skywx::Frame *f);
// Home's tick: draws the next frame when one is due.
void step();
// Live weather on (the painter then leaves the falling rain, the running drips and the snow out).
bool enabled();
// Serial R<n>: n rain streaks; 0 turns live weather off.
void setStreaks(int n);

}  // namespace skylive
