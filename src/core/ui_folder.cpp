#include "core/ui_folder.h"

#include <system_error>

namespace vitool {
namespace {

bool Take(const std::filesystem::path& appDir, const wchar_t* folder) {
    std::error_code error;
    std::filesystem::rename(appDir / folder, appDir / L"ui", error);
    return !error;
}

}  // namespace

bool RecoverUi(const std::filesystem::path& appDir) {
    std::error_code ignored;
    if (std::filesystem::exists(appDir / L"ui", ignored)) {
        std::filesystem::remove_all(appDir / L"ui.old", ignored);   // of an update that did finish
        return true;
    }
    // Without "ui.old" the swap never started and "ui.new" may be half copied.
    if (!std::filesystem::exists(appDir / L"ui.old", ignored)) return false;
    if (Take(appDir, L"ui.new")) {
        std::filesystem::remove_all(appDir / L"ui.old", ignored);
        return true;
    }
    return Take(appDir, L"ui.old");
}

bool RestoreOldUi(const std::filesystem::path& appDir) {
    std::error_code ignored;
    if (!std::filesystem::exists(appDir / L"ui.old", ignored)) return std::filesystem::exists(appDir / L"ui", ignored);
    if (std::filesystem::exists(appDir / L"ui", ignored)) {
        std::filesystem::remove_all(appDir / L"ui.new", ignored);
        std::filesystem::rename(appDir / L"ui", appDir / L"ui.new", ignored);
    }
    return Take(appDir, L"ui.old") || Take(appDir, L"ui.new");
}

}  // namespace vitool
