// A debug start: TOAD_START_STAGE boots straight into one course, past the title and the menus (docs/testing.md).
//
//   TOAD_START_STAGE=<stage name>      the first course of that name (PullUpStage, BossFire2Stage, ...)
//   TOAD_START_STAGE=<course id>       by the list's course id (1..148 on 1.3.0)
//   TOAD_START_STAGE=<season>-<stage>  by book and stage number (2-15), for names that repeat (GameOverStage)
//   ...+open                           every course open and cleared (in the save as well: use a folder of its own)
//   ...+best                           the same with every gem, badge and a best time
//   ...+pixel                          as a search for Pixel Toad
//   ...+goal                           the star comes to the player after five seconds, which ends the course (a boss: won after 25);
//                                      this and every later one, so A alone goes through the book; without a course too
//   TOAD_START_STAGE=list              log the course list the game loaded, then exit
//
// tools/stage_list.py prints the same list from the player's RomFS without running the game.
#pragma once

#include <cstdint>
#include <string_view>

namespace nx {
struct LoadedModule;
}

namespace nx::game {

// What TOAD_START_STAGE asks for.
struct StageRequest {
    enum Kind { None, List, Name, Course, SeasonStage } kind = None;
    std::string_view name;  // Kind::Name
    int course = 0;         // Kind::Course
    int season = 0, stage = 0;  // Kind::SeasonStage
};
StageRequest parse_stage_request(std::string_view text);

// One row of the game's course list (StageListHolder's SeasonInfoList, flattened).
struct CourseRow {
    int season = 0, stage = 0, course = 0;
    int type = 0;  // StageDatabaseInfo's type id: 3 a picture demo, 4 a picture (a page of the book, no stage)
    const char* name = nullptr;
};
constexpr int kCoursePictureDemo = 3, kCoursePicture = 4, kCoursePrologue = 5, kCourseBonus = 1, kCourseMiniGame = 2;
// The row that answers `req` among `rows`, or nullptr.
const CourseRow* match_course(const StageRequest& req, const CourseRow* rows, int count);

// Called by install_hooks on 1.3.0 with main loaded and linked: puts the start-stage sites in main's dispatch table
// when TOAD_START_STAGE is set. Returns the number installed (0 without the variable).
int install_start_stage(const LoadedModule& main_mod);

}  // namespace nx::game
