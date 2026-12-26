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

#include <cstdint>
#include <limits>
#include <optional>

namespace gfxstream {

// The glPixelStorei() values of one direction, pack or unpack. The initial values are GL's.
struct PixelStore {
    int32_t alignment = 4;
    int32_t rowLength = 0;
    int32_t imageHeight = 0;
    int32_t skipPixels = 0;
    int32_t skipRows = 0;
    int32_t skipImages = 0;
};

// The bytes of one pixel in client memory. Nothing for a format or type that no GLES version has.
inline std::optional<uint32_t> GetClientPixelSize(uint32_t format, uint32_t type) {
    switch (type) {
        // Types that hold a whole pixel.
        case 0x8033:  // GL_UNSIGNED_SHORT_4_4_4_4
        case 0x8034:  // GL_UNSIGNED_SHORT_5_5_5_1
        case 0x8363:  // GL_UNSIGNED_SHORT_5_6_5
        case 0x8365:  // GL_UNSIGNED_SHORT_4_4_4_4_REV_EXT
        case 0x8366:  // GL_UNSIGNED_SHORT_1_5_5_5_REV_EXT
            return 2;
        case 0x8368:  // GL_UNSIGNED_INT_2_10_10_10_REV
        case 0x84FA:  // GL_UNSIGNED_INT_24_8
        case 0x8C3B:  // GL_UNSIGNED_INT_10F_11F_11F_REV
        case 0x8C3E:  // GL_UNSIGNED_INT_5_9_9_9_REV
        case 0x8DF6:  // GL_UNSIGNED_INT_10_10_10_2_OES
            return 4;
        case 0x8DAD:  // GL_FLOAT_32_UNSIGNED_INT_24_8_REV
            return 8;
        default:
            break;
    }

    uint32_t components = 0;
    switch (format) {
        case 0x1901:  // GL_STENCIL_INDEX
        case 0x1902:  // GL_DEPTH_COMPONENT
        case 0x1903:  // GL_RED
        case 0x1906:  // GL_ALPHA
        case 0x1909:  // GL_LUMINANCE
        case 0x8D94:  // GL_RED_INTEGER
            components = 1;
            break;
        case 0x190A:  // GL_LUMINANCE_ALPHA
        case 0x8227:  // GL_RG
        case 0x8228:  // GL_RG_INTEGER
            components = 2;
            break;
        case 0x1907:  // GL_RGB
        case 0x8D98:  // GL_RGB_INTEGER
            components = 3;
            break;
        case 0x1908:  // GL_RGBA
        case 0x80E1:  // GL_BGRA_EXT
        case 0x8D99:  // GL_RGBA_INTEGER
            components = 4;
            break;
        default:
            return std::nullopt;
    }
    switch (type) {
        case 0x1400:  // GL_BYTE
        case 0x1401:  // GL_UNSIGNED_BYTE
            return components;
        case 0x1402:  // GL_SHORT
        case 0x1403:  // GL_UNSIGNED_SHORT
        case 0x140B:  // GL_HALF_FLOAT
        case 0x8D61:  // GL_HALF_FLOAT_OES
            return components * 2;
        case 0x1404:  // GL_INT
        case 0x1405:  // GL_UNSIGNED_INT
        case 0x1406:  // GL_FLOAT
        case 0x140C:  // GL_FIXED
            return components * 4;
        default:
            return std::nullopt;
    }
}

// How far GL reads or writes from the start of client memory for an image, counted as GL does: the
// skipped images, rows and pixels, whole rows up to the last one, and of that one only its pixels.
// 0 if GL touches none: for an empty image, and for values that it refuses.
inline uint64_t GetPixelDataSize(int32_t width, int32_t height, int32_t depth, uint32_t format,
                                 uint32_t type, const PixelStore& store) {
    const std::optional<uint32_t> pixelSize = GetClientPixelSize(format, type);
    if (!pixelSize || width <= 0 || height <= 0 || depth <= 0) {
        return 0;
    }
    // More than any packet has. Reached instead of a wrapped result.
    constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
    auto add = [](uint64_t a, uint64_t b) { return a > kMax - b ? kMax : a + b; };
    auto mul = [](uint64_t a, uint64_t b) { return b != 0 && a > kMax / b ? kMax : a * b; };
    auto value = [](int32_t v) { return static_cast<uint64_t>(v > 0 ? v : 0); };

    const uint64_t alignment = store.alignment > 0 ? store.alignment : 1;
    const uint64_t rowPixels = store.rowLength > 0 ? store.rowLength : width;
    const uint64_t imageRows = store.imageHeight > 0 ? store.imageHeight : height;
    // At most 2^31 * 16 bytes, so this fits.
    const uint64_t rowSize = (rowPixels * *pixelSize + alignment - 1) / alignment * alignment;

    const uint64_t images = add(value(store.skipImages), static_cast<uint64_t>(depth) - 1);
    const uint64_t rows =
        add(mul(images, imageRows), add(value(store.skipRows), static_cast<uint64_t>(height) - 1));
    const uint64_t lastRow = (value(store.skipPixels) + static_cast<uint64_t>(width)) * *pixelSize;
    return add(mul(rows, rowSize), lastRow);
}

}  // namespace gfxstream
