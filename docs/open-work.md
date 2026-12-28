# Open work

Known gaps, each with what it takes. Nothing here stops the game from being played.

## For players

- **A lost graphics card** (a driver restarted or updated while the game runs): the game goes on with a new device and restores single-level targets with completed copies in guest memory. It also keeps a bounded set of snapshots of stable, recently sampled GPU-only targets, including their mip levels, array layers, and separate depth and stencil planes. Targets without a completed compatible snapshot can still be wrong until the next course loads.

## For the code

- Lifted files' compile time: 2.2 s each (clang 21, x86-64), of which all their headers are 0.18 s and the C++ front end 0.6 s; `-fno-vectorize`, `-fno-slp-vectorize` and `-O1` save 4 % at most. What is left to gain is in the text the lifter writes.
- A ThreadSanitizer job for the clock and scheduler tests that need no game.
- A test that runs small functions lifted and on an ARM64 machine and compares the two.
