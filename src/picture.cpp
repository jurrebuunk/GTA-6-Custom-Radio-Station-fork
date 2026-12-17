// picture.cpp  --  see picture.hpp.
#include "picture.hpp"

#include <windows.h>
#include <wincodec.h>

#include <algorithm>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace fm {

namespace {
template <typename T> void release(T*& p) { if (p) { p->Release(); p = nullptr; } }
}

std::string square_jpeg(const std::wstring& file, int px, float quality)
{
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::string out;
    IWICImagingFactory* f = nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICBitmapClipper* clip = nullptr;
    IWICBitmapScaler* scaler = nullptr;
    IWICFormatConverter* conv = nullptr;
    IStream* mem = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fe = nullptr;
    IPropertyBag2* props = nullptr;
    UINT w = 0, h = 0;
    if (px > 0 &&
        SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
        SUCCEEDED(f->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&w, &h)) && w && h) {
        const UINT side = std::min(w, h);
        const WICRect middle{(INT)((w - side) / 2), (INT)((h - side) / 2), (INT)side, (INT)side};
        const UINT to = std::min<UINT>(side, (UINT)px);
        WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
        if (SUCCEEDED(f->CreateBitmapClipper(&clip)) && SUCCEEDED(clip->Initialize(frame, &middle)) &&
            SUCCEEDED(f->CreateBitmapScaler(&scaler)) &&
            SUCCEEDED(scaler->Initialize(clip, to, to, WICBitmapInterpolationModeFant)) &&
            SUCCEEDED(f->CreateFormatConverter(&conv)) &&
            SUCCEEDED(conv->Initialize(scaler, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0,
                                       WICBitmapPaletteTypeCustom)) &&
            SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &mem)) &&
            SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc)) &&
            SUCCEEDED(enc->Initialize(mem, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fe, &props))) {
            PROPBAG2 opt{};
            opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
            VARIANT v;
            VariantInit(&v);
            v.vt = VT_R4;
            v.fltVal = quality;
            props->Write(1, &opt, &v);
            HGLOBAL g = nullptr;
            STATSTG st{};
            if (SUCCEEDED(fe->Initialize(props)) && SUCCEEDED(fe->SetSize(to, to)) && SUCCEEDED(fe->SetPixelFormat(&fmt)) &&
                IsEqualGUID(fmt, GUID_WICPixelFormat24bppBGR) && SUCCEEDED(fe->WriteSource(conv, nullptr)) &&
                SUCCEEDED(fe->Commit()) && SUCCEEDED(enc->Commit()) && SUCCEEDED(GetHGlobalFromStream(mem, &g)) &&
                SUCCEEDED(mem->Stat(&st, STATFLAG_NONAME)))
                if (const void* p = GlobalLock(g)) {
                    out.assign((const char*)p, (size_t)st.cbSize.QuadPart);
                    GlobalUnlock(g);
                }
        }
    }
    release(props); release(fe); release(enc); release(mem); release(conv); release(scaler); release(clip);
    release(frame); release(dec); release(f);
    if (SUCCEEDED(init)) CoUninitialize();
    return out;
}

std::string base64(const std::string& b)
{
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    o.reserve((b.size() + 2) / 3 * 4);
    for (size_t i = 0; i < b.size(); i += 3) {
        const unsigned n = (unsigned char)b[i] << 16 | (i + 1 < b.size() ? (unsigned char)b[i + 1] << 8 : 0) |
                           (i + 2 < b.size() ? (unsigned char)b[i + 2] : 0);
        o += t[n >> 18 & 63];
        o += t[n >> 12 & 63];
        o += i + 1 < b.size() ? t[n >> 6 & 63] : '=';
        o += i + 2 < b.size() ? t[n & 63] : '=';
    }
    return o;
}

} // namespace fm
