// The system asking the program to end other than at its window's close button: Ctrl+C, Ctrl+Break,
// its console window closed, the session ending (Windows); SIGINT, SIGTERM or SIGHUP elsewhere,
// where SDL doesn't turn them into its quit event. They ended the process on the spot: a save still
// being written, the settings and the pipeline cache lost with it. Counted here instead, and taken
// by the program's loop as the window's close is.
#pragma once

namespace qilin::host {

// From now on they are counted. `window`: there is one, and SDL makes SIGINT and SIGTERM its quit
// event. Not on iPadOS or Android, whose apps are ended another way. A third request, where the
// loop isn't answering, ends the program at once. Also: a pipe nobody reads any more (a terminal's
// `| head`) no longer ends the program (SIGPIPE).
void take_quit_requests(bool window);
// Whether the system has asked since the program began. `soon`: it ends the program itself within
// about five seconds.
bool quit_requested(bool* soon = nullptr);
// As if it had (tests).
void request_quit(bool soon = false);

}  // namespace qilin::host
