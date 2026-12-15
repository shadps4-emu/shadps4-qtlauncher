// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <map>
#include <set>
#include <QFile>
#include <QMessageBox>
#include <QProcess>
#include <QXmlStreamReader>
#include <common/path_util.h>
#include <common/scm_rev.h>
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/versions.h"
#include "emulator_settings.h"
#include "qt_gui/gui_settings.h"
#include "qt_gui/main_window.h"
#include "qt_gui/version_dialog.h"
#include "user_settings.h"

using json = nlohmann::json;

namespace fs = std::filesystem;

#define tr(...) MainWindow::tr(__VA_ARGS__)

enum class TransferOption : s32 {
    Copy = 0,
    Move,
    MoveAndLinkBack,
    Nothing,
    SdlCancelled = -1,
};

static void MovePath(fs::path const& _from, fs::path const& _to) {
    std::error_code ec;
    fs::rename(_from, _to, ec);
    if (ec) {
        fs::copy(_from, _to, fs::copy_options::recursive | fs::copy_options::skip_existing, ec);
        if (!ec) {
            fs::remove_all(_from, ec);
        }
    }
}

static bool DirectoryContainsFiles(const fs::path& dir, std::error_code& ec) {
    if (!fs::exists(dir, ec) || fs::is_symlink(dir, ec)) {
        return false;
    }
    for (const auto& entry : fs::recursive_directory_iterator(dir, ec)) {
        if (!entry.is_directory(ec)) {
            return true;
        }
    }
    return false;
}

static void CleanEmptyDirectories(const fs::path& root) {
    std::error_code ec;
    if (!fs::exists(root, ec) || fs::is_symlink(root, ec)) {
        return;
    }
    bool has_files = false;
    for (const auto& entry : fs::recursive_directory_iterator(root, ec)) {
        if (!entry.is_directory(ec)) {
            has_files = true;
            break;
        }
    }
    if (!has_files) {
        fs::remove_all(root, ec);
    }
}

static void TransferDirectoryContents(const fs::path& source_dir, const fs::path& target_dir,
                                      TransferOption option) {
    std::error_code ec;
    if (!fs::exists(source_dir, ec) || fs::is_symlink(source_dir, ec)) {
        return;
    }
    fs::create_directories(target_dir, ec);

    for (const auto& entry : fs::directory_iterator(source_dir, ec)) {
        if (entry.is_symlink(ec)) {
            continue;
        }
        const auto src_path = entry.path();
        const auto dst_path = target_dir / src_path.filename();

        if (entry.is_directory(ec)) {
            if (!fs::exists(dst_path, ec)) {
                switch (option) {
                case TransferOption::Copy:
                    fs::copy(src_path, dst_path, fs::copy_options::recursive, ec);
                    break;
                case TransferOption::Move:
                    MovePath(src_path, dst_path);
                    break;
                case TransferOption::MoveAndLinkBack:
                    MovePath(src_path, dst_path);
                    fs::create_directory_symlink(dst_path, src_path, ec);
                    break;
                default:
                    break;
                }
            } else {
                TransferDirectoryContents(src_path, dst_path, option);
                if (option == TransferOption::MoveAndLinkBack && fs::is_empty(src_path, ec)) {
                    fs::remove(src_path, ec);
                    fs::create_directory_symlink(dst_path, src_path, ec);
                }
            }
        } else {
            if (!fs::exists(dst_path, ec)) {
                switch (option) {
                case TransferOption::Copy:
                    fs::copy_file(src_path, dst_path, ec);
                    break;
                case TransferOption::Move:
                    MovePath(src_path, dst_path);
                    break;
                case TransferOption::MoveAndLinkBack:
                    MovePath(src_path, dst_path);
                    fs::create_symlink(dst_path, src_path, ec);
                    break;
                default:
                    break;
                }
            }
        }
    }
}

static constexpr const char* kMigrationMarkerV2 = ".user_data_migration_v2.complete";

static bool IsEightCharHex(const std::string& name) {
    return name.size() == 8 &&
           name.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}

static std::optional<s32> ParseProfileDirUid(const std::string& name, bool& is_hex) {
    if (name.empty()) {
        return std::nullopt;
    }
    try {
        if (IsEightCharHex(name)) {
            const u64 val = std::stoull(name, nullptr, 16);
            if (val <= 0x7FFFFFFFULL) {
                is_hex = true;
                return static_cast<s32>(val);
            }
            return std::nullopt;
        }
        if (std::all_of(name.begin(), name.end(), ::isdigit)) {
            const u64 val = std::stoull(name, nullptr, 10);
            if (val <= 0x7FFFFFFFULL) {
                is_hex = false;
                return static_cast<s32>(val);
            }
        }
    } catch (...) {
    }
    return std::nullopt;
}

static bool HasLegacyGameDataTrophies(const fs::path& game_data_dir) {
    std::error_code ec;
    if (!fs::exists(game_data_dir, ec) || fs::is_symlink(game_data_dir, ec)) {
        return false;
    }
    for (const auto& entry : fs::directory_iterator(game_data_dir, ec)) {
        if (!entry.is_directory(ec)) {
            continue;
        }
        const auto trophy_files = entry.path() / "TrophyFiles";
        if (!fs::exists(trophy_files, ec)) {
            continue;
        }
        for (const auto& sub : fs::directory_iterator(trophy_files, ec)) {
            if (sub.is_directory(ec) && fs::exists(sub.path() / "Xml" / "TROP.XML", ec)) {
                return true;
            }
        }
    }
    return false;
}

static std::vector<std::pair<fs::path, fs::path>> GetLegacyUserPartitionPairs() {
    const auto user_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    const auto user_partition_dir = Common::FS::GetUserPath(Common::FS::PathType::UserPartitionDir);

    std::vector<std::pair<fs::path, fs::path>> candidates = {
        {user_dir / "trophy", Common::FS::GetUserPath(Common::FS::PathType::TrophyDir)},
        {user_dir / "licenses", Common::FS::GetUserPath(Common::FS::PathType::LicensesDir)},
        {user_dir / "data", Common::FS::GetUserPath(Common::FS::PathType::GameDataDir)},
        {user_dir / "download", Common::FS::GetUserPath(Common::FS::PathType::DownloadDir)},
        {user_dir / "temp", Common::FS::GetUserPath(Common::FS::PathType::TempDataDir)},
        {user_dir / "addcont", EmulatorSettings.GetAddonInstallDir()},
        {user_dir / "user_system", user_partition_dir / "system"},
    };

    std::vector<std::pair<fs::path, fs::path>> pairs;
    for (auto& [src, dst] : candidates) {
        if (src.lexically_normal() != dst.lexically_normal()) {
            pairs.emplace_back(std::move(src), std::move(dst));
        }
    }
    return pairs;
}

static void FinalizeSourceDir(const fs::path& source_root, const fs::path& target_root,
                              TransferOption option) {
    std::error_code ec;
    if (option == TransferOption::Move) {
        CleanEmptyDirectories(source_root);
    } else if (option == TransferOption::MoveAndLinkBack) {
        if (fs::exists(source_root, ec) && !fs::is_symlink(source_root, ec) &&
            fs::is_empty(source_root, ec)) {
            fs::remove(source_root, ec);
            fs::create_directory_symlink(target_root, source_root, ec);
        }
    }
}

static void CheckAndMigrateTrophies(TransferOption option, s32 primary_uid) {
    LOG_INFO(Loader, "Starting trophy migration");
    const auto user_dir = EmulatorSettings.GetHomeDir() / FormatUidHex(primary_uid);
    const auto old_trophy_base_dir =
        Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "game_data";
    const auto new_trophy_global_dir = Common::FS::GetUserPath(Common::FS::PathType::TrophyDir);
    if (!fs::exists(old_trophy_base_dir)) {
        return;
    }

    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(old_trophy_base_dir, ec)) {
        if (!entry.is_directory(ec)) {
            continue;
        }
        const auto trophy_files_dir = entry.path() / "TrophyFiles";
        if (!fs::exists(trophy_files_dir, ec)) {
            continue;
        }

        for (const auto& subentry : fs::directory_iterator(trophy_files_dir, ec)) {
            if (!subentry.is_directory(ec)) {
                continue;
            }

            const auto old_trophy_dir = subentry.path();
            const auto xml_path = old_trophy_dir / "Xml" / "TROP.XML";
            if (!fs::exists(xml_path, ec)) {
                continue;
            }

            QFile file(QString::fromStdString(xml_path.string()));
            if (!file.open(QIODevice::ReadOnly)) {
                continue;
            }

            QXmlStreamReader xml(&file);
            std::string npcommid;
            while (!xml.atEnd()) {
                xml.readNext();
                if (xml.isStartElement() && xml.name() == u"npcommid") {
                    npcommid = xml.readElementText().toStdString();
                    break;
                }
            }

            if (xml.hasError() || npcommid.empty()) {
                continue;
            }

            const auto new_trophy_file = user_dir / "trophy" / (npcommid + ".xml");
            if (fs::exists(new_trophy_file, ec)) {
                continue;
            }

            const auto new_trophy_dir = new_trophy_global_dir / npcommid;
            if (!fs::exists(new_trophy_dir, ec)) {
                fs::create_directories(new_trophy_dir, ec);
                fs::copy(old_trophy_dir, new_trophy_dir, fs::copy_options::recursive, ec);
            }

            fs::create_directories(user_dir / "trophy", ec);
            switch (option) {
            case TransferOption::Copy:
                fs::copy_file(xml_path, new_trophy_file, ec);
                break;
            case TransferOption::Move:
                MovePath(xml_path, new_trophy_file);
                break;
            case TransferOption::MoveAndLinkBack:
                MovePath(xml_path, new_trophy_file);
                fs::create_symlink(new_trophy_file, xml_path, ec);
                break;
            default:
                break;
            }
        }
    }
    LOG_INFO(Loader, "Trophy migration complete");
}

static TransferOption AskSaveDataMigrationOption(QWidget* parent = nullptr) {
    QMessageBox msgbox(parent);

    msgbox.setWindowTitle(tr("User Data Migration"));
#ifdef _WIN32
    msgbox.setText(tr(
        "The shadPS4 user data directory structure has been updated to match the PS4 system "
        "format, and existing profile data has been detected in legacy locations.\n\n"
        "After migration, rebuilding the save database will be required for the emulator to "
        "detect your saves. You will be prompted to rebuild it, or you can run 'Rebuild Save "
        "Database' from the File menu at any time.\n\n"
        "Do you wish to copy your data over, move it over, or continue without doing anything?"));
#else
    msgbox.setText(
        tr("The shadPS4 user data directory structure has been updated to match the PS4 system "
           "format, and existing profile data has been detected in legacy locations.\n\n"
           "After migration, rebuilding the save database will be required for the emulator to "
           "detect your saves. You will be prompted to rebuild it, or you can run 'Rebuild Save "
           "Database' from the File menu at any time.\n\n"
           "Do you wish to copy your data over, move it over, move and link back to the original "
           "location, or continue without doing anything?"));
#endif

    auto* copy_btn = (QAbstractButton*)msgbox.addButton(tr("Copy"), QMessageBox::AcceptRole);
    auto* move_btn = (QAbstractButton*)msgbox.addButton(tr("Move"), QMessageBox::AcceptRole);

#ifndef _WIN32
    auto* link_btn =
        (QAbstractButton*)msgbox.addButton(tr("Move and link back"), QMessageBox::AcceptRole);
#endif

    auto* nothing_btn =
        (QAbstractButton*)msgbox.addButton(tr("Do nothing"), QMessageBox::RejectRole);

    msgbox.exec();

    auto* clicked = msgbox.clickedButton();

    if (clicked == copy_btn)
        return TransferOption::Copy;

    if (clicked == move_btn)
        return TransferOption::Move;

#ifndef _WIN32
    if (clicked == link_btn)
        return TransferOption::MoveAndLinkBack;
#endif

    return TransferOption::Nothing;
}

bool HasUnmigratedSaveData() {
    const auto user_dir_base = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    const auto home_dir = EmulatorSettings.GetHomeDir();
    const auto old_home_dir = user_dir_base / "home";
    const auto migration_done_path = home_dir / kMigrationMarkerV2;
    std::error_code ec;

    if (fs::exists(migration_done_path, ec)) {
        return false;
    }

    // Legacy user IDs in users.json (< 0x10000000)
    for (const auto& user : UserSettings.GetUserManager().GetAllUsers()) {
        if (user.user_id >= 0 && !IsValidUserId(user.user_id)) {
            return true;
        }
    }

    // Legacy profile directories in both current home_dir and old UserDir/home
    const auto scan_home = [&](const fs::path& root, bool is_legacy_root) {
        if (!fs::exists(root, ec) || fs::is_symlink(root, ec)) {
            return false;
        }
        for (const auto& entry : fs::directory_iterator(root, ec)) {
            if (!entry.is_directory(ec) || entry.is_symlink(ec)) {
                continue;
            }
            bool is_hex = false;
            const auto parsed = ParseProfileDirUid(entry.path().filename().string(), is_hex);
            if (!parsed.has_value()) {
                continue;
            }
            const bool needs_move = is_legacy_root || !is_hex || !IsValidUserId(*parsed);
            if (needs_move && DirectoryContainsFiles(entry.path(), ec)) {
                return true;
            }
        }
        return false;
    };

    if (scan_home(home_dir, false)) {
        return true;
    }
    if (old_home_dir.lexically_normal() != home_dir.lexically_normal() &&
        scan_home(old_home_dir, true)) {
        return true;
    }

    // Legacy pre-multiuser path: savedata/1
    if (DirectoryContainsFiles(user_dir_base / "savedata" / "1", ec)) {
        return true;
    }

    // Legacy trophy directory under game_data/*/TrophyFiles
    if (HasLegacyGameDataTrophies(user_dir_base / "game_data")) {
        return true;
    }

    // Legacy /user partition directories placed directly under UserDir
    for (const auto& [src, dst] : GetLegacyUserPartitionPairs()) {
        if (DirectoryContainsFiles(src, ec)) {
            return true;
        }
    }

    // Stage 2 savedata.db directories under system_data/savedata/<legacy_hex>
    const auto sys_savedata_dir = user_dir_base / "system_data" / "savedata";
    if (fs::exists(sys_savedata_dir, ec) && !fs::is_symlink(sys_savedata_dir, ec)) {
        for (const auto& entry : fs::directory_iterator(sys_savedata_dir, ec)) {
            if (!entry.is_directory(ec) || entry.is_symlink(ec)) {
                continue;
            }
            bool is_hex = false;
            const auto parsed = ParseProfileDirUid(entry.path().filename().string(), is_hex);
            if (parsed.has_value() && !IsValidUserId(*parsed) &&
                DirectoryContainsFiles(entry.path(), ec)) {
                return true;
            }
        }
    }

    return false;
}

static bool g_rebuild_prompted = false;

static fs::path FindEmulatorExecutable() {
    gui_settings settings{};
    const QString selected = settings.GetValue(gui::vm_versionSelected).toString();
    if (!selected.isEmpty() && fs::exists(selected.toStdString())) {
        return selected.toStdString();
    }
    const auto versions = VersionManager::GetVersionList();
    for (const auto& v : versions) {
        if (!v.path.empty() && fs::exists(v.path)) {
            return v.path;
        }
    }
    return {};
}

static bool EmulatorSupportsRebuild(const fs::path& emu_path) {
    if (emu_path.empty()) {
        return false;
    }
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(QString::fromStdString(emu_path.string()), {"--help"});
    if (!process.waitForStarted(5000)) {
        return false;
    }
    if (!process.waitForFinished(5000)) {
        process.kill();
        return false;
    }
    const QString output = QString::fromUtf8(process.readAll());
    return output.contains("--rebuild-savedata");
}

enum class CoreCheckResult {
    Ready,
    ContinueWithoutRebuild,
    Cancelled,
};

static CoreCheckResult EnsureRebuildCapableEmulator(QWidget* parent, bool allow_continue_anyway) {
    while (true) {
        const auto emu_path = FindEmulatorExecutable();
        if (EmulatorSupportsRebuild(emu_path)) {
            return CoreCheckResult::Ready;
        }

        QMessageBox msgbox(parent);
        msgbox.setWindowTitle(tr("Emulator Update Required"));
        msgbox.setIcon(QMessageBox::Warning);
        if (emu_path.empty()) {
            msgbox.setText(
                tr("No emulator core is currently selected.\n\n"
                   "A recent emulator build is required to rebuild the save database after "
                   "migrating user data. Would you like to open the Version Manager to download "
                   "or select the latest build now?"));
        } else {
            msgbox.setText(
                tr("The currently selected emulator build does not support the new save database "
                   "format.\n\n"
                   "Would you like to open the Version Manager to update your nightly build or "
                   "select a newer version before continuing?"));
        }

        auto* update_btn = msgbox.addButton(tr("Open Version Manager"), QMessageBox::AcceptRole);
        QPushButton* continue_btn = nullptr;
        if (allow_continue_anyway) {
            continue_btn =
                msgbox.addButton(tr("Continue Without Updating"), QMessageBox::ActionRole);
        }
        auto* cancel_btn = msgbox.addButton(QMessageBox::Cancel);
        msgbox.setDefaultButton(update_btn);
        msgbox.exec();

        auto* clicked = msgbox.clickedButton();
        if (clicked == update_btn) {
            auto settings = std::make_shared<gui_settings>();
            VersionDialog version_dialog(settings, parent);
            version_dialog.checkUpdatePre(false);
            version_dialog.exec();
            continue;
        }
        if (continue_btn != nullptr && clicked == continue_btn) {
            return CoreCheckResult::ContinueWithoutRebuild;
        }
        (void)cancel_btn;
        return CoreCheckResult::Cancelled;
    }
}

bool PerformSaveDataMigration(QWidget* parent) {
    LOG_INFO(Loader, "Starting unified user data migration");
    const auto user_dir_base = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    const auto home_dir = EmulatorSettings.GetHomeDir();
    const auto old_home_dir = user_dir_base / "home";
    const auto migration_done_path = home_dir / kMigrationMarkerV2;
    std::error_code ec;

    const auto core_check = EnsureRebuildCapableEmulator(parent, true);
    if (core_check == CoreCheckResult::Cancelled) {
        LOG_INFO(Loader, "User data migration cancelled during emulator version check");
        return false;
    }

    TransferOption user_choice = AskSaveDataMigrationOption(parent);
    if (user_choice == TransferOption::Nothing || user_choice == TransferOption::SdlCancelled) {
        LOG_INFO(Loader, "User data migration cancelled or deferred by user");
        return false;
    }

    // Build deterministic old_uid -> valid user ID mapping avoiding collisions
    std::map<s32, s32> uid_map;
    std::set<s32> used_uids;
    auto& users_vec = UserSettings.GetUserManager().GetUsers().user;
    for (const auto& u : users_vec) {
        if (IsValidUserId(u.user_id)) {
            uid_map[u.user_id] = u.user_id;
            used_uids.insert(u.user_id);
        }
    }
    auto resolve_target_uid = [&](s32 raw_id) -> s32 {
        if (const auto it = uid_map.find(raw_id); it != uid_map.end()) {
            return it->second;
        }
        s32 candidate = MapLegacyUserId(raw_id);
        while (used_uids.contains(candidate) && candidate < USER_ID_MAX) {
            ++candidate;
        }
        uid_map[raw_id] = candidate;
        used_uids.insert(candidate);
        return candidate;
    };
    for (const auto& u : users_vec) {
        if (u.user_id >= 0) {
            resolve_target_uid(u.user_id);
        }
    }

    s32 primary_uid = USER_ID_MIN;
    if (const auto* def = UserSettings.GetUserManager().GetUserByPlayerIndex(1);
        def != nullptr && def->user_id >= 0) {
        primary_uid = resolve_target_uid(def->user_id);
    } else if (!users_vec.empty() && users_vec.front().user_id >= 0) {
        primary_uid = resolve_target_uid(users_vec.front().user_id);
    }

    // Collect profile migration pairs ordered newest -> oldest so newer files take priority
    std::vector<std::pair<fs::path, fs::path>> valid_hex_pairs;
    std::vector<std::pair<fs::path, fs::path>> legacy_hex_pairs;
    std::vector<std::pair<fs::path, fs::path>> decimal_pairs;

    auto add_pair_unique = [](std::vector<std::pair<fs::path, fs::path>>& list, const fs::path& src,
                              const fs::path& dst) {
        if (src.lexically_normal() == dst.lexically_normal()) {
            return;
        }
        if (std::find_if(list.begin(), list.end(), [&](const auto& p) {
                return p.first.lexically_normal() == src.lexically_normal();
            }) == list.end()) {
            list.emplace_back(src, dst);
        }
    };

    auto collect_from_root = [&](const fs::path& root, bool is_legacy_root) {
        if (!fs::exists(root, ec) || fs::is_symlink(root, ec)) {
            return;
        }
        for (const auto& entry : fs::directory_iterator(root, ec)) {
            if (!entry.is_directory(ec) || entry.is_symlink(ec)) {
                continue;
            }
            bool is_hex = false;
            const auto parsed = ParseProfileDirUid(entry.path().filename().string(), is_hex);
            if (!parsed.has_value()) {
                continue;
            }
            const s32 target_uid = resolve_target_uid(*parsed);
            const fs::path target_dir = home_dir / FormatUidHex(target_uid);
            if (is_hex && IsValidUserId(*parsed)) {
                if (is_legacy_root) {
                    add_pair_unique(valid_hex_pairs, entry.path(), target_dir);
                }
            } else if (is_hex) {
                add_pair_unique(legacy_hex_pairs, entry.path(), target_dir);
            } else {
                add_pair_unique(decimal_pairs, entry.path(), target_dir);
            }
        }
    };

    collect_from_root(home_dir, false);
    if (old_home_dir.lexically_normal() != home_dir.lexically_normal()) {
        collect_from_root(old_home_dir, true);
    }

    auto process_pairs = [&](const std::vector<std::pair<fs::path, fs::path>>& pairs) {
        for (const auto& [source_root, target_root] : pairs) {
            LOG_INFO(Loader, "Migrating user profile from {} to {}", source_root.string(),
                     target_root.string());
            TransferDirectoryContents(source_root, target_root, user_choice);
            FinalizeSourceDir(source_root, target_root, user_choice);
        }
    };
    process_pairs(valid_hex_pairs);
    process_pairs(legacy_hex_pairs);
    process_pairs(decimal_pairs);

    // Stage 0 legacy savedata/1 path
    const auto old_dino_dir = user_dir_base / "savedata" / "1";
    const auto dino_target = home_dir / FormatUidHex(primary_uid) / "savedata";
    if (fs::exists(old_dino_dir, ec) && !fs::is_symlink(old_dino_dir, ec)) {
        LOG_INFO(Loader, "Checking legacy save data from {}", old_dino_dir.string());
        TransferDirectoryContents(old_dino_dir, dino_target, user_choice);
        FinalizeSourceDir(old_dino_dir, dino_target, user_choice);
        if (user_choice == TransferOption::Move) {
            CleanEmptyDirectories(old_dino_dir.parent_path());
        }
    }

    // Stage 0 legacy trophies under game_data/*/TrophyFiles
    CheckAndMigrateTrophies(user_choice, primary_uid);

    // Legacy /user partition directories placed directly under UserDir
    for (const auto& [src, dst] : GetLegacyUserPartitionPairs()) {
        if (fs::exists(src, ec) && !fs::is_symlink(src, ec) && DirectoryContainsFiles(src, ec)) {
            LOG_INFO(Loader, "Migrating /user directory from {} to {}", src.string(), dst.string());
            TransferDirectoryContents(src, dst, user_choice);
            FinalizeSourceDir(src, dst, user_choice);
        }
    }

    // Stage 2 savedata.db directories under system_data/savedata/<legacy_hex>
    const auto sys_savedata_dir = user_dir_base / "system_data" / "savedata";
    if (fs::exists(sys_savedata_dir, ec) && !fs::is_symlink(sys_savedata_dir, ec)) {
        std::vector<std::pair<fs::path, fs::path>> db_pairs;
        for (const auto& entry : fs::directory_iterator(sys_savedata_dir, ec)) {
            if (!entry.is_directory(ec) || entry.is_symlink(ec)) {
                continue;
            }
            bool is_hex = false;
            const auto parsed = ParseProfileDirUid(entry.path().filename().string(), is_hex);
            if (parsed.has_value() && !IsValidUserId(*parsed)) {
                const s32 target_uid = resolve_target_uid(*parsed);
                add_pair_unique(db_pairs, entry.path(),
                                sys_savedata_dir / FormatUidHex(target_uid));
            }
        }
        for (const auto& [src, dst] : db_pairs) {
            LOG_INFO(Loader, "Migrating save database directory from {} to {}", src.string(),
                     dst.string());
            TransferDirectoryContents(src, dst, user_choice);
            FinalizeSourceDir(src, dst, user_choice);
        }
    }

    // Clean up old markers and empty legacy UserDir/home directory
    for (const auto& stale_marker : {
             home_dir / ".savedata_migration.complete",
             home_dir / ".user_data_migration.complete",
             old_home_dir / ".savedata_migration.complete",
             old_home_dir / ".user_data_migration.complete",
         }) {
        if (fs::exists(stale_marker, ec)) {
            fs::remove(stale_marker, ec);
        }
    }
    if (old_home_dir.lexically_normal() != home_dir.lexically_normal()) {
        FinalizeSourceDir(old_home_dir, home_dir, user_choice);
    }

    // Update legacy user IDs in users.json to valid user IDs
    bool users_updated = false;
    for (auto& u : users_vec) {
        if (u.user_id >= 0 && !IsValidUserId(u.user_id)) {
            u.user_id = resolve_target_uid(u.user_id);
            users_updated = true;
        }
    }
    if (users_updated) {
        UserSettings.Save();
    }
    UserSettings.GetUserManager().EnsureUserDirectories();

    // Mark migration complete
    fs::create_directories(home_dir, ec);
    std::ofstream ofs(migration_done_path);
    ofs << "";

    g_rebuild_prompted = true;
    if (core_check == CoreCheckResult::Ready) {
        QMessageBox rebuild_box(parent);
        rebuild_box.setWindowTitle(tr("Rebuild Save Database"));
        rebuild_box.setText(tr("User data migration completed.\n"
                               "Do you want to rebuild the save database now?"));
        rebuild_box.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
        rebuild_box.setDefaultButton(QMessageBox::Yes);
        if (rebuild_box.exec() == QMessageBox::Yes) {
            RebuildSaveDataDatabase(parent);
        }
    } else {
        QMessageBox::information(
            parent, tr("User Data Migration"),
            tr("User data migration completed.\n\n"
               "Please update your emulator build via the Version Manager and run 'Rebuild Save "
               "Database' from the File menu before launching games."));
    }

    return true;
}

bool RebuildSaveDataDatabase(QWidget* parent, std::optional<u32> user_id) {
    if (HasUnmigratedSaveData()) {
        QMessageBox warn(parent);
        warn.setWindowTitle(tr("Rebuild Save Database"));
        warn.setIcon(QMessageBox::Warning);
        warn.setText(tr("Unmigrated user profile data was detected.\n"
                        "Migration must be performed before the save database can be rebuilt.\n\n"
                        "Do you want to migrate your user data now?"));
        warn.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
        warn.setDefaultButton(QMessageBox::Yes);
        if (warn.exec() == QMessageBox::Yes) {
            if (!PerformSaveDataMigration(parent)) {
                return false;
            }
        } else {
            return false;
        }
    }

    if (EnsureRebuildCapableEmulator(parent, false) != CoreCheckResult::Ready) {
        return false;
    }

    const auto emu_path = FindEmulatorExecutable();
    if (emu_path.empty()) {
        return false;
    }

    QStringList args{"--rebuild-savedata"};
    if (user_id.has_value()) {
        args.append(QString::fromStdString(FormatUidHex(*user_id)));
    }

    QProcess process;
    process.start(QString::fromStdString(emu_path.string()), args);
    if (!process.waitForStarted(5000)) {
        QMessageBox::critical(parent, tr("Rebuild Save Database"),
                              tr("Failed to start emulator process."));
        return false;
    }

    process.waitForFinished(60000);
    if (process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0) {
        QMessageBox::information(parent, tr("Rebuild Save Database"),
                                 tr("Save data database successfully rebuilt."));
        return true;
    } else {
        QMessageBox::critical(
            parent, tr("Rebuild Save Database"),
            tr("Failed to rebuild save data database. Ensure your emulator build supports database "
               "rebuilding."));
        return false;
    }
}

static void CheckMissingSaveDataDatabase(QWidget* parent = nullptr) {
    if (g_rebuild_prompted || HasUnmigratedSaveData()) {
        return;
    }

    const auto home_dir = EmulatorSettings.GetHomeDir();
    const auto user_dir_base = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    std::error_code ec;

    if (!fs::exists(home_dir, ec)) {
        return;
    }

    bool missing_db = false;

    for (const auto& user : UserSettings.GetUserManager().GetAllUsers()) {
        if (user.user_id < 0) {
            continue;
        }
        const auto hex_id = FormatUidHex(user.user_id);
        const auto save_dir = home_dir / hex_id / "savedata";
        if (fs::exists(save_dir, ec) && !fs::is_empty(save_dir, ec)) {
            const auto db_path =
                user_dir_base / "system_data" / "savedata" / hex_id / "db" / "user" / "savedata.db";
            if (!fs::exists(db_path, ec)) {
                missing_db = true;
                break;
            }
        }
    }

    if (!missing_db) {
        for (const auto& entry : fs::directory_iterator(home_dir, ec)) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            const std::string name = entry.path().filename().string();
            if (name.size() == 8 &&
                name.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos) {
                const auto save_dir = entry.path() / "savedata";
                if (fs::exists(save_dir, ec) && !fs::is_empty(save_dir, ec)) {
                    const auto db_path = user_dir_base / "system_data" / "savedata" / name / "db" /
                                         "user" / "savedata.db";
                    if (!fs::exists(db_path, ec)) {
                        missing_db = true;
                        break;
                    }
                }
            }
        }
    }

    if (!missing_db) {
        return;
    }

    g_rebuild_prompted = true;
    QMessageBox msgbox(parent);
    msgbox.setWindowTitle(tr("Save Data Database"));
    msgbox.setText(
        tr("The save data database is missing for existing saves.\n"
           "Rebuilding the database is required for the emulator to detect your save files.\n\n"
           "Do you want to rebuild the save database now?"));
    msgbox.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
    msgbox.setDefaultButton(QMessageBox::Yes);

    if (msgbox.exec() == QMessageBox::Yes) {
        RebuildSaveDataDatabase(parent);
    }
}

void CheckSaveAndTrophyMigration() {
    try {
        if (HasUnmigratedSaveData()) {
            PerformSaveDataMigration(nullptr);
        } else {
            CheckMissingSaveDataDatabase(nullptr);
        }
    } catch (std::exception const& e) {
        LOG_ERROR(Loader, "Error checking save data migration: {}", e.what());
    }
}

// Singleton storage
std::shared_ptr<UserSettingsImpl> UserSettingsImpl::s_instance = nullptr;
std::mutex UserSettingsImpl::s_mutex;

// Singleton
UserSettingsImpl::UserSettingsImpl() = default;

UserSettingsImpl::~UserSettingsImpl() {
    Save();
}

std::shared_ptr<UserSettingsImpl> UserSettingsImpl::GetInstance() {
    std::lock_guard lock(s_mutex);
    if (!s_instance)
        s_instance = std::make_shared<UserSettingsImpl>();
    return s_instance;
}

void UserSettingsImpl::SetInstance(std::shared_ptr<UserSettingsImpl> instance) {
    std::lock_guard lock(s_mutex);
    s_instance = std::move(instance);
}

bool UserSettingsImpl::Save() const {
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "users.json";
    try {
        json j;
        j["Users"] = m_userManager.GetUsers();
        j["Users"]["commit_hash"] = std::string(Common::g_scm_rev);

        std::ofstream out(path);
        if (!out) {
            LOG_ERROR(Config, "Failed to open user settings for writing: {}", path.string());
            return false;
        }
        out << std::setw(2) << j;
        return !out.fail();
    } catch (const std::exception& e) {
        LOG_ERROR(Config, "Error saving user settings: {}", e.what());
        return false;
    }
}

bool UserSettingsImpl::Load() {
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "users.json";
    try {
        if (!std::filesystem::exists(path)) {
            LOG_DEBUG(Config, "User settings file not found: {}", path.string());
            // Create default user if no file exists
            if (m_userManager.GetUsers().user.empty()) {
                m_userManager.GetUsers() = m_userManager.CreateDefaultUsers();
            }
            Save(); // Save default users
            CheckSaveAndTrophyMigration();
            m_userManager.EnsureUserDirectories();
            return false;
        }

        std::ifstream in(path);
        if (!in) {
            LOG_ERROR(Config, "Failed to open user settings: {}", path.string());
            return false;
        }

        json j;
        in >> j;

        // Create a default Users object
        auto default_users = m_userManager.CreateDefaultUsers();

        // Convert default_users to json for merging
        json default_json;
        default_json["Users"] = default_users;

        // Merge the loaded json with defaults (preserves existing data, adds missing fields)
        if (j.contains("Users")) {
            json current = default_json["Users"];
            current.update(j["Users"]);
            m_userManager.GetUsers() = current.get<Users>();
        } else {
            m_userManager.GetUsers() = default_users;
        }

        if (m_userManager.GetUsers().commit_hash != Common::g_scm_rev) {
            Save();
        }

        LOG_DEBUG(Config, "User settings loaded successfully");
        CheckSaveAndTrophyMigration();
        m_userManager.EnsureUserDirectories();
        return true;
    } catch (const std::exception& e) {
        LOG_ERROR(Config, "Error loading user settings: {}", e.what());
        // Fall back to defaults
        if (m_userManager.GetUsers().user.empty()) {
            m_userManager.GetUsers() = m_userManager.CreateDefaultUsers();
        }
        CheckSaveAndTrophyMigration();
        m_userManager.EnsureUserDirectories();
        return false;
    }
}
