// display_adapter.h - TEMPORARY helper for testing: builds a DisplayBoard from
// the current busArray until main does its own formatting.
//
// This is the only part of the display component that knows about busArray.
// Delete this file (and display_adapter.cpp) once main formats boards itself.

#pragma once

#include "display.h"
#include <time.h>

class busArray;   // from busEntry.h (not included here: it has no include guard)

// Fills `out` from the first buses due within 120 minutes (later ones are not
// shown), one per row: route (with display aliases, e.g. 2022 ->
// 202A), ETA as minutes or "NOW", the GPS-lost flag, and the date and time of
// `now` (the caller passes it so it knows which minute is shown). Sets `flash`
// (the minute-change flash of the bottom bar) when the minute has changed since the
// previous board it built. Returns
// false, leaving `out` untouched, if the system clock has not been set yet, so
// 1970 dates and wrong times are never shown.
bool boardFromBuses(busArray& buses, DisplayBoard& out, time_t now);
