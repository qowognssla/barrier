/*
 * barrier -- mouse and keyboard sharing utility
 * Copyright (C) Barrier contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License.
 */

#include "platform/MSWindowsClipboardPNGConverter.h"

#include "base/Log.h"

#include <objbase.h>
#include <wincodec.h>

#include <cstring>
#include <cstdint>
#include <limits>

namespace {

HGLOBAL copyToGlobal(const void* data, size_t size)
{
    if (size == 0) {
        return nullptr;
    }
    HGLOBAL global = GlobalAlloc(GMEM_MOVEABLE | GMEM_DDESHARE, size);
    if (global == nullptr) {
        return nullptr;
    }
    void* destination = GlobalLock(global);
    if (destination == nullptr) {
        GlobalFree(global);
        return nullptr;
    }
    std::memcpy(destination, data, size);
    GlobalUnlock(global);
    return global;
}

template<class T>
void releaseCom(T*& object)
{
    if (object != nullptr) {
        object->Release();
        object = nullptr;
    }
}

} // namespace

IClipboard::EFormat
MSWindowsClipboardPNGConverter::getFormat() const
{
    return IClipboard::kPNG;
}

UINT
MSWindowsClipboardPNGConverter::getWin32Format() const
{
    static const UINT format = RegisterClipboardFormat(TEXT("PNG"));
    return format;
}

HANDLE
MSWindowsClipboardPNGConverter::fromIClipboard(const std::string& data) const
{
    return copyToGlobal(data.data(), data.size());
}

std::string
MSWindowsClipboardPNGConverter::toIClipboard(HANDLE data) const
{
    const void* source = GlobalLock(data);
    if (source == nullptr) {
        return {};
    }
    const SIZE_T size = GlobalSize(data);
    std::string png(static_cast<const char*>(source), size);
    GlobalUnlock(data);
    return png;
}

HANDLE
convertPNGToDIB(const std::string& png)
{
    // Parenthesise max() so the windows.h min/max macros do not expand it.
    if (png.empty() || png.size() > (std::numeric_limits<DWORD>::max)()) {
        return nullptr;
    }

    const HRESULT initResult = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninitialize = SUCCEEDED(initResult);
    if (FAILED(initResult) && initResult != RPC_E_CHANGED_MODE) {
        return nullptr;
    }

    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    HANDLE result = nullptr;

    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                  CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) {
        hr = factory->CreateStream(&stream);
    }
    if (SUCCEEDED(hr)) {
        hr = stream->InitializeFromMemory(
            reinterpret_cast<BYTE*>(const_cast<char*>(png.data())),
            static_cast<DWORD>(png.size()));
    }
    if (SUCCEEDED(hr)) {
        hr = factory->CreateDecoderFromStream(stream, nullptr,
                                              WICDecodeMetadataCacheOnLoad,
                                              &decoder);
    }
    if (SUCCEEDED(hr)) {
        hr = decoder->GetFrame(0, &frame);
    }
    if (SUCCEEDED(hr)) {
        hr = factory->CreateFormatConverter(&converter);
    }
    if (SUCCEEDED(hr)) {
        hr = converter->Initialize(frame, GUID_WICPixelFormat32bppBGRA,
                                   WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom);
    }

    UINT width = 0;
    UINT height = 0;
    if (SUCCEEDED(hr)) {
        hr = converter->GetSize(&width, &height);
    }

    const uint64_t stride64 = static_cast<uint64_t>(width) * 4u;
    const uint64_t pixels64 = stride64 * static_cast<uint64_t>(height);
    const uint64_t total64 = sizeof(BITMAPINFOHEADER) + pixels64;
    if (SUCCEEDED(hr) && width > 0 && height > 0 &&
        height <= static_cast<UINT>((std::numeric_limits<LONG>::max)()) &&
        stride64 <= (std::numeric_limits<UINT>::max)() &&
        pixels64 <= (std::numeric_limits<UINT>::max)() &&
        total64 <= (std::numeric_limits<SIZE_T>::max)()) {
        HGLOBAL dib = GlobalAlloc(GMEM_MOVEABLE | GMEM_DDESHARE,
                                  static_cast<SIZE_T>(total64));
        BYTE* memory = static_cast<BYTE*>(GlobalLock(dib));
        if (memory != nullptr) {
            BITMAPINFOHEADER header = {};
            header.biSize = sizeof(header);
            header.biWidth = static_cast<LONG>(width);
            header.biHeight = -static_cast<LONG>(height); // top-down BGRA
            header.biPlanes = 1;
            header.biBitCount = 32;
            header.biCompression = BI_RGB;
            header.biSizeImage = static_cast<DWORD>(pixels64);
            std::memcpy(memory, &header, sizeof(header));
            hr = converter->CopyPixels(
                nullptr, static_cast<UINT>(stride64),
                static_cast<UINT>(pixels64), memory + sizeof(header));
            GlobalUnlock(dib);
            if (SUCCEEDED(hr)) {
                result = dib;
            } else {
                GlobalFree(dib);
            }
        } else if (dib != nullptr) {
            GlobalFree(dib);
        }
    }

    if (FAILED(hr)) {
        LOG((CLOG_WARN "failed to decode PNG clipboard image with WIC: 0x%08x",
             static_cast<unsigned int>(hr)));
    }
    releaseCom(converter);
    releaseCom(frame);
    releaseCom(decoder);
    releaseCom(stream);
    releaseCom(factory);
    if (uninitialize) {
        CoUninitialize();
    }
    return result;
}
