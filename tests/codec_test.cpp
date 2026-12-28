// The WIC and JPEG half of ImageDecoder.cpp, sliced out of the real source; of the third-party codecs only libjpeg is linked.
#include <windows.h>
#include <wincodec.h>
#include <wincodecsdk.h>
#include <algorithm>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <functional>
#include <thread>
#include "check.h"
#include "ImageDecoder.h"
#include <webp/demux.h>
#include <libheif/heif.h>
#include <avif/avif.h>
#include <jpeglib.h>

static size_t g_iccBytes = 0;
static std::wstring ApplyIccProfile(uint8_t*, UINT, UINT, const uint8_t*, size_t n, int = 1) { g_iccBytes = n; return {}; }
static std::wstring IccProfileName(const uint8_t*, size_t) { return L"profile"; }
static size_t g_exifBytes = 0;
static void ParseRawExif(const uint8_t*, size_t n, DecodeOutput&) { g_exifBytes = n; }
static std::vector<uint8_t> BrotliInflate(const uint8_t*, size_t) { return {}; }
static bool DecodeWebP(const std::wstring&, DecodeOutput&, int) { return false; }
static bool DecodeHEIF(const std::wstring&, DecodeOutput&, int) { return false; }
static bool DecodeJXL(const std::wstring&, DecodeOutput&, int) { return false; }
static bool DecodeAVIF(const std::wstring&, DecodeOutput&, int) { return false; }
static bool SaveImageWebP(const std::wstring&, const uint8_t*, UINT, UINT, const std::vector<uint8_t>&, int, bool) { return false; }
static bool SaveImageHEIC(const std::wstring&, const uint8_t*, UINT, UINT, const std::vector<uint8_t>&, int) { return false; }
static bool SaveImageJXL(const std::wstring&, const uint8_t*, UINT, UINT, const std::vector<uint8_t>&, int) { return false; }
static bool RepackJpeg(const std::wstring&, const std::wstring&, const std::wstring&) { return false; }
static bool SaveImageAVIF(const std::wstring&, const uint8_t*, UINT, UINT, const std::vector<uint8_t>&, int) { return false; }

static std::vector<uint8_t> ExtractExifTiff(const std::wstring& srcPath);
#include "decoder_extract.inc"

static IWICImagingFactory* g_wic;

// Grey levels per pixel, row by row; written with WIC so the tests need no binary fixtures.
static void WriteImage(const std::wstring& path, REFGUID container, UINT w, UINT h,
                       std::vector<std::vector<uint8_t>> frames, int orientation = 0, const char* make = nullptr)
{
    IWICStream* s; IWICBitmapEncoder* enc;
    g_wic->CreateStream(&s);
    s->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    g_wic->CreateEncoder(container, nullptr, &enc);
    enc->Initialize(s, WICBitmapEncoderNoCache);
    for (auto& grey : frames)
    {
        IWICBitmapFrameEncode* f; IPropertyBag2* props = nullptr;
        enc->CreateNewFrame(&f, &props);
        f->Initialize(props);
        f->SetSize(w, h);
        const bool gif = container == GUID_ContainerFormatGif;
        const bool jpeg = container == GUID_ContainerFormatJpeg;
        WICPixelFormatGUID fmt = gif ? GUID_WICPixelFormat8bppIndexed : jpeg ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
        f->SetPixelFormat(&fmt);
        if (gif)
        {
            IWICPalette* pal; g_wic->CreatePalette(&pal);
            pal->InitializePredefined(WICBitmapPaletteTypeFixedGray256, FALSE);
            f->SetPalette(pal);
            pal->Release();
        }
        IWICMetadataQueryWriter* q = nullptr;
        if ((orientation || make) && SUCCEEDED(f->GetMetadataQueryWriter(&q)))
        {
            const std::wstring root = jpeg ? L"/app1/ifd/" : L"/ifd/";
            PROPVARIANT v; PropVariantInit(&v);
            if (orientation) { v.vt = VT_UI2; v.uiVal = USHORT(orientation); q->SetMetadataByName((root + L"{ushort=274}").c_str(), &v); }
            if (make) { v.vt = VT_LPSTR; v.pszVal = const_cast<char*>(make); q->SetMetadataByName((root + L"{ushort=271}").c_str(), &v); }
            q->Release();
        }
        const UINT bpp = gif ? 1 : jpeg ? 3 : 4;
        std::vector<uint8_t> px;
        for (uint8_t g : grey) for (UINT c = 0; c < bpp; ++c) px.push_back(c == 3 ? 255 : g);
        f->WritePixels(h, w * bpp, UINT(px.size()), px.data());
        f->Commit();
        f->Release();
        if (props) props->Release();
    }
    enc->Commit();
    enc->Release();
    s->Release();
}
static std::vector<int> Grey(const DecodeOutput& o)
{
    std::vector<int> g;
    for (size_t i = 0; i < o.pixels.size(); i += 4) g.push_back(o.pixels[i]);
    return g;
}
static UINT FrameCount(const std::wstring& path)
{
    IWICBitmapDecoder* d; UINT n = 0;
    if (FAILED(g_wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &d))) return 0;
    d->GetFrameCount(&n);
    d->Release();
    return n;
}
static std::vector<uint8_t> Bgra(std::initializer_list<int> g)
{
    std::vector<uint8_t> p;
    for (int v : g) { p.push_back(uint8_t(v)); p.push_back(uint8_t(v)); p.push_back(uint8_t(v)); p.push_back(255); }
    return p;
}

static void CheckOrientations(std::initializer_list<int> list)
{
    // stored pixels: 10 20 / 30 40 / 50 60
    const std::vector<std::vector<int>> want = {
        { 10,20, 30,40, 50,60 }, { 20,10, 40,30, 60,50 }, { 60,50, 40,30, 20,10 }, { 50,60, 30,40, 10,20 },
        { 10,30,50, 20,40,60 }, { 50,30,10, 60,40,20 }, { 60,40,20, 50,30,10 }, { 20,40,60, 10,30,50 } };
    auto d = NewTempDir();
    for (int o : list)
    {
        auto p = d + L"\\o" + std::to_wstring(o) + L".tif";
        WriteImage(p, GUID_ContainerFormatTiff, 2, 3, { { 10,20,30,40,50,60 } }, o);
        DecodeOutput out;
        CHECK(DecodeImage(p, out, 0));
        CHECK(out.width == (o >= 5 ? 3u : 2u));
        CHECK(Grey(out) == want[o - 1]);
        DecodeOutput meta;
        CHECK(ExtractMetaWIC(p, meta));
        CHECK(meta.width == out.width && meta.height == out.height);
    }
}
TEST("EXIF orientations 1-4, 6 and 8 come out upright") { CheckOrientations({ 1, 2, 3, 4, 6, 8 }); }
TEST("EXIF orientations 5 and 7 come out upright") { CheckOrientations({ 5, 7 }); }
TEST("a JPEG of any size comes out upright for every orientation, as Windows decodes it")
{
    // four flat quarters: 40 80 / 120 200
    const UINT w = 83, h = 151;
    std::vector<uint8_t> grey;
    for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) grey.push_back(y < h / 2 ? (x < w / 2 ? 40 : 80) : (x < w / 2 ? 120 : 200));
    const std::vector<std::vector<int>> want = {
        { 40,80, 120,200 }, { 80,40, 200,120 }, { 200,120, 80,40 }, { 120,200, 40,80 },
        { 40,120, 80,200 }, { 120,40, 200,80 }, { 200,80, 120,40 }, { 80,200, 40,120 } };
    auto d = NewTempDir();
    for (int o = 1; o <= 8; ++o)
    {
        auto p = d + L"\\o" + std::to_wstring(o) + L".jpg";
        WriteImage(p, GUID_ContainerFormatJpeg, w, h, { grey }, o);
        DecodeOutput out;
        CHECK(DecodeImage(p, out, 0));
        CHECK(out.width == (o >= 5 ? h : w) && out.height == (o >= 5 ? w : h));
        for (int q = 0; q < 4; ++q)
        {
            const size_t x = q % 2 ? out.width - 5 : 4, y = q / 2 ? out.height - 5 : 4;
            CHECK(abs(out.pixels[(y * out.width + x) * 4] - want[o - 1][q]) <= 3);
            CHECK(out.pixels[(y * out.width + x) * 4 + 3] == 255);
        }
    }
}
TEST("a JPEG with damaged data is left to Windows, a sound one is not")
{
    auto d = NewTempDir();
    std::vector<uint8_t> grey(200 * 200);
    for (size_t i = 0; i < grey.size(); ++i) grey[i] = uint8_t(i * 7);
    WriteImage(d + L"\\a.jpg", GUID_ContainerFormatJpeg, 200, 200, { grey });
    auto file = ReadFileBytes(d + L"\\a.jpg");
    std::vector<uint8_t> px;
    UINT w = 0, h = 0;
    CHECK(DecodeJpegPixels(file, 0, 0, px, w, h) && w == 200 && h == 200);
    CHECK(DecodeJpegPixels(file, 20, 20, px, w, h) && w == 50 && h == 50 && px.size() == 50 * 50 * 4);
    file.resize(file.size() / 2);
    CHECK(!DecodeJpegPixels(file, 0, 0, px, w, h) && px.empty());
    file.resize(3);
    CHECK(!DecodeJpegPixels(file, 0, 0, px, w, h));
}
TEST("a JPEG's embedded color profile is read and applied")
{
    auto d = NewTempDir();
    std::vector<uint8_t> icc(200, 0);
    icc[3] = 200; icc[8] = 2; memcpy(&icc[12], "mntrRGB XYZ ", 12); memcpy(&icc[36], "acsp", 4);
    const std::string body(icc.begin(), icc.end());
    WriteImage(d + L"\\p.jpg", GUID_ContainerFormatJpeg, 2, 1, { { 10, 20 } });
    std::string plain = ReadAll(d + L"\\p.jpg");
    std::string app2 = std::string("ICC_PROFILE\0\x01\x01", 14) + body;
    const size_t len = app2.size() + 2;
    WriteText(d + L"\\q.jpg", plain.substr(0, 2) + "\xFF\xE2" + char(len >> 8) + char(len & 255) + app2 + plain.substr(2));
    DecodeOutput a, b;
    g_iccBytes = 0;
    CHECK(DecodeImage(d + L"\\p.jpg", a, 1));
    CHECK(g_iccBytes == 0 && a.iccProfileName.empty());
    CHECK(DecodeImage(d + L"\\q.jpg", b, 1));
    CHECK(g_iccBytes == 200 && b.iccProfileName == L"profile");
    CHECK(SaveImage(d + L"\\q.jpg", L"JPEG", b.pixels.data(), b.width, b.height, d + L"\\q.jpg", SaveOptions{}));
    CHECK(ReadAll(d + L"\\q.jpg").find("ICC_PROFILE") == std::string::npos);
    DecodeOutput c;
    g_iccBytes = 0;
    CHECK(DecodeImage(d + L"\\q.jpg", c, 1) && g_iccBytes == 0);
}
TEST("empty, missing, truncated and mislabelled files fail cleanly")
{
    auto d = NewTempDir();
    WriteText(d + L"\\empty.jpg", "");
    WriteText(d + L"\\text.png", "this is not a picture");
    WriteText(d + L"\\cut.jpg", std::string("\xFF\xD8\xFF\xE1\xFF\xFF" "Exif\0\0II", 14));
    for (auto n : { L"empty.jpg", L"text.png", L"cut.jpg", L"missing.jpg" })
    {
        DecodeOutput out;
        CHECK(!DecodeImage(d + L"\\" + n, out, 0));
        CHECK(out.pixels.empty());
    }
}
TEST("truncated or garbage sources never crash EXIF extraction")
{
    auto d = NewTempDir();
    const std::string cases[] = {
        std::string("\xFF\xD8\xFF\xE1\xFF\xFF" "Exif\0\0II", 14),
        std::string("\x89PNG\r\n\x1a\n\xFF\xFF\xFF\xFF" "eXIf", 16),
        std::string("II\x2a\0\xFF\xFF\xFF\xFF" "abcdefgh", 16),
        std::string("\0\0\0\x0cJXL \r\n\x87\n\0\0\0\x01" "Exif\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF", 28) };
    int i = 0;
    for (auto& c : cases)
    {
        auto p = d + L"\\" + std::to_wstring(i++);
        WriteText(p, c);
        CHECK(ExtractExifTiff(p).empty());
    }
}
TEST("JPEG saved over itself keeps the camera tag and is not rotated twice")
{
    auto p = NewTempDir() + L"\\a.jpg";
    WriteImage(p, GUID_ContainerFormatJpeg, 16, 8, { std::vector<uint8_t>(128, 90) }, 6, "TestCam");
    DecodeOutput first;
    REQUIRE(DecodeImage(p, first, 0));
    REQUIRE(first.width == 8 && first.height == 16);
    REQUIRE(SaveImage(p, L"JPEG", first.pixels.data(), first.width, first.height, p, SaveOptions{}));
    DecodeOutput again;
    REQUIRE(DecodeImage(p, again, 0));
    CHECK(again.width == 8 && again.height == 16);
    CHECK(again.cameraMake == L"TestCam");
    CHECK(!Exists(p + L".lumtmp"));
}
// Exif IFD: ColorSpace = Uncalibrated, 4000 x 3000
static std::vector<uint8_t> WideGamutExif()
{
    return { 'M','M',0,42, 0,0,0,8,  0,1, 0x87,0x69,0,4,0,0,0,1,0,0,0,26, 0,0,0,0,
             0,3, 0xA0,1,0,3,0,0,0,1,0xFF,0xFF,0,0, 0xA0,2,0,4,0,0,0,1,0,0,0x0F,0xA0, 0xA0,3,0,3,0,0,0,1,0x0B,0xB8,0,0, 0,0,0,0 };
}
TEST("a saved copy says sRGB and its own size, whatever the source said")
{
    auto d = NewTempDir();
    WriteImage(d + L"\\plain.jpg", GUID_ContainerFormatJpeg, 16, 8, { std::vector<uint8_t>(128, 90) });
    const auto text = ReadAll(d + L"\\plain.jpg");
    std::vector<uint8_t> b(text.begin(), text.end());
    JpegInsertExif(b, WideGamutExif());
    WriteText(d + L"\\p3.jpg", std::string(b.begin(), b.end()));
    DecodeOutput in;
    REQUIRE(DecodeImage(d + L"\\p3.jpg", in, 0));

    auto tags = [&](const std::wstring& name) {
        auto t = ExtractExifTiff(name);
        auto at = [&](size_t o) { return o + 1 < t.size() ? t[o] << 8 | t[o + 1] : -1; };
        size_t ifd = 0;
        for (size_t i = 0; i + 1 < t.size(); ++i) if (at(i) == 0xA001) { ifd = i; break; }
        const bool le = !t.empty() && t[0] == 'I';
        if (le) for (size_t i = 0; i + 1 < t.size(); ++i) if (t[i] == 1 && t[i + 1] == 0xA0) { ifd = i; break; }
        std::vector<int> v;
        for (int i = 0; i < 3 && ifd; ++i)
        {
            const size_t e = ifd + i * 12;
            const bool isLong = (le ? t[e + 2] : t[e + 3]) == 4;
            v.push_back(le ? t[e + 8] | t[e + 9] << 8 : at(isLong ? e + 10 : e + 8));
        }
        return v;
    };
    CHECK(tags(d + L"\\p3.jpg") == std::vector<int>({ 0xFFFF, 4000, 3000 }));
    REQUIRE(SaveImage(d + L"\\a.png", L"PNG", in.pixels.data(), 16, 8, d + L"\\p3.jpg", SaveOptions{}));
    REQUIRE(SaveImage(d + L"\\b.jpg", L"JPEG", in.pixels.data(), 16, 8, d + L"\\p3.jpg", SaveOptions{}));
    REQUIRE(SaveImage(d + L"\\c.jpg", L"JPEG", in.pixels.data(), 16, 8, d + L"\\a.png", SaveOptions{}));
    for (auto n : { L"\\a.png", L"\\b.jpg", L"\\c.jpg" }) CHECK(tags(d + n) == std::vector<int>({ 1, 16, 8 }));

    for (size_t cut = 0; cut < WideGamutExif().size(); ++cut)
    {
        auto t = WideGamutExif();
        t.resize(cut);
        PatchExifPixelInfo(t.data(), t.size(), 1, 1);
    }
}
TEST("converting JPEG to PNG and back carries the camera tag and leaves the source alone")
{
    auto d = NewTempDir();
    WriteImage(d + L"\\a.jpg", GUID_ContainerFormatJpeg, 16, 8, { std::vector<uint8_t>(128, 90) }, 6, "TestCam");
    const auto before = ReadAll(d + L"\\a.jpg");
    DecodeOutput in;
    REQUIRE(DecodeImage(d + L"\\a.jpg", in, 0));
    REQUIRE(SaveImage(d + L"\\b.png", L"PNG", in.pixels.data(), in.width, in.height, d + L"\\a.jpg", SaveOptions{}));
    CHECK(ReadAll(d + L"\\a.jpg") == before);
    CHECK(ReadAll(d + L"\\b.png").find("TestCam") != std::string::npos);
    const std::string orientationUpright("\x01\x12\x00\x03\x00\x00\x00\x01\x00\x01", 10);
    CHECK(ReadAll(d + L"\\b.png").find(orientationUpright) != std::string::npos);
    DecodeOutput out;
    g_exifBytes = 0;
    REQUIRE(DecodeImage(d + L"\\b.png", out, 0));
    CHECK(out.width == 8 && out.height == 16);
    CHECK(g_exifBytes > 0);
    REQUIRE(SaveImage(d + L"\\c.jpg", L"JPEG", out.pixels.data(), out.width, out.height, d + L"\\b.png", SaveOptions{}));
    CHECK(ReadAll(d + L"\\c.jpg").find("TestCam") != std::string::npos);
}
TEST("lossless JXL is offered for color and gray JPEGs, not for CMYK")
{
    auto d = NewTempDir();
    WriteImage(d + L"\\rgb.jpg", GUID_ContainerFormatJpeg, 16, 8, { std::vector<uint8_t>(128, 90) });
    std::string s = ReadAll(d + L"\\rgb.jpg");
    CHECK(DetectJpegRepack(d + L"\\rgb.jpg") == JpegRepack::ToJxl);
    const size_t sof = s.find("\xFF\xC0");
    REQUIRE(sof != std::string::npos);
    auto with = [&](size_t at, char v) { auto t = s; t[sof + at] = v; WriteText(d + L"\\x.jpg", t); return DetectJpegRepack(d + L"\\x.jpg"); };
    CHECK(with(9, 1) == JpegRepack::ToJxl);
    CHECK(with(9, 4) == JpegRepack::None);
    CHECK(with(4, 12) == JpegRepack::None);
    CHECK(with(1, char(0xC9)) == JpegRepack::None);
    WriteText(d + L"\\x.jpg", s.substr(0, sof + 6));
    CHECK(DetectJpegRepack(d + L"\\x.jpg") == JpegRepack::None);
}
TEST("transparent pixels become white in JPEG, black when asked")
{
    auto d = NewTempDir();
    std::vector<uint8_t> clear(8 * 8 * 4, 0);
    SaveOptions black; black.flattenBlack = true;
    for (bool toBlack : { false, true })
    {
        auto p = d + (toBlack ? L"\\k.jpg" : L"\\w.jpg");
        REQUIRE(SaveImage(p, L"JPEG", clear.data(), 8, 8, L"", toBlack ? black : SaveOptions{}));
        DecodeOutput out;
        REQUIRE(DecodeImage(p, out, 0));
        CHECK(toBlack ? Grey(out)[0] < 5 : Grey(out)[0] > 250);
    }
}
TEST("a save into a missing folder reports failure")
{
    auto px = Bgra({ 1 });
    for (auto f : { L"JPEG", L"PNG", L"BMP", L"TIFF" })
        CHECK(!SaveImage(NewTempDir() + L"\\nope\\x", f, px.data(), 1, 1, L"", SaveOptions{}));
}
TEST("a read-only original survives a failed save")
{
    auto d = NewTempDir();
    auto px = Bgra({ 1 });
    for (auto f : { L"JPEG", L"PNG" })
    {
        auto p = d + L"\\" + f;
        WriteText(p, "original");
        SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_READONLY);
        CHECK(!SaveImage(p, f, px.data(), 1, 1, p, SaveOptions{}));
        CHECK(ReadAll(p) == "original");
        CHECK(!Exists(p + L".lumtmp"));
        SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
    }
}
TEST("saving a PNG over itself writes a temp file first instead of truncating the original")
{
    auto d = NewTempDir();
    WriteImage(d + L"\\a.png", GUID_ContainerFormatPng, 2, 1, { { 10, 20 } });
    REQUIRE(CreateHardLinkW((d + L"\\witness").c_str(), (d + L"\\a.png").c_str(), nullptr));
    const auto before = ReadAll(d + L"\\a.png");
    auto px = Bgra({ 30 });
    REQUIRE(SaveImage(d + L"\\a.png", L"PNG", px.data(), 1, 1, d + L"\\a.png", SaveOptions{}));
    CHECK(ReadAll(d + L"\\witness") == before);
}
TEST("an animated GIF decodes as animation")
{
    auto p = NewTempDir() + L"\\a.gif";
    WriteImage(p, GUID_ContainerFormatGif, 2, 1, { { 0, 255 }, { 255, 0 } });
    REQUIRE(FrameCount(p) == 2);
    DecodeOutput out;
    REQUIRE(DecodeImage(p, out, 0));
    REQUIRE(out.frames.size() == 2);
    CHECK(out.pixels.empty());
    CHECK(out.width == 2 && out.height == 1);
    CHECK(out.frames[0].pixels == Bgra({ 0, 255 }));
    CHECK(out.frames[1].pixels == Bgra({ 255, 0 }));
}

struct GifFrame { UINT x, y, w, h; int delay, disposal; std::string px; };  // px: 0 black, 1 white, 2 grey, '.' transparent

// Written by hand: WIC's encoder cannot be trusted to keep offsets, disposal and transparency as given.
static void WriteGif(const std::wstring& path, UINT w, UINT h, const std::vector<GifFrame>& frames, size_t cut = 0)
{
    std::string b = "GIF89a";
    auto u8 = [&](int v) { b.push_back(char(v)); };
    auto u16 = [&](int v) { u8(v & 255); u8(v >> 8); };
    u16(w); u16(h); u8(0x91); u8(0); u8(0);
    for (int g : { 0, 255, 128, 77 }) { u8(g); u8(g); u8(g); }
    for (const auto& f : frames)
    {
        u8(0x21); u8(0xF9); u8(4); u8(f.disposal << 2 | 1); u16(f.delay); u8(3); u8(0);
        u8(0x2C); u16(f.x); u16(f.y); u16(f.w); u16(f.h); u8(0);
        u8(2);
        std::string data; unsigned acc = 0; int bits = 0;
        auto code = [&](unsigned c) { acc |= c << bits; bits += 3; while (bits >= 8) { data.push_back(char(acc & 255)); acc >>= 8; bits -= 8; } };
        for (char c : f.px) { code(4); code(c == '.' ? 3 : c - '0'); }
        code(5);
        if (bits) data.push_back(char(acc));
        for (size_t i = 0; i < data.size(); i += 255) { auto s = data.substr(i, 255); u8(int(s.size())); b += s; }
        u8(0);
    }
    u8(0x3B);
    b.resize(b.size() - cut);
    WriteText(path, b);
}
// The canvas as text, in the same letters.
static std::string Look(const AnimFrame& f)
{
    std::string s;
    for (size_t i = 0; i < f.pixels.size(); i += 4)
        s += f.pixels[i + 3] == 0 ? '.' : f.pixels[i] == 0 ? '0' : f.pixels[i] == 255 ? '1' : f.pixels[i] == 128 ? '2' : '?';
    return s;
}
static std::vector<std::string> Play(UINT w, UINT h, const std::vector<GifFrame>& frames, DecodeOutput& out, size_t cut = 0)
{
    auto p = NewTempDir() + L"\\a.gif";
    WriteGif(p, w, h, frames, cut);
    std::vector<std::string> looks;
    if (DecodeImage(p, out, 0)) for (const auto& f : out.frames) looks.push_back(Look(f));
    return looks;
}
using Looks = std::vector<std::string>;
TEST("a GIF patch is drawn at its offset over the frame before it")
{
    DecodeOutput out;
    CHECK(Play(3, 2, { { 0, 0, 3, 2, 5, 1, "000000" }, { 1, 1, 2, 1, 7, 1, "1." }, { 0, 0, 1, 1, 9, 0, "2" } }, out)
          == Looks({ "000000", "000010", "200010" }));
    REQUIRE(out.frames.size() == 3);
    CHECK(out.width == 3 && out.height == 2 && out.frames[1].width == 3 && out.frames[1].height == 2);
    CHECK(out.frames[0].durationMs == 50 && out.frames[1].durationMs == 70 && out.frames[2].durationMs == 90);
}
TEST("GIF disposal clears only the patch or brings back what was under it")
{
    DecodeOutput a, b, c;
    CHECK(Play(3, 1, { { 0, 0, 3, 1, 5, 1, "000" }, { 1, 0, 1, 1, 5, 2, "1" }, { 2, 0, 1, 1, 5, 1, "2" } }, a) == Looks({ "000", "010", "0.2" }));
    CHECK(Play(3, 1, { { 0, 0, 3, 1, 5, 1, "000" }, { 1, 0, 1, 1, 5, 3, "1" }, { 2, 0, 1, 1, 5, 1, "2" } }, b) == Looks({ "000", "010", "002" }));
    CHECK(Play(2, 1, { { 0, 0, 2, 1, 5, 3, "11" }, { 0, 0, 1, 1, 5, 1, "2" } }, c) == Looks({ "11", "2." }));
}
TEST("GIF delays of 0 and 10 ms play at 100 ms, 20 ms is kept")
{
    DecodeOutput out;
    Play(1, 1, { { 0, 0, 1, 1, 0, 1, "0" }, { 0, 0, 1, 1, 1, 1, "1" }, { 0, 0, 1, 1, 2, 1, "2" } }, out);
    REQUIRE(out.frames.size() == 3);
    CHECK(out.frames[0].durationMs == 100 && out.frames[1].durationMs == 100 && out.frames[2].durationMs == 20);
}
TEST("GIF patches that reach outside the canvas are clipped")
{
    DecodeOutput out;
    CHECK(Play(2, 2, { { 0, 0, 2, 2, 5, 1, "0000" }, { 1, 1, 2, 2, 5, 2, "1111" }, { 5, 5, 1, 1, 5, 2, "1" }, { 0, 0, 1, 1, 5, 1, "2" } }, out)
          == Looks({ "0000", "0001", "000.", "200." }));
}
TEST("a GIF with one image stays a still picture")
{
    DecodeOutput out;
    CHECK(Play(2, 1, { { 0, 0, 2, 1, 5, 1, "01" } }, out).empty());
    CHECK(out.width == 2 && Grey(out) == std::vector<int>({ 0, 255 }));
}
TEST("a GIF cut off in its last image still opens")
{
    for (size_t cut = 1; cut < 40; ++cut)
    {
        DecodeOutput out;
        auto looks = Play(2, 1, { { 0, 0, 2, 1, 5, 1, "00" }, { 0, 0, 2, 1, 5, 1, "11" }, { 0, 0, 2, 1, 5, 1, "22" } }, out, cut);
        CHECK(looks.size() >= 2 || !out.pixels.empty());
        if (cut < 24) CHECK(looks.size() >= 2 && looks[0] == "00" && looks[1] == "11");  // one image is 23 bytes, plus the trailer
    }
}
TEST("a small GIF that asks for hours of work opens as a still picture")
{
    DecodeOutput out;
    const auto start = GetTickCount64();
    CHECK(Play(8000, 8000, std::vector<GifFrame>(3000, { 0, 0, 1, 1, 5, 3, "1" }), out).empty());
    CHECK(!out.pixels.empty());
    CHECK(GetTickCount64() - start < 5000);
}
TEST("frames shrink by whole blocks and edges keep their own average")
{
    AnimFrame f;
    BoxShrink(Bgra({ 0, 100, 40, 100, 200, 60 }), 3, 2, 2, f);
    CHECK(f.width == 2 && f.height == 1);
    CHECK(f.pixels == Bgra({ 100, 50 }));
}
TEST("saving an edited GIF still produces a GIF")
{
    auto p = NewTempDir() + L"\\a.gif";
    auto px = Bgra({ 10, 20 });
    REQUIRE(SaveImage(p, L"GIF", px.data(), 2, 1, p, SaveOptions{}));
    CHECK(ReadAll(p).substr(0, 3) == "GIF");
}
TEST("a multi-page TIFF is not overwritten by its edited first page")
{
    auto p = NewTempDir() + L"\\a.tif";
    WriteImage(p, GUID_ContainerFormatTiff, 2, 1, { { 0, 255 }, { 255, 0 } });
    REQUIRE(FrameCount(p) == 2);
    auto px = Bgra({ 10, 20 });
    const auto before = ReadAll(p);
    CHECK(!CanOverwriteImage(p, L"TIFF"));
    CHECK(!SaveImage(p, L"TIFF", px.data(), 2, 1, p, SaveOptions{}));
    CHECK(FrameCount(p) == 2);
    CHECK(ReadAll(p) == before);
    CHECK(!Exists(p + L".lumtmp"));
}
TEST("a multi-page TIFF another program has locked is not overwritten either")
{
    auto p = NewTempDir() + L"\\a.tif";
    WriteImage(p, GUID_ContainerFormatTiff, 2, 1, { { 0, 255 }, { 255, 0 } });
    HANDLE lock = CreateFileW(p.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(lock != INVALID_HANDLE_VALUE);
    CHECK(!CanOverwriteImage(p, L"TIFF"));
    std::thread t([&] { Sleep(400); CloseHandle(lock); });
    auto px = Bgra({ 10, 20 });
    CHECK(!SaveImage(p, L"TIFF", px.data(), 2, 1, p, SaveOptions{}));
    t.join();
    CHECK(FrameCount(p) == 2);
}
TEST("an animated GIF is not overwritten, a copy of its first frame is fine")
{
    auto d = NewTempDir();
    auto p = d + L"\\a.gif";
    WriteImage(p, GUID_ContainerFormatGif, 2, 1, { { 0, 255 }, { 255, 0 } });
    const auto before = ReadAll(p);
    auto px = Bgra({ 10, 20 });
    CHECK(!CanOverwriteImage(p, L"GIF"));
    CHECK(!SaveImage(p, L"GIF", px.data(), 2, 1, p, SaveOptions{}));
    CHECK(SaveImage(d + L"\\copy.png", L"PNG", px.data(), 2, 1, p, SaveOptions{}));
    CHECK(ReadAll(p) == before);
}
TEST("single images can be saved in place, icons cannot")
{
    auto d = NewTempDir();
    WriteImage(d + L"\\a.gif", GUID_ContainerFormatGif, 2, 1, { { 0, 255 } });
    WriteImage(d + L"\\a.tif", GUID_ContainerFormatTiff, 2, 1, { { 0, 255 } }, 6, "TestCam");
    WriteText(d + L"\\a.ico", "icon");
    CHECK(CanOverwriteImage(d + L"\\a.gif", L"GIF"));
    CHECK(CanOverwriteImage(d + L"\\a.tif", L"TIF"));
    CHECK(CanOverwriteImage(d + L"\\gone.jpg", L"JPEG"));
    CHECK(!CanOverwriteImage(d + L"\\a.ico", L"ICO"));
    auto px = Bgra({ 10, 20 });
    CHECK(!SaveImage(d + L"\\a.ico", L"ICO", px.data(), 2, 1, d + L"\\a.ico", SaveOptions{}));
    CHECK(ReadAll(d + L"\\a.ico") == "icon");
    REQUIRE(SaveImage(d + L"\\a.tif", L"TIF", px.data(), 2, 1, d + L"\\a.tif", SaveOptions{}));
    DecodeOutput out;
    REQUIRE(DecodeImage(d + L"\\a.tif", out, 0));
    CHECK(out.width == 2 && out.height == 1 && Grey(out)[0] == 10);
    CHECK(out.cameraMake == L"TestCam");
}
TEST("a saved GIF keeps its colours and transparency")
{
    auto p = NewTempDir() + L"\\a.gif";
    std::vector<uint8_t> px;
    for (int i = 0; i < 200; ++i) { px.push_back(uint8_t(i)); px.push_back(uint8_t(255 - i)); px.push_back(uint8_t(i / 2)); px.push_back(255); }
    for (int i = 0; i < 4; ++i) px[7 * 4 + i] = 0;
    REQUIRE(SaveImage(p, L"GIF", px.data(), 20, 10, p, SaveOptions{}));
    DecodeOutput out;
    REQUIRE(DecodeImage(p, out, 0));
    REQUIRE(out.pixels.size() == px.size());
    int worst = 0;
    for (size_t i = 0; i < px.size(); ++i) worst = (std::max)(worst, abs(int(px[i]) - int(out.pixels[i])));
    CHECK(worst == 0);
    CHECK(out.pixels[7 * 4 + 3] == 0);
}
TEST("a GIF with more than 256 colours stays close and keeps transparency")
{
    auto p = NewTempDir() + L"\\a.gif";
    std::vector<uint8_t> px;
    for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) { px.push_back(uint8_t(x * 4)); px.push_back(uint8_t(y * 4)); px.push_back(90); px.push_back(255); }
    for (int i = 0; i < 4 * 64; ++i) px[i] = 0;
    REQUIRE(SaveImage(p, L"GIF", px.data(), 64, 64, p, SaveOptions{}));
    DecodeOutput out;
    REQUIRE(DecodeImage(p, out, 0));
    REQUIRE(out.pixels.size() == px.size());
    double sum = 0;
    for (size_t i = 0; i < px.size(); ++i) sum += abs(int(px[i]) - int(out.pixels[i]));
    CHECK(sum / px.size() < 8);
    CHECK(out.pixels[3] == 0 && out.pixels[65 * 4 + 3] == 255);
}
TEST("a save waits for another reader of the file instead of failing")
{
    auto p = NewTempDir() + L"\\a.png";
    WriteImage(p, GUID_ContainerFormatPng, 2, 1, { { 10, 20 } });
    HANDLE reader = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    std::thread t([&] { Sleep(400); CloseHandle(reader); });
    auto px = Bgra({ 30 });
    CHECK(SaveImage(p, L"PNG", px.data(), 1, 1, p, SaveOptions{}));
    t.join();
    DecodeOutput out;
    REQUIRE(DecodeImage(p, out, 0));
    CHECK(out.width == 1);
}
TEST("a hidden file stays hidden and keeps its creation date after a save")
{
    for (auto f : { L"JPEG", L"PNG", L"BMP" })
    {
        auto p = NewTempDir() + L"\\x";
        WriteText(p, "old");
        HANDLE h = CreateFileW(p.c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        FILETIME made{ 0, 0x01D00000 };
        SetFileTime(h, &made, nullptr, nullptr);
        CloseHandle(h);
        SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_HIDDEN);
        auto px = Bgra({ 1 });
        CHECK(SaveImage(p, f, px.data(), 1, 1, p, SaveOptions{}));
        WIN32_FILE_ATTRIBUTE_DATA a{};
        GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a);
        CHECK(a.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN);
        CHECK(a.ftCreationTime.dwHighDateTime == made.dwHighDateTime);
    }
}

int main()
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_wic));
    return RunAll();
}
