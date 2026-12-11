// The first start's question, as a message box (SDL3): bring in the best save found (import.hpp's at_startup),
// or not now. The others are in the settings menu's "Import save from emulator". Built when the program has
// SDL3 (the host layer); without it the program passes choose_from_environment.
#pragma once

#include "nx/save/import.hpp"

namespace nx::save {

Chooser message_box_chooser();

}  // namespace nx::save
