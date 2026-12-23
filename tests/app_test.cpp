// Compiles main.cpp unchanged; every call that would reach the real desktop, Recycle Bin, registry or network is redirected.
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <mmsystem.h>
#include <dwmapi.h>
#include <commdlg.h>
#include <shlwapi.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <map>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <string>
#include "check.h"

namespace fake {
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::pair<UINT, LPARAM>> posted;
    std::vector<std::wstring> recycled;
    FILEOP_FLAGS lastDeleteFlags = 0;
    bool deleteFails = false;
    std::map<std::wstring, DWORD> registry;
    std::wstring dialogAnswer;
    DWORD dialogFilter = 0;
    int messageBoxAnswer = IDNO, messageBoxes = 0;
    bool ctrl = false;
    std::wstring title;

    BOOL Post(HWND, UINT msg, WPARAM, LPARAM l)
    {
        std::lock_guard<std::mutex> lk(m);
        posted.push_back({ msg, l });
        cv.notify_all();
        return TRUE;
    }
    int ShFileOp(SHFILEOPSTRUCTW* op)
    {
        lastDeleteFlags = op->fFlags;
        if (deleteFails) return 1;
        std::wstring from = op->pFrom;
        if (!Exists(from)) return 2;
        recycled.push_back(from);
        DeleteFileW(from.c_str());
        return 0;
    }
    BOOL SaveDialog(OPENFILENAMEW* ofn)
    {
        if (dialogAnswer.empty()) return FALSE;
        wcsncpy_s(ofn->lpstrFile, ofn->nMaxFile, dialogAnswer.c_str(), _TRUNCATE);
        if (dialogFilter) ofn->nFilterIndex = dialogFilter;
        return TRUE;
    }
    int MsgBox(HWND, LPCWSTR, LPCWSTR, UINT) { ++messageBoxes; return messageBoxAnswer; }
    LSTATUS RegCreate(HKEY, LPCWSTR, DWORD, LPWSTR, DWORD, REGSAM, void*, PHKEY k, LPDWORD) { *k = (HKEY)1; return ERROR_SUCCESS; }
    LSTATUS RegOpen(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY k) { *k = (HKEY)1; return ERROR_SUCCESS; }
    LSTATUS RegSet(HKEY, LPCWSTR n, DWORD, DWORD, const BYTE* d, DWORD) { registry[n] = *reinterpret_cast<const DWORD*>(d); return ERROR_SUCCESS; }
    LSTATUS RegQuery(HKEY, LPCWSTR n, LPDWORD, LPDWORD, LPBYTE d, LPDWORD)
    {
        auto it = registry.find(n);
        if (it == registry.end()) return ERROR_FILE_NOT_FOUND;
        *reinterpret_cast<DWORD*>(d) = it->second;
        return ERROR_SUCCESS;
    }
    LSTATUS RegClose(HKEY) { return ERROR_SUCCESS; }
    LSTATUS RegGet(HKEY, LPCWSTR, LPCWSTR, DWORD, LPDWORD, PVOID, LPDWORD) { return ERROR_FILE_NOT_FOUND; }
    BOOL Invalidate(HWND, const RECT*, BOOL) { return TRUE; }
    UINT_PTR SetTimerF(HWND, UINT_PTR id, UINT, TIMERPROC) { return id; }
    BOOL KillTimerF(HWND, UINT_PTR) { return TRUE; }
    BOOL SetTitle(HWND, LPCWSTR t) { title = t; return TRUE; }
    SHORT KeyState(int k) { return (k == VK_CONTROL && ctrl) ? SHORT(0x8000) : SHORT(0); }
    int destroys = 0;
    BOOL Destroy(HWND) { ++destroys; return TRUE; }
}

#define PostMessageW fake::Post
#undef PostMessage
#define PostMessage fake::Post
#define SHFileOperationW fake::ShFileOp
#define GetSaveFileNameW fake::SaveDialog
#define MessageBoxW fake::MsgBox
#define RegCreateKeyExW fake::RegCreate
#define RegOpenKeyExW fake::RegOpen
#define RegSetValueExW fake::RegSet
#define RegQueryValueExW fake::RegQuery
#define RegCloseKey fake::RegClose
#define RegGetValueW fake::RegGet
#define InvalidateRect fake::Invalidate
#define SetTimer fake::SetTimerF
#define KillTimer fake::KillTimerF
#define SetWindowTextW fake::SetTitle
#define GetKeyState fake::KeyState
#define DestroyWindow fake::Destroy
#define WinMain LuminaWinMain

#include "../LuminaCpp/src/main.cpp"

// ---- fake decoder: a file's text is its "pixels" ----
static std::atomic<bool> g_blockSave{false};
struct SaveCall { std::wstring path, format, source; std::vector<uint8_t> pixels; UINT w, h; };
static std::vector<SaveCall> g_saves;
static bool g_saveResult = true;

bool DecodeImage(const std::wstring& path, DecodeOutput& out, int)
{
    const std::string body = ReadAll(path);
    if (body.empty()) return false;
    out.width = 2; out.height = 1;
    out.pixels = { uint8_t(body[0]), 0, 0, 255, 0, uint8_t(body[0]), 0, 255 };
    out.format = L"JPEG";
    return true;
}
bool ExtractImageMeta(const std::wstring&, DecodeOutput&) { return false; }
bool ExtractHEICEmbeddedPreview(const std::wstring&, std::vector<uint8_t>&, UINT&, UINT&) { return false; }
bool DecodeImageForThumbnail(const std::wstring&, UINT, std::vector<uint8_t>&, UINT&, UINT&, int, bool) { return false; }
bool ScaleToThumbnail(const std::vector<uint8_t>&, UINT, UINT, UINT, std::vector<uint8_t>&, UINT&, UINT&) { return false; }
bool DecodePngToPixels(const uint8_t*, size_t, std::vector<uint8_t>&, UINT&, UINT&) { return false; }
bool SaveImage(const std::wstring& path, const std::wstring& format, const uint8_t* px, UINT w, UINT h,
               const std::wstring& source, const SaveOptions&)
{
    while (g_blockSave) Sleep(1);
    g_saves.push_back({ path, format, source, std::vector<uint8_t>(px, px + size_t(w) * h * 4), w, h });
    return g_saveResult;
}
std::wstring FetchLocationName(double, double) { return {}; }
void LatLonToTileXY(double, double, int, int& x, int& y) { x = y = 0; }
void LatLonToPixelInTile(double, double, int, int, int, int& x, int& y) { x = y = 0; }
std::vector<uint8_t> FetchOsmTile(int, int, int) { return {}; }

// ---- fake renderer: remembers what is on screen ----
static std::vector<uint8_t> g_screen;
Renderer::Renderer(HWND) {}
Renderer::~Renderer() {}
void Renderer::Render(const ViewState&, const ImageInfo*) {}
void Renderer::Resize(UINT, UINT) {}
bool Renderer::LoadImageFromPixels(const uint8_t* p, UINT w, UINT h, const std::wstring&) { g_screen.assign(p, p + size_t(w) * h * 4); return true; }
void Renderer::ClearImage() { g_screen.clear(); }
#include "renderer_stubs.inc"

// ---- driving the app ----
static uint8_t Shown() { return g_screen.empty() ? 0 : (std::max)(g_screen[0], g_screen[1]); }

static bool Pump(UINT want)
{
    std::unique_lock<std::mutex> lk(fake::m);
    for (;;)
    {
        while (!fake::posted.empty())
        {
            auto [msg, l] = fake::posted.front();
            fake::posted.pop_front();
            lk.unlock();
            bool hit = msg == want;
            if (msg == WM_DECODE_DONE)
            {
                hit = hit && reinterpret_cast<DecodeResult*>(l)->generation == g_decodeGeneration.load();
                On_WM_DECODE_DONE(nullptr, l);
            }
            else if (msg == WM_SAVE_DONE) On_WM_SAVE_DONE(nullptr, l);
            if (hit) return true;
            lk.lock();
        }
        if (fake::cv.wait_for(lk, std::chrono::seconds(5)) == std::cv_status::timeout) return false;
    }
}
static void Key(WPARAM k) { On_WM_KEYDOWN(nullptr, k); }

// Opens <dir>\name the way WinMain does; each file's first byte is its name's first letter.
static std::wstring Open(const wchar_t* name, std::initializer_list<const wchar_t*> files = { L"a.jpg", L"b.jpg", L"c.jpg" })
{
    g_blockSave = false;
    Sleep(20);
    { std::lock_guard<std::mutex> lk(fake::m); fake::posted.clear(); }
    ++g_decodeGeneration;
    for (auto& [p, r] : g_decodeCache) delete r;
    g_decodeCache.clear();
    g_metaCache.clear();
    g_viewState = ViewState{};
    g_edit = EditState{};
    g_imageInfo = ImageInfo{};
    g_isSaving = false;
    g_saves.clear();
    g_saveResult = true;
    g_screen.clear();
    fake::recycled.clear();
    fake::deleteFails = false;
    fake::ctrl = false;
    fake::dialogAnswer.clear();
    fake::dialogFilter = 0;
    fake::messageBoxes = 0;
    fake::destroys = 0;

    auto d = NewTempDir();
    for (auto f : files) WriteText(d + L"\\" + f, std::string(1, char(f[0])));
    delete g_navigator;
    g_navigator = new FolderNavigator(d + L"\\" + name);
    StartDecode(nullptr, d + L"\\" + name);
    Pump(WM_DECODE_DONE);
    return d;
}

TEST("arrow keys show the neighbour and wrap around")
{
    Open(L"c.jpg");
    CHECK(Shown() == 'c');
    Key(VK_RIGHT); Pump(WM_DECODE_DONE);
    CHECK(Shown() == 'a');
    CHECK(fake::title.starts_with(L"a.jpg"));
    Key(VK_LEFT);
    if (Shown() != 'c') Pump(WM_DECODE_DONE);
    CHECK(Shown() == 'c');
}
TEST("delete asks first, Esc keeps the file")
{
    auto d = Open(L"b.jpg");
    Key(VK_DELETE);
    CHECK(g_viewState.showDeleteConfirmDialog);
    Key(VK_ESCAPE);
    Key(VK_RETURN);
    CHECK(Exists(d + L"\\b.jpg"));
    CHECK(fake::recycled.empty());
}
TEST("confirmed delete recycles the shown file only and moves to the next")
{
    auto d = Open(L"b.jpg");
    Key(VK_DELETE); Key(VK_RETURN);
    REQUIRE(fake::recycled.size() == 1);
    CHECK(fake::recycled[0] == d + L"\\b.jpg");
    CHECK(fake::lastDeleteFlags & FOF_ALLOWUNDO);
    Pump(WM_DECODE_DONE);
    CHECK(Shown() == 'c');
    CHECK(Exists(d + L"\\a.jpg") && Exists(d + L"\\c.jpg"));
}
TEST("deleting the only file empties the view")
{
    Open(L"a.jpg", { L"a.jpg" });
    Key(VK_DELETE); Key(VK_RETURN);
    CHECK(g_screen.empty());
    CHECK(g_edit.filePath.empty());
    CHECK(fake::title == L"Lumina");
    Key(VK_DELETE);
    CHECK(!g_viewState.showDeleteConfirmDialog);
}
TEST("a delete the shell refuses changes nothing")
{
    auto d = Open(L"b.jpg");
    fake::deleteFails = true;
    Key(VK_DELETE); Key(VK_RETURN);
    CHECK(Exists(d + L"\\b.jpg"));
    CHECK(Shown() == 'b');
    CHECK(g_navigator->total() == 3);
}
KNOWN_BUG("delete pressed while the next photo is still loading does not delete the previous one")
{
    auto d = Open(L"a.jpg");
    Key(VK_RIGHT);
    const std::wstring named = g_imageInfo.filename;
    Key(VK_DELETE); Key(VK_RETURN);
    CHECK(Exists(d + L"\\a.jpg"));
    CHECK(fake::recycled.empty() || NameOf(fake::recycled[0]) == named);
}
TEST("unsaved rotation blocks delete with a warning")
{
    auto d = Open(L"b.jpg");
    Key(VK_OEM_6);
    CHECK(g_edit.isDirty);
    CHECK(g_edit.width == 1 && g_edit.height == 2);
    Key(VK_DELETE);
    CHECK(g_viewState.showUnsavedWarningDialog);
    Key(VK_RETURN);
    CHECK(Exists(d + L"\\b.jpg"));
}
TEST("navigating away drops the unsaved edit and never caches it as the file")
{
    Open(L"a.jpg");
    Key(VK_OEM_6);
    Key(VK_RIGHT); Pump(WM_DECODE_DONE);
    CHECK(!g_edit.isDirty);
    Key(VK_LEFT); Pump(WM_DECODE_DONE);
    CHECK(Shown() == 'a');
    CHECK(g_edit.width == 2 && g_edit.height == 1);
    CHECK(g_saves.empty());
}
TEST("discarding an edit does not leave the edited pixels in the cache")
{
    auto d = Open(L"a.jpg");
    Key(VK_OEM_6);
    DoDiscard(nullptr);
    Key(VK_RIGHT);
    CHECK(!g_decodeCache.count(d + L"\\a.jpg"));
}
TEST("save writes the edited pixels over the shown file")
{
    auto d = Open(L"b.jpg");
    Key(VK_OEM_6);
    DoSave(nullptr);
    REQUIRE(Pump(WM_SAVE_DONE));
    REQUIRE(g_saves.size() == 1);
    CHECK(g_saves[0].path == d + L"\\b.jpg");
    CHECK(g_saves[0].source == d + L"\\b.jpg");
    CHECK(g_saves[0].w == 1 && g_saves[0].h == 2);
    CHECK(!g_edit.isDirty && !g_viewState.editDirty);
}
TEST("save without an edit writes nothing")
{
    Open(L"b.jpg");
    DoSave(nullptr);
    CHECK(!g_isSaving);
}
TEST("a failed save keeps the edit and says so")
{
    Open(L"b.jpg");
    Key(VK_OEM_6);
    g_saveResult = false;
    DoSave(nullptr);
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(g_edit.isDirty);
    CHECK(g_viewState.showUnsavedWarningDialog);
    CHECK(g_viewState.noticeKind == 2);
}
KNOWN_BUG("moving on while a save runs does not file the new photo's pixels under the saved name")
{
    auto d = Open(L"a.jpg");
    Key(VK_OEM_6);
    g_blockSave = true;
    DoSave(nullptr);
    Key(VK_RIGHT); REQUIRE(Pump(WM_DECODE_DONE));
    g_blockSave = false;
    REQUIRE(Pump(WM_SAVE_DONE));
    Key(VK_LEFT);
    if (Shown() != 'a') Pump(WM_DECODE_DONE);
    CHECK(Shown() == 'a');
    g_saves.clear();
    Key(VK_OEM_6);
    DoSave(nullptr);
    REQUIRE(Pump(WM_SAVE_DONE));
    REQUIRE(g_saves.size() == 1);
    CHECK(g_saves[0].path == d + L"\\a.jpg");
    CHECK((std::max)(g_saves[0].pixels[0], g_saves[0].pixels[1]) == 'a');
}
KNOWN_BUG("moving on while Save As runs keeps delete aimed at the photo on screen")
{
    auto d = Open(L"a.jpg");
    Key(VK_OEM_6);
    fake::dialogAnswer = d + L"\\copy.png";
    fake::dialogFilter = 2;
    g_blockSave = true;
    DoSaveAs(nullptr);
    Key(VK_RIGHT); REQUIRE(Pump(WM_DECODE_DONE));
    g_blockSave = false;
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(g_edit.filePath == d + L"\\b.jpg");
}
TEST("Save As retargets later saves to the new file and leaves the source")
{
    auto d = Open(L"a.jpg");
    Key(VK_OEM_6);
    fake::dialogAnswer = d + L"\\copy.jpg";
    fake::dialogFilter = 2;
    DoSaveAs(nullptr);
    REQUIRE(Pump(WM_SAVE_DONE));
    REQUIRE(g_saves.size() == 1);
    CHECK(g_saves[0].path == d + L"\\copy.png");
    CHECK(g_saves[0].format == L"PNG");
    CHECK(g_saves[0].source == d + L"\\a.jpg");
    CHECK(g_edit.filePath == d + L"\\copy.png");
}
TEST("Save As over an existing file under the corrected extension needs a yes")
{
    auto d = Open(L"a.jpg");
    WriteText(d + L"\\b.png");
    Key(VK_OEM_6);
    fake::dialogAnswer = d + L"\\b.jpg";
    fake::dialogFilter = 2;
    fake::messageBoxAnswer = IDNO;
    DoSaveAs(nullptr);
    CHECK(fake::messageBoxes == 1);
    CHECK(!g_isSaving);
}
KNOWN_BUG("Save As name without extension inside a dotted folder stays in that folder")
{
    auto d = Open(L"a.jpg") + L"\\my.photos";
    CreateDirectoryW(d.c_str(), nullptr);
    fake::dialogAnswer = d + L"\\holiday";
    fake::dialogFilter = 1;
    CHECK(ShowSaveAsDialog(nullptr, d + L"\\a.jpg") == d + L"\\holiday.jpg");
}
TEST("Convert keeps a matching extension, fixes a wrong one, confirms overwrite")
{
    auto d = Open(L"a.jpg") + L"\\my.photos";
    CreateDirectoryW(d.c_str(), nullptr);
    const ConvertFormatInfo* jpeg = nullptr;
    for (auto& f : kConvertFormats) if (std::wstring(f.format) == L"JPEG") jpeg = &f;
    REQUIRE(jpeg);
    fake::dialogAnswer = d + L"\\x.JPEG";
    CHECK(ShowConvertSaveDialog(nullptr, d + L"\\a.png", *jpeg) == d + L"\\x.JPEG");
    fake::dialogAnswer = d + L"\\x";
    CHECK(ShowConvertSaveDialog(nullptr, d + L"\\a.png", *jpeg) == d + L"\\x.jpg");
    WriteText(d + L"\\x.jpg");
    fake::dialogAnswer = d + L"\\x.png";
    fake::messageBoxAnswer = IDNO;
    CHECK(ShowConvertSaveDialog(nullptr, d + L"\\a.png", *jpeg).empty());
    fake::messageBoxAnswer = IDYES;
    CHECK(ShowConvertSaveDialog(nullptr, d + L"\\a.png", *jpeg) == d + L"\\x.jpg");
}
TEST("Convert writes a copy and leaves the open file and its edit alone")
{
    auto d = Open(L"a.jpg");
    Key(VK_OEM_6);
    DoOpenConvertDialog(nullptr);
    fake::dialogAnswer = d + L"\\out";
    Key(VK_RETURN);
    REQUIRE(Pump(WM_SAVE_DONE));
    REQUIRE(g_saves.size() == 1);
    CHECK(g_saves[0].path != d + L"\\a.jpg");
    CHECK(g_edit.filePath == d + L"\\a.jpg");
    CHECK(g_edit.isDirty);
}
TEST("current file renamed outside: the view moves to a file that exists")
{
    auto d = Open(L"a.jpg");
    MoveFileW((d + L"\\a.jpg").c_str(), (d + L"\\z.jpg").c_str());
    Timer_DirChange(nullptr);
    Pump(WM_DECODE_DONE);
    CHECK(Shown() == 'b');
    CHECK(g_edit.filePath == d + L"\\b.jpg");
    CHECK(g_viewState.imageIndex == 1 && g_viewState.imageTotal == 3);
}
TEST("unrelated file added outside keeps the shown photo and updates the count")
{
    auto d = Open(L"b.jpg");
    Key(VK_OEM_6);
    WriteText(d + L"\\0.jpg");
    Timer_DirChange(nullptr);
    CHECK(g_edit.isDirty);
    CHECK(g_viewState.imageIndex == 3 && g_viewState.imageTotal == 4);
}
TEST("current file deleted outside with unsaved edits keeps the edit on screen")
{
    auto d = Open(L"b.jpg");
    Key(VK_OEM_6);
    DeleteFileW((d + L"\\b.jpg").c_str());
    Timer_DirChange(nullptr);
    CHECK(g_edit.isDirty);
    CHECK(g_edit.filePath == d + L"\\b.jpg");
}
KNOWN_BUG("after that, Right goes to the following photo instead of skipping it")
{
    auto d = Open(L"b.jpg", { L"a.jpg", L"b.jpg", L"c.jpg", L"d.jpg" });
    Key(VK_OEM_6);
    DeleteFileW((d + L"\\b.jpg").c_str());
    Timer_DirChange(nullptr);
    Key(VK_RIGHT); REQUIRE(Pump(WM_DECODE_DONE));
    CHECK(Shown() == 'c');
}
KNOWN_BUG("folder emptied then refilled from outside shows the new file")
{
    auto d = Open(L"a.jpg", { L"a.jpg" });
    DeleteFileW((d + L"\\a.jpg").c_str());
    Timer_DirChange(nullptr);
    WriteText(d + L"\\n.jpg", "n");
    Timer_DirChange(nullptr);
    CHECK(g_navigator->total() == 1);
}
TEST("a second save or a rotate is ignored while a save runs")
{
    Open(L"a.jpg");
    Key(VK_OEM_6);
    g_blockSave = true;
    DoSave(nullptr);
    DoSave(nullptr);
    Key(VK_OEM_6);
    CHECK(g_edit.width == 1 && g_edit.height == 2);
    g_blockSave = false;
    REQUIRE(Pump(WM_SAVE_DONE));
    Sleep(50);
    CHECK(g_saves.size() == 1);
}
KNOWN_BUG("Esc during a save does not close the window before the file is written")
{
    Open(L"a.jpg");
    Key(VK_OEM_6);
    g_blockSave = true;
    DoSave(nullptr);
    Key(VK_ESCAPE);
    const int destroyed = fake::destroys;
    g_blockSave = false;
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(destroyed == 0);
}
KNOWN_BUG("Discard pressed during a save does not drop an edit that is being written")
{
    Open(L"a.jpg");
    Key(VK_OEM_6);
    g_blockSave = true;
    DoSave(nullptr);
    DoDiscard(nullptr);
    const bool stillDirty = g_edit.isDirty;
    g_blockSave = false;
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(stillDirty);
}
TEST("unreadable file shows an error and offers no save")
{
    auto d = Open(L"a.jpg");
    WriteText(d + L"\\b.jpg", "");
    Key(VK_RIGHT); Pump(WM_DECODE_DONE);
    CHECK(g_imageInfo.errorMessage == L"Cannot open this file");
    CHECK(g_screen.empty());
    Key(VK_OEM_6);
    CHECK(!g_edit.isDirty);
}
TEST("rotation and crop move the right pixels")
{
    auto px = [](std::initializer_list<int> v) { std::vector<uint8_t> o; for (int x : v) for (int c = 0; c < 4; ++c) o.push_back(uint8_t(x)); return o; };
    auto p = px({ 1,2,3, 4,5,6 }); UINT w = 3, h = 2;
    RotatePixels90CW(p, w, h);
    CHECK(w == 2 && h == 3 && p == px({ 4,1, 5,2, 6,3 }));
    RotatePixels90CCW(p, w, h);
    CHECK(w == 3 && h == 2 && p == px({ 1,2,3, 4,5,6 }));
    RotatePixels90CCW(p, w, h);
    CHECK(p == px({ 3,6, 2,5, 1,4 }));
    p = px({ 1,2,3, 4,5,6 }); w = 3; h = 2;
    CropPixelsRect(p, w, h, 1, 0, 99, 2);
    CHECK(w == 2 && h == 2 && p == px({ 2,3, 5,6 }));
    CropPixelsRect(p, w, h, 2, 0, 1, 2);
    CHECK(w == 2 && h == 2);
}
TEST("resize dialog keeps the aspect ratio and never reaches zero")
{
    g_viewState = ViewState{};
    g_viewState.resizeOrigW = 400; g_viewState.resizeOrigH = 200;
    g_viewState.resizeW = 400; g_viewState.resizeH = 200;
    g_viewState.resizeLockAspect = true; g_viewState.resizeMode = 0;
    ResizeDlgAdjust(nullptr, 5);
    CHECK(g_viewState.resizeW == 390 && g_viewState.resizeH == 195);
    for (int i = 0; i < 60; ++i) ResizeDlgAdjust(nullptr, 7);
    CHECK(g_viewState.resizeW >= 1 && g_viewState.resizeH >= 1);
}
TEST("save format follows the extension")
{
    CHECK(GetFormatFromPath(L"a.TIF") == L"TIFF");
    CHECK(GetFormatFromPath(L"a.heif") == L"HEIC");
    CHECK(GetFormatFromPath(L"a.webp") == L"WebP");
    CHECK(GetFormatFromPath(L"a.PNG") == L"PNG");
    CHECK(GetFormatFromPath(L"a") == L"JPEG");
}
TEST("settings survive a restart, junk values are ignored")
{
    fake::registry.clear();
    g_viewState = ViewState{};
    g_viewState.showInfoPanel = true;
    g_viewState.showThumbStrip = false;
    g_viewState.use12HourTime = true;
    g_viewState.locationConsent = LocationConsent::Disabled;
    SaveSettings();
    g_viewState = ViewState{};
    LoadSettings();
    CHECK(g_viewState.showInfoPanel && !g_viewState.showThumbStrip && g_viewState.use12HourTime);
    CHECK(g_viewState.locationConsent == LocationConsent::Disabled);
    CHECK(g_locationConsentAtomic == 2);
    fake::registry[L"LocationConsent"] = 77;
    g_viewState = ViewState{};
    LoadSettings();
    CHECK(g_viewState.locationConsent == LocationConsent::NotAsked);
}
TEST("a saved window that is tiny or off every screen is not restored")
{
    auto load = [](int x, int y, int w, int h) {
        fake::registry = { { L"WindowX", DWORD(x) }, { L"WindowY", DWORD(y) }, { L"WindowW", DWORD(w) }, { L"WindowH", DWORD(h) } };
        g_savedWindowRect = {};
        LoadSettings();
        return g_savedWindowRect.valid;
    };
    CHECK(load(10, 10, 800, 600));
    CHECK(!load(10, 10, 50, 600));
    CHECK(!load(-30000, -30000, 800, 600));
}

int main()
{
    g_renderer = new Renderer(nullptr);
    int rc = RunAll();
    ExitProcess(rc);
}
