/*
 * barrier -- mouse and keyboard sharing utility
 * Copyright (C) Barrier contributors
 *
 * This package is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * found in the file LICENSE that should have accompanied this file.
 */

#include "platform/ClipboardImageTransport.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>

namespace {

constexpr std::size_t kDefaultLimitMB = 16;
constexpr std::size_t kBytesPerMB = 1024 * 1024;

} // namespace

ClipboardImageWireFormat
clipboardImageWireFormat(const char* value)
{
    if (value == nullptr) {
        return ClipboardImageWireFormat::Bitmap;
    }
    std::string normalized(value);
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](unsigned char character) {
                       return static_cast<char>(std::tolower(character));
                   });
    return normalized == "png" ? ClipboardImageWireFormat::PNG
                                : ClipboardImageWireFormat::Bitmap;
}

std::size_t
clipboardImageLimitBytes(const char* value)
{
    if (value == nullptr || *value == '\0') {
        return kDefaultLimitMB * kBytesPerMB;
    }

    char* end = nullptr;
    const unsigned long long megabytes = std::strtoull(value, &end, 10);
    const unsigned long long maxMegabytes =
        std::numeric_limits<std::size_t>::max() / kBytesPerMB;
    if (end == value || *end != '\0' || megabytes == 0 ||
        megabytes > maxMegabytes) {
        return kDefaultLimitMB * kBytesPerMB;
    }
    return static_cast<std::size_t>(megabytes) * kBytesPerMB;
}

unsigned int
legacyBitmapMaxDimension(std::size_t limitBytes)
{
    const std::size_t pixelBudget = limitBytes / 4;
    if (pixelBudget == 0) {
        return 0;
    }
    const long double dimension = std::sqrt(static_cast<long double>(pixelBudget));
    const long double maxUnsigned =
        static_cast<long double>(std::numeric_limits<unsigned int>::max());
    if (dimension >= maxUnsigned) {
        return std::numeric_limits<unsigned int>::max();
    }
    return static_cast<unsigned int>(dimension);
}
