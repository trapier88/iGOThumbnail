#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shobjidl.h>
#include <thumbcache.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <string>
#include <vector>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <new>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(linker, "/EXPORT:DllGetClassObject,PRIVATE")
#pragma comment(linker, "/EXPORT:DllCanUnloadNow,PRIVATE")
#pragma comment(linker, "/EXPORT:DllRegisterServer,PRIVATE")
#pragma comment(linker, "/EXPORT:DllUnregisterServer,PRIVATE")

using Microsoft::WRL::ComPtr;
static const CLSID CLSID_iGOThumbnailProvider = { 0x8b36d31e,0x7d4a,0x4f31,{ 0x9a,0x42,0x63,0x12,0x98,0x8d,0x70,0xc5 } };
static long g_objects = 0;
static long g_locks = 0;
STDAPI DllRegisterServer(void);

static bool ReadAll(IStream* stream, std::vector<BYTE>& data) {
    STATSTG st{};
    if (FAILED(stream->Stat(&st, STATFLAG_NONAME)) || st.cbSize.QuadPart > 64ull * 1024 * 1024) return false;
    data.resize((size_t)st.cbSize.QuadPart);
    LARGE_INTEGER zero{}; stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    ULONG got = 0;
    return data.empty() || (SUCCEEDED(stream->Read(data.data(), (ULONG)data.size(), &got)) && got == data.size());
}
static uint16_t U16(const BYTE* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint16_t BE16(const BYTE* p) { return (uint16_t)((p[0] << 8) | p[1]); }

static bool DecodeIgo(const std::vector<BYTE>& in, UINT& w, UINT& h, std::vector<BYTE>& bgra) {
    if (in.size() < 12 || in[0] != 'R' || in[1] != 'L') return false;

    uint16_t fmt = U16(&in[2]);
    w = U16(&in[4]);
    h = U16(&in[6]);
    uint16_t ncolors = U16(&in[8]);
    uint16_t nchunks = U16(&in[10]);

    if (fmt > 3 || !w || !h || w > 4096 || h > 4096 ||
        !ncolors || !nchunks || nchunks > 4096) return false;

    size_t pos = 12;
    if ((size_t)ncolors > (in.size() - pos) / 2) return false;

    std::vector<uint16_t> pal(ncolors);
    for (unsigned i = 0; i < ncolors; ++i, pos += 2)
        pal[i] = U16(&in[pos]);

    // Les formats 1 et 3 possèdent une palette alpha d'un octet par couleur.
    std::vector<BYTE> alpha;
    if (fmt == 1 || fmt == 3) {
        if ((size_t)ncolors > in.size() - pos) return false;
        alpha.assign(in.begin() + pos, in.begin() + pos + ncolors);
        pos += ncolors;
    }

    // Les tailles de blocs sont lues en octets, avec prise en charge défensive du marqueur 0xFF étendu.
    std::vector<size_t> chunkSizes;
    chunkSizes.reserve(nchunks);
    size_t totalChunkBytes = 0;
    for (unsigned i = 0; i < nchunks; ++i) {
        if (pos >= in.size()) return false;
        unsigned b = in[pos++];
        size_t len = b;
        if (b == 0xFF) {
            if (in.size() - pos < 2) return false;
            len = ((size_t)in[pos] << 8) | in[pos + 1];
            pos += 2;
        }
        if (totalChunkBytes > in.size() - pos || len > in.size() - pos - totalChunkBytes) return false;
        totalChunkBytes += len;
        chunkSizes.push_back(len);
    }
    if (totalChunkBytes != in.size() - pos) return false;

    const size_t pixelCount = (size_t)w * h;
    std::vector<unsigned> pixelIndices;
    pixelIndices.reserve(pixelCount);
    for (size_t chunkIndex = 0; chunkIndex < chunkSizes.size(); ++chunkIndex) {
        // Chaque bloc correspond à une ligne : le décalage de palette repart à zéro.
        uint16_t colorOffset = 0;
        size_t chunkEnd = pos + chunkSizes[chunkIndex];
        while (pos < chunkEnd) {
            BYTE op = in[pos++];
            unsigned index = 0;
            unsigned count = 1;

            if (op == 0xFE) {
                if (chunkEnd - pos < 2) return false;
                index = (unsigned)in[pos++] + colorOffset;
                count = in[pos++];
            }
            else if (op == 0xFF) {
                if (chunkEnd - pos < 1) return false;
                index = 0;
                count = in[pos++];
            }
            else if (op == 0xFD) {
                if (chunkEnd - pos < 2) return false;
                colorOffset = U16(&in[pos]);
                pos += 2;
                continue;
            }
            else if (op == 0x00) {
                index = 0;
            }
            else {
                index = (unsigned)op + colorOffset;
            }

            if (!count || index >= pal.size() || count > pixelCount - pixelIndices.size())
                return false;
            pixelIndices.insert(pixelIndices.end(), count, index);
        }
    }

    if (pixelIndices.size() != pixelCount) return false;

    bgra.resize(pixelCount * 4);
    for (size_t i = 0; i < pixelCount; ++i) {
        uint16_t c = pal[pixelIndices[i]];
        BYTE r = (BYTE)(((c >> 11) & 31) * 255 / 31);
        BYTE g = (BYTE)(((c >> 5) & 63) * 255 / 63);
        BYTE b = (BYTE)((c & 31) * 255 / 31);
        BYTE a = 255;
        if (c == 0xF81F) a = 0;
        else if (!alpha.empty()) a = (BYTE)((unsigned)alpha[pixelIndices[i]] * 255 / 32);
        bgra[i * 4 + 0] = b;
        bgra[i * 4 + 1] = g;
        bgra[i * 4 + 2] = r;
        bgra[i * 4 + 3] = a;
    }
    return true;
}

class Thumbnail final : public IThumbnailProvider, public IInitializeWithStream {
    LONG refs = 1; ComPtr<IStream> stream;
public:
    Thumbnail() { InterlockedIncrement(&g_objects); }
    ~Thumbnail() { InterlockedDecrement(&g_objects); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER; *ppv = nullptr;
        if (riid == IID_IUnknown || riid == __uuidof(IThumbnailProvider)) *ppv = static_cast<IThumbnailProvider*>(this);
        else if (riid == __uuidof(IInitializeWithStream)) *ppv = static_cast<IInitializeWithStream*>(this);
        else return E_NOINTERFACE;
        AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override { ULONG n = (ULONG)InterlockedDecrement(&refs); if (!n) delete this; return n; }
    HRESULT STDMETHODCALLTYPE Initialize(IStream* s, DWORD) override { if (!s) return E_INVALIDARG; stream = s; return S_OK; }

    HRESULT STDMETHODCALLTYPE GetThumbnail(UINT cx, HBITMAP* phbmp, WTS_ALPHATYPE* alpha) override {
        if (!phbmp || !alpha || !stream) return E_INVALIDARG; *phbmp = nullptr; *alpha = WTSAT_ARGB;
        std::vector<BYTE> bytes, pixels; UINT w = 0, h = 0;
        if (!ReadAll(stream.Get(), bytes)) return E_FAIL;
        ComPtr<IWICImagingFactory> factory; HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)); if (FAILED(hr)) return hr;
        ComPtr<IWICBitmapSource> baseSource;
        if (bytes.size() >= 2 && bytes[0] == 'R' && bytes[1] == 'L') {
            if (!DecodeIgo(bytes, w, h, pixels)) return HRESULT_FROM_WIN32(ERROR_BAD_FORMAT);
            ComPtr<IWICBitmap> bitmap; hr = factory->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGRA, w * 4, (UINT)pixels.size(), pixels.data(), &bitmap); if (SUCCEEDED(hr)) hr = bitmap.As(&baseSource);
        }
        else {
            ComPtr<IWICStream> ws; hr = factory->CreateStream(&ws); if (FAILED(hr)) return hr;
            hr = ws->InitializeFromMemory(bytes.data(), (DWORD)bytes.size()); if (FAILED(hr)) return hr;
            ComPtr<IWICBitmapDecoder> dec; hr = factory->CreateDecoderFromStream(ws.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &dec); if (FAILED(hr)) return hr;
            ComPtr<IWICBitmapFrameDecode> frame; hr = dec->GetFrame(0, &frame); if (FAILED(hr)) return hr;
            ComPtr<IWICFormatConverter> conv; hr = factory->CreateFormatConverter(&conv); if (FAILED(hr)) return hr;
            hr = conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom); if (FAILED(hr)) return hr;
            hr = conv.As(&baseSource);
        }
        if (FAILED(hr)) return hr;
        UINT sw = 0, sh = 0; baseSource->GetSize(&sw, &sh); if (!sw || !sh) return E_FAIL;
        double scale = std::min(1.0, std::min((double)cx / sw, (double)cx / sh)); UINT dw = std::max(1u, (UINT)(sw * scale)), dh = std::max(1u, (UINT)(sh * scale));
        ComPtr<IWICBitmapSource> source = baseSource;
        if (dw != sw || dh != sh) { ComPtr<IWICBitmapScaler> scaler; hr = factory->CreateBitmapScaler(&scaler); if (FAILED(hr)) return hr; hr = scaler->Initialize(baseSource.Get(), dw, dh, WICBitmapInterpolationModeFant); if (FAILED(hr)) return hr; source = scaler; }
        std::vector<BYTE> out((size_t)dw * dh * 4); hr = source->CopyPixels(nullptr, dw * 4, (UINT)out.size(), out.data()); if (FAILED(hr)) return hr;
        BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = (LONG)dw; bi.bmiHeader.biHeight = -(LONG)dh; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr; HDC dc = GetDC(nullptr); HBITMAP hb = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0); ReleaseDC(nullptr, dc); if (!hb) return HRESULT_FROM_WIN32(GetLastError());
        memcpy(bits, out.data(), out.size()); *phbmp = hb; return S_OK;
    }
};

class Factory final : public IClassFactory {
    LONG refs = 1;
public:
    Factory() { InterlockedIncrement(&g_objects); } ~Factory() { InterlockedDecrement(&g_objects); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override { if (!ppv)return E_POINTER;*ppv = nullptr;if (riid == IID_IUnknown || riid == IID_IClassFactory)*ppv = this;else return E_NOINTERFACE;AddRef();return S_OK; }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); } ULONG STDMETHODCALLTYPE Release() override { ULONG n = (ULONG)InterlockedDecrement(&refs);if (!n)delete this;return n; }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override { if (outer)return CLASS_E_NOAGGREGATION; auto* t = new(std::nothrow) Thumbnail();if (!t)return E_OUTOFMEMORY;HRESULT hr = t->QueryInterface(riid, ppv);t->Release();return hr; }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override { if (lock)InterlockedIncrement(&g_locks);else InterlockedDecrement(&g_locks);return S_OK; }
};

static std::wstring GuidText(REFGUID g) { wchar_t b[64]{};StringFromGUID2(g, b, 64);return b; }
static HRESULT SetReg(HKEY root, const std::wstring& key, const wchar_t* name, const std::wstring& value) { HKEY h{};LONG e = RegCreateKeyExW(root, key.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &h, nullptr);if (e != ERROR_SUCCESS)return HRESULT_FROM_WIN32(e);e = RegSetValueExW(h, name, 0, REG_SZ, (const BYTE*)value.c_str(), (DWORD)((value.size() + 1) * sizeof(wchar_t)));RegCloseKey(h);return HRESULT_FROM_WIN32(e); }
static HRESULT ModulePath(std::wstring& path) { HMODULE m = nullptr;if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&DllRegisterServer, &m))return HRESULT_FROM_WIN32(GetLastError());wchar_t b[MAX_PATH]{};DWORD n = GetModuleFileNameW(m, b, MAX_PATH);if (!n || n == MAX_PATH)return HRESULT_FROM_WIN32(GetLastError());path = b;return S_OK; }

STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, LPVOID* ppv) { if (clsid != CLSID_iGOThumbnailProvider)return CLASS_E_CLASSNOTAVAILABLE;auto* f = new(std::nothrow)Factory();if (!f)return E_OUTOFMEMORY;HRESULT hr = f->QueryInterface(riid, ppv);f->Release();return hr; }
STDAPI DllCanUnloadNow(void) { return (g_objects == 0 && g_locks == 0) ? S_OK : S_FALSE; }
STDAPI DllRegisterServer(void) { std::wstring path;HRESULT hr = ModulePath(path);if (FAILED(hr))return hr;std::wstring cls = GuidText(CLSID_iGOThumbnailProvider), base = L"Software\\Classes\\", ck = base + L"CLSID\\" + cls, ik = ck + L"\\InprocServer32", bk = base + L"SystemFileAssociations\\.bmp\\ShellEx\\{e357fccd-a995-4576-b01f-234630154e96}";hr = SetReg(HKEY_CURRENT_USER, ck, nullptr, L"iGO Thumbnail Provider");if (SUCCEEDED(hr))hr = SetReg(HKEY_CURRENT_USER, ik, nullptr, path);if (SUCCEEDED(hr))hr = SetReg(HKEY_CURRENT_USER, ik, L"ThreadingModel", L"Apartment");if (SUCCEEDED(hr))hr = SetReg(HKEY_CURRENT_USER, bk, nullptr, cls);return hr; }
STDAPI DllUnregisterServer(void) { std::wstring cls = GuidText(CLSID_iGOThumbnailProvider), base = L"Software\\Classes\\", ck = base + L"CLSID\\" + cls, bk = base + L"SystemFileAssociations\\.bmp\\ShellEx\\{e357fccd-a995-4576-b01f-234630154e96}";RegDeleteTreeW(HKEY_CURRENT_USER, ck.c_str());RegDeleteTreeW(HKEY_CURRENT_USER, bk.c_str());return S_OK; }
