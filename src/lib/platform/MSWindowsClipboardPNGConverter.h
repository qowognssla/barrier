/*
 * barrier -- mouse and keyboard sharing utility
 * Copyright (C) Barrier contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License.
 */

#pragma once

#include "platform/MSWindowsClipboard.h"

//! Preserve PNG clipboard bytes and expose them through Windows' registered
//! "PNG" clipboard format.
class MSWindowsClipboardPNGConverter : public IMSWindowsClipboardConverter {
public:
    IClipboard::EFormat getFormat() const override;
    UINT getWin32Format() const override;
    HANDLE fromIClipboard(const std::string& data) const override;
    std::string toIClipboard(HANDLE data) const override;
};

//! Decode a PNG to a top-down 32-bit CF_DIB using Windows Imaging Component.
//! The PNG representation is still placed on the clipboard as well; CF_DIB is
//! supplied for applications that only understand the standard bitmap format.
HANDLE convertPNGToDIB(const std::string& png);
