// Moves the running executable out of the installer's way without ever
// leaving its place empty: if the update is cut short, the app still opens.
#pragma once

#include <filesystem>

namespace vitool {

// Renames executable to moved and leaves a copy where it was. On failure
// nothing has changed.
bool MoveExecutableAside(const std::filesystem::path& executable, const std::filesystem::path& moved);
// Puts moved back over whatever the installer left.
bool RestoreExecutable(const std::filesystem::path& executable, const std::filesystem::path& moved);
// The copy while it is being written.
std::filesystem::path ExecutableCopy(const std::filesystem::path& executable);

}  // namespace vitool
