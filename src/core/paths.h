#pragma once

#include <filesystem>

namespace vitool {

std::filesystem::path ExecutableDir();
// %LOCALAPPDATA%\Vitool Box, created on first use.
std::filesystem::path DataDir();
// Bytes taken by the files in a folder and its subfolders; 0 if it is missing.
unsigned long long FolderSize(const std::filesystem::path& folder);

}  // namespace vitool
