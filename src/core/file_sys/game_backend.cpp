// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <fstream>
#include <system_error>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/file_format/psf.h"
#include "core/file_sys/backends/host_directory_backend.h"
#include "core/file_sys/backends/zarchive_backend.h"
#include "core/file_sys/game_backend.h"

namespace Core::FileSys {

namespace {

u64 GetBackendContentSize(const IGameBackend& backend, const std::string& rel_dir) {
    u64 total = 0;
    for (const auto& entry : backend.ListDir(rel_dir)) {
        if (entry.is_directory) {
            const std::string child = rel_dir.empty() ? entry.name : rel_dir + "/" + entry.name;
            total += GetBackendContentSize(backend, child);
        } else {
            total += entry.size;
        }
    }
    return total;
}

} // namespace

bool IsZArchiveFile(const std::filesystem::path& path) {
    std::error_code ec;
    return path.extension() == ".zar" && std::filesystem::is_regular_file(path, ec) && !ec;
}

std::filesystem::path StripZArchiveExtension(const std::filesystem::path& path) {
    if (path.extension() == ".zar") {
        std::filesystem::path stripped = path;
        stripped.replace_extension();
        return stripped;
    }
    return path;
}

std::optional<std::filesystem::path> BaseGameFromOverlay(const std::filesystem::path& path) {
    const std::filesystem::path stem_path = StripZArchiveExtension(path);
    const std::string name = Common::FS::PathToUTF8String(stem_path.filename());
    for (const std::string_view suffix : {"-UPDATE", "-patch", "-mods"}) {
        if (name.size() > suffix.size() && name.ends_with(suffix)) {
            return stem_path.parent_path() / name.substr(0, name.size() - suffix.size());
        }
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> ResolveGameRoot(const std::filesystem::path& root) {
    std::error_code ec;
    if (std::filesystem::is_directory(root, ec)) {
        return root;
    }
    if (IsZArchiveFile(root)) {
        return root;
    }
    std::filesystem::path with_ext = root;
    with_ext += ".zar";
    if (IsZArchiveFile(with_ext)) {
        return with_ext;
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> ResolveGameExecutable(const std::filesystem::path& game_root,
                                                           bool include_overlays) {
    const auto base_root = ResolveGameRoot(game_root);
    if (!base_root.has_value()) {
        return std::nullopt;
    }

    const auto backend = OpenGameBackend(*base_root);
    if (!backend) {
        return std::nullopt;
    }

    const auto sfo_bytes = backend->ReadFile("sce_sys/param.sfo");
    if (!sfo_bytes.has_value()) {
        return std::nullopt;
    }

    bool use_eboot2 = false;
    PSF psf;
    if (psf.Open(*sfo_bytes)) {
        if (const auto category = psf.GetString("CATEGORY"); category.has_value()) {
            use_eboot2 = *category == "gdk" || *category == "gpk";
        }
    }

    if (use_eboot2) {
        if (include_overlays) {
            const std::filesystem::path stem = StripZArchiveExtension(*base_root);
            for (const std::string_view suffix : {"-UPDATE", "-patch"}) {
                std::filesystem::path candidate = stem;
                candidate += suffix;
                if (const auto overlay_root = ResolveGameRoot(candidate);
                    overlay_root.has_value() && Exists(*overlay_root, "eboot2.bin")) {
                    return *overlay_root / "eboot2.bin";
                }
            }
        }
        if (backend->Exists("eboot2.bin")) {
            return *base_root / "eboot2.bin";
        }
        return std::nullopt;
    }

    if (backend->Exists("eboot.bin")) {
        return IsZArchiveFile(*base_root) ? *base_root : (*base_root / "eboot.bin");
    }
    return std::nullopt;
}

std::unique_ptr<IGameBackend> OpenGameBackend(const std::filesystem::path& root) {
    const auto resolved = ResolveGameRoot(root);
    if (!resolved.has_value()) {
        return nullptr;
    }

    if (IsZArchiveFile(*resolved)) {
        auto backend = std::make_unique<ZArchiveGameBackend>(*resolved);
        if (!backend->IsOpen()) {
            return nullptr;
        }
        return backend;
    }

    return std::make_unique<HostDirectoryBackend>(*resolved);
}

std::optional<std::vector<u8>> ReadGameFile(const std::filesystem::path& game_root,
                                            std::string_view rel_path) {
    const auto backend = OpenGameBackend(game_root);
    if (!backend) {
        return std::nullopt;
    }
    return backend->ReadFile(rel_path);
}

bool Exists(const std::filesystem::path& game_root, std::string_view rel_path) {
    const auto backend = OpenGameBackend(game_root);
    if (!backend) {
        return false;
    }
    return backend->Exists(rel_path);
}

std::optional<std::filesystem::path> ResolveGameFilePath(const std::filesystem::path& game_root,
                                                         std::string_view rel_path) {
    const auto backend = OpenGameBackend(game_root);
    if (!backend) {
        return std::nullopt;
    }

    // Directory-backed: just hand back the real path if the file exists.
    if (const auto host_root = backend->HostRootPath()) {
        const std::filesystem::path full_path = *host_root / rel_path;
        std::error_code ec;
        if (std::filesystem::is_regular_file(full_path, ec) && !ec) {
            return full_path;
        }
        return std::nullopt;
    }

    const std::string archive_key = std::to_string(
        std::hash<std::string>{}(std::filesystem::absolute(backend->RootPath()).string()));
    const std::filesystem::path cache_dir =
        Common::FS::GetUserPath(Common::FS::PathType::CacheDir) / "zar_meta" / archive_key;
    const std::filesystem::path dest = cache_dir / std::filesystem::path(rel_path);

    std::error_code ec;
    const auto archive_time = std::filesystem::last_write_time(backend->RootPath(), ec);
    if (!ec && std::filesystem::is_regular_file(dest, ec) && !ec) {
        const auto dest_time = std::filesystem::last_write_time(dest, ec);
        if (!ec && dest_time >= archive_time) {
            return dest;
        }
    }

    const auto data = backend->ReadFile(rel_path);
    if (!data.has_value()) {
        return std::nullopt;
    }

    std::error_code mkdir_ec;
    std::filesystem::create_directories(dest.parent_path(), mkdir_ec);

    std::ofstream out(dest, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        LOG_ERROR(Common_Filesystem, "Failed to open destination for archive extraction: {}",
                  dest.string());
        return std::nullopt;
    }
    out.write(reinterpret_cast<const char*>(data->data()),
              static_cast<std::streamsize>(data->size()));
    if (!out.good()) {
        return std::nullopt;
    }
    return dest;
}

u64 GetGameRootSize(const std::filesystem::path& game_root) {
    std::error_code ec;

    if (IsZArchiveFile(game_root)) {
        const auto size = std::filesystem::file_size(game_root, ec);
        return ec ? 0ull : static_cast<u64>(size);
    }

    if (!std::filesystem::is_directory(game_root, ec) || ec) {
        return 0ull;
    }

    u64 total = 0;
    for (std::filesystem::recursive_directory_iterator
             it(game_root, std::filesystem::directory_options::skip_permission_denied, ec),
         end;
         it != end; it.increment(ec)) {
        if (ec) {
            break;
        }
        std::error_code entry_ec;
        if (it->is_regular_file(entry_ec) && !entry_ec) {
            const auto size = it->file_size(entry_ec);
            if (!entry_ec) {
                total += static_cast<u64>(size);
            }
        }
    }
    return total;
}

u64 GetGameRootContentSize(const std::filesystem::path& game_root) {
    if (!IsZArchiveFile(game_root)) {
        return GetGameRootSize(game_root);
    }

    const auto backend = OpenGameBackend(game_root);
    return backend ? GetBackendContentSize(*backend, "") : 0ull;
}

} // namespace Core::FileSys
