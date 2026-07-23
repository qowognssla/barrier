/*
 * barrier -- mouse and keyboard sharing utility
 * Copyright (C) Barrier contributors
 *
 * This package is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * found in the file LICENSE that should have accompanied this file.
 */

#pragma once

#include <cstddef>

enum class ClipboardImageWireFormat
{
    Bitmap,
    PNG,
};

// Bitmap is the compatibility default because released Barrier clients do not
// know the newer PNG clipboard format. Pass "png" explicitly to opt in.
ClipboardImageWireFormat clipboardImageWireFormat(const char* value);

// Parse BARRIER_CLIPBOARD_LIMIT_MB. Invalid and empty values use 16 MiB.
std::size_t clipboardImageLimitBytes(const char* value);

// Return a conservative square bounding dimension for a 24/32-bit legacy DIB.
// The four-bytes-per-pixel budget leaves room for headers and row alignment.
unsigned int legacyBitmapMaxDimension(std::size_t limitBytes);
