#include "core/executable_swap.h"

#include <windows.h>

namespace vitool {

std::filesystem::path ExecutableCopy(const std::filesystem::path& executable) {
    auto path = executable;
    return path += L".copy";
}

bool MoveExecutableAside(const std::filesystem::path& executable, const std::filesystem::path& moved) {
    // Copied first, so between the two renames there is no slow step.
    const auto copy = ExecutableCopy(executable);
    if (!CopyFileW(executable.c_str(), copy.c_str(), FALSE)) {
        DeleteFileW(copy.c_str());
        return false;
    }
    if (!MoveFileExW(executable.c_str(), moved.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(copy.c_str());
        return false;
    }
    if (!MoveFileExW(copy.c_str(), executable.c_str(), 0)) {
        MoveFileExW(moved.c_str(), executable.c_str(), 0);
        DeleteFileW(copy.c_str());
        return false;
    }
    return true;
}

bool RestoreExecutable(const std::filesystem::path& executable, const std::filesystem::path& moved) {
    return MoveFileExW(moved.c_str(), executable.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
}

}  // namespace vitool
