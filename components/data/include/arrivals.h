// arrivals.h - reads bus arrivals out of the Wichita Transit stop page.
//
// Pure text handling (no modem, no clock), so it can be tested on a computer.

#pragma once

#include "busEntry.h"

// Reads every arrival row in `html` into `out` (cleared first). The ETA is the
// estimated departure time minus `nowMinuteOfDay` (local time, 0..1439), with
// midnight handled. Buses that have already left are skipped; a row that cannot
// be read is skipped and never stops the others from being read.
//
// Returns the number of rows found on the page (0 = a valid page with no
// buses), or -1 if `html` is not the stop page at all (error page, empty or
// cut-off answer). `out` is left empty in that case.
int parseArrivals(const char* html, int nowMinuteOfDay, busArray& out);

// "7:51 PM" (leading/trailing spaces allowed) -> minutes after midnight, or -1.
int parseClockTime(const char* text, int len);
