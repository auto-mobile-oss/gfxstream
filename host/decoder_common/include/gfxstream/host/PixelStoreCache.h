// Copyright 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#include <optional>

#include "gfxstream/host/PixelDataSize.h"

namespace gfxstream {

// The glPixelStorei() values of the context that is current on this thread, as GL last reported
// them, so that not every upload has to ask GL for them. Each decoder asks for the names that its
// GLES version has. Both decoders of a thread can change the values of the same context, so a
// change through either one drops all of them, as does another context. The host's own GL code
// restores the values that it changes in a guest's context.
struct PixelStoreCache {
    std::optional<PixelStore> gles1Pack;
    std::optional<PixelStore> gles1Unpack;
    std::optional<PixelStore> gles2Pack;
    std::optional<PixelStore> gles2Unpack;

    static PixelStoreCache& get() {
        static thread_local PixelStoreCache cache;
        return cache;
    }
    static void drop() { get() = {}; }
};

}  // namespace gfxstream
