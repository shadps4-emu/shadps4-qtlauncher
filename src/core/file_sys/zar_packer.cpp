// SPDX-FileCopyrightText: Copyright 2026 shadLauncher4 Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>
#include <queue>

#include <zarchive/zarchivecommon.h>
#include <zstd.h>
#include "common/sha256.h"
#include "core/file_sys/game_backend.h"
#include "core/file_sys/zar_packer.h"

namespace Core::FileSys {

namespace {

// The archive format compresses every 64KiB of the concatenated file data
// independently, so blocks can be compressed on all cores at once. Blocks are
// handed to the workers in chunks to keep the queue overhead negligible.
constexpr size_t BlockSize = _ZARCHIVE::COMPRESSED_BLOCK_SIZE;
constexpr size_t BlocksPerChunk = 16;
constexpr size_t ChunkSize = BlockSize * BlocksPerChunk;
// Same level the reference ZArchive writer uses, so archives stay identical.
constexpr int CompressionLevel = 6;

struct Chunk {
    std::vector<u8> input = std::vector<u8>(ChunkSize);
    std::vector<u8> output = std::vector<u8>(ChunkSize);
    std::array<u32, BlocksPerChunk> block_sizes{};
    size_t num_blocks = 0;
    size_t output_size = 0;
    bool compressed = false; // guarded by PackPipeline::mutex
};

// Reader (caller) -> N compression workers -> hasher -> writer.
// The hasher and writer each run on their own thread and consume chunks in
// submission order, so the archive layout does not depend on thread timing.
class PackPipeline {
public:
    PackPipeline(std::ofstream& output_, Common::Sha256& sha_) : output(output_), sha(sha_) {
        const size_t num_workers = std::max(1u, std::thread::hardware_concurrency());
        max_chunks = num_workers * 3 + 8;
        threads.reserve(num_workers + 2);
        for (size_t i = 0; i < num_workers; ++i) {
            threads.emplace_back([this] { CompressLoop(); });
        }
        threads.emplace_back([this] { HashLoop(); });
        threads.emplace_back([this] { WriteLoop(); });
    }

    ~PackPipeline() {
        Abort();
        Join();
    }

    // Returns an empty chunk to fill, blocking while too many are in flight.
    // Returns nullptr once the pipeline has failed or was aborted.
    Chunk* Acquire() {
        std::unique_lock lock{mutex};
        free_cv.wait(lock,
                     [&] { return aborted || !free_chunks.empty() || chunks.size() < max_chunks; });
        if (aborted) {
            return nullptr;
        }
        if (free_chunks.empty()) {
            return chunks.emplace_back(std::make_unique<Chunk>()).get();
        }
        Chunk* chunk = free_chunks.back();
        free_chunks.pop_back();
        return chunk;
    }

    // Queues a chunk holding num_blocks full blocks of input.
    void Submit(Chunk* chunk, size_t num_blocks) {
        chunk->num_blocks = num_blocks;
        chunk->compressed = false;
        {
            std::scoped_lock lock{mutex};
            compress_queue.push_back(chunk);
            hash_queue.push_back(chunk);
        }
        compress_cv.notify_one();
    }

    // Waits for everything submitted to be written. Returns false on write error.
    bool Finish() {
        {
            std::scoped_lock lock{mutex};
            closed = true;
        }
        NotifyAll();
        Join();
        return !write_failed;
    }

    void Abort() {
        {
            std::scoped_lock lock{mutex};
            aborted = true;
        }
        NotifyAll();
    }

    // Only valid after Finish().
    u64 BytesWritten() const {
        return bytes_written;
    }
    std::vector<_ZARCHIVE::CompressionOffsetRecord>& OffsetRecords() {
        return offset_records;
    }

private:
    void NotifyAll() {
        compress_cv.notify_all();
        hash_cv.notify_all();
        write_cv.notify_all();
        free_cv.notify_all();
    }

    void Join() {
        for (auto& thread : threads) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    }

    void CompressLoop() {
        ZSTD_CCtx* cctx = ZSTD_createCCtx();
        std::vector<u8> scratch(ZSTD_compressBound(BlockSize));

        while (true) {
            Chunk* chunk;
            {
                std::unique_lock lock{mutex};
                compress_cv.wait(lock,
                                 [&] { return aborted || closed || !compress_queue.empty(); });
                if (aborted || compress_queue.empty()) {
                    break;
                }
                chunk = compress_queue.front();
                compress_queue.pop_front();
            }

            u8* out = chunk->output.data();
            for (size_t i = 0; i < chunk->num_blocks; ++i) {
                const u8* in = chunk->input.data() + i * BlockSize;
                size_t size = cctx ? ZSTD_compressCCtx(cctx, scratch.data(), scratch.size(), in,
                                                       BlockSize, CompressionLevel)
                                   : BlockSize;
                if (ZSTD_isError(size) || size >= BlockSize) {
                    // Blocks that don't shrink are stored as-is.
                    size = BlockSize;
                    std::memcpy(out, in, BlockSize);
                } else {
                    std::memcpy(out, scratch.data(), size);
                }
                chunk->block_sizes[i] = static_cast<u32>(size);
                out += size;
            }
            chunk->output_size = static_cast<size_t>(out - chunk->output.data());

            {
                std::scoped_lock lock{mutex};
                chunk->compressed = true;
            }
            hash_cv.notify_one();
        }

        ZSTD_freeCCtx(cctx);
    }

    void HashLoop() {
        while (true) {
            Chunk* chunk;
            {
                std::unique_lock lock{mutex};
                hash_cv.wait(lock, [&] {
                    if (aborted || hash_queue.empty()) {
                        return aborted || closed;
                    }
                    return hash_queue.front()->compressed;
                });
                if (aborted || hash_queue.empty()) {
                    break;
                }
                chunk = hash_queue.front();
                hash_queue.pop_front();
            }

            sha.Update(chunk->output.data(), chunk->output_size);

            {
                std::scoped_lock lock{mutex};
                write_queue.push_back(chunk);
            }
            write_cv.notify_one();
        }

        {
            std::scoped_lock lock{mutex};
            hashing_done = true;
        }
        write_cv.notify_one();
    }

    void WriteLoop() {
        u64 num_blocks_written = 0;
        while (true) {
            Chunk* chunk;
            {
                std::unique_lock lock{mutex};
                write_cv.wait(lock,
                              [&] { return aborted || hashing_done || !write_queue.empty(); });
                if (aborted || write_queue.empty()) {
                    break;
                }
                chunk = write_queue.front();
                write_queue.pop_front();
            }

            for (size_t i = 0; i < chunk->num_blocks; ++i) {
                const size_t slot = num_blocks_written % _ZARCHIVE::ENTRIES_PER_OFFSETRECORD;
                if (slot == 0) {
                    offset_records.emplace_back().baseOffset = bytes_written;
                }
                offset_records.back().size[slot] = static_cast<u16>(chunk->block_sizes[i] - 1);
                bytes_written += chunk->block_sizes[i];
                ++num_blocks_written;
            }

            output.write(reinterpret_cast<const char*>(chunk->output.data()),
                         static_cast<std::streamsize>(chunk->output_size));
            if (!output.good()) {
                write_failed = true;
                Abort();
                break;
            }

            {
                std::scoped_lock lock{mutex};
                free_chunks.push_back(chunk);
            }
            free_cv.notify_one();
        }
    }

    std::ofstream& output;
    Common::Sha256& sha;

    std::mutex mutex;
    std::condition_variable compress_cv;
    std::condition_variable hash_cv;
    std::condition_variable write_cv;
    std::condition_variable free_cv;

    std::vector<std::unique_ptr<Chunk>> chunks;
    std::vector<Chunk*> free_chunks;
    std::deque<Chunk*> compress_queue;
    std::deque<Chunk*> hash_queue; // every submitted chunk, in order
    std::deque<Chunk*> write_queue;
    size_t max_chunks = 0;
    bool closed = false;
    bool aborted = false;
    bool hashing_done = false;

    // Owned by the writer thread until it has been joined.
    std::vector<_ZARCHIVE::CompressionOffsetRecord> offset_records;
    u64 bytes_written = 0;
    bool write_failed = false;

    std::vector<std::thread> threads;
};

// Directory tree of the archive, laid out the same way as ZArchiveWriter does.
class ArchiveTree {
public:
    ArchiveTree() {
        nodes.emplace_back(); // root
    }

    bool AddDirectory(std::string_view path) {
        while (!path.empty() && (path.back() == '/' || path.back() == '\\')) {
            path.remove_suffix(1);
        }
        return AddNode(path, false) != nullptr;
    }

    bool AddFile(std::string_view path, u64 file_offset) {
        Node* node = AddNode(path, true);
        if (!node) {
            return false;
        }
        node->file_offset = file_offset;
        current_file = static_cast<u32>(node - nodes.data());
        return true;
    }

    void GrowCurrentFile(u64 size) {
        nodes[current_file].file_size += size;
    }

    void Serialize(std::vector<u8>& out, u64 base_offset, _ZARCHIVE::Footer& footer) {
        const auto append = [&](const void* data, size_t size) {
            const u8* bytes = static_cast<const u8*>(data);
            out.insert(out.end(), bytes, bytes + size);
        };

        // Name table: every name is prefixed by its length in one or two bytes.
        footer.sectionNames.offset = base_offset + out.size();
        std::vector<u32> name_offsets(names.size());
        u32 name_table_size = 0;
        for (size_t i = 0; i < names.size(); ++i) {
            name_offsets[i] = name_table_size;
            const std::string_view name = std::string_view{names[i]}.substr(0, 0x7FFF);
            if (name.size() >= 0x80) {
                const u8 header[2] = {static_cast<u8>((name.size() & 0x7F) | 0x80),
                                      static_cast<u8>(name.size() >> 7)};
                append(header, 2);
                name_table_size += 2;
            } else {
                const u8 header = static_cast<u8>(name.size());
                append(&header, 1);
                name_table_size += 1;
            }
            append(name.data(), name.size());
            name_table_size += static_cast<u32>(name.size());
        }
        footer.sectionNames.size = base_offset + out.size() - footer.sectionNames.offset;

        // Breadth-first: sort every directory so the reader can binary search
        // it, and give its children a contiguous index range.
        std::queue<u32> pending;
        std::vector<u32> order;
        order.reserve(nodes.size());
        pending.push(0);
        u32 next_index = 1;
        while (!pending.empty()) {
            Node& node = nodes[pending.front()];
            order.push_back(pending.front());
            pending.pop();
            if (node.is_file) {
                continue;
            }
            std::sort(node.children.begin(), node.children.end(), [&](u32 a, u32 b) {
                return _ZARCHIVE::CompareNodeName(names[nodes[a].name_index],
                                                  names[nodes[b].name_index]) > 0;
            });
            node.start_index = next_index;
            next_index += static_cast<u32>(node.children.size());
            for (const u32 child : node.children) {
                pending.push(child);
            }
        }

        footer.sectionFileTree.offset = base_offset + out.size();
        for (const u32 index : order) {
            const Node& node = nodes[index];
            _ZARCHIVE::FileDirectoryEntry entry{};
            entry.SetTypeAndNameOffset(node.is_file,
                                       index == 0 ? 0x7FFFFFFF : name_offsets[node.name_index]);
            if (node.is_file) {
                entry.SetFileOffset(node.file_offset);
                entry.SetFileSize(node.file_size);
            } else {
                entry.directoryRecord.count = static_cast<u32>(node.children.size());
                entry.directoryRecord.nodeStartIndex = node.start_index;
                entry.directoryRecord._reserved = 0;
            }
            _ZARCHIVE::FileDirectoryEntry::Serialize(&entry, 1, &entry);
            append(&entry, sizeof(entry));
        }
        footer.sectionFileTree.size = base_offset + out.size() - footer.sectionFileTree.offset;
    }

private:
    struct Node {
        bool is_file = false;
        u32 name_index = 0;
        u64 file_offset = 0;
        u64 file_size = 0;
        u32 start_index = 0;
        std::vector<u32> children;
        // Children by lower-cased name; names are case-insensitive in the archive.
        std::unordered_map<std::string, u32> lookup;
    };

    static std::string LookupKey(std::string_view name) {
        std::string key{name};
        for (char& c : key) {
            if (c >= 'A' && c <= 'Z') {
                c += 'a' - 'A';
            }
        }
        return key;
    }

    // Adds a node below an already existing parent directory.
    Node* AddNode(std::string_view path, bool is_file) {
        std::string_view name;
        _ZARCHIVE::SplitFilenameFromPath(path, name);

        u32 parent = 0;
        std::string_view part;
        while (_ZARCHIVE::GetNextPathNode(path, part)) {
            const auto it = nodes[parent].lookup.find(LookupKey(part));
            if (it == nodes[parent].lookup.end() || nodes[it->second].is_file) {
                return nullptr;
            }
            parent = it->second;
        }

        const u32 index = static_cast<u32>(nodes.size());
        if (!nodes[parent].lookup.emplace(LookupKey(name), index).second) {
            return nullptr; // already exists
        }
        nodes[parent].children.push_back(index);

        Node& node = nodes.emplace_back();
        node.is_file = is_file;
        const auto [it, inserted] =
            name_indices.try_emplace(std::string{name}, static_cast<u32>(names.size()));
        if (inserted) {
            names.emplace_back(name);
        }
        node.name_index = it->second;
        return &node;
    }

    std::vector<Node> nodes;
    std::vector<std::string> names;
    std::unordered_map<std::string, u32> name_indices;
    u32 current_file = 0;
};

} // namespace

bool PackDirectoryToZArchive(const std::filesystem::path& input_dir,
                             const std::filesystem::path& output_zar,
                             const std::function<bool(const PackProgress&)>& progress_cb,
                             std::string* error_message) {
    namespace fs = std::filesystem;

    std::ofstream output;
    Common::Sha256 sha;
    std::unique_ptr<PackPipeline> pipeline;

    const auto fail = [&](const std::string& message) {
        if (error_message) {
            *error_message = message;
        }
        pipeline.reset(); // stops the threads still writing to the output
        output.close();
        std::error_code rm_ec;
        fs::remove(output_zar, rm_ec);
        return false;
    };

    std::error_code ec;
    if (!fs::is_directory(input_dir, ec) || ec) {
        if (error_message) {
            *error_message = "Input path is not a directory: " + input_dir.string();
        }
        return false;
    }

    PackProgress progress;
    for (const auto& entry : fs::recursive_directory_iterator(
             input_dir, fs::directory_options::skip_permission_denied, ec)) {
        if (ec) {
            break;
        }
        std::error_code entry_ec;
        if (entry.is_regular_file(entry_ec) && !entry_ec) {
            const auto size = entry.file_size(entry_ec);
            if (!entry_ec) {
                progress.bytes_total += size;
            }
        }
    }

    std::error_code mkdir_ec;
    fs::create_directories(output_zar.parent_path(), mkdir_ec);

    output.open(output_zar, std::ios::binary | std::ios::trunc);
    if (!output.is_open()) {
        return fail("Failed to create output file: " + output_zar.string());
    }

    ArchiveTree tree;
    pipeline = std::make_unique<PackPipeline>(output, sha);

    // File data is laid out back to back, so a chunk usually spans several files.
    Chunk* chunk = pipeline->Acquire();
    size_t chunk_fill = 0;
    u64 input_offset = 0;

    ec.clear();
    for (const auto& entry : fs::recursive_directory_iterator(
             input_dir, fs::directory_options::skip_permission_denied, ec)) {
        if (ec) {
            return fail("Failed to enumerate input directory: " + ec.message());
        }

        const fs::path rel_path = entry.path().lexically_relative(input_dir);
        if (rel_path.empty()) {
            return fail("Failed to resolve relative path for: " + entry.path().string());
        }
        const std::string archive_path = rel_path.generic_string();

        std::error_code type_ec;
        if (entry.is_directory(type_ec) && !type_ec) {
            if (!tree.AddDirectory(archive_path)) {
                return fail("Failed to create directory in archive: " + archive_path);
            }
            continue;
        }

        if (!entry.is_regular_file(type_ec) || type_ec) {
            continue; // skip symlinks/special files, matching upstream ZArchive's packer
        }

        std::error_code eq_ec;
        if (fs::equivalent(entry.path(), output_zar, eq_ec) && !eq_ec) {
            continue; // never try to pack the archive we're currently writing
        }

        progress.current_file = archive_path;
        if (progress_cb && !progress_cb(progress)) {
            return fail("Canceled");
        }

        if (!tree.AddFile(archive_path, input_offset)) {
            return fail("Failed to add file to archive: " + archive_path);
        }

        std::ifstream in(entry.path(), std::ios::binary);
        if (!in.is_open()) {
            return fail("Failed to open input file: " + entry.path().string());
        }

        while (in) {
            if (!chunk) {
                return fail("Write error while packing: " + archive_path);
            }

            in.read(reinterpret_cast<char*>(chunk->input.data() + chunk_fill),
                    static_cast<std::streamsize>(ChunkSize - chunk_fill));
            const auto read_bytes = in.gcount();
            if (read_bytes <= 0) {
                break;
            }

            chunk_fill += static_cast<size_t>(read_bytes);
            input_offset += static_cast<u64>(read_bytes);
            tree.GrowCurrentFile(static_cast<u64>(read_bytes));
            if (chunk_fill == ChunkSize) {
                pipeline->Submit(chunk, BlocksPerChunk);
                chunk = pipeline->Acquire();
                chunk_fill = 0;
            }

            progress.bytes_done += static_cast<u64>(read_bytes);
            if (progress_cb && !progress_cb(progress)) {
                return fail("Canceled");
            }
        }

        if (in.bad()) {
            return fail("Read error while packing: " + archive_path);
        }
    }

    if (!chunk) {
        return fail("Write error while finalizing archive");
    }
    if (chunk_fill > 0) {
        // The last block is zero-padded to its full size.
        const size_t num_blocks = (chunk_fill + BlockSize - 1) / BlockSize;
        std::memset(chunk->input.data() + chunk_fill, 0, num_blocks * BlockSize - chunk_fill);
        pipeline->Submit(chunk, num_blocks);
    }
    if (!pipeline->Finish()) {
        return fail("Write error while finalizing archive");
    }

    // Everything after the compressed data is small; build it in memory.
    const u64 data_size = pipeline->BytesWritten();
    _ZARCHIVE::Footer footer{};
    footer.sectionCompressedData.offset = 0;
    footer.sectionCompressedData.size = data_size;

    std::vector<u8> trailer((8 - data_size % 8) % 8, 0); // align to 8 bytes
    const u64 trailer_offset = data_size;

    auto& offset_records = pipeline->OffsetRecords();
    _ZARCHIVE::CompressionOffsetRecord::Serialize(offset_records.data(), offset_records.size(),
                                                  offset_records.data());
    const size_t offset_records_size =
        offset_records.size() * sizeof(_ZARCHIVE::CompressionOffsetRecord);
    footer.sectionOffsetRecords.offset = trailer_offset + trailer.size();
    footer.sectionOffsetRecords.size = offset_records_size;
    const u8* offset_records_bytes = reinterpret_cast<const u8*>(offset_records.data());
    trailer.insert(trailer.end(), offset_records_bytes, offset_records_bytes + offset_records_size);

    tree.Serialize(trailer, trailer_offset, footer);

    footer.sectionMetaDirectory.offset = trailer_offset + trailer.size();
    footer.sectionMetaDirectory.size = 0;
    footer.sectionMetaData.offset = trailer_offset + trailer.size();
    footer.sectionMetaData.size = 0;
    footer.magic = _ZARCHIVE::Footer::kMagic;
    footer.version = _ZARCHIVE::Footer::kVersion1;
    footer.totalSize = trailer_offset + trailer.size() + sizeof(_ZARCHIVE::Footer);

    // The integrity hash covers the whole file with the hash field itself zeroed.
    _ZARCHIVE::Footer serialized_footer;
    _ZARCHIVE::Footer::Serialize(&footer, &serialized_footer);
    sha.Update(trailer.data(), trailer.size());
    sha.Update(&serialized_footer, sizeof(serialized_footer));
    const auto digest = sha.Finish();
    std::memcpy(serialized_footer.integrityHash, digest.data(), digest.size());

    output.write(reinterpret_cast<const char*>(trailer.data()),
                 static_cast<std::streamsize>(trailer.size()));
    output.write(reinterpret_cast<const char*>(&serialized_footer), sizeof(serialized_footer));
    output.close();
    if (!output.good()) {
        return fail("Write error while finalizing archive");
    }

    return true;
}

namespace {

void CollectZArchiveEntries(const IGameBackend& backend, const std::string& rel_dir,
                            std::vector<std::string>& out_files,
                            std::vector<std::string>& out_dirs) {
    for (const auto& entry : backend.ListDir(rel_dir)) {
        const std::string child = rel_dir.empty() ? entry.name : rel_dir + "/" + entry.name;
        if (entry.is_directory) {
            out_dirs.push_back(child);
            CollectZArchiveEntries(backend, child, out_files, out_dirs);
        } else {
            out_files.push_back(child);
        }
    }
}

// Reads a single archive entry and writes it out to output_dir/rel_path,
// creating any missing parent directories. Returns an error string on
// failure, or an empty string on success.
std::string ExtractOneFile(const IGameBackend& backend, const std::filesystem::path& output_dir,
                           const std::string& rel_path) {
    namespace fs = std::filesystem;

    const auto data = backend.ReadFile(rel_path);
    if (!data.has_value()) {
        return "Failed to read file from archive: " + rel_path;
    }

    const fs::path dest_path = output_dir / fs::path(rel_path);
    std::error_code dir_ec;
    fs::create_directories(dest_path.parent_path(), dir_ec);

    std::ofstream out(dest_path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return "Failed to create output file: " + dest_path.string();
    }
    out.write(reinterpret_cast<const char*>(data->data()),
              static_cast<std::streamsize>(data->size()));
    if (!out.good()) {
        return "Write error while extracting: " + rel_path;
    }
    out.close();
    if (!out.good()) {
        return "Write error while extracting: " + rel_path;
    }
    return {};
}

} // namespace

bool UnpackZArchiveToDirectory(const std::filesystem::path& input_zar,
                               const std::filesystem::path& output_dir,
                               const std::function<bool(const UnpackProgress&)>& progress_cb,
                               std::string* error_message) {
    namespace fs = std::filesystem;

    const auto fail = [&](const std::string& message) {
        if (error_message) {
            *error_message = message;
        }
        return false;
    };

    if (!IsZArchiveFile(input_zar)) {
        return fail("Input path is not a ZArchive file: " + input_zar.string());
    }

    const auto backend = OpenGameBackend(input_zar);
    if (!backend || !backend->IsOpen()) {
        return fail("Failed to open ZArchive: " + input_zar.string());
    }

    std::error_code mkdir_ec;
    fs::create_directories(output_dir, mkdir_ec);
    if (mkdir_ec) {
        return fail("Failed to create output directory: " + output_dir.string());
    }

    std::vector<std::string> files;
    std::vector<std::string> dirs;
    CollectZArchiveEntries(*backend, "", files, dirs);

    for (const auto& rel_dir : dirs) {
        std::error_code dir_ec;
        fs::create_directories(output_dir / fs::path(rel_dir), dir_ec);
        if (dir_ec) {
            return fail("Failed to create directory: " + rel_dir);
        }
    }

    UnpackProgress progress;
    progress.files_total = files.size();

    for (const auto& rel_path : files) {
        progress.current_file = rel_path;
        if (progress_cb && !progress_cb(progress)) {
            return fail("Canceled");
        }

        if (const std::string error = ExtractOneFile(*backend, output_dir, rel_path);
            !error.empty()) {
            return fail(error);
        }

        progress.files_done++;
        if (progress_cb && !progress_cb(progress)) {
            return fail("Canceled");
        }
    }

    return true;
}

bool ExtractZArchiveFiles(const std::filesystem::path& input_zar,
                          const std::filesystem::path& output_dir,
                          const std::vector<std::string>& rel_paths,
                          const std::function<bool(const UnpackProgress&)>& progress_cb,
                          std::string* error_message) {
    namespace fs = std::filesystem;

    const auto fail = [&](const std::string& message) {
        if (error_message) {
            *error_message = message;
        }
        return false;
    };

    if (!IsZArchiveFile(input_zar)) {
        return fail("Input path is not a ZArchive file: " + input_zar.string());
    }
    if (rel_paths.empty()) {
        return fail("No files were selected for extraction.");
    }

    const auto backend = OpenGameBackend(input_zar);
    if (!backend || !backend->IsOpen()) {
        return fail("Failed to open ZArchive: " + input_zar.string());
    }

    std::error_code mkdir_ec;
    fs::create_directories(output_dir, mkdir_ec);
    if (mkdir_ec) {
        return fail("Failed to create output directory: " + output_dir.string());
    }

    UnpackProgress progress;
    progress.files_total = rel_paths.size();

    for (const auto& rel_path : rel_paths) {
        progress.current_file = rel_path;
        if (progress_cb && !progress_cb(progress)) {
            return fail("Canceled");
        }

        if (const std::string error = ExtractOneFile(*backend, output_dir, rel_path);
            !error.empty()) {
            return fail(error);
        }

        progress.files_done++;
        if (progress_cb && !progress_cb(progress)) {
            return fail("Canceled");
        }
    }

    return true;
}

} // namespace Core::FileSys
