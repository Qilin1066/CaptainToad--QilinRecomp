// Which memory has been written to, told by the processor: watched pages are read-only, and the first write to one
// faults, opens it and is counted. For copies of data that hardly ever changes (the renderer's of the game's models):
// kept for as long as nothing was written, without reading the data again to know.
//
// Only for memory that is read/write while it is watched. The system's own writes into it (a file read straight into
// it) don't fault, they fail: a SystemWrite around them. Before pages are given back or committed anew: page_watch_open.
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#include <cstddef>
#include <cstdint>

namespace qilin::rt {

// Turns it on for this process: false where it can't be. page_fault must then see this process's faults: on Windows it
// does by itself; elsewhere the program's own signal handler asks it first.
bool page_watch_start();

// Makes the pages that hold any of these bytes read-only. The stamp to compare later; 0: they can't be watched.
uint64_t page_watch(const void* memory, size_t size);
// Whether nothing was written to those pages since `stamp` was given (of the same bytes).
bool page_watch_same(const void* memory, size_t size, uint64_t stamp);
// Goes up with every page opened: while it stands still, what was the same still is.
uint64_t page_watch_writes();
// As if all of them had just been written to: writable again.
void page_watch_open(const void* memory, size_t size);

// Opened, and not watched by anyone, for as long as this lives.
class SystemWrite {
public:
    SystemWrite(const void* memory, size_t size);
    ~SystemWrite();
    SystemWrite(const SystemWrite&) = delete;
    SystemWrite& operator=(const SystemWrite&) = delete;

private:
    int place_ = -1;
};

// A fault at `address`: true when it was a write to a watched page. It can go on (nothing here allocates or waits).
bool page_fault(const void* address);

}  // namespace qilin::rt
