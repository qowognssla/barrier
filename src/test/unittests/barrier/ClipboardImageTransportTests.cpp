/*
 * barrier -- mouse and keyboard sharing utility
 * Copyright (C) Barrier contributors
 *
 * This package is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * found in the file LICENSE that should have accompanied this file.
 */

#include "platform/ClipboardImageTransport.h"

#include <gtest/gtest.h>

TEST(ClipboardImageTransportTests, wireFormat_defaultsToLegacyBitmap)
{
    EXPECT_EQ(ClipboardImageWireFormat::Bitmap,
              clipboardImageWireFormat(nullptr));
    EXPECT_EQ(ClipboardImageWireFormat::Bitmap,
              clipboardImageWireFormat("legacy"));
    EXPECT_EQ(ClipboardImageWireFormat::Bitmap,
              clipboardImageWireFormat("unknown"));
}

TEST(ClipboardImageTransportTests, wireFormat_pngRequiresExplicitOptIn)
{
    EXPECT_EQ(ClipboardImageWireFormat::PNG,
              clipboardImageWireFormat("png"));
    EXPECT_EQ(ClipboardImageWireFormat::PNG,
              clipboardImageWireFormat("PNG"));
}

TEST(ClipboardImageTransportTests, limit_defaultsTo16MiB)
{
    constexpr std::size_t expected = 16u * 1024u * 1024u;
    EXPECT_EQ(expected, clipboardImageLimitBytes(nullptr));
    EXPECT_EQ(expected, clipboardImageLimitBytes(""));
    EXPECT_EQ(expected, clipboardImageLimitBytes("0"));
    EXPECT_EQ(expected, clipboardImageLimitBytes("invalid"));
}

TEST(ClipboardImageTransportTests, limit_acceptsPositiveMegabytes)
{
    EXPECT_EQ(32u * 1024u * 1024u, clipboardImageLimitBytes("32"));
}

TEST(ClipboardImageTransportTests, legacyDimensionUsesConservativePixelBudget)
{
    EXPECT_EQ(2048u, legacyBitmapMaxDimension(16u * 1024u * 1024u));
    EXPECT_EQ(1024u, legacyBitmapMaxDimension(4u * 1024u * 1024u));
    EXPECT_EQ(0u, legacyBitmapMaxDimension(0));
}
