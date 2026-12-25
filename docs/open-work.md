# Open work

Known gaps, each with what it takes. Nothing here stops the game from being played.

## For players

- **A lost graphics card** (a driver restarted or updated while the game runs) ends the game with a message. Going on needs every Vulkan object of `host/` and `runtime/render/` made again, and the game's render targets drawn again: their contents exist only on the card. Large.
- **Touch controls**: fingers reach the game's touch screen, but nothing gives the sticks, A, B and X without a controller. Needs buttons over the picture that take their own fingers and pass the others on.
- **The settings menu and the Android app's screens in other languages**: about 120 texts in `runtime/settings/src/menu.cpp`, and the app's from its Java code into `strings.xml`, with a font that has the letters.
- **Fewer pictures while a phone is hot**: read the system's thermal state and hold the pictures between the game's steps back. The game's own 60 steps stay. Needs a phone to try it on.
- **Brightness, contrast, gamma, saturation and a colour blindness aid**: a term in the last pass of `host/src/display.cpp`, its shaders built again.
- **Night mode for the sound, mono and balance**: a small stage before the queue of `host/src/audio.cpp`.
- **Remove the game's copy and build on the phone, the saves kept**: today only removing the app frees the gigabytes, and the saves go with it.
- **The last good settings kept beside the file** (`captaintoad.ini.last`), read when a power cut left the file empty. Writes are atomic already, so it is rare.
- **Say at the next start that the last one crashed**, and where the log is, on Linux and macOS. Windows shows a box.

## For the code

- The host's own callers (module and offset) after a crash's address in the log. The game's backtrace is there.
- The lifted files include `<cmath>`, `<limits>`, `<type_traits>` and the SIMD headers: measure one file's compile without them first.
- A ThreadSanitizer job for the clock and scheduler tests that need no game.
- A test that runs small functions lifted and on an ARM64 machine and compares the two.
