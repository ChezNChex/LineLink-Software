// display_adapter.h - TEMPORARY helper for testing: builds a DisplayBoard from
// the current busArray until main does its own formatting.
//
// This is the only part of the display component that knows about busArray.
// Delete this file (and display_adapter.cpp) once main formats boards itself.

#pragma once

#include "display.h"
#include <time.h>

class busArray;   // from busEntry.h (not included here: it has no include guard)

// Fills `out` from the first 4 buses: route, "NOW" / "N MIN" ETAs, and the
// date and time of `now` (the caller passes it so it knows which minute is shown). Never sets `flash` (it has no memory between
// calls). Returns false, leaving `out` untouched, if the system clock has not
// been set yet, so 1970 dates and wrong times are never shown.
bool boardFromBuses(busArray& buses, DisplayBoard& out, time_t now);
