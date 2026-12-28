#include "ImageDecoder.h"
#include "GpuHevc.h"
#include <mutex>
#include <atomic>

#include <algorithm>
#include <wincodec.h>
#include <wincodecsdk.h>   // IWICMetadataBlockReader/Writer, IWICMetadataQueryWriter
#include <cwchar>
#include <csetjmp>
#include <cstdio>
#include <functional>
#include <cstring>  // memcpy
#include <thread>
#include <cmath>    // std::pow, std::floor, std::tan, std::cos, std::log

// vcpkg bundled decoders
#include <webp/decode.h>
#include <webp/demux.h>   // WebPAnimDecoder (animated WebP)
#include <webp/encode.h>  // WebPEncodeRGBA (encode)
#include <webp/mux.h>     // WebPMux (EXIF chunk ekleme)
#include <libheif/heif.h>
#include <libheif/heif_tiling.h>
#include <jxl/decode.h>
#include <jxl/codestream_header.h>
#include <jxl/thread_parallel_runner.h>
#include <jxl/encode.h>
#include <brotli/decode.h>  // JXL "brob" (brotli-compressed) metadata boxes
#include <avif/avif.h>
#include <jpeglib.h>

#pragma comment(lib, "libwebpdemux.lib")
#pragma comment(lib, "libwebpmux.lib")
#pragma comment(lib, "jxl_threads.lib")

#pragma warning(push)
#pragma warning(disable: 5033)  // lcms2: 'register' C++17'de kaldırıldı
#include <lcms2.h>
#pragma warning(pop)
#pragma comment(lib, "lcms2.lib")

// ─── Dosya okuma yardımcısı ───────────────────────────────────────────────────

static std::vector<uint8_t> ReadFileBytes(const std::wstring& path)
{
    HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return {};

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(hFile, &fileSize) ||
        fileSize.QuadPart <= 0 ||
        fileSize.QuadPart > 512LL * 1024 * 1024)  // 512 MB limit
    {
        CloseHandle(hFile);
        return {};
    }

    std::vector<uint8_t> data(static_cast<size_t>(fileSize.QuadPart));
    DWORD bytesRead = 0;
    bool ok = ReadFile(hFile, data.data(), static_cast<DWORD>(data.size()), &bytesRead, nullptr);
    CloseHandle(hFile);

    if (!ok || bytesRead != static_cast<DWORD>(data.size())) return {};
    return data;
}

// ─── Piksel dönüşüm yardımcıları ─────────────────────────────────────────────

// BGRA düz alfa → BGRA pre-multiplied (Direct2D gereksinimi)
static void PremultiplyBGRA(uint8_t* pixels, UINT width, UINT height)
{
    const UINT count = width * height;
    for (UINT i = 0; i < count; i++)
    {
        uint8_t* p = pixels + i * 4;
        const uint32_t a = p[3];
        if (a < 255)
        {
            p[0] = static_cast<uint8_t>((p[0] * a + 127) / 255);
            p[1] = static_cast<uint8_t>((p[1] * a + 127) / 255);
            p[2] = static_cast<uint8_t>((p[2] * a + 127) / 255);
        }
    }
}

// RGBA ↔ BGRA: R ve B kanallarını değiştir
static void SwapRB(uint8_t* pixels, UINT width, UINT height)
{
    const UINT count = width * height;
    for (UINT i = 0; i < count; i++)
    {
        uint8_t* p = pixels + i * 4;
        const uint8_t tmp = p[0];
        p[0] = p[2];
        p[2] = tmp;
    }
}

// RGBA → BGRA + pre-multiply tek geçişte (SwapRB + Premultiply ayrı iki passtan daha hızlı).
// ICC profili gerektirmeyen HEIC/JXL için kullanılır; cache bandwidth yarıya iner.
static void SwapRBAndPremultiply(uint8_t* pixels, UINT width, UINT height)
{
    const UINT count = width * height;
    for (UINT i = 0; i < count; i++)
    {
        uint8_t* p = pixels + i * 4;
        const uint32_t a = p[3];
        const uint8_t  r = p[0];   // RGBA'da R
        const uint8_t  b = p[2];   // RGBA'da B
        if (a < 255)
        {
            p[0] = static_cast<uint8_t>((b * a + 127) / 255);   // BGRA B = premul(B_src)
            p[1] = static_cast<uint8_t>((p[1] * a + 127) / 255);
            p[2] = static_cast<uint8_t>((r * a + 127) / 255);   // BGRA R = premul(R_src)
        }
        else
        {
            p[0] = b;   // opak: sadece swap
            p[2] = r;
        }
    }
}

// ─── WIC decoder: JPEG, PNG, BMP, GIF, TIFF, ICO ─────────────────────────────

static std::wstring WicQueryStr(IWICMetadataQueryReader* r, const wchar_t* q)
{
    PROPVARIANT pv;
    PropVariantInit(&pv);
    std::wstring result;

    if (SUCCEEDED(r->GetMetadataByName(q, &pv)))
    {
        if (pv.vt == VT_LPWSTR && pv.pwszVal)
        {
            result = pv.pwszVal;
        }
        else if (pv.vt == VT_LPSTR && pv.pszVal)
        {
            int len = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, pv.pszVal, -1, nullptr, 0);
            if (len > 1)
            {
                result.resize(len - 1);
                MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, pv.pszVal, -1, result.data(), len - 1);
            }
        }
    }

    PropVariantClear(&pv);
    while (!result.empty() && (result.back() == L'\0' || result.back() == L' '))
        result.pop_back();
    return result;
}

// qPrimary denenir; boşsa qFallback — PNG/TIFF path farklılıkları için
static std::wstring WicQueryStr2(IWICMetadataQueryReader* r,
                                  const wchar_t* q1, const wchar_t* q2)
{
    auto v = WicQueryStr(r, q1);
    return v.empty() ? WicQueryStr(r, q2) : v;
}

static std::wstring WicQueryRational(IWICMetadataQueryReader* r,
                                     const wchar_t* q, const wchar_t* mode)
{
    PROPVARIANT pv;
    PropVariantInit(&pv);
    std::wstring result;

    if (SUCCEEDED(r->GetMetadataByName(q, &pv)))
    {
        ULONG num = 0, den = 1;
        bool valid = false;

        if (pv.vt == VT_UI8)
        {
            num   = pv.uhVal.LowPart;
            den   = pv.uhVal.HighPart;
            valid = (den > 0);
        }
        else if (pv.vt == VT_R8 && pv.dblVal > 0.0)
        {
            wchar_t buf[32];
            if (wcscmp(mode, L"aperture") == 0)
                swprintf_s(buf, L"f/%.1f", pv.dblVal);
            else
            {
                ULONG d = static_cast<ULONG>(1.0 / pv.dblVal + 0.5);
                if (d > 1) swprintf_s(buf, L"1/%lus", d);
                else       swprintf_s(buf, L"%.1fs",  pv.dblVal);
            }
            result = buf;
        }

        if (valid)
        {
            wchar_t buf[32];
            if (wcscmp(mode, L"aperture") == 0)
            {
                swprintf_s(buf, L"f/%.1f", static_cast<double>(num) / den);
            }
            else
            {
                if (num > 0 && den > num)
                    swprintf_s(buf, L"1/%lus", den / num);
                else if (num > 0)
                    swprintf_s(buf, L"%.1fs", static_cast<double>(num) / den);
                else
                    buf[0] = L'\0';
            }
            result = buf;
        }
    }

    PropVariantClear(&pv);
    return result;
}

static std::wstring WicQueryRational2(IWICMetadataQueryReader* r,
                                       const wchar_t* q1, const wchar_t* q2,
                                       const wchar_t* mode)
{
    auto v = WicQueryRational(r, q1, mode);
    return v.empty() ? WicQueryRational(r, q2, mode) : v;
}

// GPS koordinat rational dizisini DMS formatında oku; ondalık dereceyi de döndürür.
// Başarılıysa true, bulunamazsa false döner.
// decimal: N/E = pozitif, S/W = negatif
static bool WicReadGPSCoord(IWICMetadataQueryReader* r,
                             const wchar_t* qRef, const wchar_t* qCoord,
                             std::wstring& display, double& decimal)
{
    std::wstring ref = WicQueryStr(r, qRef);
    if (ref.empty()) return false;

    PROPVARIANT pv;
    PropVariantInit(&pv);
    bool result = false;

    if (SUCCEEDED(r->GetMetadataByName(qCoord, &pv)))
    {
        if ((pv.vt == (VT_VECTOR | VT_UI8)) && pv.cauh.cElems >= 3)
        {
            auto rat = [](ULARGE_INTEGER u) -> double {
                return u.HighPart > 0 ? static_cast<double>(u.LowPart) / u.HighPart : 0.0;
            };
            double deg = rat(pv.cauh.pElems[0]);
            double min = rat(pv.cauh.pElems[1]);
            double sec = rat(pv.cauh.pElems[2]);

            wchar_t buf[64];
            swprintf_s(buf, L"%.0f\u00b0%02.0f\u2032%05.2f\u2033%ls",
                       deg, min, sec, ref.c_str());
            display = buf;

            double absVal = deg + min / 60.0 + sec / 3600.0;
            wchar_t refCh = ref.empty() ? L'?' : ref[0];
            decimal = (refCh == L'S' || refCh == L'W') ? -absVal : absVal;
            result = true;
        }
    }
    PropVariantClear(&pv);
    return result;
}

// GPS irtifa oku (ör. "123.4 m")
static std::wstring WicQueryGPSAltitude(IWICMetadataQueryReader* r,
                                         const wchar_t* qRef, const wchar_t* qAlt)
{
    PROPVARIANT pvRef;
    PropVariantInit(&pvRef);
    bool belowSea = false;
    if (SUCCEEDED(r->GetMetadataByName(qRef, &pvRef)))
    {
        if (pvRef.vt == VT_UI1) belowSea = (pvRef.bVal == 1);
        PropVariantClear(&pvRef);
    }

    PROPVARIANT pv;
    PropVariantInit(&pv);
    std::wstring result;

    if (SUCCEEDED(r->GetMetadataByName(qAlt, &pv)) &&
        pv.vt == VT_UI8 && pv.uhVal.HighPart > 0)
    {
        double alt = static_cast<double>(pv.uhVal.LowPart) / pv.uhVal.HighPart;
        wchar_t buf[32];
        swprintf_s(buf, belowSea ? L"%.1f m (below)" : L"%.1f m", alt);
        result = buf;
    }
    PropVariantClear(&pv);
    return result;
}

static void ForBands(UINT h, int threads, const std::function<void(UINT, UINT)>& work)
{
    const UINT bands = static_cast<UINT>((std::max)(1, (std::min)((std::min)(threads, 8), static_cast<int>(h / 256))));
    auto y = [&](UINT i) { return static_cast<UINT>(static_cast<uint64_t>(h) * i / bands); };
    std::vector<std::jthread> workers;
    for (UINT i = 1; i < bands; ++i) workers.emplace_back([&, i] { work(y(i), y(i + 1)); });
    work(0, y(1));
}

// ─── ICC renk profili → sRGB dönüşümü (lcms2) ────────────────────────────────
// Piksel tamponu BGRA düz alfa (premultiply öncesi) olmalıdır.
// Profil adını (Description) döner; dönüşüm uygulanamadıysa sadece adı döner.
static std::wstring ApplyIccProfile(uint8_t* pixels, UINT w, UINT h,
                                     const uint8_t* iccData, size_t iccSize, int threads = 1)
{
    if (!iccData || iccSize == 0 || !pixels) return {};

    cmsHPROFILE src = cmsOpenProfileFromMem(iccData, static_cast<cmsUInt32Number>(iccSize));
    if (!src) return {};

    // Profil açıklama adını oku (önce tr-TR, sonra en-US)
    wchar_t descBuf[256] = {};
    if (cmsGetProfileInfo(src, cmsInfoDescription, "tr", "TR", descBuf, 256) == 0)
        cmsGetProfileInfo(src, cmsInfoDescription, "en", "US", descBuf, 256);
    std::wstring profileName = descBuf;
    // Sonundaki boşlukları temizle
    while (!profileName.empty() && (profileName.back() == L' ' || profileName.back() == L'\0'))
        profileName.pop_back();

    cmsHPROFILE dst = cmsCreate_sRGBProfile();
    if (!dst) { cmsCloseProfile(src); return profileName; }

    // TYPE_BGRA_8: 8bpp BGRA (alpha extra channel, renk kanalları B-G-R)
    cmsHTRANSFORM xform = cmsCreateTransform(
        src, TYPE_BGRA_8,
        dst, TYPE_BGRA_8,
        INTENT_PERCEPTUAL, 0);

    cmsCloseProfile(src);
    cmsCloseProfile(dst);

    if (!xform) return profileName;

    // Most photos are tagged sRGB already; skip a transform that would change nothing
    {
        uint8_t in[125][4], conv[125][4];
        for (int i = 0; i < 125; ++i)
        {
            in[i][0] = static_cast<uint8_t>(i % 5 * 63);
            in[i][1] = static_cast<uint8_t>(i / 5 % 5 * 63);
            in[i][2] = static_cast<uint8_t>(i / 25 * 63);
            in[i][3] = 255;
        }
        cmsDoTransform(xform, in, conv, 125);
        bool same = true;
        for (int i = 0; i < 125 && same; ++i)
            for (int c = 0; c < 3; ++c)
                if (abs(in[i][c] - conv[i][c]) > 1) { same = false; break; }
        if (same) { cmsDeleteTransform(xform); return profileName; }
    }

    ForBands(h, threads, [&](UINT y0, UINT y1)
    {
        uint8_t* p = pixels + static_cast<size_t>(y0) * w * 4;
        cmsDoTransform(xform, p, p, static_cast<cmsUInt32Number>(w) * (y1 - y0));
    });
    cmsDeleteTransform(xform);

    return profileName;
}

// Straight-alpha pixels as decoded -> sRGB, premultiplied BGRA. Returns the profile's name.
static std::wstring FinishPixels(std::vector<uint8_t>& pixels, UINT w, UINT h, const std::vector<uint8_t>& icc,
                                 bool swapRB, int threads)
{
    const size_t stride = static_cast<size_t>(w) * 4;
    std::wstring name;
    if (!icc.empty())
    {
        if (swapRB) ForBands(h, threads, [&](UINT a, UINT b) { SwapRB(&pixels[a * stride], w, b - a); });
        name = ApplyIccProfile(pixels.data(), w, h, icc.data(), icc.size(), threads);
        swapRB = false;
    }
    ForBands(h, threads, [&](UINT a, UINT b)
    {
        if (swapRB) SwapRBAndPremultiply(&pixels[a * stride], w, b - a);
        else        PremultiplyBGRA(&pixels[a * stride], w, b - a);
    });
    return name;
}

// Copies rows y0.. of a W x H picture to where an EXIF orientation of 2-8 puts them in dst
static void OrientRows(const uint32_t* src, UINT y0, UINT rows, UINT W, UINT H, UINT16 orientation, uint32_t* dst)
{
    const bool sideways   = orientation >= 5;
    const bool mirrorX    = orientation == 2 || orientation == 3 || orientation == 7 || orientation == 8;
    const bool mirrorY    = orientation == 3 || orientation == 4 || orientation == 6 || orientation == 7;
    const ptrdiff_t perX  = (mirrorX ? -1 : 1) * (sideways ? ptrdiff_t(H) : 1);
    const ptrdiff_t perY  = (mirrorY ? -1 : 1) * (sideways ? 1 : ptrdiff_t(W));
    const ptrdiff_t start = (mirrorX ? -perX * ptrdiff_t(W - 1) : 0) + (mirrorY ? -perY * ptrdiff_t(H - 1) : 0);
    constexpr UINT kBlock = 32;
    for (UINT by = 0; by < rows; by += kBlock)
        for (UINT x = 0; x < W; ++x)
        {
            const uint32_t* s = src + size_t(by) * W + x;
            uint32_t*       d = dst + start + ptrdiff_t(x) * perX + ptrdiff_t(y0 + by) * perY;
            for (UINT y = by; y < (std::min)(by + kBlock, rows); ++y, s += W, d += perY) *d = *s;
        }
}

static void OrientPixels(std::vector<uint8_t>& pixels, UINT& w, UINT& h, UINT16 orientation, int threads)
{
    if (orientation < 2 || orientation > 8) return;
    std::vector<uint8_t> turned(pixels.size());
    const auto* src = reinterpret_cast<const uint32_t*>(pixels.data());
    auto*       dst = reinterpret_cast<uint32_t*>(turned.data());
    ForBands(h, threads, [&](UINT a, UINT b) { OrientRows(src + size_t(a) * w, a, b - a, w, h, orientation, dst); });
    if (orientation >= 5) std::swap(w, h);
    pixels.swap(turned);
}

// Opaque BGRA straight from libjpeg-turbo, much faster than Windows' decoder. With minW/minH set it may return
// a 1/2, 1/4 or 1/8 picture that is still twice that large. False leaves the file to Windows: CMYK, damaged data.
// No C++ object may be created after setjmp: an error jumps past its destructor.
static bool DecodeJpegPixels(const std::vector<uint8_t>& file, UINT minW, UINT minH,
                             std::vector<uint8_t>& pixels, UINT& w, UINT& h, UINT16 orientation = 1)
{
    struct JpegError
    {
        jpeg_error_mgr base;
        jmp_buf        jump;
    };
    constexpr UINT         kRows = 32;
    std::vector<uint8_t>   strip;
    const bool             turn = orientation >= 2 && orientation <= 8;
    jpeg_decompress_struct c{};
    JpegError              e{};
    c.err = jpeg_std_error(&e.base);
    e.base.error_exit     = [](j_common_ptr p) { longjmp(reinterpret_cast<JpegError*>(p->err)->jump, 1); };
    e.base.output_message = [](j_common_ptr) {};
#pragma warning(suppress: 4611)
    if (setjmp(e.jump))
    {
        jpeg_destroy_decompress(&c);
        pixels.clear();
        return false;
    }
    jpeg_create_decompress(&c);
    jpeg_mem_src(&c, file.data(), static_cast<unsigned long>(file.size()));
    jpeg_read_header(&c, TRUE);
    bool ok = c.num_components == 1 || (c.num_components == 3 && c.jpeg_color_space != JCS_UNKNOWN);
    if (ok)
    {
        c.out_color_space = JCS_EXT_BGRA;
        c.scale_num       = 1;
        c.scale_denom     = 1;
        while (minW && minH && c.scale_denom < 8
               && c.image_width / (c.scale_denom * 4) >= minW && c.image_height / (c.scale_denom * 4) >= minH)
            c.scale_denom *= 2;
        if (c.scale_denom == 8 && c.progressive_mode)
        {
            // A 1/8 picture needs only the first scans of a progressive file, the ones holding block averages
            c.buffered_image     = TRUE;
            c.do_block_smoothing = FALSE;
            jpeg_start_decompress(&c);
            for (int st = 0; st != JPEG_REACHED_EOI;)
            {
                st = jpeg_consume_input(&c);
                bool all = st == JPEG_SCAN_COMPLETED;
                for (int i = 0; all && i < c.num_components; ++i) all = c.coef_bits[i][0] >= 0;
                if (all) break;
            }
            jpeg_start_output(&c, c.input_scan_number);
        }
        else jpeg_start_decompress(&c);

        w = c.output_width;
        h = c.output_height;
        pixels.resize(static_cast<size_t>(w) * h * 4);
        if (turn) strip.resize(static_cast<size_t>(w) * kRows * 4);
        while (c.output_scanline < h)
        {
            const UINT top = c.output_scanline, count = (std::min)(kRows, h - top);
            uint8_t*   to  = turn ? strip.data() : pixels.data() + static_cast<size_t>(top) * w * 4;
            JSAMPROW   rows[kRows];
            for (UINT i = 0; i < count; ++i) rows[i] = to + static_cast<size_t>(i) * w * 4;
            while (c.output_scanline < top + count)
                jpeg_read_scanlines(&c, rows + (c.output_scanline - top), top + count - c.output_scanline);
            if (turn) OrientRows(reinterpret_cast<const uint32_t*>(to), top, count, w, h, orientation,
                                 reinterpret_cast<uint32_t*>(pixels.data()));
        }
        if (turn && orientation >= 5) std::swap(w, h);
        ok = e.base.num_warnings == 0;
    }
    jpeg_destroy_decompress(&c);
    if (!ok) pixels.clear();
    return ok;
}

// ─── Ham EXIF (TIFF-IFD) ayrıştırıcı ─────────────────────────────────────────
// HEIC ve AVIF dosyalarından elde edilen ham EXIF byte dizisini ayrıştırır.
// Baş kısmındaki "Exif\0\0" veya HEIC 4-byte ISO offset ön eki varsa atlanır.
static void ParseRawExif(const uint8_t* data, size_t size, DecodeOutput& out)
{
    // "Exif\0\0" ön ekini atla (JPEG APP1 payload formatı)
    if (size >= 6 && memcmp(data, "Exif\0\0", 6) == 0)
    {
        data += 6;
        size -= 6;
    }
    // HEIC/libheif EXIF item formatı (ISO 14496-12 ExifDataBlock):
    // İlk 4 byte big-endian uint32 = 4-byte alanının hemen ardından TIFF header'a olan offset.
    // Örn. iPhone HEIC: offset=6 → 4 byte + "Exif\0\0" (6 byte) + TIFF verisi.
    else if (size >= 4)
    {
        uint32_t off4 = (uint32_t(data[0]) << 24) | (uint32_t(data[1]) << 16) |
                        (uint32_t(data[2]) << 8)  |  uint32_t(data[3]);
        size_t tiffStart = static_cast<size_t>(4) + off4;
        if (tiffStart + 4 <= size)
        {
            const uint8_t* t = data + tiffStart;
            if ((t[0] == 'I' && t[1] == 'I') || (t[0] == 'M' && t[1] == 'M'))
            {
                data  = t;
                size -= tiffStart;
            }
        }
    }
    if (size < 8) return;

    // Byte sırası: II = little-endian, MM = big-endian
    const bool le = (data[0] == 'I' && data[1] == 'I');
    if (!le && !(data[0] == 'M' && data[1] == 'M')) return;

    auto r16 = [&](size_t o) -> uint16_t {
        if (o + 2 > size) return 0;
        return le ? static_cast<uint16_t>(uint32_t(data[o]) | uint32_t(data[o+1]) << 8)
                  : static_cast<uint16_t>(uint32_t(data[o]) << 8 | uint32_t(data[o+1]));
    };
    auto r32 = [&](size_t o) -> uint32_t {
        if (o + 4 > size) return 0;
        return le ? (uint32_t(data[o]) | uint32_t(data[o+1])<<8 | uint32_t(data[o+2])<<16 | uint32_t(data[o+3])<<24)
                  : (uint32_t(data[o])<<24 | uint32_t(data[o+1])<<16 | uint32_t(data[o+2])<<8 | uint32_t(data[o+3]));
    };

    if (r16(2) != 42) return;  // TIFF magic
    uint32_t ifd0 = r32(4);

    // TIFF veri tipi → byte boyutu (indis = tip numarası)
    static const uint8_t kTypeSz[13] = {0,1,1,2,4,8,1,1,2,4,8,4,8};

    // IFD'yi ayrıştır; her kayıt için cb(tag, type, count, resolvedDataOffset) çağrılır.
    // resolvedDataOffset: değer <= 4 byte ise inline konumu, aksi hâlde işaret ettiği konum.
    auto parseIFD = [&](uint32_t ifdOff, auto cb)
    {
        if (ifdOff + 2 > size) return;
        uint16_t n = r16(ifdOff);
        for (uint16_t i = 0; i < n; ++i)
        {
            uint32_t e = ifdOff + 2 + i * 12;
            if (e + 12 > size) break;
            uint16_t tag  = r16(e);
            uint16_t type = r16(e + 2);
            uint32_t cnt  = r32(e + 4);
            uint32_t bsz  = (type < 13) ? uint32_t(kTypeSz[type]) * cnt : cnt;
            uint32_t doff = (bsz <= 4) ? (e + 8) : r32(e + 8);
            if (doff + bsz > uint32_t(size)) continue;
            cb(tag, type, cnt, doff);
        }
    };

    // ASCII string okuyucu
    auto readAscii = [&](uint32_t off, uint32_t cnt) -> std::wstring {
        std::wstring s;
        for (uint32_t i = 0; i < cnt && off + i < size; ++i)
        {
            char c = static_cast<char>(data[off + i]);
            if (!c) break;
            s += static_cast<wchar_t>(static_cast<unsigned char>(c));
        }
        while (!s.empty() && s.back() == L' ') s.pop_back();
        return s;
    };

    // RATIONAL okuyucu (unsigned)
    auto readRat = [&](uint32_t off) -> double {
        uint32_t num = r32(off), den = r32(off + 4);
        return den > 0 ? double(num) / den : 0.0;
    };

    // GPS DMS → görüntü metni
    auto gpsDMS = [&](double absVal, wchar_t ref) -> std::wstring {
        int    deg  = int(absVal);
        double minD = (absVal - deg) * 60.0;
        int    minI = int(minD);
        double sec  = (minD - minI) * 60.0;
        wchar_t buf[64];
        swprintf_s(buf, L"%d\u00b0%02d\u2032%05.2f\u2033%c", deg, minI, sec, ref);
        return buf;
    };

    uint32_t exifIFDOff = 0, gpsIFDOff = 0;

    // ── IFD0 ─────────────────────────────────────────────────────────────────
    parseIFD(ifd0, [&](uint16_t tag, uint16_t type, uint32_t cnt, uint32_t off)
    {
        switch (tag)
        {
        case 0x010F:  // Make
            if (type == 2 && out.cameraMake.empty())
                out.cameraMake = readAscii(off, cnt);
            break;
        case 0x0110:  // Model
            if (type == 2 && out.cameraModel.empty())
                out.cameraModel = readAscii(off, cnt);
            break;
        case 0x0132:  // DateTime (modification) — DateTimeOriginal ile üzerine yazılacak
            if (type == 2 && out.dateTaken.empty())
                out.dateTaken = readAscii(off, cnt);
            break;
        case 0x8769:  // ExifIFD offset
            if (type == 4) exifIFDOff = r32(off);
            break;
        case 0x8825:  // GPS IFD offset
            if (type == 4) gpsIFDOff = r32(off);
            break;
        }
    });

    // ── ExifIFD ───────────────────────────────────────────────────────────────
    if (exifIFDOff > 0)
    {
        parseIFD(exifIFDOff, [&](uint16_t tag, uint16_t type, uint32_t cnt, uint32_t off)
        {
            switch (tag)
            {
            case 0x9003:  // DateTimeOriginal
                if (type == 2)
                    out.dateTaken = readAscii(off, cnt);
                break;
            case 0x829D:  // FNumber (diyafram)
                if (type == 5 && out.aperture.empty())
                {
                    double v = readRat(off);
                    if (v > 0.0) {
                        wchar_t buf[32];
                        swprintf_s(buf, L"f/%.1f", v);
                        out.aperture = buf;
                    }
                }
                break;
            case 0x829A:  // ExposureTime (enstantane)
                if (type == 5 && out.shutterSpeed.empty())
                {
                    uint32_t num = r32(off), den = r32(off + 4);
                    if (den > 0) {
                        wchar_t buf[32];
                        if (num > 0 && den > num)
                            swprintf_s(buf, L"1/%us",  den / num);
                        else if (num > 0)
                            swprintf_s(buf, L"%.1fs", double(num) / den);
                        else
                            buf[0] = L'\0';
                        if (buf[0]) out.shutterSpeed = buf;
                    }
                }
                break;
            case 0x8827:  // ISOSpeedRatings
                if (out.iso.empty())
                {
                    wchar_t buf[16];
                    if      (type == 3) { swprintf_s(buf, L"%u",  uint32_t(r16(off)));  out.iso = buf; }
                    else if (type == 4) { swprintf_s(buf, L"%u",  r32(off));             out.iso = buf; }
                }
                break;
            }
        });
    }

    // ── GPS IFD ───────────────────────────────────────────────────────────────
    if (gpsIFDOff > 0)
    {
        char     latRef = 0, lonRef = 0;
        uint32_t latOff = 0, lonOff = 0, latCnt = 0, lonCnt = 0;
        uint8_t  altRef = 0;
        uint32_t altOff = 0;
        bool     hasAlt = false;

        parseIFD(gpsIFDOff, [&](uint16_t tag, uint16_t type, uint32_t cnt, uint32_t off)
        {
            switch (tag)
            {
            case 0x0001:  // GPSLatitudeRef
                if (type == 2 && off < size) latRef = static_cast<char>(data[off]);
                break;
            case 0x0002:  // GPSLatitude
                if (type == 5 && cnt >= 3) { latOff = off; latCnt = cnt; }
                break;
            case 0x0003:  // GPSLongitudeRef
                if (type == 2 && off < size) lonRef = static_cast<char>(data[off]);
                break;
            case 0x0004:  // GPSLongitude
                if (type == 5 && cnt >= 3) { lonOff = off; lonCnt = cnt; }
                break;
            case 0x0005:  // GPSAltitudeRef
                if (type == 1) altRef = data[off];
                break;
            case 0x0006:  // GPSAltitude
                if (type == 5) { altOff = off; hasAlt = true; }
                break;
            }
            (void)cnt;
        });

        if (latRef && latOff > 0)
        {
            double val = readRat(latOff) + readRat(latOff+8)/60.0 + readRat(latOff+16)/3600.0;
            out.gpsLatitude  = gpsDMS(val, static_cast<wchar_t>(latRef));
            out.gpsLatDecimal = (latRef == 'S') ? -val : val;
        }
        if (lonRef && lonOff > 0)
        {
            double val = readRat(lonOff) + readRat(lonOff+8)/60.0 + readRat(lonOff+16)/3600.0;
            out.gpsLongitude = gpsDMS(val, static_cast<wchar_t>(lonRef));
            out.gpsLonDecimal = (lonRef == 'W') ? -val : val;
        }
        if (!out.gpsLatitude.empty() && !out.gpsLongitude.empty())
            out.hasGpsDecimal = true;

        if (hasAlt && altOff > 0)
        {
            double alt = readRat(altOff);
            wchar_t buf[32];
            swprintf_s(buf, (altRef == 1) ? L"%.1f m (below)" : L"%.1f m", alt);
            out.gpsAltitude = buf;
        }
    }
}

// ─── ICC profil adı yardımcısı ────────────────────────────────────────────────
// Ham ICC baytlarından profil açıklama adını döndürür; piksellere dokunmaz.
static std::wstring IccProfileName(const uint8_t* iccData, size_t iccSize)
{
    if (!iccData || iccSize == 0) return {};
    cmsHPROFILE prof = cmsOpenProfileFromMem(iccData, static_cast<cmsUInt32Number>(iccSize));
    if (!prof) return {};
    wchar_t descBuf[256] = {};
    if (cmsGetProfileInfo(prof, cmsInfoDescription, "tr", "TR", descBuf, 256) == 0)
        cmsGetProfileInfo(prof, cmsInfoDescription, "en", "US", descBuf, 256);
    std::wstring name = descBuf;
    while (!name.empty() && (name.back() == L' ' || name.back() == L'\0'))
        name.pop_back();
    cmsCloseProfile(prof);
    return name;
}

// EXIF Orientation (1-8) → WICBitmapTransformOptions
static WICBitmapTransformOptions ExifOrientationToTransform(UINT16 o)
{
    switch (o)
    {
    case 2: return WICBitmapTransformFlipHorizontal;
    case 3: return WICBitmapTransformRotate180;
    case 4: return WICBitmapTransformFlipVertical;
    case 5: return static_cast<WICBitmapTransformOptions>(
                WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal);
    case 6: return WICBitmapTransformRotate90;
    case 7: return static_cast<WICBitmapTransformOptions>(
                WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal);
    case 8: return WICBitmapTransformRotate270;
    default: return WICBitmapTransformRotate0;
    }
}

// Orientation: JPEG → /app1/ifd/..., TIFF/PNG → /ifd/...; yoksa 1
static UINT16 WicReadOrientation(IWICMetadataQueryReader* mqr)
{
    UINT16 orientation = 1;
    PROPVARIANT pvO;
    PropVariantInit(&pvO);
    bool gotOri = SUCCEEDED(mqr->GetMetadataByName(L"/app1/ifd/{ushort=274}", &pvO));
    if (!gotOri)
    {
        PropVariantClear(&pvO);
        PropVariantInit(&pvO);
        gotOri = SUCCEEDED(mqr->GetMetadataByName(L"/ifd/{ushort=274}", &pvO));
    }
    if (gotOri)
    {
        if      (pvO.vt == VT_UI2) orientation = pvO.uiVal;
        else if (pvO.vt == VT_UI4) orientation = static_cast<UINT16>(pvO.ulVal);
    }
    PropVariantClear(&pvO);
    return orientation;
}

// ─── WIC frame metadata okuyucu ──────────────────────────────────────────────
// EXIF, GPS ve ICC profil bilgilerini frame'den okur; piksellere dokunmaz.
// orientation: EXIF yönelim değeri (1-8); iccDataOut: piksel dönüşümü için ham ICC baytları.
static int ResolveDecodeThreads(int maxThreads)
{
    if (maxThreads > 0) return maxThreads;
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors > 0 ? static_cast<int>(si.dwNumberOfProcessors) : 1;
}

static std::vector<uint8_t> ExtractExifTiff(const std::wstring& srcPath);

// WIC does not expose a PNG's eXIf chunk under the paths WicReadFrameMeta asks for
static void ReadPngExif(const std::wstring& path, DecodeOutput& out)
{
    const auto dot = path.rfind(L'.');
    if (dot == std::wstring::npos || _wcsicmp(path.c_str() + dot, L".png") != 0) return;
    const auto exif = ExtractExifTiff(path);
    if (!exif.empty()) ParseRawExif(exif.data(), exif.size(), out);
}

static std::vector<BYTE> WicReadIccProfile(IWICImagingFactory* wic, IWICBitmapFrameDecode* frame, std::wstring& name)
{
    std::vector<BYTE> icc;
    UINT count = 0;
    if (FAILED(frame->GetColorContexts(0, nullptr, &count)) || count == 0) return icc;

    // GetColorContexts fills contexts the caller created, it does not create them
    std::vector<IWICColorContext*> ctx((std::min)(count, 8u), nullptr);
    bool ok = true;
    for (auto& c : ctx) ok = ok && SUCCEEDED(wic->CreateColorContext(&c));
    ok = ok && SUCCEEDED(frame->GetColorContexts(static_cast<UINT>(ctx.size()), ctx.data(), &count));
    for (auto* c : ctx)
    {
        if (!c) continue;
        WICColorContextType type = WICColorContextUninitialized;
        if (ok && icc.empty() && SUCCEEDED(c->GetType(&type)))
        {
            UINT size = 0, exifSpace = 0;
            if (type == WICColorContextProfile && SUCCEEDED(c->GetProfileBytes(0, nullptr, &size)) && size > 0)
            {
                icc.resize(size);
                if (SUCCEEDED(c->GetProfileBytes(size, icc.data(), &size))) name = IccProfileName(icc.data(), icc.size());
                else icc.clear();
            }
            else if (type == WICColorContextExifColorSpace && SUCCEEDED(c->GetExifColorSpace(&exifSpace)))
            {
                if (exifSpace == 1)          name = L"sRGB";
                else if (exifSpace == 65535) name = L"Uncalibrated";
            }
        }
        c->Release();
    }
    return icc;
}

static void WicReadFrameMeta(IWICImagingFactory* wic, IWICBitmapFrameDecode* frame, DecodeOutput& out,
                              UINT16& orientation, std::vector<BYTE>& iccDataOut)
{
    orientation = 1;

    IWICMetadataQueryReader* mqr = nullptr;
    if (SUCCEEDED(frame->GetMetadataQueryReader(&mqr)) && mqr)
    {
        orientation = WicReadOrientation(mqr);

        // Make/model/date: JPEG = /app1/ifd/..., TIFF = /ifd/... (PNG eXIf de aynı)
        out.cameraMake   = WicQueryStr2(mqr, L"/app1/ifd/{ushort=271}",        L"/ifd/{ushort=271}");
        out.cameraModel  = WicQueryStr2(mqr, L"/app1/ifd/{ushort=272}",        L"/ifd/{ushort=272}");
        out.dateTaken    = WicQueryStr2(mqr, L"/app1/ifd/exif/{ushort=36867}", L"/ifd/exif/{ushort=36867}");
        out.aperture     = WicQueryRational2(mqr, L"/app1/ifd/exif/{ushort=33437}", L"/ifd/exif/{ushort=33437}", L"aperture");
        out.shutterSpeed = WicQueryRational2(mqr, L"/app1/ifd/exif/{ushort=33434}", L"/ifd/exif/{ushort=33434}", L"shutter");

        // ISO
        auto readIso = [&](const wchar_t* q)
        {
            PROPVARIANT pvIso;
            PropVariantInit(&pvIso);
            if (SUCCEEDED(mqr->GetMetadataByName(q, &pvIso)))
            {
                wchar_t buf[16];
                if      (pvIso.vt == VT_UI2) { swprintf_s(buf, L"%u",  static_cast<unsigned>(pvIso.uiVal)); out.iso = buf; }
                else if (pvIso.vt == VT_UI4) { swprintf_s(buf, L"%lu", pvIso.ulVal);                         out.iso = buf; }
                PropVariantClear(&pvIso);
            }
        };
        readIso(L"/app1/ifd/exif/{ushort=34855}");
        if (out.iso.empty()) readIso(L"/ifd/exif/{ushort=34855}");

        // GPS koordinatları — JPEG: /app1/ifd/gps/..., TIFF/PNG: /ifd/gps/...
        double latDec = 0.0, lonDec = 0.0;
        bool hasLat = WicReadGPSCoord(mqr,
            L"/app1/ifd/gps/{ushort=1}", L"/app1/ifd/gps/{ushort=2}",
            out.gpsLatitude, latDec);
        if (!hasLat)
            hasLat = WicReadGPSCoord(mqr,
                L"/ifd/gps/{ushort=1}", L"/ifd/gps/{ushort=2}",
                out.gpsLatitude, latDec);

        bool hasLon = WicReadGPSCoord(mqr,
            L"/app1/ifd/gps/{ushort=3}", L"/app1/ifd/gps/{ushort=4}",
            out.gpsLongitude, lonDec);
        if (!hasLon)
            hasLon = WicReadGPSCoord(mqr,
                L"/ifd/gps/{ushort=3}", L"/ifd/gps/{ushort=4}",
                out.gpsLongitude, lonDec);

        if (hasLat && hasLon)
        {
            out.hasGpsDecimal = true;
            out.gpsLatDecimal = latDec;
            out.gpsLonDecimal = lonDec;
        }

        out.gpsAltitude = WicQueryGPSAltitude(mqr,
            L"/app1/ifd/gps/{ushort=5}", L"/app1/ifd/gps/{ushort=6}");
        if (out.gpsAltitude.empty())
            out.gpsAltitude = WicQueryGPSAltitude(mqr,
                L"/ifd/gps/{ushort=5}", L"/ifd/gps/{ushort=6}");

        mqr->Release();
    }

    iccDataOut = WicReadIccProfile(wic, frame, out.iccProfileName);
}

static bool DecodeWithWIC(const std::wstring& path, DecodeOutput& out, int maxThreads)
{
    IWICImagingFactory* wic = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))))
        return false;

    IWICBitmapDecoder* decoder = nullptr;
    HRESULT hr = wic->CreateDecoderFromFilename(
        path.c_str(), nullptr, GENERIC_READ,
        WICDecodeMetadataCacheOnDemand,  // OnLoad rejects the whole file when any EXIF tag is malformed
        &decoder);
    if (FAILED(hr)) { wic->Release(); return false; }

    GUID container{};
    decoder->GetContainerFormat(&container);
    IWICBitmapFrameDecode* frame = nullptr;
    hr = decoder->GetFrame(0, &frame);
    decoder->Release();
    if (FAILED(hr)) { wic->Release(); return false; }

    // EXIF metadata + ICC profili
    UINT16 orientation = 1;
    std::vector<BYTE> wicIccData;
    WicReadFrameMeta(wic, frame, out, orientation, wicIccData);
    ReadPngExif(path, out);

    const int threads = ResolveDecodeThreads(maxThreads);
    if (container != GUID_ContainerFormatJpeg
        || !DecodeJpegPixels(ReadFileBytes(path), 0, 0, out.pixels, out.width, out.height, orientation))
    {
        // 32bppBGRA (düz alfa) — ICC uygulandıktan sonra manuel premultiply
        IWICFormatConverter* converter = nullptr;
        hr = wic->CreateFormatConverter(&converter);
        if (SUCCEEDED(hr))
            hr = converter->Initialize(frame, GUID_WICPixelFormat32bppBGRA,
                                       WICBitmapDitherTypeNone, nullptr, 0.0f,
                                       WICBitmapPaletteTypeMedianCut);
        if (SUCCEEDED(hr)) hr = converter->GetSize(&out.width, &out.height);
        if (SUCCEEDED(hr))
        {
            const UINT stride = out.width * 4;
            out.pixels.resize(static_cast<size_t>(stride) * out.height);
            hr = converter->CopyPixels(nullptr, stride, static_cast<UINT>(out.pixels.size()), out.pixels.data());
        }
        if (FAILED(hr)) out.pixels.clear();
        if (converter) converter->Release();
        if (!out.pixels.empty()) OrientPixels(out.pixels, out.width, out.height, orientation, threads);
    }
    frame->Release();
    wic->Release();
    if (out.pixels.empty()) return false;

    // out.iccProfileName WicReadFrameMeta tarafından zaten set edildi.
    FinishPixels(out.pixels, out.width, out.height, wicIccData, false, threads);
    return true;
}

// ─── Animated GIF ────────────────────────────────────────────────────────────

static UINT WicQueryUInt(IWICMetadataQueryReader* r, const wchar_t* q)
{
    if (!r) return 0;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    UINT v = 0;
    if (SUCCEEDED(r->GetMetadataByName(q, &pv)))
    {
        if (pv.vt == VT_UI1)      v = pv.bVal;
        else if (pv.vt == VT_UI2) v = pv.uiVal;
    }
    PropVariantClear(&pv);
    return v;
}

// n x n pixels become one; edge blocks are averaged over the pixels they really have.
static void BoxShrink(const std::vector<uint8_t>& src, UINT w, UINT h, UINT n, AnimFrame& dst)
{
    dst.width  = (w + n - 1) / n;
    dst.height = (h + n - 1) / n;
    dst.pixels.resize(static_cast<size_t>(dst.width) * dst.height * 4);
    for (UINT y = 0; y < dst.height; ++y)
        for (UINT x = 0; x < dst.width; ++x)
        {
            const UINT x1 = (std::min)(w, (x + 1) * n), y1 = (std::min)(h, (y + 1) * n);
            UINT sum[4] = {}, count = 0;
            for (UINT sy = y * n; sy < y1; ++sy)
                for (UINT sx = x * n; sx < x1; ++sx, ++count)
                    for (int c = 0; c < 4; ++c)
                        sum[c] += src[(static_cast<size_t>(sy) * w + sx) * 4 + c];
            for (int c = 0; c < 4; ++c)
                dst.pixels[(static_cast<size_t>(y) * dst.width + x) * 4 + c] = static_cast<uint8_t>((sum[c] + count / 2) / count);
        }
}

// WIC returns each GIF frame as stored: a patch with an offset. This draws them onto the full canvas.
// False for a single image; the caller then takes the still path.
static bool DecodeAnimatedGif(const std::wstring& path, DecodeOutput& out)
{
    constexpr uint64_t kMaxFrameBytes = 512ull << 20;  // all frames together, longer animations are scaled down
    constexpr uint64_t kMaxWork = 1500ull * 1000 * 1000;  // pixels touched, about 10 s; a tiny file can ask for hours

    IWICImagingFactory* wic = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))))
        return false;
    UINT count = 0;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))
        || FAILED(decoder->GetFrameCount(&count)) || count < 2)
    {
        if (decoder) decoder->Release();
        wic->Release();
        return false;
    }

    UINT canvasW = 0, canvasH = 0, shrink = 1;
    {
        IWICMetadataQueryReader* meta = nullptr;
        if (SUCCEEDED(decoder->GetMetadataQueryReader(&meta)))
        {
            canvasW = WicQueryUInt(meta, L"/logscrdesc/Width");
            canvasH = WicQueryUInt(meta, L"/logscrdesc/Height");
            meta->Release();
        }
    }

    std::vector<AnimFrame> frames;
    std::vector<uint8_t> canvas, before, patch;
    uint64_t work = 0;
    for (UINT i = 0; i < count; ++i)
    {
        IWICBitmapFrameDecode* frame = nullptr;
        if (FAILED(decoder->GetFrame(i, &frame))) break;

        UINT left = 0, top = 0, delay = 0, disposal = 0;
        IWICMetadataQueryReader* meta = nullptr;
        if (SUCCEEDED(frame->GetMetadataQueryReader(&meta)))
        {
            left     = WicQueryUInt(meta, L"/imgdesc/Left");
            top      = WicQueryUInt(meta, L"/imgdesc/Top");
            delay    = WicQueryUInt(meta, L"/grctlext/Delay");
            disposal = WicQueryUInt(meta, L"/grctlext/Disposal");
            meta->Release();
        }

        UINT w = 0, h = 0;
        IWICFormatConverter* conv = nullptr;
        HRESULT hr = frame->GetSize(&w, &h);
        if (SUCCEEDED(hr) && i == 0)
        {
            canvasW = (std::max)(canvasW, left + w);
            canvasH = (std::max)(canvasH, top + h);
            const uint64_t canvasBytes = static_cast<uint64_t>(canvasW) * canvasH * 4;
            if (canvasBytes == 0 || canvasBytes > kMaxFrameBytes || canvasBytes / 4 * count > kMaxWork) hr = E_FAIL;
            else
            {
                while (static_cast<uint64_t>((canvasW + shrink - 1) / shrink) * ((canvasH + shrink - 1) / shrink) * 4 * count
                           > kMaxFrameBytes
                       && (shrink < canvasW || shrink < canvasH))
                    ++shrink;
                canvas.assign(static_cast<size_t>(canvasBytes), 0);
            }
        }
        work += static_cast<uint64_t>(w) * h;
        if (SUCCEEDED(hr) && (static_cast<uint64_t>(w) * h * 4 > kMaxFrameBytes || work > kMaxWork)) hr = E_FAIL;
        if (SUCCEEDED(hr)) hr = wic->CreateFormatConverter(&conv);
        if (SUCCEEDED(hr))
            hr = conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                  WICBitmapPaletteTypeCustom);
        if (SUCCEEDED(hr))
        {
            patch.resize(static_cast<size_t>(w) * h * 4);
            hr = conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(patch.size()), patch.data());
        }
        if (conv) conv->Release();
        frame->Release();
        if (FAILED(hr)) break;  // a damaged tail still leaves the frames before it

        if (disposal == 3) before = canvas;
        const UINT x1 = (std::min)(canvasW, left + w), y1 = (std::min)(canvasH, top + h);
        for (UINT y = top; y < y1; ++y)
            for (UINT x = left; x < x1; ++x)
            {
                const uint8_t* s = &patch[(static_cast<size_t>(y - top) * w + (x - left)) * 4];
                if (s[3]) memcpy(&canvas[(static_cast<size_t>(y) * canvasW + x) * 4], s, 4);
            }

        AnimFrame f;
        f.durationMs = delay > 1 ? static_cast<int>(delay * 10) : 100;  // browsers play 0 and 10 ms as 100 ms
        if (shrink > 1) BoxShrink(canvas, canvasW, canvasH, shrink, f);
        else
        {
            f.width  = canvasW;
            f.height = canvasH;
            f.pixels = canvas;
        }
        frames.push_back(std::move(f));

        if (disposal == 3) canvas.swap(before);
        else if (disposal == 2 && left < x1)
            for (UINT y = top; y < y1; ++y)
                memset(&canvas[(static_cast<size_t>(y) * canvasW + left) * 4], 0, static_cast<size_t>(x1 - left) * 4);
    }
    decoder->Release();
    wic->Release();
    if (frames.size() < 2) return false;

    out.width  = canvasW;
    out.height = canvasH;
    out.frames = std::move(frames);
    return true;
}

// ─── WebP decoder (libwebp) ───────────────────────────────────────────────────

static bool DecodeWebP(const std::wstring& path, DecodeOutput& out, int maxThreads)
{
    auto data = ReadFileBytes(path);
    if (data.empty()) return false;

    // ICC + EXIF chunk'larını çıkar (WebPDemux ile)
    std::vector<uint8_t> webpIccData;
    {
        WebPData rawData = { data.data(), data.size() };
        WebPDemuxer* dmx = WebPDemux(&rawData);
        if (dmx)
        {
            WebPChunkIterator chunkIter;
            if (WebPDemuxGetChunk(dmx, "ICCP", 1, &chunkIter))
            {
                webpIccData.assign(chunkIter.chunk.bytes,
                                   chunkIter.chunk.bytes + chunkIter.chunk.size);
                WebPDemuxReleaseChunkIterator(&chunkIter);
            }
            // EXIF chunk — kameradan gelen WebP fotoğraflarında bulunur (ör. Android/Pixel)
            if (WebPDemuxGetChunk(dmx, "EXIF", 1, &chunkIter))
            {
                ParseRawExif(chunkIter.chunk.bytes, chunkIter.chunk.size, out);
                WebPDemuxReleaseChunkIterator(&chunkIter);
            }
            WebPDemuxDelete(dmx);
        }
    }

    const int threads = ResolveDecodeThreads(maxThreads);
    WebPDecoderConfig cfg;
    if (!WebPInitDecoderConfig(&cfg) || WebPGetFeatures(data.data(), data.size(), &cfg.input) != VP8_STATUS_OK)
        return false;
    if (!cfg.input.has_animation)
    {
        out.width  = static_cast<UINT>(cfg.input.width);
        out.height = static_cast<UINT>(cfg.input.height);
        out.pixels.resize(static_cast<size_t>(out.width) * out.height * 4);
        cfg.options.use_threads       = threads > 1;
        cfg.output.colorspace         = MODE_BGRA;
        cfg.output.is_external_memory = 1;
        cfg.output.u.RGBA = { out.pixels.data(), static_cast<int>(out.width * 4), out.pixels.size() };
        if (WebPDecode(data.data(), data.size(), &cfg) != VP8_STATUS_OK) { out.pixels.clear(); return false; }
        out.iccProfileName = FinishPixels(out.pixels, out.width, out.height, webpIccData, false, threads);
        return true;
    }

    WebPData webpData = { data.data(), data.size() };
    WebPAnimDecoderOptions opts;
    WebPAnimDecoderOptionsInit(&opts);
    opts.color_mode = MODE_BGRA;

    WebPAnimDecoder* dec = WebPAnimDecoderNew(&webpData, &opts);
    if (!dec) return false;

    WebPAnimInfo info;
    if (!WebPAnimDecoderGetInfo(dec, &info))
    {
        WebPAnimDecoderDelete(dec);
        return false;
    }

    // Animated WebP: tüm frame'leri decode et
    int prevTimestamp = 0;
    while (WebPAnimDecoderHasMoreFrames(dec))
    {
        uint8_t* buf = nullptr;
        int timestamp = 0;
        if (!WebPAnimDecoderGetNext(dec, &buf, &timestamp)) break;

        AnimFrame frame;
        frame.width      = info.canvas_width;
        frame.height     = info.canvas_height;
        frame.durationMs = timestamp - prevTimestamp;
        if (frame.durationMs <= 0) frame.durationMs = 100;
        prevTimestamp    = timestamp;

        const size_t sz = static_cast<size_t>(info.canvas_width) * info.canvas_height * 4;
        frame.pixels.assign(buf, buf + sz);  // buf BGRA
        if (!webpIccData.empty())
        {
            auto name = ApplyIccProfile(frame.pixels.data(), frame.width, frame.height,
                                        webpIccData.data(), webpIccData.size());
            if (out.iccProfileName.empty()) out.iccProfileName = std::move(name);
        }
        PremultiplyBGRA(frame.pixels.data(), frame.width, frame.height);
        out.frames.push_back(std::move(frame));
    }

    WebPAnimDecoderDelete(dec);

    out.width  = info.canvas_width;
    out.height = info.canvas_height;
    out.format = L"WebP";
    if (out.frames.size() == 1)
    {
        out.pixels = std::move(out.frames[0].pixels);
        out.frames.clear();
    }
    return !out.pixels.empty() || !out.frames.empty();
}

// ─── HEIF/HEIC decoder ───────────────────────────────────────────────────────
// Karolu (telefon) ve saydam fotoğraflar libheif ile çözülür; tek parça ve 10 bit
// dosyalar Windows HEIF Image Extensions ile. Seçilen yol başarısızsa diğeri denenir.

static bool TryDecodeHEIFWithWIC(const std::wstring& path, DecodeOutput& out)
{
    IWICImagingFactory2* pFactory = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory2, nullptr,
        CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pFactory))))
        return false;

    // HEIF codec kurulu değilse burada WINCODEC_ERR_COMPONENTNOTFOUND döner
    IWICBitmapDecoder* pDecoder = nullptr;
    HRESULT hr = pFactory->CreateDecoderFromFilename(
        path.c_str(), nullptr, GENERIC_READ,
        WICDecodeMetadataCacheOnLoad, &pDecoder);
    if (FAILED(hr)) { pFactory->Release(); return false; }

    IWICBitmapFrameDecode* pFrame = nullptr;
    hr = pDecoder->GetFrame(0, &pFrame);
    if (FAILED(hr)) { pDecoder->Release(); pFactory->Release(); return false; }

    // WIC HEIF codec, HEIF container'daki döndürme/çevirme dönüşümlerini
    // otomatik olarak uygular; renk profilini uygulamaz (DecodeHEIF yapar).
    IWICFormatConverter* pConvert = nullptr;
    pFactory->CreateFormatConverter(&pConvert);
    hr = pConvert->Initialize(pFrame, GUID_WICPixelFormat32bppBGRA,
        WICBitmapDitherTypeNone, nullptr, 0.0f, WICBitmapPaletteTypeCustom);
    pFrame->Release();
    if (FAILED(hr))
    {
        pConvert->Release(); pDecoder->Release(); pFactory->Release();
        return false;
    }

    UINT w = 0, h = 0;
    pConvert->GetSize(&w, &h);
    const UINT stride  = w * 4;
    const UINT bufSize = stride * h;
    out.pixels.resize(bufSize);
    hr = pConvert->CopyPixels(nullptr, stride, bufSize, out.pixels.data());

    pConvert->Release();
    pDecoder->Release();
    pFactory->Release();

    if (FAILED(hr)) { out.pixels.clear(); return false; }

    out.width  = w;
    out.height = h;
    out.format = L"HEIC";
    return true;
}

static bool ExtractMetaHEIF(const std::wstring& path, DecodeOutput& out, std::vector<uint8_t>* iccOut = nullptr);

static bool PreferLibheif(const std::wstring& path)
{
    auto data = ReadFileBytes(path);
    if (data.empty()) return false;

    bool prefer = false;
    heif_context* ctx = heif_context_alloc();
    heif_image_handle* handle = nullptr;
    if (heif_context_read_from_memory_without_copy(ctx, data.data(), data.size(), nullptr).code == heif_error_Ok
        && heif_context_get_primary_image_handle(ctx, &handle).code == heif_error_Ok)
    {
        heif_image_tiling tiling{};
        const bool tiled = heif_image_handle_get_image_tiling(handle, 1, &tiling).code == heif_error_Ok
                        && tiling.num_columns * tiling.num_rows > 1;
        // The Windows decoder drops the alpha channel
        prefer = (tiled || heif_image_handle_has_alpha_channel(handle))
              && heif_image_handle_get_luma_bits_per_pixel(handle) == 8;
        heif_image_handle_release(handle);
    }
    heif_context_free(ctx);
    return prefer;
}

static bool DecodeHEIFWithWIC(const std::wstring& path, DecodeOutput& out, int maxThreads)
{
    if (!TryDecodeHEIFWithWIC(path, out)) return false;

    // Pikseller WIC'ten geldi; EXIF/GPS alanlarını hızlı metadata
    // extract ile doldur (~10-20ms, piksel decode yok)
    DecodeOutput metaOnly;
    std::vector<uint8_t> icc;
    if (ExtractMetaHEIF(path, metaOnly, &icc))
    {
        out.dateTaken    = metaOnly.dateTaken;
        out.cameraMake   = metaOnly.cameraMake;
        out.cameraModel  = metaOnly.cameraModel;
        out.aperture     = metaOnly.aperture;
        out.shutterSpeed = metaOnly.shutterSpeed;
        out.iso          = metaOnly.iso;
        out.gpsLatitude  = metaOnly.gpsLatitude;
        out.gpsLongitude = metaOnly.gpsLongitude;
        out.gpsAltitude  = metaOnly.gpsAltitude;
        out.hasGpsDecimal  = metaOnly.hasGpsDecimal;
        out.gpsLatDecimal  = metaOnly.gpsLatDecimal;
        out.gpsLonDecimal  = metaOnly.gpsLonDecimal;
        out.iccProfileName = metaOnly.iccProfileName;
    }
    FinishPixels(out.pixels, out.width, out.height, icc, false, ResolveDecodeThreads(maxThreads));
    return true;
}

static const char* HeifDecoderId(const heif_image_handle* handle, bool gpu)
{
    if (!gpu) return nullptr;
    heif_color_profile_nclx* nclx = nullptr;
    const bool has = heif_image_handle_get_nclx_color_profile(handle, &nclx).code == heif_error_Ok && nclx;
    if (nclx) heif_nclx_color_profile_free(nclx);
    return has ? GpuHevc::kDecoderId : GpuHevc::kDecoderIdNoNclx;
}

static bool DecodeHEIFWithLibheif(const std::wstring& path, DecodeOutput& out, int maxThreads,
                                  bool gpu = false)
{
    auto data = ReadFileBytes(path);
    if (data.empty()) return false;

    heif_context* ctx = heif_context_alloc();

    const int nThreads = ResolveDecodeThreads(maxThreads);
    // Worker threads don't inherit the caller's low priority; 0 keeps tiles on this thread.
    heif_context_set_max_decoding_threads(ctx, nThreads == 1 ? 0 : nThreads);

    // Bellek üzerinden oku (Windows yolu dönüşümü gerekmez)
    heif_error err = heif_context_read_from_memory_without_copy(
        ctx, data.data(), data.size(), nullptr);
    if (err.code != heif_error_Ok)
    {
        heif_context_free(ctx);
        return false;
    }

    heif_image_handle* handle = nullptr;
    err = heif_context_get_primary_image_handle(ctx, &handle);
    if (err.code != heif_error_Ok)
    {
        heif_context_free(ctx);
        return false;
    }

    // ICC profili çıkar
    std::vector<uint8_t> heifIccData;
    {
        heif_color_profile_type cpType = heif_image_handle_get_color_profile_type(handle);
        if (cpType == heif_color_profile_type_rICC || cpType == heif_color_profile_type_prof)
        {
            size_t sz = heif_image_handle_get_raw_color_profile_size(handle);
            if (sz > 0)
            {
                heifIccData.resize(sz);
                heif_image_handle_get_raw_color_profile(handle, heifIccData.data());
            }
        }
    }

    // EXIF bloğu varsa parse et (libheif 4-byte ISO offset header dahil döner; ParseRawExif halleder)
    {
        int nMeta = heif_image_handle_get_number_of_metadata_blocks(handle, "Exif");
        if (nMeta > 0)
        {
            heif_item_id metaId;
            heif_image_handle_get_list_of_metadata_block_IDs(handle, "Exif", &metaId, 1);
            size_t exifSz = heif_image_handle_get_metadata_size(handle, metaId);
            if (exifSz > 0)
            {
                std::vector<uint8_t> exifBuf(exifSz);
                if (heif_image_handle_get_metadata(handle, metaId, exifBuf.data()).code
                    == heif_error_Ok)
                {
                    ParseRawExif(exifBuf.data(), exifSz, out);
                }
            }
        }
    }

    heif_image* img = nullptr;
    // libheif transformasyonları (EXIF yönelimi dahil) otomatik uygular
    heif_decoding_options* opts = heif_decoding_options_alloc();
    opts->decoder_id = HeifDecoderId(handle, gpu);
    err = heif_decode_image(handle, &img, heif_colorspace_RGB, heif_chroma_interleaved_RGBA, opts);
    heif_decoding_options_free(opts);
    if (err.code != heif_error_Ok)
    {
        heif_image_handle_release(handle);
        heif_context_free(ctx);
        return false;
    }

    int stride = 0;
    const uint8_t* src = heif_image_get_plane_readonly(
        img, heif_channel_interleaved, &stride);

    const int w = heif_image_get_width(img,  heif_channel_interleaved);
    const int h = heif_image_get_height(img, heif_channel_interleaved);
    out.width  = static_cast<UINT>(w);
    out.height = static_cast<UINT>(h);
    out.pixels.resize(static_cast<size_t>(w) * h * 4);

    // Stride farklıysa satır satır kopyala
    ForBands(out.height, nThreads, [&](UINT y0, UINT y1)
    {
        for (UINT row = y0; row < y1; ++row)
            memcpy(out.pixels.data() + static_cast<size_t>(row) * w * 4,
                   src              + static_cast<size_t>(row) * stride,
                   static_cast<size_t>(w) * 4);
    });

    heif_image_release(img);
    heif_image_handle_release(handle);
    heif_context_free(ctx);

    out.iccProfileName = FinishPixels(out.pixels, out.width, out.height, heifIccData, true, nThreads);
    out.format = L"HEIC";
    return true;
}

// Averages a few samples per output pixel straight from the YCbCr planes: a filmstrip picture needs
// about 1 in 2000 of the photo's pixels, so converting all of them to RGB first is wasted work.
static bool DecodeHeifThumb(const std::wstring& path, UINT targetH, bool gpu,
                            std::vector<uint8_t>& pixels, UINT& width, UINT& height)
{
    const auto data = ReadFileBytes(path);
    if (data.empty()) return false;
    heif_context* ctx = heif_context_alloc();
    heif_context_set_max_decoding_threads(ctx, 0);
    heif_image_handle* handle = nullptr;
    heif_image*        img    = nullptr;
    std::vector<uint8_t> icc;
    if (heif_context_read_from_memory_without_copy(ctx, data.data(), data.size(), nullptr).code == heif_error_Ok
        && heif_context_get_primary_image_handle(ctx, &handle).code == heif_error_Ok)
    {
        icc.resize(heif_image_handle_get_raw_color_profile_size(handle));
        if (!icc.empty() && heif_image_handle_get_raw_color_profile(handle, icc.data()).code != heif_error_Ok) icc.clear();
        heif_decoding_options* opts = heif_decoding_options_alloc();
        opts->decoder_id = HeifDecoderId(handle, gpu);
        opts->output_image_nclx_profile_passthrough = 1;
        if (heif_decode_image(handle, &img, heif_colorspace_undefined, heif_chroma_undefined, opts).code != heif_error_Ok)
            img = nullptr;
        heif_decoding_options_free(opts);
        heif_image_handle_release(handle);
    }
    heif_context_free(ctx);
    if (!img) return false;

    size_t sy = 0, sb = 0, sr = 0, sa = 0;
    const uint8_t* y  = heif_image_get_plane_readonly2(img, heif_channel_Y,     &sy);
    const uint8_t* cb = heif_image_get_plane_readonly2(img, heif_channel_Cb,    &sb);
    const uint8_t* cr = heif_image_get_plane_readonly2(img, heif_channel_Cr,    &sr);
    const uint8_t* al = heif_image_get_plane_readonly2(img, heif_channel_Alpha, &sa);
    const int w = heif_image_get_width(img, heif_channel_Y), h = heif_image_get_height(img, heif_channel_Y);
    const bool plain = y && cb && cr && w > 1 && h > 1 && heif_image_get_chroma_format(img) == heif_chroma_420
        && heif_image_get_bits_per_pixel_range(img, heif_channel_Y) == 8
        && (!al || (heif_image_get_bits_per_pixel_range(img, heif_channel_Alpha) == 8
                    && heif_image_get_width(img, heif_channel_Alpha) == w && heif_image_get_height(img, heif_channel_Alpha) == h));
    if (!plain) { heif_image_release(img); return false; }

    double kr = 0.299, kbl = 0.114;
    bool   full = true;
    heif_color_profile_nclx* nclx = nullptr;
    if (heif_image_get_nclx_color_profile(img, &nclx).code == heif_error_Ok && nclx)
    {
        full = nclx->full_range_flag;
        if (nclx->matrix_coefficients == heif_matrix_coefficients_ITU_R_BT_709_5) { kr = 0.2126; kbl = 0.0722; }
        if (nclx->matrix_coefficients == heif_matrix_coefficients_ITU_R_BT_2020_2_non_constant_luminance) { kr = 0.2627; kbl = 0.0593; }
        heif_nclx_color_profile_free(nclx);
    }
    const float ys = full ? 1.0f : 255.0f / 219.0f, cs = full ? 1.0f : 255.0f / 224.0f, y0 = full ? 0.0f : 16.0f;
    const float rv = float(2 - 2 * kr) * cs, bu = float(2 - 2 * kbl) * cs;
    const float gu = float((2 - 2 * kbl) * kbl / (1 - kr - kbl)) * cs, gv = float((2 - 2 * kr) * kr / (1 - kr - kbl)) * cs;

    height = (std::min)(targetH, UINT(h));
    width  = (std::max)(1u, UINT(uint64_t(w) * height / h));
    pixels.resize(size_t(width) * height * 4);
    constexpr int kGrid = 6;
    for (UINT ty = 0; ty < height; ++ty)
        for (UINT tx = 0; tx < width; ++tx)
        {
            int Y = 0, U = 0, V = 0, A = 0;
            for (int j = 0; j < kGrid; ++j)
                for (int i = 0; i < kGrid; ++i)
                {
                    const size_t px = size_t((uint64_t(tx) * kGrid * 2 + 2 * i + 1) * w / (uint64_t(width)  * kGrid * 2));
                    const size_t py = size_t((uint64_t(ty) * kGrid * 2 + 2 * j + 1) * h / (uint64_t(height) * kGrid * 2));
                    Y += y[py * sy + px];
                    U += cb[py / 2 * sb + px / 2];
                    V += cr[py / 2 * sr + px / 2];
                    A += al ? al[py * sa + px] : 255;
                }
            constexpr float n = float(kGrid * kGrid);
            const float Yf = (Y / n - y0) * ys, Uf = U / n - 128.0f, Vf = V / n - 128.0f;
            auto clip = [](float v) { return uint8_t((std::max)(0.0f, (std::min)(255.0f, v + 0.5f))); };
            uint8_t* d = &pixels[(size_t(ty) * width + tx) * 4];
            d[0] = clip(Yf + bu * Uf);
            d[1] = clip(Yf - gu * Uf - gv * Vf);
            d[2] = clip(Yf + rv * Vf);
            d[3] = clip(A / n);
        }
    heif_image_release(img);
    if (!icc.empty()) ApplyIccProfile(pixels.data(), width, height, icc.data(), icc.size());
    PremultiplyBGRA(pixels.data(), width, height);
    return true;
}

static bool DecodeHEIF(const std::wstring& path, DecodeOutput& out, int maxThreads)
{
    if (GpuHevc::Ready() && DecodeHEIFWithLibheif(path, out, maxThreads, true)) return true;
    const bool libheifFirst = PreferLibheif(path);
    if (libheifFirst && DecodeHEIFWithLibheif(path, out, maxThreads)) return true;
    if (DecodeHEIFWithWIC(path, out, maxThreads)) return true;
    return !libheifFirst && DecodeHEIFWithLibheif(path, out, maxThreads);
}

// ─── JXL decoder (libjxl) ────────────────────────────────────────────────────

static bool DecodeJXL(const std::wstring& path, DecodeOutput& out, int maxThreads)
{
    auto data = ReadFileBytes(path);
    if (data.empty()) return false;

    const int nJxlThreads = ResolveDecodeThreads(maxThreads);
    void* jxlRunner = nJxlThreads > 1
                          ? JxlThreadParallelRunnerCreate(nullptr, static_cast<size_t>(nJxlThreads))
                          : nullptr;

    JxlDecoder* dec = JxlDecoderCreate(nullptr);
    if (!dec) { if (jxlRunner) JxlThreadParallelRunnerDestroy(jxlRunner); return false; }

    if (jxlRunner)
        JxlDecoderSetParallelRunner(dec, JxlThreadParallelRunner, jxlRunner);

    JxlDecoderSubscribeEvents(dec,
        JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FRAME | JXL_DEC_FULL_IMAGE
        | JXL_DEC_BOX);  // JXL container box'larını oku (EXIF için)
    JxlDecoderSetInput(dec, data.data(), data.size());
    JxlDecoderCloseInput(dec);

    JxlBasicInfo   basicInfo{};
    JxlPixelFormat fmt = { 4, JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0 };  // RGBA

    bool isAnimated      = false;
    bool success         = false;
    int  currentDurMs    = 100;
    std::vector<uint8_t> frameBuf;
    std::vector<uint8_t> jxlIccData;

    // EXIF box okuma — kameradan gelen JXL dosyalarında bulunur
    std::vector<uint8_t> jxlExifBuf;
    bool inExifBox = false;

    for (;;)
    {
        JxlDecoderStatus status = JxlDecoderProcessInput(dec);

        if (status == JXL_DEC_BASIC_INFO)
        {
            if (JxlDecoderGetBasicInfo(dec, &basicInfo) != JXL_DEC_SUCCESS) break;
            isAnimated = (basicInfo.have_animation == JXL_TRUE
                          && basicInfo.animation.tps_numerator > 0);
        }
        else if (status == JXL_DEC_COLOR_ENCODING)
        {
            size_t iccSize = 0;
            if (JxlDecoderGetICCProfileSize(dec, JXL_COLOR_PROFILE_TARGET_DATA, &iccSize)
                    == JXL_DEC_SUCCESS && iccSize > 0)
            {
                jxlIccData.resize(iccSize);
                if (JxlDecoderGetColorAsICCProfile(dec, JXL_COLOR_PROFILE_TARGET_DATA,
                        jxlIccData.data(), iccSize) != JXL_DEC_SUCCESS)
                    jxlIccData.clear();
            }
        }
        else if (status == JXL_DEC_FRAME)
        {
            if (isAnimated)
            {
                JxlFrameHeader fh{};
                if (JxlDecoderGetFrameHeader(dec, &fh) == JXL_DEC_SUCCESS && fh.duration > 0)
                {
                    currentDurMs = static_cast<int>(
                        1000.0 * fh.duration
                        * basicInfo.animation.tps_denominator
                        / basicInfo.animation.tps_numerator);
                    if (currentDurMs <= 0) currentDurMs = 100;
                }
                else
                {
                    currentDurMs = 100;
                }
            }
        }
        else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER)
        {
            if (success && !isAnimated) break;  // still image already decoded; a further frame is not wanted
            size_t bufSize = 0;
            if (JxlDecoderImageOutBufferSize(dec, &fmt, &bufSize) != JXL_DEC_SUCCESS) break;
            frameBuf.resize(bufSize);
            if (JxlDecoderSetImageOutBuffer(dec, &fmt, frameBuf.data(), bufSize)
                != JXL_DEC_SUCCESS) break;
        }
        else if (status == JXL_DEC_FULL_IMAGE)
        {
            if (isAnimated)
            {
                AnimFrame frame;
                frame.width      = basicInfo.xsize;
                frame.height     = basicInfo.ysize;
                frame.durationMs = currentDurMs;
                frame.pixels     = frameBuf;  // copy — frameBuf reused for next frame
                SwapRB(frame.pixels.data(), frame.width, frame.height);
                if (!jxlIccData.empty())
                {
                    auto name = ApplyIccProfile(frame.pixels.data(), frame.width, frame.height,
                                                jxlIccData.data(), jxlIccData.size());
                    if (out.iccProfileName.empty()) out.iccProfileName = std::move(name);
                }
                PremultiplyBGRA(frame.pixels.data(), frame.width, frame.height);
                out.frames.push_back(std::move(frame));
            }
            else if (!success)
            {
                out.width  = basicInfo.xsize;
                out.height = basicInfo.ysize;
                out.pixels = std::move(frameBuf);
                success    = true;
                // keep looping: an "Exif" box written after the codestream is only reached
                // by processing on to JXL_DEC_SUCCESS
            }
        }
        else if (status == JXL_DEC_SUCCESS)
        {
            if (isAnimated && !out.frames.empty())
            {
                out.width  = basicInfo.xsize;
                out.height = basicInfo.ysize;
                success    = true;
            }
            break;
        }
        else if (status == JXL_DEC_BOX)
        {
            // Önceki EXIF box tamamlandı — buffer'ı serbest bırak ve parse et
            if (inExifBox && !jxlExifBuf.empty())
            {
                size_t rem     = JxlDecoderReleaseBoxBuffer(dec);
                size_t written = jxlExifBuf.size() - rem;
                if (written > 0)
                    ParseRawExif(jxlExifBuf.data(), written, out);
                inExifBox = false;
                jxlExifBuf.clear();
            }
            // Yeni box: "Exif" ise buffer hazırla
            JxlBoxType boxType{};
            if (JxlDecoderGetBoxType(dec, boxType, JXL_FALSE) == JXL_DEC_SUCCESS
                && memcmp(boxType, "Exif", 4) == 0)
            {
                jxlExifBuf.resize(256 * 1024);  // 256 KB — kamera EXIF için yeterli
                JxlDecoderSetBoxBuffer(dec, jxlExifBuf.data(), jxlExifBuf.size());
                inExifBox = true;
            }
        }
        else if (status == JXL_DEC_ERROR)
        {
            break;
        }
    }

    // Loop bitmeden tamamlanan son EXIF box (stream aniden biterse)
    if (inExifBox && !jxlExifBuf.empty())
    {
        size_t rem     = JxlDecoderReleaseBoxBuffer(dec);
        size_t written = jxlExifBuf.size() - rem;
        if (written > 0)
            ParseRawExif(jxlExifBuf.data(), written, out);
    }

    JxlDecoderDestroy(dec);
    if (jxlRunner) JxlThreadParallelRunnerDestroy(jxlRunner);

    if (!success) { out.pixels.clear(); out.frames.clear(); return false; }

    if (!isAnimated)
    {
        // Statik JXL: RGBA → BGRA + premultiply
        out.iccProfileName = FinishPixels(out.pixels, out.width, out.height, jxlIccData, true, nJxlThreads);
    }
    return true;
}

// ─── AVIF decoder (libavif) ───────────────────────────────────────────────────

// Yardımcı: avifImage BGRA dönüşümü + DecodeOutput veya AnimFrame'e yaz
// libjxl's own runner starts normal-priority threads; these keep the priority of the background worker calling it
static JxlParallelRetCode RunLikeCaller(void*, void* jxl, JxlParallelRunInit init, JxlParallelRunFunction func,
                                        uint32_t start, uint32_t end)
{
    const uint32_t threads = (std::min)({ 4u, (std::max)(1u, std::thread::hardware_concurrency() / 2), (std::max)(1u, end - start) });
    if (const JxlParallelRetCode rc = init(jxl, threads)) return rc;
    std::atomic<uint32_t> next{start};
    auto work = [&](size_t id) { for (uint32_t i; (i = next++) < end;) func(jxl, i, id); };
    const int priority = GetThreadPriority(GetCurrentThread());
    std::vector<std::thread> helpers;
    for (uint32_t id = 1; id < threads; ++id)
        helpers.emplace_back([&, id]
        {
            SetThreadPriority(GetCurrentThread(), priority);
            work(id);
        });
    work(0);
    for (auto& h : helpers) h.join();
    return 0;
}

// Most JXL files start with the picture at 1/8 size; decoding stops there.
// Losslessly stored pixels have no such stage and are read to the end.
static bool DecodeJxlThumb(const std::wstring& path, UINT targetH,
                           std::vector<uint8_t>& pixels, UINT& width, UINT& height)
{
    const auto data = ReadFileBytes(path);
    if (data.size() < 12) return false;
    if (memcmp(data.data(), "\xFF\x0A", 2) != 0 && memcmp(data.data(), "\0\0\0\x0cJXL \r\n\x87\n", 12) != 0) return false;

    struct Sums
    {
        UINT srcW = 0, srcH = 0, w = 0, h = 0, step = 1;
        std::vector<uint32_t> sum;    // R, G, B, A, count
        std::mutex mutex;

    } s;

    JxlDecoder* dec = JxlDecoderCreate(nullptr);
    if (!dec) return false;
    const JxlPixelFormat fmt = { 4, JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0 };
    std::vector<uint8_t> icc;
    bool done = false;
    if (JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FRAME_PROGRESSION
                                       | JXL_DEC_FULL_IMAGE) == JXL_DEC_SUCCESS
        && JxlDecoderSetProgressiveDetail(dec, kDC) == JXL_DEC_SUCCESS
        && JxlDecoderSetParallelRunner(dec, RunLikeCaller, nullptr) == JXL_DEC_SUCCESS)
    {
        // Given the whole file at once the decoder would not stop at the small picture
        const size_t step = data.size() / 32 + 4096;
        size_t pos = 0, given = 0;
        while (!done)
        {
            const JxlDecoderStatus st = JxlDecoderProcessInput(dec);
            if (st == JXL_DEC_BASIC_INFO)
            {
                JxlBasicInfo info{};
                if (JxlDecoderGetBasicInfo(dec, &info) != JXL_DEC_SUCCESS || !info.xsize || !info.ysize) break;
                s.srcW = info.xsize; s.srcH = info.ysize;
                s.h = (std::min)(targetH, s.srcH);
                s.w = (std::max)(1u, UINT(uint64_t(s.srcW) * s.h / s.srcH));
                if (s.w > 65536) break;
                s.step = (std::max)(1u, (std::min)(3u, (std::min)(s.srcH / s.h, s.srcW / s.w)));
                s.sum.assign(size_t(s.w) * s.h * 5, 0);
            }
            else if (st == JXL_DEC_COLOR_ENCODING)
            {
                size_t n = 0;
                if (JxlDecoderGetICCProfileSize(dec, JXL_COLOR_PROFILE_TARGET_DATA, &n) != JXL_DEC_SUCCESS) continue;
                icc.resize(n);
                if (n && JxlDecoderGetColorAsICCProfile(dec, JXL_COLOR_PROFILE_TARGET_DATA, icc.data(), n) != JXL_DEC_SUCCESS)
                    icc.clear();
            }
            else if (st == JXL_DEC_NEED_IMAGE_OUT_BUFFER)
            {
                auto take = [](void* opaque, size_t x, size_t y, size_t n, const void* px)
                {
                    auto& s = *static_cast<Sums*>(opaque);
                    if (y >= s.srcH || y % s.step) return;
                    const auto* p = static_cast<const uint8_t*>(px);
                    std::lock_guard<std::mutex> lk(s.mutex);
                    uint32_t* row = &s.sum[size_t(uint64_t(y) * s.h / s.srcH) * s.w * 5];
                    for (size_t i = 0; i < n && x + i < s.srcW; i += s.step)
                    {
                        uint32_t* d = row + size_t(uint64_t(x + i) * s.w / s.srcW) * 5;
                        for (int c = 0; c < 4; ++c) d[c] += p[i * 4 + c];
                        ++d[4];
                    }
                };
                if (JxlDecoderSetImageOutCallback(dec, &fmt, take, &s) != JXL_DEC_SUCCESS) break;
            }
            else if (st == JXL_DEC_NEED_MORE_INPUT)
            {
                pos = given - JxlDecoderReleaseInput(dec);
                if (given == data.size()) break;
                given = (std::min)(data.size(), given + step);
                if (JxlDecoderSetInput(dec, &data[pos], given - pos) != JXL_DEC_SUCCESS) break;
                if (given == data.size()) JxlDecoderCloseInput(dec);
            }
            else if (st == JXL_DEC_FRAME_PROGRESSION)
            {
                // Explorer asks for sizes above 1/8, where this stage would only be blurry
                if (s.srcH / (std::max)(size_t(1), JxlDecoderGetIntendedDownsamplingRatio(dec)) < s.h) continue;
                done = JxlDecoderFlushImage(dec) == JXL_DEC_SUCCESS;
                if (!done) std::fill(s.sum.begin(), s.sum.end(), 0u);
            }
            else if (st == JXL_DEC_FULL_IMAGE) done = true;
            else break;
        }
    }
    JxlDecoderDestroy(dec);
    if (!done) return false;

    width = s.w; height = s.h;
    pixels.resize(size_t(width) * height * 4);
    for (size_t i = 0; i < size_t(width) * height; ++i)
    {
        const uint32_t* v = &s.sum[i * 5];
        if (!v[4]) return false;
        const int to[] = { 2, 1, 0, 3 };
        for (int c = 0; c < 4; ++c) pixels[i * 4 + to[c]] = uint8_t((v[c] + v[4] / 2) / v[4]);
    }
    if (!icc.empty()) ApplyIccProfile(pixels.data(), width, height, icc.data(), icc.size());
    PremultiplyBGRA(pixels.data(), width, height);
    return true;
}

// libavif reports the file's rotation and mirroring but leaves applying them to the caller
static void ApplyAvifTransforms(const avifImage* img, std::vector<uint8_t>& pixels, UINT& w, UINT& h)
{
    const int  turns  = img->transformFlags & AVIF_TRANSFORM_IROT ? img->irot.angle & 3 : 0;  // anti-clockwise
    const bool mirror = (img->transformFlags & AVIF_TRANSFORM_IMIR) != 0;
    if (!turns && !mirror) return;
    const UINT ow = turns & 1 ? h : w, oh = turns & 1 ? w : h;
    std::vector<uint8_t> dst(pixels.size());
    for (UINT y = 0; y < oh; ++y)
        for (UINT x = 0; x < ow; ++x)
        {
            const UINT rx = mirror && img->imir.axis == 1 ? ow - 1 - x : x;
            const UINT ry = mirror && img->imir.axis == 0 ? oh - 1 - y : y;
            const UINT sx = turns == 0 ? rx : turns == 1 ? w - 1 - ry : turns == 2 ? w - 1 - rx : ry;
            const UINT sy = turns == 0 ? ry : turns == 1 ? rx : turns == 2 ? h - 1 - ry : h - 1 - rx;
            memcpy(&dst[(size_t(y) * ow + x) * 4], &pixels[(size_t(sy) * w + sx) * 4], 4);
        }
    pixels = std::move(dst);
    w = ow;
    h = oh;
}

static bool AvifFrameToPixels(avifDecoder* decoder, std::vector<uint8_t>& outPixels,
                               UINT& outW, UINT& outH)
{
    avifImage* img = decoder->image;
    avifRGBImage rgb{};
    avifRGBImageSetDefaults(&rgb, img);
    rgb.format = AVIF_RGB_FORMAT_BGRA;
    rgb.depth  = 8;  // the default is the file's own depth
    rgb.maxThreads = decoder->maxThreads;
    outW = rgb.width;
    outH = rgb.height;
    outPixels.resize(static_cast<size_t>(outW) * outH * 4);
    rgb.pixels   = outPixels.data();
    rgb.rowBytes = outW * 4;

    const bool ok = (avifImageYUVToRGB(img, &rgb) == AVIF_RESULT_OK);
    if (ok) ApplyAvifTransforms(img, outPixels, outW, outH);
    return ok;
}

// Shrinks the YUV planes first, so only the small picture is converted to RGB
static bool DecodeAvifThumb(const std::wstring& path, UINT targetH,
                            std::vector<uint8_t>& pixels, UINT& width, UINT& height)
{
    const auto data = ReadFileBytes(path);
    if (data.size() < 12 || memcmp(&data[4], "ftyp", 4) != 0) return false;
    avifDecoder* decoder = avifDecoderCreate();
    if (!decoder) return false;
    decoder->maxThreads = 1;
    std::vector<uint8_t> icc;
    bool ok = false;
    if (avifDecoderSetIOMemory(decoder, data.data(), data.size()) == AVIF_RESULT_OK
        && avifDecoderParse(decoder) == AVIF_RESULT_OK
        && avifDecoderNextImage(decoder) == AVIF_RESULT_OK)
    {
        const avifImage* img = decoder->image;
        icc.assign(img->icc.data, img->icc.data + img->icc.size);
        const bool sideways = (img->transformFlags & AVIF_TRANSFORM_IROT) && (img->irot.angle & 1);
        const UINT shownH = sideways ? img->width : img->height, shownW = sideways ? img->height : img->width;
        UINT h = (std::min)(targetH, shownH);
        UINT w = (std::max)(1u, UINT(uint64_t(shownW) * h / shownH));
        if (sideways) std::swap(w, h);
        const avifCropRect all = { 0, 0, img->width, img->height };
        if (avifImage* view = avifImageCreateEmpty())
        {
            avifDiagnostics diag{};
            if (avifImageSetViewRect(view, img, &all) == AVIF_RESULT_OK && avifImageScale(view, w, h, &diag) == AVIF_RESULT_OK)
            {
                avifRGBImage rgb{};
                avifRGBImageSetDefaults(&rgb, view);
                rgb.format = AVIF_RGB_FORMAT_BGRA;
                rgb.depth  = 8;
                pixels.resize(size_t(w) * h * 4);
                rgb.pixels   = pixels.data();
                rgb.rowBytes = w * 4;
                ok = avifImageYUVToRGB(view, &rgb) == AVIF_RESULT_OK;
                width = w; height = h;
                if (ok) ApplyAvifTransforms(img, pixels, width, height);
            }
            avifImageDestroy(view);
        }
    }
    avifDecoderDestroy(decoder);
    if (!ok) return false;
    if (!icc.empty()) ApplyIccProfile(pixels.data(), width, height, icc.data(), icc.size());
    PremultiplyBGRA(pixels.data(), width, height);
    return true;
}

static bool DecodeAVIF(const std::wstring& path, DecodeOutput& out, int maxThreads)
{
    auto data = ReadFileBytes(path);
    if (data.empty()) return false;

    avifDecoder* decoder = avifDecoderCreate();
    if (!decoder) return false;

    decoder->maxThreads = ResolveDecodeThreads(maxThreads);

    if (avifDecoderSetIOMemory(decoder, data.data(), data.size()) != AVIF_RESULT_OK
        || avifDecoderParse(decoder) != AVIF_RESULT_OK)
    {
        avifDecoderDestroy(decoder);
        return false;
    }

    // EXIF + ICC: parse'dan sonra decoder->image'da mevcut
    if (decoder->image && decoder->image->exif.size > 0)
        ParseRawExif(decoder->image->exif.data, decoder->image->exif.size, out);

    // ICC profili yakala
    std::vector<uint8_t> avifIccData;
    if (decoder->image && decoder->image->icc.size > 0)
        avifIccData.assign(decoder->image->icc.data,
                           decoder->image->icc.data + decoder->image->icc.size);

    if (decoder->imageCount > 1)
    {
        // Animated AVIF
        while (avifDecoderNextImage(decoder) == AVIF_RESULT_OK)
        {
            AnimFrame frame;
            if (!AvifFrameToPixels(decoder, frame.pixels, frame.width, frame.height))
                continue;

            int durMs = static_cast<int>(decoder->imageTiming.duration * 1000.0);
            if (durMs <= 0) durMs = 100;
            frame.durationMs = durMs;

            if (!avifIccData.empty())
            {
                auto name = ApplyIccProfile(frame.pixels.data(), frame.width, frame.height,
                                            avifIccData.data(), avifIccData.size());
                if (out.iccProfileName.empty()) out.iccProfileName = std::move(name);
            }
            PremultiplyBGRA(frame.pixels.data(), frame.width, frame.height);
            out.frames.push_back(std::move(frame));
        }
        out.width  = out.frames.empty() ? 0 : out.frames[0].width;
        out.height = out.frames.empty() ? 0 : out.frames[0].height;
        out.format = L"AVIF";
        avifDecoderDestroy(decoder);
        return !out.frames.empty();
    }
    else
    {
        // Statik AVIF
        bool ok = (avifDecoderNextImage(decoder) == AVIF_RESULT_OK);
        if (ok) ok = AvifFrameToPixels(decoder, out.pixels, out.width, out.height);
        const int threads = decoder->maxThreads;
        avifDecoderDestroy(decoder);

        if (!ok) { out.pixels.clear(); return false; }
        out.iccProfileName = FinishPixels(out.pixels, out.width, out.height, avifIccData, false, threads);
        return true;
    }
}

// ─── Format-specific metadata extractor'lar (piksel decode YOK) ──────────────
// Her fonksiyon sadece container/stream'i açıp EXIF+boyut okur; piksel decode etmez.

static bool ExtractMetaWIC(const std::wstring& path, DecodeOutput& out)
{
    IWICImagingFactory* wic = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))))
        return false;

    IWICBitmapDecoder* decoder = nullptr;
    HRESULT hr = wic->CreateDecoderFromFilename(
        path.c_str(), nullptr, GENERIC_READ,
        WICDecodeMetadataCacheOnDemand,  // OnLoad rejects the whole file when any EXIF tag is malformed
        &decoder);
    if (FAILED(hr)) { wic->Release(); return false; }

    IWICBitmapFrameDecode* frame = nullptr;
    hr = decoder->GetFrame(0, &frame);
    decoder->Release();
    if (FAILED(hr)) { wic->Release(); return false; }

    UINT w = 0, h = 0;
    frame->GetSize(&w, &h);

    UINT16 orientation = 1;
    std::vector<BYTE> iccData;
    WicReadFrameMeta(wic, frame, out, orientation, iccData);
    ReadPngExif(path, out);

    // 90/270 dönüşünde w ve h yer değiştirir (tam decode ile aynı sonuç)
    if (orientation == 5 || orientation == 6 || orientation == 7 || orientation == 8)
        std::swap(w, h);
    out.width  = w;
    out.height = h;

    frame->Release();
    wic->Release();
    return true;
}

static bool ExtractMetaWebP(const std::wstring& path, DecodeOutput& out)
{
    auto data = ReadFileBytes(path);
    if (data.empty()) return false;

    WebPData rawData = { data.data(), data.size() };
    WebPDemuxer* dmx = WebPDemux(&rawData);
    if (!dmx) return false;

    out.width  = WebPDemuxGetI(dmx, WEBP_FF_CANVAS_WIDTH);
    out.height = WebPDemuxGetI(dmx, WEBP_FF_CANVAS_HEIGHT);

    WebPChunkIterator chunkIter;
    // ICC profil adı
    if (WebPDemuxGetChunk(dmx, "ICCP", 1, &chunkIter))
    {
        out.iccProfileName = IccProfileName(chunkIter.chunk.bytes, chunkIter.chunk.size);
        WebPDemuxReleaseChunkIterator(&chunkIter);
    }
    // EXIF
    if (WebPDemuxGetChunk(dmx, "EXIF", 1, &chunkIter))
    {
        ParseRawExif(chunkIter.chunk.bytes, chunkIter.chunk.size, out);
        WebPDemuxReleaseChunkIterator(&chunkIter);
    }

    WebPDemuxDelete(dmx);
    return out.width > 0;
}

static bool ExtractMetaHEIF(const std::wstring& path, DecodeOutput& out, std::vector<uint8_t>* iccOut)
{
    auto data = ReadFileBytes(path);
    if (data.empty()) return false;

    heif_context* ctx = heif_context_alloc();
    heif_error err = heif_context_read_from_memory_without_copy(
        ctx, data.data(), data.size(), nullptr);
    if (err.code != heif_error_Ok) { heif_context_free(ctx); return false; }

    heif_image_handle* handle = nullptr;
    err = heif_context_get_primary_image_handle(ctx, &handle);
    if (err.code != heif_error_Ok) { heif_context_free(ctx); return false; }

    // Boyutlar (piksel decode gerektirmez)
    out.width  = static_cast<UINT>(heif_image_handle_get_width(handle));
    out.height = static_cast<UINT>(heif_image_handle_get_height(handle));

    // ICC profil adı
    heif_color_profile_type cpType = heif_image_handle_get_color_profile_type(handle);
    if (cpType == heif_color_profile_type_rICC || cpType == heif_color_profile_type_prof)
    {
        size_t sz = heif_image_handle_get_raw_color_profile_size(handle);
        if (sz > 0)
        {
            std::vector<uint8_t> icc(sz);
            heif_image_handle_get_raw_color_profile(handle, icc.data());
            out.iccProfileName = IccProfileName(icc.data(), sz);
            if (iccOut) *iccOut = std::move(icc);
        }
    }

    // EXIF
    int nMeta = heif_image_handle_get_number_of_metadata_blocks(handle, "Exif");
    if (nMeta > 0)
    {
        heif_item_id metaId;
        heif_image_handle_get_list_of_metadata_block_IDs(handle, "Exif", &metaId, 1);
        size_t exifSz = heif_image_handle_get_metadata_size(handle, metaId);
        if (exifSz > 0)
        {
            std::vector<uint8_t> exifBuf(exifSz);
            if (heif_image_handle_get_metadata(handle, metaId, exifBuf.data()).code
                == heif_error_Ok)
                ParseRawExif(exifBuf.data(), exifSz, out);
        }
    }

    heif_image_handle_release(handle);
    heif_context_free(ctx);
    return out.width > 0;
}

// ─── HEIC gömülü thumbnail decoder ───────────────────────────────────────────
// HEIC/HEIF container'ındaki embedded thumbnail'i decode eder (~5-20ms).
// iPhone/kamera fotoğraflarında genellikle 512×384 veya daha küçük bir JPEG/HEVC
// thumbnail bulunur. Tam decode (~100-200ms) tamamlanana kadar anlık önizleme sağlar.

bool ExtractHEICEmbeddedPreview(const std::wstring& path,
                                 std::vector<uint8_t>& pixelsOut,
                                 UINT& widthOut, UINT& heightOut)
{
    char pathUtf8[MAX_PATH * 4]{};
    WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1,
                        pathUtf8, static_cast<int>(sizeof(pathUtf8)), nullptr, nullptr);

    heif_context* ctx = heif_context_alloc();
    heif_error err = heif_context_read_from_file(ctx, pathUtf8, nullptr);
    if (err.code != heif_error_Ok) { heif_context_free(ctx); return false; }

    heif_image_handle* handle = nullptr;
    err = heif_context_get_primary_image_handle(ctx, &handle);
    if (err.code != heif_error_Ok) { heif_context_free(ctx); return false; }

    // The thumbnail item often carries no profile of its own, so use the main image's
    std::vector<uint8_t> icc(heif_image_handle_get_raw_color_profile_size(handle));
    if (!icc.empty() && heif_image_handle_get_raw_color_profile(handle, icc.data()).code != heif_error_Ok)
        icc.clear();

    int nThumbs = heif_image_handle_get_number_of_thumbnails(handle);
    if (nThumbs <= 0)
    {
        heif_image_handle_release(handle);
        heif_context_free(ctx);
        return false;
    }

    heif_item_id thumbId;
    heif_image_handle_get_list_of_thumbnail_IDs(handle, &thumbId, 1);

    heif_image_handle* thumbHandle = nullptr;
    err = heif_image_handle_get_thumbnail(handle, thumbId, &thumbHandle);
    heif_image_handle_release(handle);
    if (err.code != heif_error_Ok) { heif_context_free(ctx); return false; }

    heif_image* img = nullptr;
    // Thumbnail küçük olduğu için threading options gerekmez
    err = heif_decode_image(thumbHandle, &img,
                            heif_colorspace_RGB, heif_chroma_interleaved_RGBA, nullptr);
    heif_image_handle_release(thumbHandle);
    if (err.code != heif_error_Ok) { heif_context_free(ctx); return false; }

    int stride = 0;
    const uint8_t* src = heif_image_get_plane_readonly(
        img, heif_channel_interleaved, &stride);
    const int w = heif_image_get_width(img,  heif_channel_interleaved);
    const int h = heif_image_get_height(img, heif_channel_interleaved);

    widthOut  = static_cast<UINT>(w);
    heightOut = static_cast<UINT>(h);
    pixelsOut.resize(static_cast<size_t>(w) * h * 4);
    for (int row = 0; row < h; row++)
        memcpy(pixelsOut.data() + static_cast<size_t>(row) * w * 4,
               src              + static_cast<size_t>(row) * stride,
               static_cast<size_t>(w) * 4);

    heif_image_release(img);
    heif_context_free(ctx);

    SwapRB(pixelsOut.data(), widthOut, heightOut);
    if (!icc.empty())
        ApplyIccProfile(pixelsOut.data(), widthOut, heightOut, icc.data(), icc.size());
    PremultiplyBGRA(pixelsOut.data(), widthOut, heightOut);
    return true;
}

static bool ExtractMetaJXL(const std::wstring& path, DecodeOutput& out)
{
    auto data = ReadFileBytes(path);
    if (data.empty()) return false;

    JxlDecoder* dec = JxlDecoderCreate(nullptr);
    if (!dec) return false;

    // Yalnızca temel bilgi ve EXIF box — piksel olaylarına abone olmaz
    JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO | JXL_DEC_BOX);
    JxlDecoderSetInput(dec, data.data(), data.size());
    JxlDecoderCloseInput(dec);

    std::vector<uint8_t> jxlExifBuf;
    bool inExifBox = false;

    for (;;)
    {
        JxlDecoderStatus status = JxlDecoderProcessInput(dec);

        if (status == JXL_DEC_BASIC_INFO)
        {
            JxlBasicInfo basicInfo{};
            if (JxlDecoderGetBasicInfo(dec, &basicInfo) == JXL_DEC_SUCCESS)
            {
                out.width  = basicInfo.xsize;
                out.height = basicInfo.ysize;
            }
        }
        else if (status == JXL_DEC_BOX)
        {
            if (inExifBox && !jxlExifBuf.empty())
            {
                size_t rem     = JxlDecoderReleaseBoxBuffer(dec);
                size_t written = jxlExifBuf.size() - rem;
                if (written > 0)
                    ParseRawExif(jxlExifBuf.data(), written, out);
                inExifBox = false;
                jxlExifBuf.clear();
            }
            JxlBoxType boxType{};
            if (JxlDecoderGetBoxType(dec, boxType, JXL_FALSE) == JXL_DEC_SUCCESS
                && memcmp(boxType, "Exif", 4) == 0)
            {
                jxlExifBuf.resize(256 * 1024);
                JxlDecoderSetBoxBuffer(dec, jxlExifBuf.data(), jxlExifBuf.size());
                inExifBox = true;
            }
        }
        else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER
              || status == JXL_DEC_SUCCESS
              || status == JXL_DEC_ERROR)
        {
            break;  // piksel decode istemeden dur
        }
    }

    if (inExifBox && !jxlExifBuf.empty())
    {
        size_t rem     = JxlDecoderReleaseBoxBuffer(dec);
        size_t written = jxlExifBuf.size() - rem;
        if (written > 0)
            ParseRawExif(jxlExifBuf.data(), written, out);
    }

    JxlDecoderDestroy(dec);
    return out.width > 0;
}

static bool ExtractMetaAVIF(const std::wstring& path, DecodeOutput& out)
{
    auto data = ReadFileBytes(path);
    if (data.empty()) return false;

    avifDecoder* decoder = avifDecoderCreate();
    if (!decoder) return false;

    bool ok = (avifDecoderSetIOMemory(decoder, data.data(), data.size()) == AVIF_RESULT_OK
            && avifDecoderParse(decoder) == AVIF_RESULT_OK);

    if (ok && decoder->image)
    {
        out.width  = decoder->image->width;
        out.height = decoder->image->height;
        if ((decoder->image->transformFlags & AVIF_TRANSFORM_IROT) && (decoder->image->irot.angle & 1))
            std::swap(out.width, out.height);
        if (decoder->image->exif.size > 0)
            ParseRawExif(decoder->image->exif.data, decoder->image->exif.size, out);
        if (decoder->image->icc.size > 0)
            out.iccProfileName = IccProfileName(decoder->image->icc.data,
                                                decoder->image->icc.size);
    }

    avifDecoderDestroy(decoder);
    return ok && out.width > 0;
}

// ─── Metadata-only dispatch ────────────────────────────────────────────────────
// Piksel decode etmeden sadece EXIF/GPS/boyut bilgilerini doldurur.
// WM_META_DONE aşaması için çağrılır; tam DecodeImage'dan ~10-20× daha hızlı.
bool ExtractImageMeta(const std::wstring& path, DecodeOutput& out)
{
    auto dot = path.rfind(L'.');
    std::wstring ext;
    if (dot != std::wstring::npos)
    {
        ext = path.substr(dot + 1);
        for (auto& c : ext) c = towupper(c);
    }
    out.format = (ext == L"JPG") ? L"JPEG" : ext;

    if (ext == L"WEBP")              return ExtractMetaWebP(path, out);
    if (ext == L"HEIC" || ext == L"HEIF") return ExtractMetaHEIF(path, out);
    if (ext == L"JXL")               return ExtractMetaJXL(path, out);
    if (ext == L"AVIF")              return ExtractMetaAVIF(path, out);
    return ExtractMetaWIC(path, out);  // JPEG, PNG, BMP, GIF, TIFF, ICO
}

// ─── Ana dispatch ─────────────────────────────────────────────────────────────

bool DecodeImage(const std::wstring& path, DecodeOutput& out, int maxThreads)
{
    // Uzantıyı büyük harfe çevirerek belirle
    auto dot = path.rfind(L'.');
    std::wstring ext;
    if (dot != std::wstring::npos)
    {
        ext = path.substr(dot + 1);
        for (auto& c : ext) c = towupper(c);
    }

    // Format etiketi
    out.format = (ext == L"JPG") ? L"JPEG" : ext;

    bool ok;
    if (ext == L"WEBP")
        ok = DecodeWebP(path, out, maxThreads);
    else if (ext == L"HEIC" || ext == L"HEIF")
        ok = DecodeHEIF(path, out, maxThreads);
    else if (ext == L"JXL")
        ok = DecodeJXL(path, out, maxThreads);
    else if (ext == L"AVIF")
        ok = DecodeAVIF(path, out, maxThreads);
    else
        ok = (ext == L"GIF" && DecodeAnimatedGif(path, out))
          || DecodeWithWIC(path, out, maxThreads);  // JPEG, PNG, BMP, GIF, TIFF, ICO

    return ok;
}

// ─── Thumbnail decode (WIC hızlı yolu + yedek) ────────────────────────────────

// WIC pipeline: Decoder → FormatConverter(BGRA) → BitmapScaler(Fant) → CopyPixels
// Metadata atlanır (WICDecodeMetadataCacheOnDemand), büyük buffer tahsis edilmez.
// JPEG, PNG, BMP, TIFF, GIF, ICO için kullanılır.
// libwebp shrinks while it decodes, so the full-size picture is never built. Animations show their first frame.
static bool DecodeWebPThumb(const std::wstring& path, UINT targetH,
                            std::vector<uint8_t>& pixels, UINT& width, UINT& height)
{
    const auto data = ReadFileBytes(path);
    WebPDecoderConfig cfg;
    if (data.empty() || !WebPInitDecoderConfig(&cfg)
        || WebPGetFeatures(data.data(), data.size(), &cfg.input) != VP8_STATUS_OK)
        return false;

    const WebPData whole = { data.data(), data.size() };
    WebPDemuxer* dmx = WebPDemux(&whole);
    if (!dmx) return false;
    std::vector<uint8_t> icc;
    WebPChunkIterator chunk;
    if (WebPDemuxGetChunk(dmx, "ICCP", 1, &chunk))
    {
        icc.assign(chunk.chunk.bytes, chunk.chunk.bytes + chunk.chunk.size);
        WebPDemuxReleaseChunkIterator(&chunk);
    }
    WebPData     picture = whole;
    WebPIterator first;
    bool         ok = true;
    if (cfg.input.has_animation)
    {
        ok = WebPDemuxGetFrame(dmx, 1, &first) != 0;
        if (ok)
        {
            ok = first.complete && first.width == cfg.input.width && first.height == cfg.input.height;
            picture = first.fragment;
            WebPDemuxReleaseIterator(&first);
        }
    }
    if (ok)
    {
        const UINT srcW = static_cast<UINT>(cfg.input.width), srcH = static_cast<UINT>(cfg.input.height);
        height = (std::min)(targetH, srcH);
        width  = (std::max)(1u, static_cast<UINT>(static_cast<uint64_t>(srcW) * height / srcH));
        pixels.resize(static_cast<size_t>(width) * height * 4);
        cfg.options.use_scaling       = 1;
        cfg.options.scaled_width      = static_cast<int>(width);
        cfg.options.scaled_height     = static_cast<int>(height);
        cfg.output.colorspace         = MODE_BGRA;
        cfg.output.is_external_memory = 1;
        cfg.output.u.RGBA = { pixels.data(), static_cast<int>(width * 4), pixels.size() };
        ok = WebPDecode(picture.bytes, picture.size, &cfg) == VP8_STATUS_OK;
    }
    WebPDemuxDelete(dmx);
    if (!ok) { pixels.clear(); return false; }
    FinishPixels(pixels, width, height, icc, false, 1);
    return true;
}

static bool DecodeThumbWithWIC(const std::wstring& path, UINT targetH,
                                std::vector<uint8_t>& pixelsOut,
                                UINT& widthOut, UINT& heightOut)
{
    IWICImagingFactory* wic = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))))
        return false;

    IWICBitmapDecoder* decoder = nullptr;
    HRESULT hr = wic->CreateDecoderFromFilename(
        path.c_str(), nullptr, GENERIC_READ,
        WICDecodeMetadataCacheOnDemand,  // metadata atlama — thumbnail için gereksiz
        &decoder);
    if (FAILED(hr)) { wic->Release(); return false; }

    GUID container{};
    decoder->GetContainerFormat(&container);
    IWICBitmapFrameDecode* frame = nullptr;
    hr = decoder->GetFrame(0, &frame);
    decoder->Release();
    if (FAILED(hr)) { wic->Release(); return false; }

    UINT srcW = 0, srcH = 0;
    frame->GetSize(&srcW, &srcH);
    if (srcW == 0 || srcH == 0) { frame->Release(); wic->Release(); return false; }

    // EXIF yönelimi: ana görüntüyle aynı yönde görünsün
    UINT16 orientation = 1;
    {
        IWICMetadataQueryReader* mqr = nullptr;
        if (SUCCEEDED(frame->GetMetadataQueryReader(&mqr)) && mqr)
        {
            orientation = WicReadOrientation(mqr);
            mqr->Release();
        }
    }

    std::wstring profileName;
    const std::vector<BYTE> icc = WicReadIccProfile(wic, frame, profileName);

    const WICBitmapTransformOptions transform = ExifOrientationToTransform(orientation);
    const bool sideways = orientation >= 5 && orientation <= 8;
    const UINT shownW = sideways ? srcH : srcW, shownH = sideways ? srcW : srcH;

    // En-boy oranını koru, hedef yüksekliğe ölçekle
    const UINT dstH = (std::min)(shownH, targetH);
    const UINT dstW = (std::max)(1u, static_cast<UINT>(static_cast<uint64_t>(shownW) * dstH / shownH));

    std::vector<uint8_t> shrunk;
    UINT                 shrunkW = 0, shrunkH = 0;
    IWICBitmap*          decoded = nullptr;
    if (container == GUID_ContainerFormatJpeg
        && DecodeJpegPixels(ReadFileBytes(path), sideways ? dstH : dstW, sideways ? dstW : dstH, shrunk, shrunkW, shrunkH))
        wic->CreateBitmapFromMemory(shrunkW, shrunkH, GUID_WICPixelFormat32bppBGRA, shrunkW * 4,
                                    static_cast<UINT>(shrunk.size()), shrunk.data(), &decoded);

    // Format dönüştürücü: 32bpp BGRA düz alfa
    IWICFormatConverter* converter = nullptr;
    hr = wic->CreateFormatConverter(&converter);
    if (SUCCEEDED(hr))
        hr = converter->Initialize(decoded ? static_cast<IWICBitmapSource*>(decoded) : frame,
                                   GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0f,
                                   WICBitmapPaletteTypeMedianCut);
    frame->Release();
    if (decoded) decoded->Release();
    if (FAILED(hr)) { if (converter) converter->Release(); wic->Release(); return false; }

    // WIC scaler: Fant interpolation, doğrudan hedef boyuta
    // (lazy pull model — tam çözünürlük buffer tahsis edilmez)
    IWICBitmapScaler* scaler = nullptr;
    hr = wic->CreateBitmapScaler(&scaler);
    if (FAILED(hr)) { converter->Release(); wic->Release(); return false; }

    hr = scaler->Initialize(converter, sideways ? dstH : dstW, sideways ? dstW : dstH,
                            WICBitmapInterpolationModeFant);
    converter->Release();

    // Scale first, rotate the small copy: rotating the decoder output re-decodes the file per strip
    IWICBitmap*            smallBmp= nullptr;
    IWICBitmapFlipRotator* rotator = nullptr;
    IWICBitmapSource*      source  = scaler;
    if (SUCCEEDED(hr) && transform != WICBitmapTransformRotate0)
    {
        hr = wic->CreateBitmapFromSource(scaler, WICBitmapCacheOnLoad, &smallBmp);
        if (SUCCEEDED(hr)) hr = wic->CreateBitmapFlipRotator(&rotator);
        if (SUCCEEDED(hr)) hr = rotator->Initialize(smallBmp, transform);
        source = rotator;
    }
    if (SUCCEEDED(hr))
    {
        pixelsOut.resize(static_cast<size_t>(dstW) * dstH * 4);
        hr = source->CopyPixels(nullptr, dstW * 4,
                                static_cast<UINT>(pixelsOut.size()), pixelsOut.data());
    }
    if (rotator) rotator->Release();
    if (smallBmp) smallBmp->Release();
    scaler->Release();
    wic->Release();

    if (FAILED(hr)) { pixelsOut.clear(); return false; }

    if (!icc.empty()) ApplyIccProfile(pixelsOut.data(), dstW, dstH, icc.data(), icc.size());
    PremultiplyBGRA(pixelsOut.data(), dstW, dstH);
    widthOut  = dstW;
    heightOut = dstH;
    return true;
}

static void ScalePixelsNN(const std::vector<uint8_t>& src, UINT srcW, UINT srcH,
                           std::vector<uint8_t>& dst, UINT dstW, UINT dstH)
{
    dst.resize(static_cast<size_t>(dstW) * dstH * 4);
    for (UINT dy = 0; dy < dstH; ++dy) {
        UINT sy = dy * srcH / dstH;
        for (UINT dx = 0; dx < dstW; ++dx) {
            UINT sx = dx * srcW / dstW;
            const uint8_t* s = src.data() + (sy * srcW + sx) * 4;
            uint8_t* d = dst.data() + (dy * dstW + dx) * 4;
            d[0]=s[0]; d[1]=s[1]; d[2]=s[2]; d[3]=s[3];
        }
    }
}

bool DecodeImageForThumbnail(const std::wstring& path, UINT targetH,
                              std::vector<uint8_t>& pixelsOut,
                              UINT& widthOut, UINT& heightOut,
                              int maxThreads, bool allowFullHeicDecode)
{
    // WIC hızlı yolu (JPEG, PNG, BMP, TIFF, GIF, ICO) — HEIC/HEIF için atlanır:
    // sistem WIC HEIC codec'i ICC renk dönüşümü yapmaz, EXIF yönelimi uygulamaz;
    // sonuç siyah veya renk bozuk piksel olabilir.
    {
        bool skipWic = false;
        size_t dot = path.rfind(L'.');
        if (dot != std::wstring::npos) {
            std::wstring ext = path.substr(dot);
            for (auto& c : ext) c = static_cast<wchar_t>(towlower(c));
            skipWic = (ext == L".heic" || ext == L".heif");
            // Windows may have codecs for these, but they always decode and convert the whole picture
            if (ext == L".webp" && DecodeWebPThumb(path, targetH, pixelsOut, widthOut, heightOut)) return true;
            if (ext == L".jxl" && DecodeJxlThumb(path, targetH, pixelsOut, widthOut, heightOut)) return true;
            if (ext == L".avif" && DecodeAvifThumb(path, targetH, pixelsOut, widthOut, heightOut)) return true;
        }
        if (!skipWic && DecodeThumbWithWIC(path, targetH, pixelsOut, widthOut, heightOut))
            return true;
    }

    // HEIC/HEIF: gömülü thumbnail (~5-20ms), tam decode yerine kullan (~100-200ms)
    // Explorer hover'da yeni GetThumbnail çağrısı yapar; yavaş decode timeout'a girip
    // cache'deki thumbnail'i siler. Embedded thumb bunu önler.
    {
        size_t dot = path.rfind(L'.');
        if (dot != std::wstring::npos) {
            std::wstring ext = path.substr(dot);
            for (auto& c : ext) c = static_cast<wchar_t>(towlower(c));
            if (ext == L".heic" || ext == L".heif") {
                std::vector<uint8_t> embPixels;
                UINT embW = 0, embH = 0;
                if (ExtractHEICEmbeddedPreview(path, embPixels, embW, embH) &&
                    embW > 0 && embH > 0)
                {
                    if (embH <= targetH) {
                        pixelsOut = std::move(embPixels);
                        widthOut = embW; heightOut = embH;
                        return true;
                    }
                    UINT dstH = targetH;
                    UINT dstW = embW * dstH / embH;
                    if (dstW < 1) dstW = 1;
                    ScalePixelsNN(embPixels, embW, embH, pixelsOut, dstW, dstH);
                    widthOut = dstW; heightOut = dstH;
                    return true;
                }
                if (!allowFullHeicDecode) return false;
                // The Windows decoder would ignore the caller's low priority
                if ((GpuHevc::Ready() && DecodeHeifThumb(path, targetH, true, pixelsOut, widthOut, heightOut))
                    || (maxThreads == 1 && DecodeHeifThumb(path, targetH, false, pixelsOut, widthOut, heightOut)))
                    return true;
            }
        }
    }

    // Yedek: tam decode + nearest-neighbor ölçekleme (WebP, JXL, AVIF, gömülü thumb'sız HEIC)
    DecodeOutput decoded;
    if (!DecodeImage(path, decoded, maxThreads)) return false;

    const uint8_t* srcPixels = nullptr;
    UINT srcW = 0, srcH = 0;
    if (!decoded.pixels.empty())
    {
        srcPixels = decoded.pixels.data();
        srcW = decoded.width;
        srcH = decoded.height;
    }
    else if (!decoded.frames.empty())
    {
        srcPixels = decoded.frames[0].pixels.data();
        srcW = decoded.frames[0].width;
        srcH = decoded.frames[0].height;
    }
    if (!srcPixels || srcW == 0 || srcH == 0) return false;

    UINT dstH = (srcH < targetH) ? srcH : targetH;
    UINT dstW = srcW * dstH / srcH;
    if (dstW < 1) dstW = 1;

    std::vector<uint8_t> srcVec(srcPixels, srcPixels + static_cast<size_t>(srcW) * srcH * 4);
    ScalePixelsNN(srcVec, srcW, srcH, pixelsOut, dstW, dstH);

    widthOut  = dstW;
    heightOut = dstH;
    return true;
}

bool ScaleToThumbnail(const std::vector<uint8_t>& pixels, UINT width, UINT height, UINT targetH,
                      std::vector<uint8_t>& pixelsOut, UINT& widthOut, UINT& heightOut)
{
    if (width == 0 || height == 0 || pixels.size() < static_cast<size_t>(width) * height * 4)
        return false;
    heightOut = (height < targetH) ? height : targetH;
    widthOut  = width * heightOut / height;
    if (widthOut < 1) widthOut = 1;
    ScalePixelsNN(pixels, width, height, pixelsOut, widthOut, heightOut);
    return true;
}

// ─── PNG → BGRA pre-mul piksel (background thread decode) ────────────────────

bool DecodePngToPixels(const uint8_t* pngBytes, size_t byteCount,
                       std::vector<uint8_t>& outPixels, UINT& outW, UINT& outH)
{
    if (!pngBytes || byteCount == 0) return false;

    IWICImagingFactory* wic = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IWICImagingFactory, reinterpret_cast<void**>(&wic))) || !wic)
        return false;

    IWICStream* stream = nullptr;
    wic->CreateStream(&stream);
    if (!stream) { wic->Release(); return false; }
    stream->InitializeFromMemory(const_cast<BYTE*>(pngBytes), static_cast<DWORD>(byteCount));

    IWICBitmapDecoder* decoder = nullptr;
    wic->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnLoad, &decoder);
    stream->Release();
    if (!decoder) { wic->Release(); return false; }

    IWICBitmapFrameDecode* frame = nullptr;
    decoder->GetFrame(0, &frame);
    decoder->Release();
    if (!frame) { wic->Release(); return false; }

    IWICFormatConverter* conv = nullptr;
    wic->CreateFormatConverter(&conv);
    if (!conv) { frame->Release(); wic->Release(); return false; }

    conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA,
                     WICBitmapDitherTypeNone, nullptr, 0.0f, WICBitmapPaletteTypeMedianCut);
    frame->Release();

    UINT w = 0, h = 0;
    conv->GetSize(&w, &h);
    if (w == 0 || h == 0) { conv->Release(); wic->Release(); return false; }

    outPixels.resize(static_cast<size_t>(w) * h * 4);
    conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(outPixels.size()), outPixels.data());
    conv->Release();
    wic->Release();

    outW = w;
    outH = h;
    return true;
}

// ─── Kayıt (encode) yardımcıları ─────────────────────────────────────────────

// BGRA pre-multiplied → BGRA düz alfa (kayıt öncesi ön hazırlık)
static void UnpremultiplyInPlace(uint8_t* pixels, UINT count)
{
    for (UINT i = 0; i < count; ++i) {
        uint8_t* p = pixels + i * 4;
        const uint32_t a = p[3];
        if (a == 0 || a == 255) continue;
        p[0] = static_cast<uint8_t>(min(255u, (p[0] * 255u + a / 2) / a));
        p[1] = static_cast<uint8_t>(min(255u, (p[1] * 255u + a / 2) / a));
        p[2] = static_cast<uint8_t>(min(255u, (p[2] * 255u + a / 2) / a));
    }
}

static bool WriteAllBytes(const std::wstring& path, const void* data, DWORD size)
{
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(hf, data, size, &written, nullptr) && written == size;
    CloseHandle(hf);
    return ok;
}

// Ham EXIF byte dizisinde Orientation tag'ini (274) newVal olarak yazar.
// HEIC 4-byte offset header'ı veya "Exif\0\0" prefix'i varsa atlanır.
static void PatchExifOrientation(std::vector<uint8_t>& exif, uint16_t newVal)
{
    const uint8_t* p   = exif.data();
    size_t         sz  = exif.size();
    size_t         off = 0;

    // "Exif\0\0" prefix
    if (sz >= 6 && memcmp(p, "Exif\0\0", 6) == 0) { off = 6; }
    // HEIC ISO 14496-12 ExifDataBlock: ilk 4 byte big-endian offset
    else if (sz >= 4)
    {
        uint32_t iso = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
                       (uint32_t(p[2]) << 8)  |  uint32_t(p[3]);
        size_t tiff = 4 + iso;
        if (tiff + 4 <= sz &&
            ((p[tiff] == 'I' && p[tiff+1] == 'I') || (p[tiff] == 'M' && p[tiff+1] == 'M')))
            off = tiff;
    }
    if (off + 8 > sz) return;

    const uint8_t* t  = p + off;
    size_t         tsz = sz - off;
    bool le = (t[0] == 'I' && t[1] == 'I');
    if (!le && !(t[0] == 'M' && t[1] == 'M')) return;

    auto r16 = [&](size_t o) -> uint16_t {
        if (o + 2 > tsz) return 0;
        return le ? uint16_t(t[o] | (t[o+1] << 8))
                  : uint16_t((t[o] << 8) | t[o+1]);
    };
    auto r32 = [&](size_t o) -> uint32_t {
        if (o + 4 > tsz) return 0;
        return le ? (uint32_t(t[o]) | uint32_t(t[o+1])<<8 | uint32_t(t[o+2])<<16 | uint32_t(t[o+3])<<24)
                  : (uint32_t(t[o])<<24 | uint32_t(t[o+1])<<16 | uint32_t(t[o+2])<<8 | uint32_t(t[o+3]));
    };
    auto w16 = [&](size_t o, uint16_t v) {
        if (o + 2 > tsz) return;
        uint8_t* w = exif.data() + off + o;
        if (le) { w[0] = v & 0xFF; w[1] = v >> 8; }
        else    { w[0] = v >> 8;   w[1] = v & 0xFF; }
    };

    if (r16(2) != 42) return;  // TIFF magic
    uint32_t ifd0 = r32(4);
    if (ifd0 + 2 > tsz) return;
    uint16_t n = r16(ifd0);
    for (uint16_t i = 0; i < n; ++i)
    {
        size_t e = ifd0 + 2 + static_cast<size_t>(i) * 12;
        if (e + 12 > tsz) break;
        if (r16(e) == 274)  // Orientation tag
        {
            // SHORT (type=3), count=1 → value at e+8 (little-endian SHORT)
            w16(e + 8, newVal);
            return;
        }
    }
}

// Saved pixels are always sRGB and may have a new size; the copied tags must say the same.
static void PatchExifPixelInfo(uint8_t* t, size_t n, UINT width, UINT height)
{
    if (n < 8) return;
    const bool le = t[0] == 'I' && t[1] == 'I';
    if (!le && !(t[0] == 'M' && t[1] == 'M')) return;

    auto get = [&](size_t o, int bytes) {
        uint32_t v = 0;
        for (int i = 0; o + bytes <= n && i < bytes; ++i) v |= uint32_t(t[o + i]) << 8 * (le ? i : bytes - 1 - i);
        return v;
    };
    auto put = [&](size_t o, int bytes, uint32_t v) {
        for (int i = 0; i < bytes; ++i) t[o + i] = uint8_t(v >> 8 * (le ? i : bytes - 1 - i));
    };
    auto entries = [&](size_t ifd, auto&& visit) {
        const uint32_t count = get(ifd, 2);
        for (uint32_t i = 0; i < count && ifd + 14 + size_t(i) * 12 <= n; ++i) visit(ifd + 2 + size_t(i) * 12);
    };

    size_t exifIfd = 0;
    entries(get(4, 4), [&](size_t e) { if (get(e, 2) == 0x8769) exifIfd = get(e + 8, 4); });
    if (!exifIfd) return;
    entries(exifIfd, [&](size_t e) {
        const uint32_t tag = get(e, 2), type = get(e + 2, 2);
        if (get(e + 4, 4) != 1 || (type != 3 && type != 4)) return;
        const uint32_t v = tag == 0xA001 ? 1 : tag == 0xA002 ? width : tag == 0xA003 ? height : 0;
        if (v && (type == 4 || v <= 0xFFFF)) put(e + 8, type == 3 ? 2 : 4, v);
    });
}

static uint32_t ReadBE32(const uint8_t* p)
{
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

static std::vector<uint8_t> NormalizeExifTiff(const uint8_t* d, size_t n)
{
    if (n >= 6 && memcmp(d, "Exif\0\0", 6) == 0) { d += 6; n -= 6; }
    else if (n >= 4)
    {
        const size_t t = static_cast<size_t>(4) + ReadBE32(d);
        if (t + 8 <= n && ((d[t] == 'I' && d[t + 1] == 'I') || (d[t] == 'M' && d[t + 1] == 'M')))
        { d += t; n -= t; }
    }
    if (n < 8) return {};
    if (!((d[0] == 'I' && d[1] == 'I') || (d[0] == 'M' && d[1] == 'M'))) return {};
    return std::vector<uint8_t>(d, d + n);
}

// Brotli stream -> bytes, capped so a crafted box cannot balloon memory
static std::vector<uint8_t> BrotliInflate(const uint8_t* in, size_t inSize)
{
    constexpr size_t kMaxOut = 4u << 20;
    std::vector<uint8_t> out;
    BrotliDecoderState* st = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
    if (!st) return out;
    uint8_t chunk[1 << 14];
    size_t availIn = inSize;
    const uint8_t* next = in;
    BrotliDecoderResult r;
    do
    {
        size_t availOut = sizeof(chunk);
        uint8_t* nextOut = chunk;
        r = BrotliDecoderDecompressStream(st, &availIn, &next, &availOut, &nextOut, nullptr);
        out.insert(out.end(), chunk, nextOut);
        if (out.size() > kMaxOut) { out.clear(); r = BROTLI_DECODER_RESULT_ERROR; }
    } while (r == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT);
    BrotliDecoderDestroyInstance(st);
    if (r != BROTLI_DECODER_RESULT_SUCCESS) out.clear();
    return out;
}

// A TIFF file's IFD0 describes its own strips, so only metadata tags are copied into a fresh EXIF block
static std::vector<uint8_t> ExifFromTiffFile(const uint8_t* t, size_t sz)
{
    if (sz < 8) return {};
    const bool le = (t[0] == 'I');
    auto rd16 = [&](size_t o) -> uint16_t {
        if (o + 2 > sz) return 0;
        return le ? uint16_t(t[o] | (t[o + 1] << 8)) : uint16_t((t[o] << 8) | t[o + 1]);
    };
    auto rd32 = [&](size_t o) -> uint32_t {
        if (o + 4 > sz) return 0;
        return le ? (uint32_t(t[o]) | uint32_t(t[o + 1]) << 8 | uint32_t(t[o + 2]) << 16 | uint32_t(t[o + 3]) << 24)
                  : (uint32_t(t[o]) << 24 | uint32_t(t[o + 1]) << 16 | uint32_t(t[o + 2]) << 8 | uint32_t(t[o + 3]));
    };
    if (rd16(2) != 42) return {};

    struct Ent { uint16_t tag, type; uint32_t cnt; std::vector<uint8_t> raw; };
    static const size_t kUnit[] = { 0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8 };
    size_t budget = 64 * 1024;
    auto readIfd = [&](size_t ifd, auto keep) {
        std::vector<Ent> out;
        if (ifd < 8 || ifd + 2 > sz) return out;
        const uint16_t count = std::min<uint16_t>(rd16(ifd), 512);
        for (uint16_t i = 0; i < count; ++i)
        {
            const size_t e = ifd + 2 + static_cast<size_t>(i) * 12;
            if (e + 12 > sz) break;
            const uint16_t tag = rd16(e), type = rd16(e + 2);
            const uint32_t cnt = rd32(e + 4);
            if (!keep(tag) || type < 1 || type > 10 || cnt == 0 || cnt > 4096) continue;
            const size_t total = kUnit[type] * cnt;
            const size_t at = total > 4 ? rd32(e + 8) : e + 8;
            if (total > 4096 || total > budget || at + total > sz) continue;
            budget -= total;
            out.push_back({ tag, type, cnt, std::vector<uint8_t>(t + at, t + at + total) });
        }
        return out;
    };
    auto findPtr = [&](size_t ifd, uint16_t want) -> uint32_t {
        if (ifd + 2 > sz) return 0;
        const uint16_t count = std::min<uint16_t>(rd16(ifd), 512);
        for (uint16_t i = 0; i < count; ++i)
        {
            const size_t e = ifd + 2 + static_cast<size_t>(i) * 12;
            if (e + 12 > sz) break;
            if (rd16(e) == want) return rd32(e + 8);
        }
        return 0;
    };

    const uint32_t ifd0 = rd32(4);
    auto base = readIfd(ifd0, [](uint16_t g) {
        return g == 0x010E || g == 0x010F || g == 0x0110 || g == 0x0112 || g == 0x0131 ||
               g == 0x0132 || g == 0x013B || g == 0x8298;
    });
    auto exif = readIfd(findPtr(ifd0, 0x8769), [](uint16_t g) { return g != 0x927C && g != 0xA005 && g != 0x8769; });
    auto gps  = readIfd(findPtr(ifd0, 0x8825), [](uint16_t) { return true; });
    if (base.empty() && exif.empty() && gps.empty()) return {};
    if (!exif.empty()) base.push_back({ 0x8769, 4, 1, std::vector<uint8_t>(4, 0) });
    if (!gps.empty())  base.push_back({ 0x8825, 4, 1, std::vector<uint8_t>(4, 0) });

    std::vector<uint8_t> o(8, 0);
    auto put16 = [&](size_t at, uint16_t v) {
        o[at] = uint8_t(le ? v : v >> 8);
        o[at + 1] = uint8_t(le ? v >> 8 : v);
    };
    auto put32 = [&](size_t at, uint32_t v) {
        for (int k = 0; k < 4; ++k) o[at + k] = uint8_t(le ? v >> (8 * k) : v >> (24 - 8 * k));
    };
    o[0] = o[1] = le ? 'I' : 'M';
    put16(2, 42);
    put32(4, 8);

    auto writeIfd = [&](std::vector<Ent>& ents) {
        std::sort(ents.begin(), ents.end(), [](const Ent& a, const Ent& b) { return a.tag < b.tag; });
        size_t exifSlot = 0, gpsSlot = 0;
        if (o.size() & 1) o.push_back(0);
        const size_t start = o.size();
        o.resize(start + 2 + ents.size() * 12 + 4, 0);
        put16(start, static_cast<uint16_t>(ents.size()));
        for (size_t i = 0; i < ents.size(); ++i)
        {
            const size_t e = start + 2 + i * 12;
            put16(e, ents[i].tag);
            put16(e + 2, ents[i].type);
            put32(e + 4, ents[i].cnt);
            if (ents[i].tag == 0x8769) exifSlot = e + 8;
            if (ents[i].tag == 0x8825) gpsSlot = e + 8;
            if (ents[i].raw.size() <= 4)
                memcpy(&o[e + 8], ents[i].raw.data(), ents[i].raw.size());
            else
            {
                if (o.size() & 1) o.push_back(0);
                put32(e + 8, static_cast<uint32_t>(o.size()));
                o.insert(o.end(), ents[i].raw.begin(), ents[i].raw.end());
            }
        }
        return std::pair<size_t, size_t>(exifSlot, gpsSlot);
    };

    const auto [exifSlot, gpsSlot] = writeIfd(base);
    if (exifSlot)
    {
        if (o.size() & 1) o.push_back(0);
        put32(exifSlot, static_cast<uint32_t>(o.size()));
        writeIfd(exif);
    }
    if (gpsSlot)
    {
        if (o.size() & 1) o.push_back(0);
        put32(gpsSlot, static_cast<uint32_t>(o.size()));
        writeIfd(gps);
    }
    return o;
}

// Orientation is reset to 1 because the saved pixels are already upright.
static std::vector<uint8_t> ExtractExifTiff(const std::wstring& srcPath)
{
    if (srcPath.empty()) return {};
    const auto b = ReadFileBytes(srcPath);
    const size_t n = b.size();
    std::vector<uint8_t> out;

    if (n > 12 && b[0] == 0xFF && b[1] == 0xD8)
    {
        size_t p = 2;
        while (p + 4 <= n && b[p] == 0xFF)
        {
            const uint8_t m = b[p + 1];
            if (m == 0xDA || m == 0xD9) break;
            if (m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { p += 2; continue; }
            const size_t len = (size_t(b[p + 2]) << 8) | b[p + 3];
            if (len < 2 || p + 2 + len > n) break;
            if (m == 0xE1 && len >= 8 && memcmp(&b[p + 4], "Exif\0\0", 6) == 0)
            { out = NormalizeExifTiff(&b[p + 4], len - 2); break; }
            p += 2 + len;
        }
    }
    else if (n > 8 && (memcmp(b.data(), "II\x2a\0", 4) == 0 || memcmp(b.data(), "MM\0\x2a", 4) == 0))
    {
        out = ExifFromTiffFile(b.data(), n);
    }
    else if (n > 8 && memcmp(b.data(), "\x89PNG\r\n\x1a\n", 8) == 0)
    {
        size_t p = 8;
        while (p + 12 <= n)
        {
            const uint32_t len = ReadBE32(&b[p]);
            if (p + 12 + static_cast<size_t>(len) > n) break;
            if (memcmp(&b[p + 4], "eXIf", 4) == 0)
            { out = NormalizeExifTiff(&b[p + 8], len); break; }
            p += 12 + static_cast<size_t>(len);
        }
    }
    else if (n > 12 && memcmp(&b[0], "RIFF", 4) == 0 && memcmp(&b[8], "WEBP", 4) == 0)
    {
        WebPData wd = { b.data(), n };
        if (WebPDemuxer* dmx = WebPDemux(&wd))
        {
            WebPChunkIterator ci{};
            if (WebPDemuxGetChunk(dmx, "EXIF", 1, &ci))
            {
                out = NormalizeExifTiff(ci.chunk.bytes, ci.chunk.size);
                WebPDemuxReleaseChunkIterator(&ci);
            }
            WebPDemuxDelete(dmx);
        }
    }
    else if (n > 12 && memcmp(b.data(), "\0\0\0\x0c" "JXL \r\n\x87\n", 12) == 0)
    {
        // JXL container: ISO BMFF boxes; EXIF lives in an "Exif" box, or inside a "brob"
        // wrapper (brotli) whose payload starts with the real 4-char type
        size_t p = 0;
        while (p + 8 <= n)
        {
            uint64_t sz = ReadBE32(&b[p]);
            size_t   hdr = 8;
            if (sz == 1)
            {
                if (p + 16 > n) break;
                sz  = (uint64_t(ReadBE32(&b[p + 8])) << 32) | ReadBE32(&b[p + 12]);
                hdr = 16;
            }
            else if (sz == 0) sz = n - p;
            if (sz < hdr || sz > n - p) break;

            const uint8_t* payload = &b[p + hdr];
            const size_t   plen    = static_cast<size_t>(sz) - hdr;
            if (memcmp(&b[p + 4], "Exif", 4) == 0)
            { out = NormalizeExifTiff(payload, plen); break; }
            if (memcmp(&b[p + 4], "brob", 4) == 0 && plen > 4 && memcmp(payload, "Exif", 4) == 0)
            {
                const auto raw = BrotliInflate(payload + 4, plen - 4);
                if (!raw.empty()) out = NormalizeExifTiff(raw.data(), raw.size());
                break;
            }
            p += static_cast<size_t>(sz);
        }
    }
    else if (n > 12 && memcmp(&b[4], "ftyp", 4) == 0
             && (memcmp(&b[8], "avif", 4) == 0 || memcmp(&b[8], "avis", 4) == 0))
    {
        if (avifDecoder* dec = avifDecoderCreate())
        {
            dec->ignoreExif = AVIF_FALSE;
            if (avifDecoderSetIOMemory(dec, b.data(), n) == AVIF_RESULT_OK
                && avifDecoderParse(dec) == AVIF_RESULT_OK
                && dec->image && dec->image->exif.size > 0)
                out = NormalizeExifTiff(dec->image->exif.data, dec->image->exif.size);
            avifDecoderDestroy(dec);
        }
    }
    else if (n > 12 && memcmp(&b[4], "ftyp", 4) == 0)
    {
        if (heif_context* ctx = heif_context_alloc())
        {
            if (heif_context_read_from_memory_without_copy(ctx, b.data(), n, nullptr).code == heif_error_Ok)
            {
                heif_image_handle* h = nullptr;
                if (heif_context_get_primary_image_handle(ctx, &h).code == heif_error_Ok)
                {
                    if (heif_image_handle_get_number_of_metadata_blocks(h, "Exif") > 0)
                    {
                        heif_item_id id = 0;
                        heif_image_handle_get_list_of_metadata_block_IDs(h, "Exif", &id, 1);
                        const size_t sz = heif_image_handle_get_metadata_size(h, id);
                        std::vector<uint8_t> buf(sz);
                        if (sz > 0 && heif_image_handle_get_metadata(h, id, buf.data()).code == heif_error_Ok)
                            out = NormalizeExifTiff(buf.data(), sz);
                    }
                    heif_image_handle_release(h);
                }
            }
            heif_context_free(ctx);
        }
    }

    if (!out.empty()) PatchExifOrientation(out, 1);
    return out;
}

static bool JpegHasExif(const std::vector<uint8_t>& b)
{
    size_t p = 2;
    while (p + 4 <= b.size() && b[p] == 0xFF)
    {
        const uint8_t m = b[p + 1];
        if (m == 0xDA || m == 0xD9) break;
        const size_t len = (size_t(b[p + 2]) << 8) | b[p + 3];
        if (len < 2 || p + 2 + len > b.size()) break;
        if (m == 0xE1 && len >= 8 && memcmp(&b[p + 4], "Exif\0\0", 6) == 0) return true;
        p += 2 + len;
    }
    return false;
}

static void JpegPatchPixelInfo(std::vector<uint8_t>& b, UINT width, UINT height)
{
    size_t p = 2;
    while (p + 4 <= b.size() && b[p] == 0xFF && b[p + 1] != 0xDA)
    {
        const size_t len = (size_t(b[p + 2]) << 8) | b[p + 3];
        if (len < 2 || p + 2 + len > b.size()) return;
        if (b[p + 1] == 0xE1 && len >= 8 && memcmp(&b[p + 4], "Exif\0\0", 6) == 0)
            PatchExifPixelInfo(&b[p + 4] + 6, len - 8, width, height);
        p += 2 + len;
    }
}

static void JpegInsertExif(std::vector<uint8_t>& b, const std::vector<uint8_t>& tiff)
{
    if (b.size() < 6 || b[0] != 0xFF || b[1] != 0xD8 || tiff.empty()) return;
    if (tiff.size() + 8 > 0xFFFF || JpegHasExif(b)) return;
    size_t pos = 2;
    if (b[2] == 0xFF && b[3] == 0xE0) pos = 4 + ((size_t(b[4]) << 8) | b[5]);
    if (pos > b.size()) return;

    const size_t len = 2 + 6 + tiff.size();
    std::vector<uint8_t> seg = { 0xFF, 0xE1, uint8_t(len >> 8), uint8_t(len & 0xFF),
                                 'E', 'x', 'i', 'f', 0, 0 };
    seg.insert(seg.end(), tiff.begin(), tiff.end());
    b.insert(b.begin() + pos, seg.begin(), seg.end());
}

static uint32_t Crc32(const uint8_t* d, size_t n)
{
    static uint32_t table[256];
    static bool ready = false;
    if (!ready)
    {
        for (uint32_t i = 0; i < 256; ++i)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        ready = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ d[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static void PngInsertExif(std::vector<uint8_t>& b, const std::vector<uint8_t>& tiff)
{
    constexpr size_t kAfterIhdr = 8 + 12 + 13;
    if (b.size() < kAfterIhdr || memcmp(b.data(), "\x89PNG\r\n\x1a\n", 8) != 0 || tiff.empty()) return;

    std::vector<uint8_t> chunk;
    const uint32_t len = static_cast<uint32_t>(tiff.size());
    chunk.insert(chunk.end(), { uint8_t(len >> 24), uint8_t(len >> 16), uint8_t(len >> 8), uint8_t(len) });
    chunk.insert(chunk.end(), { 'e', 'X', 'I', 'f' });
    chunk.insert(chunk.end(), tiff.begin(), tiff.end());
    const uint32_t crc = Crc32(chunk.data() + 4, 4 + tiff.size());
    chunk.insert(chunk.end(), { uint8_t(crc >> 24), uint8_t(crc >> 16), uint8_t(crc >> 8), uint8_t(crc) });
    b.insert(b.begin() + kAfterIhdr, chunk.begin(), chunk.end());
}

// Rewrites a finished file through a temp file so a failed write cannot truncate the output.
static bool RewriteFileBytes(const std::wstring& path, const std::vector<uint8_t>& bytes)
{
    const std::wstring tmp = path + L".lumtmp";
    if (!WriteAllBytes(tmp, bytes.data(), static_cast<DWORD>(bytes.size()))) { DeleteFileW(tmp.c_str()); return false; }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    { DeleteFileW(tmp.c_str()); return false; }
    return true;
}

static void ApplyExifToWicFrame(IWICBitmapFrameEncode* frame, const std::vector<uint8_t>& t)
{
    IWICMetadataQueryWriter* qw = nullptr;
    if (!frame || t.size() < 8 || FAILED(frame->GetMetadataQueryWriter(&qw)) || !qw) return;

    const bool le = (t[0] == 'I');
    const size_t sz = t.size();
    auto rd16 = [&](size_t o) -> uint16_t {
        if (o + 2 > sz) return 0;
        return le ? uint16_t(t[o] | (t[o + 1] << 8)) : uint16_t((t[o] << 8) | t[o + 1]);
    };
    auto rd32 = [&](size_t o) -> uint32_t {
        if (o + 4 > sz) return 0;
        return le ? (uint32_t(t[o]) | uint32_t(t[o + 1]) << 8 | uint32_t(t[o + 2]) << 16 | uint32_t(t[o + 3]) << 24)
                  : (uint32_t(t[o]) << 24 | uint32_t(t[o + 1]) << 16 | uint32_t(t[o + 2]) << 8 | uint32_t(t[o + 3]));
    };

    enum Scope { kIfd0, kExif, kGps };
    size_t budget = 64 * 1024;  // caps total copied bytes so crafted entries sharing one offset cannot amplify work
    auto copyIfd = [&](auto&& self, size_t ifd, const wchar_t* prefix, Scope scope) -> void
    {
        if (ifd + 2 > sz) return;
        const uint16_t count = std::min<uint16_t>(rd16(ifd), 512);
        for (uint16_t i = 0; i < count; ++i)
        {
            const size_t e = ifd + 2 + static_cast<size_t>(i) * 12;
            if (e + 12 > sz) break;
            const uint16_t tag = rd16(e), type = rd16(e + 2);
            const uint32_t cnt = rd32(e + 4);

            if (scope == kIfd0 && tag == 0x8769) { self(self, rd32(e + 8), L"/ifd/exif", kExif); continue; }
            if (scope == kIfd0 && tag == 0x8825) { self(self, rd32(e + 8), L"/ifd/gps", kGps); continue; }
            if (scope == kIfd0 && tag != 0x010E && tag != 0x010F && tag != 0x0110 &&
                tag != 0x0131 && tag != 0x0132 && tag != 0x013B && tag != 0x8298) continue;
            if (scope == kExif && (tag == 0x927C || tag == 0xA005 || tag == 0x8769)) continue;

            static const size_t kUnit[] = { 0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8 };
            if (type < 1 || type > 10 || cnt == 0) continue;
            const size_t total = kUnit[type] * cnt;
            size_t at = e + 8;
            if (total > 4) at = rd32(e + 8);
            if (at + total > sz || total > 4096 || total > budget) continue;
            budget -= total;

            PROPVARIANT pv;
            PropVariantInit(&pv);
            std::vector<uint16_t> v16;
            std::vector<uint32_t> v32;
            std::vector<uint64_t> v64;
            std::vector<uint8_t>  v8(t.begin() + at, t.begin() + at + total);
            std::vector<char>     str;
            bool ok = true;

            switch (type)
            {
            case 2:
                str.assign(v8.begin(), v8.end());
                str.push_back('\0');
                pv.vt = VT_LPSTR;
                pv.pszVal = str.data();
                break;
            case 1:
                if (cnt == 1) { pv.vt = VT_UI1; pv.bVal = v8[0]; }
                else { pv.vt = VT_VECTOR | VT_UI1; pv.caub.cElems = cnt; pv.caub.pElems = v8.data(); }
                break;
            case 7:
                pv.vt = VT_BLOB;
                pv.blob.cbSize = static_cast<ULONG>(total);
                pv.blob.pBlobData = v8.data();
                break;
            case 3:
                for (uint32_t k = 0; k < cnt; ++k) v16.push_back(rd16(at + k * 2));
                if (cnt == 1) { pv.vt = VT_UI2; pv.uiVal = v16[0]; }
                else { pv.vt = VT_VECTOR | VT_UI2; pv.caui.cElems = cnt; pv.caui.pElems = v16.data(); }
                break;
            case 4:
                for (uint32_t k = 0; k < cnt; ++k) v32.push_back(rd32(at + k * 4));
                if (cnt == 1) { pv.vt = VT_UI4; pv.ulVal = v32[0]; }
                else { pv.vt = VT_VECTOR | VT_UI4; pv.caul.cElems = cnt; pv.caul.pElems = reinterpret_cast<ULONG*>(v32.data()); }
                break;
            case 5:
                for (uint32_t k = 0; k < cnt; ++k)
                    v64.push_back(uint64_t(rd32(at + k * 8)) | (uint64_t(rd32(at + k * 8 + 4)) << 32));
                if (cnt == 1) { pv.vt = VT_UI8; pv.uhVal.QuadPart = v64[0]; }
                else { pv.vt = VT_VECTOR | VT_UI8; pv.cauh.cElems = cnt; pv.cauh.pElems = reinterpret_cast<ULARGE_INTEGER*>(v64.data()); }
                break;
            default:
                ok = false;
            }
            if (!ok) continue;

            const std::wstring name = std::wstring(prefix) + L"/{ushort=" + std::to_wstring(tag) + L"}";
            qw->SetMetadataByName(name.c_str(), &pv);
        }
    };

    copyIfd(copyIfd, rd32(4), L"/ifd", kIfd0);
    qw->Release();
}

static bool WriteGifPixels(IWICImagingFactory* wic, IWICBitmapFrameEncode* frame,
                           const uint8_t* bgraStraight, UINT width, UINT height)
{
    std::vector<uint32_t> px(static_cast<size_t>(width) * height);
    memcpy(px.data(), bgraStraight, px.size() * 4);
    for (auto& c : px) c = (c >> 24) < 128 ? 0u : c | 0xFF000000u;
    std::vector<WICColor> used(px.begin(), px.end());
    std::sort(used.begin(), used.end());
    used.erase(std::unique(used.begin(), used.end()), used.end());
    const bool hasAlpha = used.front() == 0;

    IWICBitmap*          bmp  = nullptr;
    IWICPalette*         pal  = nullptr;
    IWICFormatConverter* conv = nullptr;
    HRESULT hr = wic->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppBGRA, width * 4,
                                             width * height * 4, reinterpret_cast<BYTE*>(px.data()), &bmp);
    if (SUCCEEDED(hr)) hr = wic->CreatePalette(&pal);
    const bool exact = used.size() <= 256;
    if (SUCCEEDED(hr)) hr = exact ? pal->InitializeCustom(used.data(), static_cast<UINT>(used.size()))
                                  : pal->InitializeFromBitmap(bmp, 256, hasAlpha);
    if (SUCCEEDED(hr) && !exact) hr = wic->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr) && !exact) hr = conv->Initialize(bmp, GUID_WICPixelFormat8bppIndexed, WICBitmapDitherTypeErrorDiffusion,
                                             pal, 50.0, WICBitmapPaletteTypeCustom);
    WICPixelFormatGUID pixFmt = GUID_WICPixelFormat8bppIndexed;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&pixFmt);
    if (SUCCEEDED(hr)) hr = frame->SetPalette(pal);
    if (SUCCEEDED(hr) && hasAlpha)
    {
        // The encoder does not mark the palette's transparent entry on its own
        WICColor colors[256] = {};
        UINT count = 0;
        pal->GetColors(256, colors, &count);
        IWICMetadataQueryWriter* qWr = nullptr;
        hr = frame->GetMetadataQueryWriter(&qWr);
        for (UINT i = 0; SUCCEEDED(hr) && i < count; ++i)
        {
            if (colors[i] >> 24) continue;
            PROPVARIANT pv;
            PropVariantInit(&pv);
            pv.vt      = VT_BOOL;
            pv.boolVal = VARIANT_TRUE;
            hr = qWr->SetMetadataByName(L"/grctlext/TransparencyFlag", &pv);
            pv.vt   = VT_UI1;
            pv.bVal = static_cast<UCHAR>(i);
            if (SUCCEEDED(hr)) hr = qWr->SetMetadataByName(L"/grctlext/TransparentColorIndex", &pv);
            break;
        }
        if (qWr) qWr->Release();
    }
    if (SUCCEEDED(hr) && exact)
    {
        // WIC's converter picks approximate entries even when the palette holds the exact colour
        std::vector<uint8_t> idx(px.size());
        for (size_t i = 0; i < px.size(); ++i)
            idx[i] = static_cast<uint8_t>(std::lower_bound(used.begin(), used.end(), px[i]) - used.begin());
        hr = frame->WritePixels(height, width, static_cast<UINT>(idx.size()), idx.data());
    }
    else if (SUCCEEDED(hr)) hr = frame->WriteSource(conv, nullptr);

    if (conv) conv->Release();
    if (pal)  pal->Release();
    if (bmp)  bmp->Release();
    return SUCCEEDED(hr);
}

// WIC encoder: JPEG, PNG, BMP, TIFF, GIF
// sourcePath: dolu ise kaynak dosyanın EXIF/metadata blokları kopyalanır ve
//             Orientation etiketi 1 (normal) olarak sıfırlanır (pikseller zaten döndürülmüş).
static bool SaveImageWIC(const std::wstring& path, const GUID& fmt,
                          const uint8_t* bgraStraight, UINT width, UINT height,
                          const std::wstring& sourcePath = L"", int jpegQuality = 0,
                          const std::vector<uint8_t>& exifTiff = std::vector<uint8_t>())
{
    IWICImagingFactory* wic = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))))
        return false;

    bool isJpeg = (fmt == GUID_ContainerFormatJpeg);
    bool isTiff = (fmt == GUID_ContainerFormatTiff);
    bool isGif  = (fmt == GUID_ContainerFormatGif);

    IWICBitmapDecoder*   srcDecoder  = nullptr;
    IWICBitmapFrameDecode* srcFrame  = nullptr;
    IWICMetadataBlockReader* blkRdr  = nullptr;

    if (!sourcePath.empty() && (isJpeg || isTiff))
    {
        if (SUCCEEDED(wic->CreateDecoderFromFilename(
                sourcePath.c_str(), nullptr, GENERIC_READ,
                WICDecodeMetadataCacheOnLoad, &srcDecoder)))
        {
            if (SUCCEEDED(srcDecoder->GetFrame(0, &srcFrame)))
                srcFrame->QueryInterface(IID_IWICMetadataBlockReader,
                                         reinterpret_cast<void**>(&blkRdr));
        }
    }

    IWICStream* stream = nullptr;
    HRESULT hr = wic->CreateStream(&stream);
    if (FAILED(hr)) goto cleanup_early;
    hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (FAILED(hr)) { stream->Release(); stream = nullptr; goto cleanup_early; }

    {
        IWICBitmapEncoder* encoder = nullptr;
        hr = wic->CreateEncoder(fmt, nullptr, &encoder);
        if (FAILED(hr)) { stream->Release(); goto cleanup_early; }
        hr = encoder->Initialize(stream, WICBitmapEncoderNoCache);
        if (FAILED(hr)) { encoder->Release(); stream->Release(); goto cleanup_early; }

        IWICBitmapFrameEncode* frame = nullptr;
        IPropertyBag2* props = nullptr;
        hr = encoder->CreateNewFrame(&frame, &props);
        if (FAILED(hr)) { encoder->Release(); stream->Release(); goto cleanup_early; }

        if (isJpeg && props) {
            PROPBAG2 opt{};
            opt.pstrName = const_cast<OLECHAR*>(L"ImageQuality");
            VARIANT var{};
            var.vt     = VT_R4;
            var.fltVal = jpegQuality > 0 ? jpegQuality / 100.0f : 0.92f;
            props->Write(1, &opt, &var);
        }
        frame->Initialize(props);  // props (or nullptr) geçirilmeli; Release'den önce
        if (props) props->Release();
        frame->SetSize(width, height);
        WICPixelFormatGUID pixFmt = isJpeg ? GUID_WICPixelFormat24bppBGR
                                           : GUID_WICPixelFormat32bppBGRA;
        frame->SetPixelFormat(&pixFmt);

        // Metadata kopyala (JPEG / TIFF)
        if (isTiff && !exifTiff.empty())
            ApplyExifToWicFrame(frame, exifTiff);
        else if (blkRdr)
        {
            IWICMetadataBlockWriter* blkWr = nullptr;
            if (SUCCEEDED(frame->QueryInterface(IID_IWICMetadataBlockWriter,
                                                reinterpret_cast<void**>(&blkWr))))
            {
                blkWr->InitializeFromBlockReader(blkRdr);  // hata varsa yoksay, metadata olmadan devam
                blkWr->Release();
            }

            // Orientation = 1 (Normal): pikseller zaten fiziksel olarak döndürülmüş
            IWICMetadataQueryWriter* qWr = nullptr;
            if (SUCCEEDED(frame->GetMetadataQueryWriter(&qWr)))
            {
                PROPVARIANT pv;
                PropVariantInit(&pv);
                pv.vt    = VT_UI2;
                pv.uiVal = 1;
                if (isJpeg) qWr->SetMetadataByName(L"/app1/ifd/{ushort=274}", &pv);
                if (isTiff) qWr->SetMetadataByName(L"/ifd/{ushort=274}",      &pv);
                if (isTiff) qWr->RemoveMetadataByName(L"/ifd/{ushort=34675}");  // source color profile
                PropVariantClear(&pv);
                qWr->Release();
            }
        }

        bool ok = false;
        if (isGif) {
            ok = WriteGifPixels(wic, frame, bgraStraight, width, height);
        } else if (isJpeg) {
            std::vector<uint8_t> bgr(static_cast<size_t>(width) * height * 3);
            for (UINT i = 0; i < width * height; ++i) {
                bgr[i * 3 + 0] = bgraStraight[i * 4 + 0];
                bgr[i * 3 + 1] = bgraStraight[i * 4 + 1];
                bgr[i * 3 + 2] = bgraStraight[i * 4 + 2];
            }
            ok = SUCCEEDED(frame->WritePixels(height, width * 3,
                                              static_cast<UINT>(bgr.size()), bgr.data()));
        } else {
            ok = SUCCEEDED(frame->WritePixels(height, width * 4, width * height * 4,
                                              const_cast<uint8_t*>(bgraStraight)));
        }
        ok = ok && SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());

        frame->Release();
        encoder->Release();
        stream->Release();

        if (blkRdr)   blkRdr->Release();
        if (srcFrame) srcFrame->Release();
        if (srcDecoder) srcDecoder->Release();
        wic->Release();
        return ok;
    }

cleanup_early:
    if (blkRdr)    blkRdr->Release();
    if (srcFrame)  srcFrame->Release();
    if (srcDecoder) srcDecoder->Release();
    wic->Release();
    return false;
}

// WebP encoder: libwebp (sourcePath varsa EXIF chunk kopyalanır)
static bool SaveImageWebP(const std::wstring& path, const uint8_t* bgraStraight,
                           UINT width, UINT height,
                           const std::vector<uint8_t>& exifChunk,
                           int quality = 0, bool lossless = false)
{
    // BGRA → RGBA
    std::vector<uint8_t> rgba(static_cast<size_t>(width) * height * 4);
    for (UINT i = 0; i < width * height; ++i) {
        rgba[i * 4 + 0] = bgraStraight[i * 4 + 2];
        rgba[i * 4 + 1] = bgraStraight[i * 4 + 1];
        rgba[i * 4 + 2] = bgraStraight[i * 4 + 0];
        rgba[i * 4 + 3] = bgraStraight[i * 4 + 3];
    }
    uint8_t* output = nullptr;
    size_t outputSize = lossless
        ? WebPEncodeLosslessRGBA(rgba.data(), static_cast<int>(width),
                                 static_cast<int>(height),
                                 static_cast<int>(width * 4), &output)
        : WebPEncodeRGBA(rgba.data(), static_cast<int>(width),
                         static_cast<int>(height),
                         static_cast<int>(width * 4),
                         quality > 0 ? static_cast<float>(quality) : 90.0f, &output);
    if (!output || outputSize == 0) { WebPFree(output); return false; }

    bool ok = false;
    if (exifChunk.empty())
    {
        // EXIF yoksa doğrudan yaz
        ok = WriteAllBytes(path, output, static_cast<DWORD>(outputSize));
    }
    else
    {
        WebPData encodedWebP = { output, outputSize };
        WebPMux* mux = WebPMuxCreate(&encodedWebP, 0);
        if (mux)
        {
            WebPData exifData = { exifChunk.data(), exifChunk.size() };
            WebPMuxSetChunk(mux, "EXIF", &exifData, 0);

            WebPData assembled = { nullptr, 0 };
            if (WebPMuxAssemble(mux, &assembled) == WEBP_MUX_OK)
            {
                ok = WriteAllBytes(path, assembled.bytes, static_cast<DWORD>(assembled.size));
                WebPDataClear(&assembled);
            }
            WebPMuxDelete(mux);
        }
        if (!ok)
            ok = WriteAllBytes(path, output, static_cast<DWORD>(outputSize));  // fallback: EXIF'siz yaz
    }
    WebPFree(output);
    return ok;
}

// libheif's HEVC encoder defaults to its slowest-quality preset; a viewer's "convert"
// button wants the fast one. Unknown parameter names (AV1 plugin) just return an
// error, which is ignored on purpose.
static void ApplyFastHeicPreset(heif_encoder* enc)
{
    heif_encoder_set_parameter(enc, "preset", "veryfast");
    heif_encoder_set_parameter(enc, "tu-intra-depth", "1");
}

// HEIC encoder: libheif (HEVC; AV1 fallback)
static bool SaveImageHEIC(const std::wstring& path, const uint8_t* bgraStraight,
                           UINT width, UINT height,
                           const std::vector<uint8_t>& exifTiff, int quality = 0)
{
    heif_context* ctx = heif_context_alloc();
    if (!ctx) return false;

    heif_encoder* enc = nullptr;
    heif_error err = heif_context_get_encoder_for_format(ctx, heif_compression_HEVC, &enc);
    if (err.code != heif_error_Ok)
        err = heif_context_get_encoder_for_format(ctx, heif_compression_AV1, &enc);
    if (err.code != heif_error_Ok) { heif_context_free(ctx); return false; }

    heif_encoder_set_lossy_quality(enc, quality > 0 ? quality : 85);
    ApplyFastHeicPreset(enc);

    bool hasAlpha = false;
    for (UINT i = 0; i < width * height; ++i)
        if (bgraStraight[i * 4 + 3] < 255) { hasAlpha = true; break; }

    heif_image* img = nullptr;
    heif_chroma chroma = hasAlpha ? heif_chroma_interleaved_RGBA : heif_chroma_interleaved_RGB;
    err = heif_image_create(static_cast<int>(width), static_cast<int>(height),
                            heif_colorspace_RGB, chroma, &img);
    if (err.code != heif_error_Ok) { heif_encoder_release(enc); heif_context_free(ctx); return false; }

    err = heif_image_add_plane(img, heif_channel_interleaved,
                               static_cast<int>(width), static_cast<int>(height),
                               hasAlpha ? 32 : 24);
    if (err.code != heif_error_Ok) {
        heif_image_release(img); heif_encoder_release(enc); heif_context_free(ctx); return false;
    }

    int stride = 0;
    uint8_t* plane = heif_image_get_plane(img, heif_channel_interleaved, &stride);

    for (UINT y = 0; y < height; ++y)
        for (UINT x = 0; x < width; ++x) {
            const uint8_t* s = bgraStraight + (y * width + x) * 4;
            uint8_t* d = plane + y * stride + x * (hasAlpha ? 4 : 3);
            d[0] = s[2]; d[1] = s[1]; d[2] = s[0];
            if (hasAlpha) d[3] = s[3];
        }

    // Windows decodes the file as BT.709 whatever the profile says; without a profile libheif writes BT.601
    heif_color_profile_nclx* nclx = heif_nclx_color_profile_alloc();
    heif_encoding_options* opts = heif_encoding_options_alloc();
    if (nclx)
    {
        heif_nclx_color_profile_set_color_primaries(nclx, heif_color_primaries_ITU_R_BT_709_5);
        heif_nclx_color_profile_set_transfer_characteristics(nclx, heif_transfer_characteristic_IEC_61966_2_1);
        heif_nclx_color_profile_set_matrix_coefficients(nclx, heif_matrix_coefficients_ITU_R_BT_709_5);
        nclx->full_range_flag = 1;
        opts->output_nclx_profile = nclx;
        opts->macOS_compatibility_workaround_no_nclx_profile = 0;
    }
    heif_image_handle* outHandle = nullptr;
    err = heif_context_encode_image(ctx, img, enc, opts, &outHandle);
    heif_encoding_options_free(opts);

    // Filmstrip ve hızlı önizleme için gömülü thumbnail ekle.
    // bgraStraight üzerinden önceden ölçeklenerek fresh encoder ile encode edilir;
    // ana encode'da kullanılan enc'yi yeniden kullanmak libheif'in thumbnail encode
    // etmemesine yol açabilir ve kullanıcı tam decode (~1-3s) bitene kadar boş ekran görür.
    if (err.code == heif_error_Ok && outHandle) {
        // 512px sınırına ölçekle, en-boy oranını koru
        UINT tW, tH;
        if (width >= height) { tW = (width  < 512u ? width  : 512u); tH = max(1u, height * tW / width); }
        else                  { tH = (height < 512u ? height : 512u); tW = max(1u, width  * tH / height); }

        // bgraStraight → RGB(/RGBA) nearest-neighbor küçük resim
        const UINT bpp = hasAlpha ? 4u : 3u;
        std::vector<uint8_t> thumbRgb(static_cast<size_t>(tW) * tH * bpp);
        for (UINT ty = 0; ty < tH; ++ty) {
            const UINT sy = ty * height / tH;
            for (UINT tx = 0; tx < tW; ++tx) {
                const UINT sx = tx * width / tW;
                const uint8_t* s = bgraStraight + (sy * width + sx) * 4;
                uint8_t* d = thumbRgb.data() + (ty * tW + tx) * bpp;
                d[0] = s[2]; d[1] = s[1]; d[2] = s[0];   // BGR → RGB
                if (hasAlpha) d[3] = s[3];
            }
        }

        heif_image* tImg = nullptr;
        heif_chroma tChroma = hasAlpha ? heif_chroma_interleaved_RGBA : heif_chroma_interleaved_RGB;
        if (heif_image_create(static_cast<int>(tW), static_cast<int>(tH),
                              heif_colorspace_RGB, tChroma, &tImg).code == heif_error_Ok) {
            if (heif_image_add_plane(tImg, heif_channel_interleaved,
                                     static_cast<int>(tW), static_cast<int>(tH),
                                     hasAlpha ? 32 : 24).code == heif_error_Ok) {
                int tStride = 0;
                uint8_t* tPlane = heif_image_get_plane(tImg, heif_channel_interleaved, &tStride);
                for (UINT ty = 0; ty < tH; ++ty)
                    memcpy(tPlane + static_cast<ptrdiff_t>(ty) * tStride,
                           thumbRgb.data() + static_cast<size_t>(ty) * tW * bpp,
                           static_cast<size_t>(tW) * bpp);

                heif_encoder* tEnc = nullptr;
                heif_context_get_encoder_for_format(ctx, heif_compression_HEVC, &tEnc);
                if (!tEnc)
                    heif_context_get_encoder_for_format(ctx, heif_compression_AV1, &tEnc);
                if (tEnc) {
                    heif_encoder_set_lossy_quality(tEnc, 60);
                    ApplyFastHeicPreset(tEnc);
                    heif_encoding_options* tOpts   = heif_encoding_options_alloc();
                    tOpts->output_nclx_profile = nclx;
                    tOpts->macOS_compatibility_workaround_no_nclx_profile = nclx ? 0 : 1;
                    heif_image_handle*     tHandle = nullptr;
                    heif_context_encode_thumbnail(ctx, tImg, outHandle, tEnc, tOpts, 512, &tHandle);
                    heif_encoding_options_free(tOpts);
                    heif_encoder_release(tEnc);
                    if (tHandle) heif_image_handle_release(tHandle);
                }
            }
            heif_image_release(tImg);
        }
    }

    if (nclx) heif_nclx_color_profile_free(nclx);
    heif_image_release(img);
    heif_encoder_release(enc);

    if (err.code == heif_error_Ok && outHandle && !exifTiff.empty())
        heif_context_add_exif_metadata(ctx, outHandle, exifTiff.data(), static_cast<int>(exifTiff.size()));

    bool ok = false;
    if (err.code == heif_error_Ok) {
        char pathUtf8[MAX_PATH * 4]{};
        WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1,
                            pathUtf8, static_cast<int>(sizeof(pathUtf8)), nullptr, nullptr);
        ok = (heif_context_write_to_file(ctx, pathUtf8).code == heif_error_Ok);
    }
    if (outHandle) heif_image_handle_release(outHandle);
    heif_context_free(ctx);
    return ok;
}

static bool DrainJxlEncoder(JxlEncoder* enc, std::vector<uint8_t>& out)
{
    JxlEncoderCloseInput(enc);
    out.resize(1u << 16);
    uint8_t* next  = out.data();
    size_t   avail = out.size();
    JxlEncoderStatus status;
    while ((status = JxlEncoderProcessOutput(enc, &next, &avail)) == JXL_ENC_NEED_MORE_OUTPUT)
    {
        const size_t used = static_cast<size_t>(next - out.data());
        out.resize(out.size() * 2);
        next  = out.data() + used;
        avail = out.size() - used;
    }
    out.resize(static_cast<size_t>(next - out.data()));
    return status == JXL_ENC_SUCCESS;
}

// JXL encoder: libjxl (lossy, VarDCT; EXIF goes into an "Exif" box)
static bool SaveImageJXL(const std::wstring& path, const uint8_t* bgraStraight,
                          UINT width, UINT height,
                          const std::vector<uint8_t>& exifTiff, int quality = 0)
{
    bool hasAlpha = false;
    for (size_t i = 0, n = static_cast<size_t>(width) * height; i < n; ++i)
        if (bgraStraight[i * 4 + 3] < 255) { hasAlpha = true; break; }

    const uint32_t channels = hasAlpha ? 4u : 3u;
    const size_t   pixCount = static_cast<size_t>(width) * height;
    std::vector<uint8_t> rgb(pixCount * channels);
    for (size_t i = 0; i < pixCount; ++i)
    {
        const uint8_t* s = bgraStraight + i * 4;
        uint8_t*       d = rgb.data() + i * channels;
        d[0] = s[2]; d[1] = s[1]; d[2] = s[0];
        if (hasAlpha) d[3] = s[3];
    }

    JxlEncoder* enc = JxlEncoderCreate(nullptr);
    if (!enc) return false;
    void* runner = JxlThreadParallelRunnerCreate(nullptr, JxlThreadParallelRunnerDefaultNumWorkerThreads());

    auto finish = [&](bool ok) {
        JxlEncoderDestroy(enc);
        if (runner) JxlThreadParallelRunnerDestroy(runner);
        return ok;
    };

    if (runner && JxlEncoderSetParallelRunner(enc, JxlThreadParallelRunner, runner) != JXL_ENC_SUCCESS)
        return finish(false);
    if (!exifTiff.empty() && JxlEncoderUseBoxes(enc) != JXL_ENC_SUCCESS)
        return finish(false);

    JxlBasicInfo info;
    JxlEncoderInitBasicInfo(&info);
    info.xsize                    = width;
    info.ysize                    = height;
    info.bits_per_sample          = 8;
    info.exponent_bits_per_sample = 0;
    const bool lossless           = quality >= 100;  // distance 0 needs the original profile
    info.uses_original_profile    = lossless ? JXL_TRUE : JXL_FALSE;
    if (hasAlpha)
    {
        info.num_extra_channels = 1;
        info.alpha_bits         = 8;
        info.alpha_premultiplied = JXL_FALSE;
    }
    if (JxlEncoderSetBasicInfo(enc, &info) != JXL_ENC_SUCCESS) return finish(false);

    JxlColorEncoding color{};
    JxlColorEncodingSetToSRGB(&color, JXL_FALSE);
    if (JxlEncoderSetColorEncoding(enc, &color) != JXL_ENC_SUCCESS) return finish(false);

    JxlEncoderFrameSettings* fs = JxlEncoderFrameSettingsCreate(enc, nullptr);
    if (!fs) return finish(false);
    if (lossless)
        JxlEncoderSetFrameLossless(fs, JXL_TRUE);
    else
        JxlEncoderSetFrameDistance(fs, quality > 0 ? JxlEncoderDistanceFromQuality(static_cast<float>(quality)) : 1.0f);
    JxlEncoderFrameSettingsSetOption(fs, JXL_ENC_FRAME_SETTING_EFFORT, 5);

    const JxlPixelFormat fmt = { channels, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0 };
    if (JxlEncoderAddImageFrame(fs, &fmt, rgb.data(), rgb.size()) != JXL_ENC_SUCCESS)
        return finish(false);

    if (!exifTiff.empty())
    {
        // ISO BMFF Exif box: 4-byte big-endian offset to the TIFF header, then the TIFF data
        std::vector<uint8_t> box(4 + exifTiff.size(), 0);
        memcpy(box.data() + 4, exifTiff.data(), exifTiff.size());
        if (JxlEncoderAddBox(enc, "Exif", box.data(), box.size(), JXL_FALSE) != JXL_ENC_SUCCESS)
            return finish(false);
    }
    std::vector<uint8_t> out;
    if (!DrainJxlEncoder(enc, out)) return finish(false);
    return finish(WriteAllBytes(path, out.data(), static_cast<DWORD>(out.size())));
}

// ─── Lossless JPEG <-> JXL ───────────────────────────────────────────────────

static std::vector<uint8_t> JxlFromJpeg(const std::vector<uint8_t>& jpeg)
{
    std::vector<uint8_t> out;
    JxlEncoder* enc = JxlEncoderCreate(nullptr);
    if (!enc) return out;
    void* runner = JxlThreadParallelRunnerCreate(nullptr, JxlThreadParallelRunnerDefaultNumWorkerThreads());
    if (runner) JxlEncoderSetParallelRunner(enc, JxlThreadParallelRunner, runner);

    JxlEncoderFrameSettings* fs = JxlEncoderFrameSettingsCreate(enc, nullptr);
    const bool ok = fs
        && JxlEncoderStoreJPEGMetadata(enc, JXL_TRUE) == JXL_ENC_SUCCESS
        // DecodeJXL reads plain Exif boxes only, not brotli-compressed ones
        && JxlEncoderFrameSettingsSetOption(fs, JXL_ENC_FRAME_SETTING_JPEG_COMPRESS_BOXES, 0) == JXL_ENC_SUCCESS
        && JxlEncoderAddJPEGFrame(fs, jpeg.data(), jpeg.size()) == JXL_ENC_SUCCESS
        && DrainJxlEncoder(enc, out);
    if (!ok) out.clear();
    JxlEncoderDestroy(enc);
    if (runner) JxlThreadParallelRunnerDestroy(runner);
    return out;
}

static std::vector<uint8_t> JpegFromJxl(const std::vector<uint8_t>& jxl)
{
    constexpr size_t kMaxJpeg = size_t(1) << 30;
    std::vector<uint8_t> out;
    JxlDecoder* dec = JxlDecoderCreate(nullptr);
    if (!dec) return out;
    void* runner = JxlThreadParallelRunnerCreate(nullptr, JxlThreadParallelRunnerDefaultNumWorkerThreads());
    if (runner) JxlDecoderSetParallelRunner(dec, JxlThreadParallelRunner, runner);

    size_t used = 0;
    bool   done = false, started = false;
    if (JxlDecoderSubscribeEvents(dec, JXL_DEC_JPEG_RECONSTRUCTION | JXL_DEC_FULL_IMAGE) == JXL_DEC_SUCCESS
        && JxlDecoderSetInput(dec, jxl.data(), jxl.size()) == JXL_DEC_SUCCESS)
    {
        JxlDecoderCloseInput(dec);
        for (;;)
        {
            const JxlDecoderStatus st = JxlDecoderProcessInput(dec);
            if (st == JXL_DEC_JPEG_RECONSTRUCTION)
            {
                started = true;
                out.resize(jxl.size() + jxl.size() / 2 + 65536);
                if (JxlDecoderSetJPEGBuffer(dec, out.data(), out.size()) != JXL_DEC_SUCCESS) break;
            }
            else if (st == JXL_DEC_JPEG_NEED_MORE_OUTPUT)
            {
                used = out.size() - JxlDecoderReleaseJPEGBuffer(dec);
                if (out.size() >= kMaxJpeg) break;
                out.resize(out.size() * 2);
                if (JxlDecoderSetJPEGBuffer(dec, out.data() + used, out.size() - used) != JXL_DEC_SUCCESS) break;
            }
            else if (st == JXL_DEC_FULL_IMAGE && started)
            {
                used = out.size() - JxlDecoderReleaseJPEGBuffer(dec);
                done = true;
                break;
            }
            else break;
        }
    }
    JxlDecoderDestroy(dec);
    if (runner) JxlThreadParallelRunnerDestroy(runner);
    out.resize(done ? used : 0);
    return out;
}

// JPEG XL can only carry 8-bit Huffman-coded JPEGs with 1 or 3 channels; CMYK has 4
static bool CanJxlCarryJpeg(const std::vector<uint8_t>& b)
{
    size_t p = 2;
    while (p + 10 <= b.size() && b[p] == 0xFF)
    {
        const uint8_t m = b[p + 1];
        if (m == 0xFF) { ++p; continue; }
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC)
            return m <= 0xC2 && b[p + 4] == 8 && (b[p + 9] == 1 || b[p + 9] == 3);
        if (m == 0xDA || m == 0xD9) break;
        p += 2 + ((size_t(b[p + 2]) << 8) | b[p + 3]);
    }
    return false;
}

JpegRepack DetectJpegRepack(const std::wstring& path)
{
    const auto b = ReadFileBytes(path);
    const size_t n = b.size();
    if (n > 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF)
        return CanJxlCarryJpeg(b) ? JpegRepack::ToJxl : JpegRepack::None;
    if (n < 12 || memcmp(b.data(), "\0\0\0\x0c" "JXL \r\n\x87\n", 12) != 0) return JpegRepack::None;

    for (size_t p = 0; p + 8 <= n;)
    {
        if (memcmp(&b[p + 4], "jbrd", 4) == 0) return JpegRepack::FromJxl;
        uint64_t sz = ReadBE32(&b[p]);
        if (sz == 1 && p + 16 <= n) sz = (uint64_t(ReadBE32(&b[p + 8])) << 32) | ReadBE32(&b[p + 12]);
        if (sz < 8 || sz > n - p) break;
        p += static_cast<size_t>(sz);
    }
    return JpegRepack::None;
}

static bool RepackJpeg(const std::wstring& path, const std::wstring& format, const std::wstring& sourcePath)
{
    const auto src = ReadFileBytes(sourcePath);
    if (src.empty()) return false;
    std::vector<uint8_t> out;
    if (format == L"JXL")
    {
        out = JxlFromJpeg(src);
        if (out.empty() || JpegFromJxl(out) != src) return false;
    }
    else if (format == L"JPEG")
        out = JpegFromJxl(src);
    return !out.empty() && WriteAllBytes(path, out.data(), static_cast<DWORD>(out.size()));
}

// AVIF encoder: libavif + libaom (EXIF passed in as raw TIFF data)
static bool SaveImageAVIF(const std::wstring& path, const uint8_t* bgraStraight,
                           UINT width, UINT height,
                           const std::vector<uint8_t>& exifTiff, int quality = 0)
{
    bool hasAlpha = false;
    for (UINT i = 0; i < width * height; ++i)
        if (bgraStraight[i * 4 + 3] < 255) { hasAlpha = true; break; }

    avifImage* img = avifImageCreate(width, height, 8, AVIF_PIXEL_FORMAT_YUV420);
    if (!img) return false;

    img->colorPrimaries          = AVIF_COLOR_PRIMARIES_BT709;
    img->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_SRGB;
    img->matrixCoefficients      = AVIF_MATRIX_COEFFICIENTS_BT601;
    img->yuvRange                = AVIF_RANGE_FULL;

    // Orientation is already 1 in exifTiff (pixels are upright), so no irot/imir is implied
    if (!exifTiff.empty())
        avifImageSetMetadataExif(img, exifTiff.data(), exifTiff.size());

    avifRGBImage rgb{};
    avifRGBImageSetDefaults(&rgb, img);
    rgb.format      = AVIF_RGB_FORMAT_BGRA;
    rgb.depth       = 8;
    rgb.ignoreAlpha = hasAlpha ? AVIF_FALSE : AVIF_TRUE;  // skip the alpha plane for opaque images

    if (avifRGBImageAllocatePixels(&rgb) != AVIF_RESULT_OK) {
        avifImageDestroy(img); return false;
    }
    memcpy(rgb.pixels, bgraStraight, static_cast<size_t>(width) * height * 4);

    avifResult res = avifImageRGBToYUV(img, &rgb);
    avifRGBImageFreePixels(&rgb);
    if (res != AVIF_RESULT_OK) { avifImageDestroy(img); return false; }

    avifEncoder* encoder = avifEncoderCreate();
    if (!encoder) { avifImageDestroy(img); return false; }
    encoder->quality      = quality > 0 ? quality : 80;
    encoder->qualityAlpha = 100;  // AVIF_QUALITY_LOSSLESS
    encoder->speed        = 6;  // the codec default takes ~45 s for a 12 MP photo
    encoder->autoTiling   = AVIF_TRUE;  // lets libaom actually use several threads
    SYSTEM_INFO avifSi{};
    GetSystemInfo(&avifSi);
    encoder->maxThreads   = static_cast<int>(avifSi.dwNumberOfProcessors);

    avifRWData output = AVIF_DATA_EMPTY;
    res = avifEncoderWrite(encoder, img, &output);
    avifEncoderDestroy(encoder);
    avifImageDestroy(img);

    bool ok = (res == AVIF_RESULT_OK) && output.size > 0
           && WriteAllBytes(path, output.data, static_cast<DWORD>(output.size));
    avifRWDataFree(&output);
    return ok;
}

// ─── Ana kayıt dispatcher ──────────────────────────────────────────────────────

// Pixels are sRGB by now, but WIC copies the source's profile along with its metadata
static void JpegStripIcc(std::vector<uint8_t>& b)
{
    size_t p = 2;
    while (p + 4 <= b.size() && b[p] == 0xFF && b[p + 1] != 0xDA)
    {
        const size_t len = 2 + ((size_t(b[p + 2]) << 8) | b[p + 3]);
        if (len < 4 || p + len > b.size()) break;
        if (b[p + 1] == 0xE2 && len >= 16 && memcmp(&b[p + 4], "ICC_PROFILE", 12) == 0)
            b.erase(b.begin() + p, b.begin() + p + len);
        else p += len;
    }
}

static bool EncodeToFile(const std::wstring& path, const std::wstring& format,
                         const uint8_t* bgraPreMul, UINT width, UINT height,
                         const std::wstring& sourcePath, const SaveOptions& opts)
{
    if (!bgraPreMul || width == 0 || height == 0) return false;

    // Pre-multiplied → düz alfa kopyası (orijinal tampon değişmez)
    const UINT pixCount = width * height;
    std::vector<uint8_t> straight(bgraPreMul, bgraPreMul + static_cast<size_t>(pixCount) * 4);
    UnpremultiplyInPlace(straight.data(), pixCount);

    if (format == L"JPEG")
    {
        const int bg = opts.flattenBlack ? 0 : 255;
        uint8_t* p = straight.data();
        for (UINT i = 0; i < pixCount; ++i, p += 4)
        {
            const int a = p[3];
            if (a == 255) continue;
            p[0] = static_cast<uint8_t>((p[0] * a + bg * (255 - a) + 127) / 255);
            p[1] = static_cast<uint8_t>((p[1] * a + bg * (255 - a) + 127) / 255);
            p[2] = static_cast<uint8_t>((p[2] * a + bg * (255 - a) + 127) / 255);
            p[3] = 255;
        }
    }

    const uint8_t* px = straight.data();
    std::vector<uint8_t> exif = ExtractExifTiff(sourcePath);
    PatchExifPixelInfo(exif.data(), exif.size(), width, height);

    if (format == L"JPEG")
    {
        // WIC turns any other source's blocks into an orientation-only APP1, which would block the EXIF insert below
        bool srcJpeg = false;
        HANDLE hs = CreateFileW(sourcePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hs != INVALID_HANDLE_VALUE)
        {
            uint8_t sig[2] = {};
            DWORD got = 0;
            srcJpeg = ReadFile(hs, sig, 2, &got, nullptr) && got == 2 && sig[0] == 0xFF && sig[1] == 0xD8;
            CloseHandle(hs);
        }
        if (!SaveImageWIC(path, GUID_ContainerFormatJpeg, px, width, height, srcJpeg ? sourcePath : L"", opts.quality)) return false;
        auto bytes = ReadFileBytes(path);
        if (bytes.empty()) return false;
        JpegStripIcc(bytes);
        if (!exif.empty() && !JpegHasExif(bytes)) JpegInsertExif(bytes, exif);
        JpegPatchPixelInfo(bytes, width, height);
        return RewriteFileBytes(path, bytes);
    }
    if (format == L"PNG")
    {
        if (!SaveImageWIC(path, GUID_ContainerFormatPng, px, width, height)) return false;
        if (!exif.empty())
        {
            auto bytes = ReadFileBytes(path);
            if (!bytes.empty())
            {
                PngInsertExif(bytes, exif);
                RewriteFileBytes(path, bytes);
            }
        }
        return true;
    }
    if (format == L"BMP")  return SaveImageWIC(path, GUID_ContainerFormatBmp,  px, width, height);
    if (format == L"TIFF" || format == L"TIF")
                           return SaveImageWIC(path, GUID_ContainerFormatTiff, px, width, height, sourcePath, 0, exif);
    if (format == L"WebP" || format == L"WEBP")
                           return SaveImageWebP(path, px, width, height, exif, opts.quality, opts.lossless);
    if (format == L"HEIC" || format == L"HEIF")
                           return SaveImageHEIC(path, px, width, height, exif, opts.quality);
    if (format == L"JXL")  return SaveImageJXL(path,  px, width, height, exif, opts.quality);
    if (format == L"AVIF") return SaveImageAVIF(path, px, width, height, exif, opts.quality);

    if (format == L"GIF")  return SaveImageWIC(path, GUID_ContainerFormatGif, px, width, height);

    return false;
}

static bool ReplaceWithTemp(const std::wstring& tmp, const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA old{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &old))
    {
        if (old.dwFileAttributes & FILE_ATTRIBUTE_READONLY) return false;
        HANDLE hf = CreateFileW(tmp.c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hf != INVALID_HANDLE_VALUE)
        {
            SetFileTime(hf, &old.ftCreationTime, nullptr, nullptr);
            CloseHandle(hf);
        }
        if (const DWORD keep = old.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))
            SetFileAttributesW(tmp.c_str(), keep);
    }
    // A prefetch or thumbnail decode may be holding the target open for a moment
    for (int tries = 0; tries < 50; ++tries)
    {
        if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        const DWORD err = GetLastError();
        if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION) return false;
        Sleep(100);
    }
    return false;
}

bool CanOverwriteImage(const std::wstring& path, const std::wstring& format)
{
    if (format == L"ICO") return false;

    uint8_t sig[4] = {};
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, 0, nullptr);
    if (hf == INVALID_HANDLE_VALUE)
    {
        const DWORD err = GetLastError();
        return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND
            || (format != L"GIF" && format != L"TIF" && format != L"TIFF");
    }
    DWORD got = 0;
    ReadFile(hf, sig, 4, &got, nullptr);
    CloseHandle(hf);
    if (memcmp(sig, "GIF8", 4) != 0 && memcmp(sig, "II\x2a\0", 4) != 0 && memcmp(sig, "MM\0\x2a", 4) != 0)
        return true;

    UINT frames = 0;
    IWICImagingFactory* wic = nullptr;
    IWICBitmapDecoder*  dec = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))
        && SUCCEEDED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                    WICDecodeMetadataCacheOnDemand, &dec)))
        dec->GetFrameCount(&frames);
    if (dec) dec->Release();
    if (wic) wic->Release();
    return frames == 1;
}

bool SaveImage(const std::wstring& path, const std::wstring& format,
               const uint8_t* bgraPreMul, UINT width, UINT height,
               const std::wstring& sourcePath, const SaveOptions& opts)
{
    if (_wcsicmp(path.c_str(), sourcePath.c_str()) == 0 && !CanOverwriteImage(path, format)) return false;

    const std::wstring tmp = path + L".lumtmp";
    const bool written = opts.losslessJpeg ? RepackJpeg(tmp, format, sourcePath)
                                           : EncodeToFile(tmp, format, bgraPreMul, width, height, sourcePath, opts);
    if (written && ReplaceWithTemp(tmp, path))
        return true;
    DeleteFileW(tmp.c_str());
    return false;
}
