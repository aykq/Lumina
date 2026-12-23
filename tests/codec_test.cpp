// The WIC half of ImageDecoder.cpp, sliced out of the real source; third-party codecs are not linked.
#include <windows.h>
#include <wincodec.h>
#include <wincodecsdk.h>
#include <algorithm>
#include <cmath>
#include <thread>
#include "check.h"
#include "ImageDecoder.h"
#include <webp/demux.h>
#include <libheif/heif.h>
#include <avif/avif.h>

static std::wstring ApplyIccProfile(uint8_t*, UINT, UINT, const uint8_t*, size_t) { return {}; }
static std::wstring IccProfileName(const uint8_t*, size_t) { return {}; }
static void ParseRawExif(const uint8_t*, size_t, DecodeOutput&) {}
static std::vector<uint8_t> BrotliInflate(const uint8_t*, size_t) { return {}; }
static bool DecodeWebP(const std::wstring&, DecodeOutput&) { return false; }
static bool DecodeHEIF(const std::wstring&, DecodeOutput&, int) { return false; }
static bool DecodeJXL(const std::wstring&, DecodeOutput&, int) { return false; }
static bool DecodeAVIF(const std::wstring&, DecodeOutput&, int) { return false; }
static bool SaveImageWebP(const std::wstring&, const uint8_t*, UINT, UINT, const std::vector<uint8_t>&, int, bool) { return false; }
static bool SaveImageHEIC(const std::wstring&, const uint8_t*, UINT, UINT, const std::vector<uint8_t>&, int) { return false; }
static bool SaveImageJXL(const std::wstring&, const uint8_t*, UINT, UINT, const std::vector<uint8_t>&, int) { return false; }
static bool SaveImageAVIF(const std::wstring&, const uint8_t*, UINT, UINT, const std::vector<uint8_t>&, int) { return false; }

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
TEST("converting a JPEG to PNG carries the camera tag and leaves the source alone")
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
    REQUIRE(DecodeImage(d + L"\\b.png", out, 0));
    CHECK(out.width == 8 && out.height == 16);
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
KNOWN_BUG("an animated GIF decodes as animation")
{
    auto p = NewTempDir() + L"\\a.gif";
    WriteImage(p, GUID_ContainerFormatGif, 2, 1, { { 0, 255 }, { 255, 0 } });
    REQUIRE(FrameCount(p) == 2);
    DecodeOutput out;
    REQUIRE(DecodeImage(p, out, 0));
    CHECK(out.frames.size() == 2);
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
