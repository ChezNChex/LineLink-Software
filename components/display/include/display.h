// display.h - bus arrival board for the 12" Pervasive e-paper screen
//
// All drawing happens in a background task started by displayBegin().
// The other functions only hand over a request and return immediately,
// so they are safe to call from any task.
//
// Use:
//   displayBegin();                        // once at startup, shows "LOADING"
//   displayBuses(array);                   // after every fetch
//   displayMessage("CONNECTION ERROR");    // full-screen status text
//   displaySleep();                        // blank screen, no refreshes (e.g. overnight)
//
// Font has: A-Z (lowercase is drawn as uppercase), 0-9, space and : - + . /
// Other characters are skipped.

#pragma once

class busArray;   // from busEntry.h (not included here: it has no include guard)

// Powers up the panel, starts the display task and shows "LOADING".
// Call once, after initArduino().
void displayBegin();

// Shows the bus board. busArray etas are minutes from now (as filled by getData()).
// The board keeps counting down every minute on its own between calls.
// Also wakes the display from displayMessage() / displaySleep().
void displayBuses(busArray& buses);

// Replaces the board with one centered line of text, e.g. "CONNECTION ERROR".
// Stays until the next displayBuses() / displayMessage() / displaySleep().
void displayMessage(const char* message);

// Clears the screen to white and stops all refreshes (saves power).
// Stays until the next displayBuses() / displayMessage().
void displaySleep();
