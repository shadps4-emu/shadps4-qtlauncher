// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <fstream>
#include <unordered_map>
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/types.h"
#include "core/file_sys/game_backend.h"

#ifdef __APPLE__
#include <CoreFoundation/CFBundle.h>
#include <dlfcn.h>
#include <sys/param.h>
#endif

#ifndef MAX_PATH
#ifdef _WIN32
// This is the maximum number of UTF-16 code units permissible in Windows file paths
#define MAX_PATH 260
#include <Shlobj.h>
#include <windows.h>
#else
// This is the maximum number of UTF-8 code units permissible in all other OSes' file paths
#define MAX_PATH 1024
#endif
#endif

#include <QString>

namespace Common::FS {

namespace fs = std::filesystem;

#ifdef __APPLE__
using IsTranslocatedURLFunc = Boolean (*)(CFURLRef path, bool* isTranslocated,
                                          CFErrorRef* __nullable error);
using CreateOriginalPathForURLFunc = CFURLRef __nullable (*)(CFURLRef translocatedPath,
                                                             CFErrorRef* __nullable error);

static CFURLRef UntranslocateBundlePath(const CFURLRef bundle_path) {
    CFURLRef path = nullptr;
    if (void* security_handle =
            dlopen("/System/Library/Frameworks/Security.framework/Security", RTLD_LAZY)) {
        const auto IsTranslocatedURL = reinterpret_cast<IsTranslocatedURLFunc>(
            dlsym(security_handle, "SecTranslocateIsTranslocatedURL"));
        const auto CreateOriginalPathForURL = reinterpret_cast<CreateOriginalPathForURLFunc>(
            dlsym(security_handle, "SecTranslocateCreateOriginalPathForURL"));

        bool is_translocated = false;
        if (IsTranslocatedURL && CreateOriginalPathForURL &&
            IsTranslocatedURL(bundle_path, &is_translocated, nullptr) && is_translocated) {
            path = CreateOriginalPathForURL(bundle_path, nullptr);
        }

        dlclose(security_handle);
    }
    return path;
}

static std::optional<std::filesystem::path> GetBundleParentDirectory() {
    std::optional<std::filesystem::path> path = std::nullopt;
    if (CFBundleRef bundle_ref = CFBundleGetMainBundle()) {
        if (CFURLRef bundle_url_ref = CFBundleCopyBundleURL(bundle_ref)) {
            CFURLRef untranslocated_url_ref = UntranslocateBundlePath(bundle_url_ref);

            char app_bundle_path[MAXPATHLEN];
            if (CFURLGetFileSystemRepresentation(
                    untranslocated_url_ref ? untranslocated_url_ref : bundle_url_ref, true,
                    reinterpret_cast<u8*>(app_bundle_path), sizeof(app_bundle_path))) {
                std::filesystem::path bundle_path{app_bundle_path};
                path = bundle_path.parent_path();
            }

            if (untranslocated_url_ref) {
                CFRelease(untranslocated_url_ref);
            }
            CFRelease(bundle_url_ref);
        }
    }
    return path;
}
#endif

static auto UserPaths = [] {
#if defined(__APPLE__)
    // Set the current path to the directory containing the app bundle.
    if (const auto bundle_dir = GetBundleParentDirectory()) {
        std::filesystem::current_path(*bundle_dir);
    }
#endif

    // Try the portable launcher directory first.
    auto user_dir = std::filesystem::current_path() / PORTABLE_DIR;
    if (!std::filesystem::exists(user_dir)) {
        // If it doesn't exist, use the standard path for the platform instead.
        // NOTE: On Windows we currently just create the portable directory instead.
#ifdef __APPLE__
        user_dir =
            std::filesystem::path(getenv("HOME")) / "Library" / "Application Support" / "shadPS4";
#elif defined(__linux__)
        const char* xdg_data_home = getenv("XDG_DATA_HOME");
        if (xdg_data_home != nullptr && strlen(xdg_data_home) > 0) {
            user_dir = std::filesystem::path(xdg_data_home) / "shadPS4";
        } else {
            user_dir = std::filesystem::path(getenv("HOME")) / ".local" / "share" / "shadPS4";
        }
#elif _WIN32
        TCHAR appdata[MAX_PATH] = {0};
        SHGetFolderPath(NULL, CSIDL_APPDATA, NULL, 0, appdata);
        user_dir = std::filesystem::path(appdata) / "shadPS4";
#endif
    }

    // Try the portable user directory first.
    auto launcher_dir = std::filesystem::current_path() / PORTABLE_LAUNCHER_DIR;
    if (!std::filesystem::exists(launcher_dir)) {
        // If it doesn't exist, use the standard path for the platform instead.
        // NOTE: On Windows we currently just create the portable directory instead.
#ifdef __APPLE__
        launcher_dir = std::filesystem::path(getenv("HOME")) / "Library" / "Application Support" /
                       "shadPS4QtLauncher";
#elif defined(__linux__)
        const char* xdg_data_home = getenv("XDG_DATA_HOME");
        if (xdg_data_home != nullptr && strlen(xdg_data_home) > 0) {
            launcher_dir = std::filesystem::path(xdg_data_home) / "shadPS4QtLauncher";
        } else {
            launcher_dir =
                std::filesystem::path(getenv("HOME")) / ".local" / "share" / "shadPS4QtLauncher";
        }
#elif _WIN32
        TCHAR appdata[MAX_PATH] = {0};
        SHGetFolderPath(NULL, CSIDL_APPDATA, NULL, 0, appdata);
        launcher_dir = std::filesystem::path(appdata) / "shadPS4QtLauncher";
#endif
    }

    std::unordered_map<PathType, fs::path> paths;

    const auto create_path = [&](PathType shad_path, const fs::path& new_path) {
        std::filesystem::create_directories(new_path);
        paths.insert_or_assign(shad_path, new_path);
    };

    const auto user_partition_dir = user_dir / USER_PARTITION_DIR;

    create_path(PathType::UserDir, user_dir);
    create_path(PathType::UserPartitionDir, user_partition_dir);
    create_path(PathType::LogDir, user_dir / LOG_DIR);
    create_path(PathType::ScreenshotsDir, user_dir / SCREENSHOTS_DIR);
    create_path(PathType::ShaderDir, user_dir / SHADER_DIR);
    create_path(PathType::GameDataDir, user_partition_dir / GAMEDATA_DIR);
    create_path(PathType::TempDataDir, user_partition_dir / TEMPDATA_DIR);
    create_path(PathType::SysModuleDir, user_dir / SYSMODULES_DIR);
    create_path(PathType::DownloadDir, user_partition_dir / DOWNLOAD_DIR);
    create_path(PathType::CapturesDir, user_dir / CAPTURES_DIR);
    create_path(PathType::CheatsDir, user_dir / CHEATS_DIR);
    create_path(PathType::PatchesDir, user_dir / PATCHES_DIR);
    create_path(PathType::MetaDataDir, user_dir / METADATA_DIR);
    create_path(PathType::CustomTrophy, user_dir / CUSTOM_TROPHY);
    create_path(PathType::CustomConfigs, user_dir / CUSTOM_CONFIGS);
    create_path(PathType::CacheDir, user_dir / CACHE_DIR);
    create_path(PathType::FontsDir, user_dir / FONTS_DIR);
    create_path(PathType::ImeDictionaryDir, user_dir / IME_DICTIONARY_DIR);
    create_path(PathType::HomeDir, user_partition_dir / HOME_DIR);
    create_path(PathType::TrophyDir, user_partition_dir / TROPHY_DIR / "conf");
    create_path(PathType::LicensesDir, user_partition_dir / LICENSES_DIR);

    create_path(PathType::LauncherDir, launcher_dir);
    create_path(PathType::LauncherMetaData, launcher_dir / METADATA_DIR);
    create_path(PathType::VersionDir, launcher_dir / VERSION_DIR);

    std::ofstream notice_file(user_dir / CUSTOM_TROPHY / "Notice.txt");
    if (notice_file.is_open()) {
        notice_file
            // clang-format off
<< "++++++++++++++++++++++++++++++++\n"
"+ Custom Trophy Images / Sound +\n"
"++++++++++++++++++++++++++++++++\n\n"

"You can add custom images to the trophies.\n"
"*We recommend a square resolution image, for example 200x200, 500x500, the same size as the height and width.\n"
"In this folder ('user\\custom_trophy'), add the files with the following names:\n\n"
"bronze.png\n"
"silver.png\n"
"gold.png\n"
"platinum.png\n\n"

"You can add a custom sound for trophy notifications.\n"
"*By default, no audio is played unless it is in this folder and you are using the QT version.\n"
"In this folder ('user\\custom_trophy'), add the files with the following names:\n\n"

"trophy.wav OR trophy.mp3";
        // clang-format on
        notice_file.close();
    }

    return paths;
}();

bool ValidatePath(const fs::path& path) {
    if (path.empty()) {
        LOG_ERROR(Common_Filesystem, "Input path is empty, path={}", PathToUTF8String(path));
        return false;
    }

#ifdef _WIN32
    if (path.u16string().size() >= MAX_PATH) {
        LOG_ERROR(Common_Filesystem, "Input path is too long, path={}", PathToUTF8String(path));
        return false;
    }
#else
    if (path.u8string().size() >= MAX_PATH) {
        LOG_ERROR(Common_Filesystem, "Input path is too long, path={}", PathToUTF8String(path));
        return false;
    }
#endif

    return true;
}

std::string PathToUTF8String(const std::filesystem::path& path) {
    const auto u8_string = path.u8string();
    return std::string{u8_string.begin(), u8_string.end()};
}

const fs::path& GetUserPath(PathType shad_path) {
    return UserPaths.at(shad_path);
}

std::string GetUserPathString(PathType shad_path) {
    return PathToUTF8String(GetUserPath(shad_path));
}

void SetUserPath(PathType shad_path, const fs::path& new_path) {
    if (!std::filesystem::is_directory(new_path)) {
        LOG_ERROR(Common_Filesystem, "Filesystem object at new_path={} is not a directory",
                  PathToUTF8String(new_path));
        return;
    }

    UserPaths.insert_or_assign(shad_path, new_path);
}

std::optional<fs::path> FindGameByID(const fs::path& dir, const std::string& game_id,
                                     int max_depth) {
    if (max_depth < 0) {
        return std::nullopt;
    }

    // Check if this is the game we're looking for
    if (dir.filename() == game_id && fs::exists(dir / "sce_sys" / "param.sfo")) {
        auto eboot_path = dir / "eboot.bin";
        if (fs::exists(eboot_path)) {
            return eboot_path;
        }
    }

    if (const auto zar_candidate = dir / (game_id + ".zar");
        Core::FileSys::IsZArchiveFile(zar_candidate)) {
        if (Core::FileSys::ReadGameFile(zar_candidate, "sce_sys/param.sfo").has_value()) {
            return zar_candidate / "eboot.bin";
        }
    }

    // Recursively search subdirectories
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_directory()) {
            continue;
        }
        if (auto found = FindGameByID(entry.path(), game_id, max_depth - 1)) {
            return found;
        }
    }

    return std::nullopt;
}

void PathToQString(QString& result, const std::filesystem::path& path) {
#ifdef _WIN32
    result = QString::fromStdWString(path.wstring());
#else
    result = QString::fromStdString(path.string());
#endif
}

std::filesystem::path PathFromQString(const QString& path) {
#ifdef _WIN32
    return std::filesystem::path(path.toStdWString());
#else
    return std::filesystem::path(path.toStdString());
#endif
}

} // namespace Common::FS
