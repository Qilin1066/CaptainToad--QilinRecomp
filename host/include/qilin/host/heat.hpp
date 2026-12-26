// Whether the device is too hot to go on as it is (a phone, an iPad): the system then slows its processors, and the game with
// them, so what the game can do without is better left out first.
#pragma once

namespace qilin::host {

// From the system's thermal status (0 none, 1 light, 2 moderate, 3 severe and up): hot from severe on, and no longer
// once it is back under moderate, so a phone at the edge doesn't change every few seconds.
constexpr bool hot_after(bool hot, int status) { return hot ? status >= 2 : status >= 3; }

// The status now, or 0 where the system doesn't say (computers). Any thread; a call to the system: ask
// every few seconds, not every frame.
int thermal_status();

// Whether the player asked the phone or tablet to save its battery: the system's battery saver, the iPad's low power mode,
// or Android's "battery" mode for this game. False on computers. A call to the system, as above; the main thread's.
bool power_saving();

}  // namespace qilin::host
