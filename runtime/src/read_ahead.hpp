#pragma once
// The game's files read from the disk before it asks for them, into the system's own cache of files: while the window
// and the graphics device are made (what the start loads) and while a course's first files are unpacked (what the course
// loads). The game opens, reads and unpacks one file after the other, so on a hard disk, a USB stick, a memory card or a
// network folder it stood waiting for each. What it will ask for is known from the last time (load_order.hpp), or, for a
// course never played, guessed from the names in the course's own data. And while a course is played, the one after it in
// the game's book is read: slowly, never beside a read of the game's own, and only where there is memory to spare. Before that the beginning
// of each piece of music, once: opened for the first time, one can keep the game waiting for seconds.
//
// The same thread looks once at each packed file the game uses, and tells the player which one is damaged or cut short:
// the game itself only stops, or goes on with rubbish.
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nx {

class ReadAhead {
public:
    struct Uses {
        // Where a file (load_name's) is now, a mod's in place of the game's; nothing: there is none.
        std::function<std::optional<std::filesystem::path>(std::string_view name)> find;
        std::function<void(const std::string& line)> log;
        std::function<void(const std::filesystem::path& file, const char* problem)> damaged;
        std::filesystem::path order;  // the file load_order.hpp's text is kept in
        // For the course after this one; either missing: it isn't read before it is chosen.
        std::function<bool()> busy;  // the game is reading a file right now
        std::function<bool(uint64_t bytes)> room;  // the system has memory for that much more of its cache
        std::vector<std::filesystem::path> first;  // the program's own, wanted before any of the game's
        std::function<std::chrono::steady_clock::time_point()> now;  // the time (tests; none: the clock's)
    };
    // Reads what the last start loaded, at once. (Without memory or a thread for it the game reads for itself.)
    static ReadAhead* start(Uses uses);
    // The game has just opened this file.
    void opened(const std::string& name);

    struct Counts {
        uint64_t files = 0, bytes = 0, used = 0, checked = 0, spare = 0;  // (`spare`: files of a course that wasn't chosen yet)
        uint64_t begun = 0;  // music looked into
        bool idle = false;
    };
    Counts counts() const;
    ~ReadAhead();
    ReadAhead(const ReadAhead&) = delete;
    ReadAhead& operator=(const ReadAhead&) = delete;

private:
    struct Work;
    explicit ReadAhead(std::unique_ptr<Work> work);
    std::unique_ptr<Work> work_;
};

}  // namespace nx
