// The priority of the threads that make the game's pictures.
#pragma once

namespace qilin::rt {

// The calling thread runs the game, or works on a picture the game's threads wait for: it goes ahead of the computer's
// other work. With every core busy (something compiling, a video being made) a thread like all others gets its turn
// tens of milliseconds late, some every second. One step up is enough, and leaves the sound, the desktop and what else
// asks for more ahead of it. Apple's systems go by a thread's class instead: a thread of the default class runs on the
// slow cores, or at a lower clock, whenever something else asks for the fast ones. Where the system refuses, nothing.
// QILIN_GAME_PRIORITY=off: a thread like all others (for a computer that has something more important to do).
void raise_game_thread() noexcept;
// Back among the computer's other threads: for one that does both the game's urgent work and work for later.
void lower_game_thread() noexcept;
// While the player isn't in the game (paused, or at another window), its threads are like all others: what the player does
// there goes first. Any thread, for all of them at once, those raised meanwhile as well. Apple's systems let no thread
// change another's class: there it does nothing (they slow down by themselves what isn't in front).
void rest_game_threads(bool rest) noexcept;
// The player's choice (the setting game_first, on at first): off, the raised threads are like all others, at once, but for
// those the sound needs. Any thread. On Apple's systems it does nothing, as the above.
void put_game_first(bool first) noexcept;
// The calling thread, a raised one, brings the game's sound along: a turn that comes late is heard, so put_game_first
// leaves it where it is.
void sound_needs_this_thread() noexcept;

}  // namespace qilin::rt
