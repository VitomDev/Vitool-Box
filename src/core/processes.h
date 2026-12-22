// Finding and closing the running programs of an installed app, so its
// installer can replace the files.
#pragma once

#include <filesystem>

namespace vitool {

// Whether any process runs an executable from inside the folder.
bool IsRunningFrom(const std::filesystem::path& folder);

enum class CloseResult {
    Closed,
    StillOpen,   // alive and well: it may be asking about unsaved data
    Busy,        // without an answer, but doing something: it may be saving
    Failed,      // hung, and it could not be ended
};

struct CloseTimeouts {
    unsigned long close = 5000;   // to close by itself
    unsigned long hung = 10000;   // without an answer
    unsigned long exit = 2000;    // to end once its windows are gone
    unsigned long idle = 10000;   // without using the processor or the disk either
    unsigned long busy = 60000;   // while it does use them
};

// Asks those processes to close (WM_CLOSE to their windows) and waits. One
// that is still there is only ended if it is hung: no window of it answers,
// none is visible, and it is not doing anything. Anything else is left alone,
// because it can have data that is not saved. Only for what the user has just asked for.
CloseResult CloseProgramsIn(const std::filesystem::path& folder, const CloseTimeouts& timeouts = {});

}  // namespace vitool
