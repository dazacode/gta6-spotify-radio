// Pictures for the wheel tile (art.rs decode/crop, with WIC instead of WinRT): any PNG/JPEG/BMP, the centre square
// scaled to 256x256 RGBA8 (straight alpha), Fant interpolation.
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>

#include "st_core.hpp"

#pragma comment(lib, "windowscodecs.lib")

namespace sr::station::detail {

using Microsoft::WRL::ComPtr;

namespace {
constexpr u32 SIDE = static_cast<u32>(ICON_W);
constexpr u32 MAX_SIDE = 8192;

std::string Hr(const char* what, HRESULT hr) {
    char b[96];
    std::snprintf(b, sizeof(b), "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
    return b;
}
}  // namespace

// Scale (w, h) so the short side is SIDE, and the middle SIDE x SIDE square of that.
void Crop(u32 w, u32 h, u32* sw, u32* sh, u32* x, u32* y) {
    const u64 shortSide = w < h ? w : h;
    u64 a = (static_cast<u64>(w) * SIDE + shortSide / 2) / shortSide;
    u64 b = (static_cast<u64>(h) * SIDE + shortSide / 2) / shortSide;
    if (a < SIDE) a = SIDE;
    if (b < SIDE) b = SIDE;
    *sw = static_cast<u32>(a);
    *sh = static_cast<u32>(b);
    *x = (*sw - SIDE) / 2;
    *y = (*sh - SIDE) / 2;
}

bool ReadFileBytes(const std::wstring& path, std::size_t maxSize, std::vector<u8>* out) {
    // shared for writing and deleting: the media layer may replace or delete its old cover files meanwhile
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && static_cast<u64>(size.QuadPart) <= maxSize;
    if (ok) {
        out->resize(static_cast<std::size_t>(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(f, out->data(), static_cast<DWORD>(out->size()), &got, nullptr) && got == out->size();
    }
    CloseHandle(f);
    return ok;
}

bool DecodeSquare(const void* bytes, std::size_t size, bool opaque, std::vector<u8>* out, std::string* why) {
    ComPtr<IWICImagingFactory> f;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    if (FAILED(hr)) { *why = Hr("WIC factory", hr); return false; }
    ComPtr<IWICStream> stream;
    hr = f->CreateStream(&stream);
    if (SUCCEEDED(hr))
        hr = stream->InitializeFromMemory(static_cast<BYTE*>(const_cast<void*>(bytes)), static_cast<DWORD>(size));
    if (FAILED(hr)) { *why = Hr("WIC stream", hr); return false; }
    ComPtr<IWICBitmapDecoder> dec;
    hr = f->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec);
    if (FAILED(hr)) { *why = Hr("decode", hr); return false; }
    ComPtr<IWICBitmapFrameDecode> frame;
    hr = dec->GetFrame(0, &frame);
    if (FAILED(hr)) { *why = Hr("frame", hr); return false; }
    UINT w = 0, h = 0;
    frame->GetSize(&w, &h);
    // a strip (wider than 4:1) is no cover; its scaled size would also be huge
    const UINT lo = w < h ? w : h, hi = w < h ? h : w;
    if (w == 0 || h == 0 || w > MAX_SIDE || h > MAX_SIDE || hi > 4 * lo) { *why = "no usable picture"; return false; }
    ComPtr<IWICFormatConverter> conv;
    hr = f->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr))
        hr = conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
                              WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) { *why = Hr("convert", hr); return false; }
    u32 sw = 0, sh = 0, x = 0, y = 0;
    Crop(w, h, &sw, &sh, &x, &y);
    ComPtr<IWICBitmapScaler> scaler;
    hr = f->CreateBitmapScaler(&scaler);
    if (SUCCEEDED(hr)) hr = scaler->Initialize(conv.Get(), sw, sh, WICBitmapInterpolationModeFant);
    if (FAILED(hr)) { *why = Hr("scale", hr); return false; }
    out->assign(PIXELS, 0);
    const WICRect rc{static_cast<INT>(x), static_cast<INT>(y), static_cast<INT>(SIDE), static_cast<INT>(SIDE)};
    hr = scaler->CopyPixels(&rc, SIDE * 4, static_cast<UINT>(PIXELS), out->data());
    if (FAILED(hr)) { *why = Hr("pixels", hr); return false; }
    if (opaque)
        for (std::size_t i = 3; i < PIXELS; i += 4) (*out)[i] = 255;
    return true;
}

}  // namespace sr::station::detail
