// The program begun again with the arguments it was started with: for the settings only a start takes.
#pragma once

namespace qilin::host {

// Whether this system lets a program do that (not a phone's or tablet's app).
bool can_start_again();
// Last thing before the program ends: its files closed, its window and sound let go. Elsewhere than on Windows a new
// program takes this one's place and process, and this returns only where that failed; on Windows a second process is
// begun, true is returned and the program ends as ever (the data folder's lock is waited for by the new one).
bool start_again();

// Windows: the window (of this title, one of SDL's) of a copy of the program already running, brought to the front as the
// player who started it once more expects. False: there is none, or on the other systems.
bool show_running_copy(const char* title);

}  // namespace qilin::host
