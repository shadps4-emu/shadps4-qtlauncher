// SPDX-FileCopyrightText: Copyright 2026 shadLauncher4 Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>

#include "common/types.h"

namespace Common {

// Streaming SHA-256. Uses the x86 SHA extensions when the CPU has them and
// falls back to a portable implementation otherwise.
class Sha256 {
public:
    using Digest = std::array<u8, 32>;

    Sha256();

    void Update(const void* data, size_t length);

    // Pads and returns the digest. The object must not be updated afterwards.
    Digest Finish();

private:
    using CompressFn = void (*)(u32* state, const u8* data, size_t num_blocks);

    CompressFn compress;
    std::array<u32, 8> state;
    std::array<u8, 64> buffer;
    size_t buffered = 0;
    u64 total_bytes = 0;
};

} // namespace Common
