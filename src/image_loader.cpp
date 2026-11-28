#include "image_loader.h"

#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <new>
#include <stdexcept>
#include <utility>

using Microsoft::WRL::ComPtr;

ImageDecodeSize boundedImageSize(UINT width, UINT height, UINT maxDimension) {
    if (!width || !height || !maxDimension) return {};
    const double limit = std::min(maxDimension, IMAGE_DECODE_MAX_DIMENSION);
    const double scale = std::min({1.0, limit / width, limit / height,
        std::sqrt(static_cast<double>(IMAGE_DECODE_MAX_PIXELS) /
                  (static_cast<double>(width) * height))});
    return {std::max(1u, static_cast<UINT>(std::floor(width * scale))),
            std::max(1u, static_cast<UINT>(std::floor(height * scale)))};
}

namespace {
HRESULT decodeImage(IWICImagingFactory* factory, IWICBitmapDecoder* decoder,
                    UINT maxDimension, DecodedImage& output) {
    ComPtr<IWICBitmapFrameDecode> frame;
    HRESULT hr = decoder->GetFrame(0, frame.GetAddressOf());
    if (FAILED(hr)) return hr;
    UINT sourceW = 0, sourceH = 0;
    hr = frame->GetSize(&sourceW, &sourceH);
    if (FAILED(hr)) return hr;
    if (!sourceW || !sourceH || sourceW > IMAGE_SOURCE_MAX_DIMENSION ||
        sourceH > IMAGE_SOURCE_MAX_DIMENSION ||
        static_cast<uint64_t>(sourceW) * sourceH > IMAGE_SOURCE_MAX_PIXELS)
        return WINCODEC_ERR_IMAGESIZEOUTOFRANGE;

    const auto size = boundedImageSize(sourceW, sourceH, maxDimension);
    ComPtr<IWICBitmapSource> source = frame;
    ComPtr<IWICBitmapScaler> scaler;
    if (size.width != sourceW || size.height != sourceH) {
        hr = factory->CreateBitmapScaler(scaler.GetAddressOf());
        if (FAILED(hr)) return hr;
        // Scale before format conversion/CopyPixels; never request an
        // unbounded full-resolution BGRA buffer from WIC.
        hr = scaler->Initialize(frame.Get(), size.width, size.height,
                                WICBitmapInterpolationModeFant);
        if (FAILED(hr)) return hr;
        source = scaler;
    }
    ComPtr<IWICFormatConverter> converter;
    hr = factory->CreateFormatConverter(converter.GetAddressOf());
    if (FAILED(hr)) return hr;
    hr = converter->Initialize(source.Get(), GUID_WICPixelFormat32bppPBGRA,
        WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) return hr;

    DecodedImage decoded;
    decoded.width = size.width;
    decoded.height = size.height;
    double dpiX = 96.0, dpiY = 96.0;
    if (FAILED(frame->GetResolution(&dpiX, &dpiY))) dpiX = dpiY = 96.0;
    if (!std::isfinite(dpiX) || dpiX < 1.0 || dpiX > 9600.0) dpiX = 96.0;
    if (!std::isfinite(dpiY) || dpiY < 1.0 || dpiY > 9600.0) dpiY = 96.0;
    // Preserve the intrinsic size in DIPs even when the pixel copy shrinks.
    decoded.dpiX = static_cast<float>(dpiX * size.width / sourceW);
    decoded.dpiY = static_cast<float>(dpiY * size.height / sourceH);
    const UINT stride = size.width * 4;
    const UINT bytes = stride * size.height;  // bounded to 64 MiB above
    decoded.pixels.resize(bytes);
    hr = converter->CopyPixels(nullptr, stride, bytes, decoded.pixels.data());
    if (FAILED(hr)) return hr;
    output = std::move(decoded);
    return S_OK;
}

bool asciiEqual(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char ch = a[i];
        if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        if (ch != b[i]) return false;
    }
    return true;
}

int base64Value(char ch) noexcept {
    if (ch >= 'A' && ch <= 'Z') return ch - 'A';
    if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9') return ch - '0' + 52;
    if (ch == '+') return 62;
    if (ch == '/') return 63;
    return -1;
}
}

HRESULT decodeImageFile(IWICImagingFactory* factory, const wchar_t* path,
                       UINT maxDimension, DecodedImage& output) noexcept {
    output = {};
    if (!factory || !path || !maxDimension) return E_INVALIDARG;
    try {
        ComPtr<IWICBitmapDecoder> decoder;
        HRESULT hr = factory->CreateDecoderFromFilename(path, nullptr, GENERIC_READ,
            WICDecodeMetadataCacheOnDemand, decoder.GetAddressOf());
        if (FAILED(hr)) return hr;
        return decodeImage(factory, decoder.Get(), maxDimension, output);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (const std::length_error&) {
        return E_OUTOFMEMORY;
    }
}

bool isImageDataUri(std::string_view uri) noexcept {
    return uri.size() >= 5 && asciiEqual(uri.substr(0, 5), "data:");
}

HRESULT decodeImageDataUri(IWICImagingFactory* factory, std::string_view uri,
                          UINT maxDimension, DecodedImage& output) noexcept {
    output = {};
    if (!factory || !maxDimension || !isImageDataUri(uri) ||
        uri.size() > IMAGE_DATA_URI_MAX_LENGTH) return E_INVALIDARG;
    try {
        const size_t comma = uri.find(',');
        if (comma == std::string_view::npos) return E_INVALIDARG;
        const auto header = uri.substr(5, comma - 5);
        const GUID* format = nullptr;
        if (asciiEqual(header, "image/png;base64")) format = &GUID_ContainerFormatPng;
        else if (asciiEqual(header, "image/jpeg;base64")) format = &GUID_ContainerFormatJpeg;
        else if (asciiEqual(header, "image/gif;base64")) format = &GUID_ContainerFormatGif;
        else if (asciiEqual(header, "image/bmp;base64")) format = &GUID_ContainerFormatBmp;
        else return E_INVALIDARG;

        const auto encoded = uri.substr(comma + 1);
        if (encoded.empty() || encoded.size() % 4 != 0 ||
            encoded.size() / 4 > (IMAGE_DATA_MAX_BYTES + 2) / 3) return E_INVALIDARG;
        const size_t padding = (encoded.back() == '=') +
            (encoded.size() >= 2 && encoded[encoded.size() - 2] == '=');
        const size_t decodedSize = encoded.size() / 4 * 3 - padding;
        if (!decodedSize || decodedSize > IMAGE_DATA_MAX_BYTES) return E_INVALIDARG;
        std::vector<BYTE> bytes;
        bytes.reserve(decodedSize);
        for (size_t i = 0; i < encoded.size(); i += 4) {
            const int a = base64Value(encoded[i]);
            const int b = base64Value(encoded[i + 1]);
            const int c = encoded[i + 2] == '=' ? -1 : base64Value(encoded[i + 2]);
            const int d = encoded[i + 3] == '=' ? -1 : base64Value(encoded[i + 3]);
            const bool last = i + 4 == encoded.size();
            if (a < 0 || b < 0 || (c < 0 && encoded[i + 2] != '=') ||
                (d < 0 && encoded[i + 3] != '=') ||
                (c < 0 && (d >= 0 || !last || (b & 15))) ||
                (d < 0 && (!last || (c >= 0 && (c & 3))))) return E_INVALIDARG;
            bytes.push_back(static_cast<BYTE>((a << 2) | (b >> 4)));
            if (c >= 0) bytes.push_back(static_cast<BYTE>((b << 4) | (c >> 2)));
            if (d >= 0) bytes.push_back(static_cast<BYTE>((c << 6) | d));
        }

        ComPtr<IWICStream> stream;
        HRESULT hr = factory->CreateStream(stream.GetAddressOf());
        if (FAILED(hr)) return hr;
        hr = stream->InitializeFromMemory(bytes.data(), static_cast<DWORD>(bytes.size()));
        if (FAILED(hr)) return hr;
        ComPtr<IWICBitmapDecoder> decoder;
        hr = factory->CreateDecoderFromStream(stream.Get(), nullptr,
            WICDecodeMetadataCacheOnDemand, decoder.GetAddressOf());
        if (FAILED(hr)) return hr;
        GUID actualFormat{};
        hr = decoder->GetContainerFormat(&actualFormat);
        if (FAILED(hr)) return hr;
        if (actualFormat != *format) return WINCODEC_ERR_BADIMAGE;
        return decodeImage(factory, decoder.Get(), maxDimension, output);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (const std::length_error&) {
        return E_OUTOFMEMORY;
    }
}
