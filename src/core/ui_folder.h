// Setup copies the web UI to "ui.new" and then swaps it with "ui", through
// "ui.old", which it deletes once everything is in place (SwapUi in the
// installer). If it is cut short between the two renames there is no "ui":
// these put one back.
#pragma once

#include <filesystem>

namespace vitool {

// For the start of the app, which Setup had already replaced by then: takes
// the new UI, or else the old one. Returns whether there is a "ui" folder.
bool RecoverUi(const std::filesystem::path& appDir);
// For a failed update that goes back to the old version: takes the old one,
// even if Setup got to put the new one in its place.
bool RestoreOldUi(const std::filesystem::path& appDir);

}  // namespace vitool
