// The screens going dark, on Windows: a laptop with modern standby can sleep without the two clocks
// computer_sleep.hpp compares showing it, and says so only through this notice.
#pragma once

namespace qilin::host {

// From now on, take_screen_dark() is told (once is enough; does nothing off Windows).
void watch_screen_dark();
// True once after the screens went dark while the program ran (not if they were dark from the start).
bool take_screen_dark();

}  // namespace qilin::host
