// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <filesystem>
#include <iostream>
#include <common/assert.h>
#include <common/path_util.h>
#include "emulator_settings.h"
#include "user_manager.h"
#include "user_settings.h"

namespace fs = std::filesystem;

bool UserManager::AddUser(const User& user) {
    for (const auto& u : m_users.user) {
        if (u.user_id == user.user_id)
            return false; // already exists
    }

    m_users.user.push_back(user);

    // Create user home directory and subfolders
    const auto user_dir = EmulatorSettings.GetHomeDir() / FormatUidHex(user.user_id);

    std::error_code ec;
    if (!std::filesystem::exists(user_dir, ec)) {
        std::filesystem::create_directories(user_dir / "savedata", ec);
        std::filesystem::create_directories(user_dir / "trophy", ec);
        std::filesystem::create_directories(user_dir / "inputs", ec);
        std::filesystem::create_directories(user_dir / "license", ec);
    }

    Save();
    return true;
}

bool UserManager::RemoveUser(s32 user_id) {
    auto it = std::remove_if(m_users.user.begin(), m_users.user.end(),
                             [user_id](const User& u) { return u.user_id == user_id; });
    if (it == m_users.user.end())
        return false; // not found

    const auto user_dir = EmulatorSettings.GetHomeDir() / FormatUidHex(user_id);
    const auto legacy_user_dir = EmulatorSettings.GetHomeDir() / std::to_string(user_id);

    if (std::filesystem::exists(user_dir)) {
        std::error_code ec;
        std::filesystem::remove_all(user_dir, ec);
    }
    if (std::filesystem::exists(legacy_user_dir)) {
        std::error_code ec;
        std::filesystem::remove_all(legacy_user_dir, ec);
    }

    m_users.user.erase(it, m_users.user.end());
    Save();
    return true;
}

bool UserManager::RenameUser(s32 user_id, const std::string& new_name) {
    // Find user in the internal list
    for (auto& user : m_users.user) {
        if (user.user_id == user_id) {
            if (user.user_name == new_name)
                return true; // no change

            user.user_name = new_name;
            return true;
        }
    }
    Save();
    return false;
}

User* UserManager::GetUserByID(s32 user_id) {
    for (auto& u : m_users.user) {
        if (u.user_id == user_id)
            return &u;
    }
    return nullptr;
}

User* UserManager::GetUserByPlayerIndex(s32 index) {
    for (auto& u : m_users.user) {
        if (u.player_index == index)
            return &u;
    }
    return nullptr;
}

const std::vector<User>& UserManager::GetAllUsers() const {
    return m_users.user;
}

Users UserManager::CreateDefaultUsers() {
    Users default_users;
    default_users.user = {
        {
            .user_id = USER_ID_MIN,
            .user_name = "shadPS4",
            .user_color = 1,
            .player_index = 1,
            .shadnet_npid = "",
            .shadnet_password = "",
            .shadnet_token = "",
            .shadnet_email = "",
            .shadnet_enabled = false,
        },
        {
            .user_id = USER_ID_MIN + 1,
            .user_name = "shadPS4-2",
            .user_color = 2,
            .player_index = 2,
            .shadnet_npid = "",
            .shadnet_password = "",
            .shadnet_token = "",
            .shadnet_email = "",
            .shadnet_enabled = false,
        },
        {
            .user_id = USER_ID_MIN + 2,
            .user_name = "shadPS4-3",
            .user_color = 3,
            .player_index = 3,
            .shadnet_npid = "",
            .shadnet_password = "",
            .shadnet_token = "",
            .shadnet_email = "",
            .shadnet_enabled = false,
        },
        {
            .user_id = USER_ID_MIN + 3,
            .user_name = "shadPS4-4",
            .user_color = 4,
            .player_index = 4,
            .shadnet_npid = "",
            .shadnet_password = "",
            .shadnet_token = "",
            .shadnet_email = "",
            .shadnet_enabled = false,
        },
    };

    return default_users;
}

void UserManager::EnsureUserDirectories() const {
    const auto home_dir = EmulatorSettings.GetHomeDir();
    std::error_code ec;
    fs::create_directories(home_dir, ec);

    for (const auto& u : m_users.user) {
        if (!IsValidUserId(u.user_id)) {
            continue;
        }
        const auto user_dir = home_dir / FormatUidHex(u.user_id);
        fs::create_directories(user_dir / "savedata", ec);
        fs::create_directories(user_dir / "trophy", ec);
        fs::create_directories(user_dir / "inputs", ec);
        fs::create_directories(user_dir / "license", ec);
    }
}

bool UserManager::SetDefaultUser(u32 user_id) {
    auto it = std::find_if(m_users.user.begin(), m_users.user.end(),
                           [user_id](const User& u) { return u.user_id == user_id; });
    if (it == m_users.user.end())
        return false;

    SetControllerPort(user_id, 1); // Set default user to port 1
    return Save();
}

User UserManager::GetDefaultUser() {
    if (auto* user = GetUserByPlayerIndex(1)) {
        return *user;
    }
    if (!m_users.user.empty()) {
        return m_users.user.front();
    }
    User fallback{};
    fallback.user_id = USER_ID_MIN;
    fallback.player_index = 1;
    return fallback;
}

void UserManager::SetControllerPort(u32 user_id, int port) {
    for (auto& u : m_users.user) {
        if (u.user_id != user_id && u.player_index == port)
            u.player_index = -1;
        if (u.user_id == user_id)
            u.player_index = port;
    }
    Save();
}
// Returns a list of users that have valid home directories
std::vector<User> UserManager::GetValidUsers() const {
    std::vector<User> result;
    result.reserve(m_users.user.size());

    const auto home_dir = EmulatorSettings.GetHomeDir();
    const auto legacy_home_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "home";
    std::error_code ec;

    for (const auto& user : m_users.user) {
        const auto hex_name = FormatUidHex(user.user_id);
        const auto dec_name = std::to_string(user.user_id);
        if (fs::exists(home_dir / hex_name, ec) || fs::exists(home_dir / dec_name, ec) ||
            fs::exists(legacy_home_dir / hex_name, ec) ||
            fs::exists(legacy_home_dir / dec_name, ec)) {
            result.push_back(user);
        }
    }

    return result;
}

LoggedInUsers UserManager::GetLoggedInUsers() const {
    return logged_in_users;
}

bool UserManager::Save() const {
    return UserSettings.Save();
}
