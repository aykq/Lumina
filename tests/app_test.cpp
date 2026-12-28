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
    std::wstring dialogAnswer, suggested;
    DWORD dialogFilter = 0;
    int messageBoxAnswer = IDNO, messageBoxes = 0;
    bool ctrl = false, shift = false;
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
    void (*duringDialog)() = nullptr;
    BOOL SaveDialog(OPENFILENAMEW* ofn)
    {
        suggested = ofn->lpstrFile;
        if (duringDialog) duringDialog();
        if (dialogAnswer.empty()) return FALSE;
        wcsncpy_s(ofn->lpstrFile, ofn->nMaxFile, dialogAnswer.c_str(), _TRUNCATE);
        if (dialogFilter) ofn->nFilterIndex = dialogFilter;
        return TRUE;
    }
    std::wstring openAnswer, openFilter;
    BOOL OpenDialog(OPENFILENAMEW* ofn)
    {
        openFilter = ofn->lpstrFilter + wcslen(ofn->lpstrFilter) + 1;
        if (openAnswer.empty()) return FALSE;
        wcscpy_s(ofn->lpstrFile, ofn->nMaxFile, openAnswer.c_str());
        return TRUE;
    }
    std::vector<uint8_t> clipboard;
    bool clipboardBusy = false;
    BOOL ClipOpen(HWND) { return !clipboardBusy; }
    BOOL ClipEmpty() { clipboard.clear(); return TRUE; }
    BOOL ClipClose() { return TRUE; }
    HANDLE ClipSet(UINT, HANDLE h)
    {
        auto* p = static_cast<uint8_t*>(GlobalLock(h));
        clipboard.assign(p, p + GlobalSize(h));
        GlobalUnlock(h);
        return h;
    }
    WINDOWPLACEMENT placement = {};
    RECT windowRect = {};
    LONG_PTR style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    BOOL GetPlacement(HWND, WINDOWPLACEMENT* p) { *p = placement; return TRUE; }
    BOOL SetPlacement(HWND, const WINDOWPLACEMENT* p) { placement = *p; windowRect = p->rcNormalPosition; return TRUE; }
    BOOL SetPos(HWND, HWND, int x, int y, int w, int h, UINT f) { if (!(f & SWP_NOSIZE)) windowRect = { x, y, x + w, y + h }; return TRUE; }
    BOOL GetRect(HWND, RECT* r) { *r = windowRect; return TRUE; }
    LONG_PTR GetLong(HWND, int) { return style; }
    LONG_PTR SetLong(HWND, int, LONG_PTR v) { style = v; return v; }
    HWND Foreground() { return nullptr; }
    HCURSOR Cursor(HCURSOR c) { return c; }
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
    SHORT KeyState(int k) { return (k == VK_CONTROL && ctrl) || (k == VK_SHIFT && shift) ? SHORT(0x8000) : SHORT(0); }
    int destroys = 0;
    BOOL Destroy(HWND) { ++destroys; return TRUE; }
}

#define PostMessageW fake::Post
#undef PostMessage
#define PostMessage fake::Post
#define SHFileOperationW fake::ShFileOp
#define GetSaveFileNameW fake::SaveDialog
#define MessageBoxW fake::MsgBox
#define GetOpenFileNameW fake::OpenDialog
#define OpenClipboard fake::ClipOpen
#define EmptyClipboard fake::ClipEmpty
#define CloseClipboard fake::ClipClose
#define SetClipboardData fake::ClipSet
#define GetWindowPlacement fake::GetPlacement
#define SetWindowPlacement fake::SetPlacement
#define SetWindowPos fake::SetPos
#define GetWindowRect fake::GetRect
#define GetWindowLongPtrW fake::GetLong
#define SetWindowLongPtrW fake::SetLong
#define GetForegroundWindow fake::Foreground
#define SetCursor fake::Cursor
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
static std::vector<std::wstring> g_batchSources;
static bool g_canOverwrite = true;
static SaveOptions g_saveOpts;
static JpegRepack g_repack = JpegRepack::None;
JpegRepack DetectJpegRepack(const std::wstring&) { return g_repack; }
bool CanOverwriteImage(const std::wstring&, const std::wstring&) { return g_canOverwrite; }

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
void GpuHevc::Enable() {}
bool GpuHevc::Active() { return false; }
bool ExtractHEICEmbeddedPreview(const std::wstring&, std::vector<uint8_t>&, UINT&, UINT&) { return false; }
bool DecodeImageForThumbnail(const std::wstring&, UINT, std::vector<uint8_t>&, UINT&, UINT&, int, bool) { return false; }
bool ScaleToThumbnail(const std::vector<uint8_t>&, UINT, UINT, UINT, std::vector<uint8_t>&, UINT&, UINT&) { return false; }
bool DecodePngToPixels(const uint8_t*, size_t, std::vector<uint8_t>&, UINT&, UINT&) { return false; }
bool SaveImage(const std::wstring& path, const std::wstring& format, const uint8_t* px, UINT w, UINT h,
               const std::wstring& source, const SaveOptions& opts)
{
    g_saveOpts = opts;
    while (g_blockSave) Sleep(1);
    if (opts.losslessJpeg && !px)
    {
        g_batchSources.push_back(NameOf(source));
        if (NameOf(source).starts_with(L"bad")) return false;
        WriteText(path, "s");
        return true;
    }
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
    g_canOverwrite = true;
    g_repack = JpegRepack::None;
    g_bgStarted = true;  // no prefetch: every photo must arrive through WM_DECODE_DONE
    g_closeAfterSave = g_savingEdit = false;
    g_leave = g_leaveAfterSave = nullptr;
    g_batchRunning = g_batchCancel = false;
    g_batchSources.clear();
    g_refusedUntilMs = 0;
    fake::duringDialog = nullptr;
    g_screen.clear();
    fake::recycled.clear();
    fake::deleteFails = false;
    fake::ctrl = fake::shift = false;
    fake::dialogAnswer.clear();
    fake::dialogFilter = 0;
    fake::openAnswer.clear();
    fake::clipboardBusy = false;
    g_fullScreen = FullScreen{};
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
TEST("delete pressed while the next photo is still loading does not delete the previous one")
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
TEST("leaving an unsaved edit asks first: Esc stays, Enter saves and goes on")
{
    auto d = Open(L"a.jpg");
    Key(VK_OEM_6);
    Key(VK_RIGHT);
    CHECK(IsLeaveDialogOpen() && Shown() == 'a' && g_navigator->index() == 0);
    Key(VK_ESCAPE);
    CHECK(!IsModalOpen() && g_edit.isDirty && fake::destroys == 0);
    Key(VK_RIGHT); Key(VK_RETURN);
    REQUIRE(Pump(WM_SAVE_DONE));
    REQUIRE(g_saves.size() == 1);
    CHECK(g_saves[0].path == d + L"\\a.jpg");
    if (Shown() != 'b') Pump(WM_DECODE_DONE);
    CHECK(Shown() == 'b' && !g_edit.isDirty);
}
TEST("a save that fails keeps the photo and the edit instead of leaving")
{
    Open(L"a.jpg");
    Key(VK_OEM_6);
    g_saveResult = false;
    Key(VK_RIGHT); Key(VK_RETURN);
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(g_edit.isDirty && g_navigator->index() == 0 && g_viewState.noticeKind == 2);
    g_canOverwrite = false;
    Key(VK_ESCAPE);
    Key(VK_RIGHT); Key(VK_RETURN);  // Save As opens and is cancelled
    CHECK(!g_isSaving && g_edit.isDirty && !g_leaveAfterSave && g_navigator->index() == 0);
}
TEST("closing with an unsaved edit asks, also while a converted copy is being written")
{
    auto d = Open(L"a.jpg");
    Key(VK_OEM_6);
    Key(VK_ESCAPE);
    CHECK(fake::destroys == 0 && IsLeaveDialogOpen());
    AnswerLeaveDlg(nullptr, 3);
    CHECK(fake::destroys == 1 && g_saves.empty());

    d = Open(L"a.jpg");
    Key(VK_OEM_6);
    CloseViewer(nullptr); Key(VK_RETURN);
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(fake::destroys == 1 && g_saves.size() == 1);

    d = Open(L"a.jpg");
    Key(VK_OEM_6);
    g_blockSave = true;
    fake::dialogAnswer = d + L"\\copy.png";
    DoOpenConvertDialog(nullptr); Key(VK_RETURN);
    CHECK(g_isSaving);
    Key(VK_RIGHT);
    CHECK(IsLeaveDialogOpen() && g_edit.isDirty);
    Key(VK_RETURN);
    CHECK(g_edit.isDirty && g_viewState.toastText.starts_with(L"Still saving"));
    g_blockSave = false;
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(g_navigator->index() == 0 && fake::destroys == 0);
}
TEST("the wheel does nothing behind an open dialog")
{
    Open(L"a.jpg");
    g_viewState.stripAnimHeight = 5000;
    auto wheel = [] { On_WM_MOUSEWHEEL(nullptr, MAKEWPARAM(0, 120), MAKELPARAM(0, 4000)); };
    Key(VK_F1);
    wheel();
    CHECK(g_viewState.showShortcuts && Shown() == 'a' && g_viewState.zoomTarget == 1.0f);
    Key(VK_ESCAPE);
    wheel(); Pump(WM_DECODE_DONE);
    CHECK(Shown() == 'b');
}
TEST("a discarded edit is dropped on the way out and never cached as the file")
{
    Open(L"a.jpg");
    Key(VK_OEM_6);
    Key(VK_RIGHT);
    AnswerLeaveDlg(nullptr, 3);
    Pump(WM_DECODE_DONE);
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
TEST("moving on while a save runs does not file the new photo's pixels under the saved name")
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
TEST("moving on while Save As runs keeps delete aimed at the photo on screen")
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
TEST("Save As name without extension inside a dotted folder stays in that folder")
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
    CHECK(ShowConvertSaveDialog(nullptr, d + L"\\a.png", *jpeg, L" (copy)") == d + L"\\x.JPEG");
    fake::dialogAnswer = d + L"\\x";
    CHECK(ShowConvertSaveDialog(nullptr, d + L"\\a.png", *jpeg, L" (copy)") == d + L"\\x.jpg");
    WriteText(d + L"\\x.jpg");
    fake::dialogAnswer = d + L"\\x.png";
    fake::messageBoxAnswer = IDNO;
    CHECK(ShowConvertSaveDialog(nullptr, d + L"\\a.png", *jpeg, L" (copy)").empty());
    fake::messageBoxAnswer = IDYES;
    CHECK(ShowConvertSaveDialog(nullptr, d + L"\\a.png", *jpeg, L" (copy)") == d + L"\\x.jpg");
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
TEST("after that, Right goes to the following photo instead of skipping it")
{
    auto d = Open(L"b.jpg", { L"a.jpg", L"b.jpg", L"c.jpg", L"d.jpg" });
    Key(VK_OEM_6);
    DeleteFileW((d + L"\\b.jpg").c_str());
    Timer_DirChange(nullptr);
    Key(VK_RIGHT); AnswerLeaveDlg(nullptr, 3); REQUIRE(Pump(WM_DECODE_DONE));
    CHECK(Shown() == 'c');
}
TEST("folder emptied then refilled from outside shows the new file")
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
TEST("Esc during a save does not close the window before the file is written")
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
TEST("Discard pressed during a save does not drop an edit that is being written")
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
TEST("closing the window during a save waits for it, a failed save keeps the window")
{
    for (bool ok : { true, false })
    {
        Open(L"a.jpg");
        Key(VK_OEM_6);
        g_blockSave = true;
        g_saveResult = ok;
        DoSave(nullptr);
        CHECK(WndProc(nullptr, WM_QUERYENDSESSION, 0, 0) == FALSE);
        WndProc(nullptr, WM_CLOSE, 0, 0);
        CHECK(fake::destroys == 0);
        g_blockSave = false;
        REQUIRE(Pump(WM_SAVE_DONE));
        CHECK(fake::destroys == (ok ? 1 : 0));
        CHECK(g_viewState.showUnsavedWarningDialog == !ok);
        CHECK(ok || g_edit.isDirty);
        if (ok) continue;
        Key(VK_RETURN);
        CHECK(WndProc(nullptr, WM_QUERYENDSESSION, 0, 0) == TRUE);
        WndProc(nullptr, WM_CLOSE, 0, 0);
        CHECK(fake::destroys == 0 && IsLeaveDialogOpen());
        AnswerLeaveDlg(nullptr, 3);
        CHECK(fake::destroys == 1);
    }
}
TEST("leaving and coming back during a save shows the saved file, not the old pixels")
{
    auto d = Open(L"a.jpg");
    Key(VK_OEM_6);
    g_blockSave = true;
    DoSave(nullptr);
    Key(VK_RIGHT); REQUIRE(Pump(WM_DECODE_DONE));
    Key(VK_LEFT);
    if (Shown() != 'a') REQUIRE(Pump(WM_DECODE_DONE));
    WriteText(d + L"\\a.jpg", "S");
    g_blockSave = false;
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(g_edit.pixels.empty());
    REQUIRE(Pump(WM_DECODE_DONE));
    CHECK(Shown() == 'S');
    CHECK(g_edit.filePath == d + L"\\a.jpg" && !g_edit.isDirty);
}
TEST("a prefetch that read the file before a save cannot bring its old pixels back")
{
    auto d = Open(L"b.jpg");
    const std::wstring a = d + L"\\a.jpg";
    const uint64_t before = g_cacheEpoch;
    auto stale = [&] { auto* r = new DecodeResult(); r->path = a; r->pixels = { 1, 2, 3, 4 }; r->width = r->height = 1; return r; };
    CacheDecodeResult(stale(), before);
    CHECK(g_decodeCache.count(a) == 1);
    ForgetFile(d + L"\\A.JPG");
    CHECK(g_decodeCache.count(a) == 0);
    CacheDecodeResult(stale(), before);
    CHECK(g_decodeCache.count(a) == 0);
}
TEST("a save that fails after moving on says so and leaves the new photo alone")
{
    auto d = Open(L"a.jpg");
    Key(VK_OEM_6);
    g_blockSave = true;
    g_saveResult = false;
    DoSave(nullptr);
    Key(VK_RIGHT); REQUIRE(Pump(WM_DECODE_DONE));
    g_blockSave = false;
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(g_viewState.showUnsavedWarningDialog && g_viewState.noticeKind == 2);
    CHECK(Shown() == 'b' && g_edit.filePath == d + L"\\b.jpg");
}
TEST("delete is ignored while a save runs")
{
    auto d = Open(L"a.jpg");
    Key(VK_OEM_6);
    g_blockSave = true;
    DoSave(nullptr);
    Key(VK_RIGHT); REQUIRE(Pump(WM_DECODE_DONE));
    Key(VK_DELETE); Key(VK_RETURN);
    CHECK(!g_viewState.showDeleteConfirmDialog && fake::recycled.empty());
    g_blockSave = false;
    REQUIRE(Pump(WM_SAVE_DONE));
    Key(VK_DELETE); Key(VK_RETURN);
    CHECK(fake::recycled.size() == 1 && NameOf(fake::recycled[0]) == L"b.jpg");
}
TEST("delete works on the new photo as soon as its preview is on screen")
{
    auto d = Open(L"a.jpg");
    Key(VK_RIGHT);
    auto* p = new PreviewResult();
    p->generation = g_decodeGeneration.load();
    p->path = d + L"\\b.jpg";
    p->pixels = { 'b', 0, 0, 255 };
    p->width = p->height = 1;
    On_WM_PREVIEW_DONE(nullptr, reinterpret_cast<LPARAM>(p));
    Key(VK_DELETE);
    CHECK(g_imageInfo.filename == L"b.jpg");
    Key(VK_RETURN);
    CHECK(Exists(d + L"\\a.jpg") && !Exists(d + L"\\b.jpg"));
}
TEST("Save on a file that cannot be overwritten asks for a new name instead")
{
    auto d = Open(L"a.jpg");
    Key(VK_OEM_6);
    g_canOverwrite = false;
    DoSave(nullptr);
    CHECK(!g_isSaving && g_edit.isDirty);
    fake::dialogAnswer = d + L"\\copy.png";
    fake::dialogFilter = 2;
    DoSave(nullptr);
    REQUIRE(Pump(WM_SAVE_DONE));
    REQUIRE(g_saves.size() == 1);
    CHECK(g_saves[0].path == d + L"\\copy.png");
    CHECK(g_edit.filePath == d + L"\\copy.png" && !g_edit.isDirty);
}
TEST("Ctrl+Shift+S opens Convert, S alone or with only Ctrl does not")
{
    Open(L"a.jpg");
    Key('S');
    CHECK(!g_viewState.showConvertDialog);
    fake::ctrl = true;
    Key('S');
    CHECK(!g_viewState.showConvertDialog);
    fake::shift = true;
    Key('S');
    CHECK(g_viewState.showConvertDialog);
}
TEST("Convert remembers the last format and each format's quality, a cancel changes nothing")
{
    enum { JPEG = 0, WEBP = 2, AVIF = 7 };
    fake::registry.clear();
    auto d = Open(L"a.jpg");
    DoOpenConvertDialog(nullptr);
    CHECK(g_viewState.convertFormat == 1);
    SelectConvertFormat(WEBP);
    ConvertDlgAdjust(3);
    SelectConvertFormat(AVIF);
    CHECK(g_viewState.convertQuality == 80);
    SelectConvertFormat(WEBP);
    CHECK(g_viewState.convertQuality == 85);
    Key(VK_RETURN);
    CHECK(fake::registry.empty());
    fake::dialogAnswer = d + L"\\out";
    Key(VK_RETURN);
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(g_viewState.toastText == L"Saved as out.webp");
    Open(L"a.jpg");
    DoOpenConvertDialog(nullptr);
    CHECK(g_viewState.convertFormat == WEBP && g_viewState.convertQuality == 85);
    fake::registry[L"ConvertFormat"] = JPEG;
    fake::registry[L"ConvertQualityWebP"] = 900;
    CloseConvertDialog(nullptr);
    DoOpenConvertDialog(nullptr);
    CHECK(g_viewState.convertFormat == 1);
    SelectConvertFormat(WEBP);
    CHECK(g_viewState.convertQuality == 90);
    fake::registry[L"ConvertFormat"] = 99;
    CloseConvertDialog(nullptr);
    DoOpenConvertDialog(nullptr);
    CHECK(g_viewState.convertFormat == 1);
    fake::registry.clear();
}
TEST("Convert repacks a JPEG as JXL without loss, but never an edited one or with Lossless off")
{
    enum { JPEG = 0, JXL = 6 };
    fake::registry.clear();
    auto d = Open(L"a.jpg");
    g_repack = JpegRepack::ToJxl;
    auto convert = [&](int format, bool toggle) {
        DoOpenConvertDialog(nullptr);
        SelectConvertFormat(format);
        if (toggle) g_viewState.convertLosslessJpeg = !g_viewState.convertLosslessJpeg;
        fake::dialogAnswer = d + L"\\out";
        Key(VK_RETURN);
        return Pump(WM_SAVE_DONE);
    };
    REQUIRE(convert(JXL, false));
    CHECK(g_saveOpts.losslessJpeg);
    REQUIRE(convert(1, false));
    CHECK(!g_saveOpts.losslessJpeg);
    REQUIRE(convert(JXL, true));
    CHECK(!g_saveOpts.losslessJpeg);
    REQUIRE(convert(JXL, false));
    CHECK(!g_saveOpts.losslessJpeg);
    REQUIRE(convert(JXL, true));
    CHECK(g_saveOpts.losslessJpeg);
    g_saveResult = false;
    REQUIRE(convert(JXL, false));
    CHECK(g_viewState.noticeKind == 3);
    Key(VK_ESCAPE);
    g_saveResult = true;
    Key(VK_OEM_6);
    REQUIRE(convert(JXL, false));
    CHECK(!g_saveOpts.losslessJpeg);
    fake::registry.clear();
}
TEST("dropping a photo opens it with its own folder")
{
    Open(L"a.jpg");
    auto d = NewTempDir();
    for (auto f : { L"m.jpg", L"n.jpg", L"x.txt" }) WriteText(d + L"\\" + f, std::string(1, char(f[0])));
    OpenDropped(nullptr, { d + L"\\x.txt", d + L"\\n.jpg" });
    REQUIRE(Pump(WM_DECODE_DONE));
    CHECK(Shown() == 'n' && g_edit.filePath == d + L"\\n.jpg");
    CHECK(g_viewState.imageIndex == 2 && g_viewState.imageTotal == 2);
    Key(VK_LEFT);
    REQUIRE(Pump(WM_DECODE_DONE));
    CHECK(Shown() == 'm');
    StopDirectoryWatcher();
}
TEST("a dropped folder opens at its first photo, anything else keeps the view")
{
    auto a = Open(L"b.jpg");
    auto d = NewTempDir(), empty = NewTempDir();
    WriteText(d + L"\\x.txt");
    OpenDropped(nullptr, { d + L"\\x.txt", empty, d + L"\\missing.jpg" });
    CHECK(Shown() == 'b' && !g_viewState.toastText.empty() && g_edit.filePath == a + L"\\b.jpg");
    DoOpenConvertDialog(nullptr);
    OpenDropped(nullptr, { a });
    CHECK(Shown() == 'b' && g_viewState.showConvertDialog);
    CloseConvertDialog(nullptr);
    OpenDropped(nullptr, { a + L"\\" });
    REQUIRE(Pump(WM_DECODE_DONE));
    CHECK(Shown() == 'a' && g_viewState.imageTotal == 3);
    StopDirectoryWatcher();
}
TEST("a photo dropped on an empty window opens")
{
    auto d = Open(L"a.jpg");
    ShowNothing(nullptr);
    delete g_navigator;
    g_navigator = nullptr;
    CHECK(!g_imageInfo.errorMessage.empty());
    OpenDropped(nullptr, { d + L"\\c.jpg" });
    REQUIRE(Pump(WM_DECODE_DONE));
    CHECK(Shown() == 'c' && g_imageInfo.errorMessage.empty());
    StopDirectoryWatcher();
}
TEST("F11 shows only the photo, survives browsing, and Esc brings the window back")
{
    fake::registry.clear();
    fake::placement.rcNormalPosition = fake::windowRect = { 100, 100, 900, 700 };
    Open(L"a.jpg");
    g_viewState.showInfoPanel = true;
    Key(VK_F11);
    CHECK(g_fullScreen.active && !(fake::style & WS_CAPTION));
    CHECK(!g_viewState.showThumbStrip && !g_viewState.showInfoPanel && g_viewState.stripAnimHeight == 0);
    CHECK(fake::windowRect.right - fake::windowRect.left == GetSystemMetrics(SM_CXSCREEN));
    Timer_IndexIdle(nullptr);
    CHECK(g_viewState.controlsHidden);
    Key(VK_RIGHT); Pump(WM_DECODE_DONE);
    CHECK(g_fullScreen.active && g_viewState.controlsHidden && Shown() == 'b');
    On_WM_MOUSEMOVE(nullptr, MAKELPARAM(5, 5));
    CHECK(!g_viewState.controlsHidden);
    Timer_IndexIdle(nullptr);
    On_WM_MOUSEMOVE(nullptr, MAKELPARAM(5, 5));
    CHECK(g_viewState.controlsHidden);
    Key('T');
    CHECK(fake::registry[L"ShowThumbStrip"] == 1 && fake::registry[L"ShowInfoPanel"] == 1);
    SaveWindowPlacement(nullptr);
    CHECK(fake::registry[L"WindowX"] == 100 && fake::registry[L"WindowW"] == 800);
    Key(VK_ESCAPE);
    CHECK(!g_fullScreen.active && fake::destroys == 0 && (fake::style & WS_CAPTION));
    CHECK(g_viewState.showThumbStrip && g_viewState.showInfoPanel && !g_viewState.controlsHidden);
    CHECK(fake::windowRect.left == 100 && fake::windowRect.right == 900);
    Timer_IndexIdle(nullptr);
    CHECK(!g_viewState.controlsHidden);
    Key(VK_ESCAPE);
    CHECK(fake::destroys == 1);
    fake::registry.clear();
}
TEST("Ctrl+C copies the photo on screen, unsaved edits included, C alone does not")
{
    Open(L"a.jpg");
    fake::clipboard.clear();
    Key('C');
    CHECK(fake::clipboard.empty());
    fake::ctrl = true;
    Key('C');
    REQUIRE(fake::clipboard.size() >= 40 + 8);
    auto* bi = reinterpret_cast<BITMAPINFOHEADER*>(fake::clipboard.data());
    CHECK(bi->biWidth == 2 && bi->biHeight == 1 && bi->biBitCount == 32);
    CHECK(fake::clipboard[40] == 'a' && fake::clipboard[45] == 'a');
    CHECK(g_viewState.toastText == L"Photo copied" && g_viewState.toastDone);
    fake::ctrl = false;
    Key(VK_OEM_6);
    fake::ctrl = true;
    Key('C');
    bi = reinterpret_cast<BITMAPINFOHEADER*>(fake::clipboard.data());
    CHECK(bi->biWidth == 1 && bi->biHeight == 2);
    CHECK(fake::clipboard[45] == 'a' || fake::clipboard[41] == 'a');  // the bottom row comes first
    fake::clipboardBusy = true;
    Key('C');
    CHECK(g_viewState.toastText == L"The photo could not be copied" && !g_viewState.toastDone);
}
TEST("Ctrl+S saves the edit over the photo and says so, with nothing to save it only says that")
{
    auto d = Open(L"b.jpg");
    fake::ctrl = true;
    Key('S');
    CHECK(!g_isSaving && g_viewState.toastText == L"No changes to save");
    fake::ctrl = false;
    Key('S');
    Key(VK_OEM_6);
    Key('S');
    CHECK(!g_isSaving && g_edit.isDirty);
    fake::ctrl = true;
    Key('S');
    CHECK(g_viewState.toastText == L"Saving…");
    REQUIRE(Pump(WM_SAVE_DONE));
    REQUIRE(g_saves.size() == 1);
    CHECK(g_saves[0].path == d + L"\\b.jpg" && !g_edit.isDirty);
    CHECK(g_viewState.toastText == L"Changes saved" && g_viewState.toastDone);
    Key(VK_RIGHT);
    CHECK(g_edit.isDirty);
    g_saveResult = false;
    Key('S');
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(g_edit.isDirty && g_viewState.toastText.empty() && g_viewState.noticeKind == 2);
}
TEST("F1 lists the shortcuts and holds the other keys until it is closed")
{
    Open(L"a.jpg");
    Key(VK_F1);
    CHECK(g_viewState.showShortcuts);
    Key(VK_RIGHT); Key(VK_DELETE); On_WM_CHAR(nullptr, L'+');
    CHECK(Shown() == 'a' && !g_viewState.showDeleteConfirmDialog && g_viewState.zoomTarget == 1.0f);
    Key(VK_ESCAPE);
    CHECK(!g_viewState.showShortcuts && fake::destroys == 0);
    Key(VK_F1); Key(VK_F1);
    CHECK(!g_viewState.showShortcuts);
    Key(VK_F1);
    On_WM_LBUTTONDOWN(nullptr, MAKELPARAM(3, 3));
    On_WM_LBUTTONUP(nullptr, MAKELPARAM(3, 3));
    CHECK(!g_viewState.showShortcuts && Shown() == 'a');
    DoOpenConvertDialog(nullptr);
    Key(VK_F1);
    CHECK(!g_viewState.showShortcuts && g_viewState.showConvertDialog);
}
TEST("a message eases in, stays while browsing, fades out and starts over when repeated")
{
    Open(L"a.jpg");
    fake::ctrl = true;
    auto at = [](double ms) { g_toastStartMs = NowMs() - ms; Timer_Toast(nullptr); };
    Key('C');
    CHECK(g_viewState.toastAgeMs < 50);
    at(200);
    CHECK(g_viewState.toastAgeMs >= 200 && g_viewState.toastAgeMs < Toast::EnterMs);
    at(1000);
    CHECK(g_viewState.toastAgeMs == Toast::EnterMs && g_viewState.toastAlpha == 1.0f);
    fake::ctrl = false;
    Key(VK_RIGHT); Pump(WM_DECODE_DONE);
    CHECK(g_viewState.toastText == L"Photo copied" && g_viewState.toastDone);
    at(Toast::EnterMs + kToastHoldMs + 130);
    CHECK(g_viewState.toastAlpha > 0.2f && g_viewState.toastAlpha < 0.8f);
    fake::ctrl = true;
    Key('C');
    CHECK(g_viewState.toastAgeMs < 50 && g_viewState.toastAlpha == 1.0f);
    at(Toast::EnterMs + kToastHoldMs + 400);
    CHECK(g_viewState.toastText.empty());
    ShowToast(nullptr, L"1 of 2", 0);
    ShowToast(nullptr, L"2 of 2", 0);
    CHECK(g_viewState.toastAgeMs == Toast::EnterMs);
    at(60000);
    CHECK(g_viewState.toastText == L"2 of 2" && g_viewState.toastAlpha == 1.0f);
}
TEST("a copied transparent photo gets a white background")
{
    const auto dib = MakeDib({ 0,0,0,0, 10,20,30,255, 50,50,50,100, 1,2,3,255 }, 2, 2);
    const std::vector<uint8_t> px(dib.begin() + 40, dib.end());
    CHECK(px == std::vector<uint8_t>({ 205,205,205,255, 1,2,3,255, 255,255,255,255, 10,20,30,255 }));
}
TEST("Ctrl+O opens the chosen photo with its folder, a cancel keeps the view")
{
    Open(L"a.jpg");
    auto other = NewTempDir();
    WriteText(other + L"\\z.jxl", "z");
    fake::ctrl = true;
    Key('O');
    CHECK(Shown() == 'a' && g_navigator->total() == 3);
    CHECK(fake::openFilter.find(L"*.heic") != std::wstring::npos && fake::openFilter.find(L"*.jxl") != std::wstring::npos);
    fake::openAnswer = other + L"\\z.jxl";
    Key('O');
    REQUIRE(Pump(WM_DECODE_DONE));
    CHECK(Shown() == 'z' && g_navigator->total() == 1);
    StopDirectoryWatcher();
}
TEST("+ and - zoom, 0 fits the photo again, and dialogs keep the keys to themselves")
{
    Open(L"a.jpg");
    On_WM_CHAR(nullptr, L'+');
    CHECK(g_viewState.zoomTarget > 1.1f);
    On_WM_CHAR(nullptr, L'-'); On_WM_CHAR(nullptr, L'-');
    CHECK(g_viewState.zoomTarget < 0.9f);
    g_viewState.panXTarget = 40;
    On_WM_CHAR(nullptr, L'0');
    CHECK(g_viewState.zoomTarget == 1.0f && g_viewState.panXTarget == 0);
    DoOpenConvertDialog(nullptr);
    On_WM_CHAR(nullptr, L'+');
    CHECK(g_viewState.zoomTarget == 1.0f);
}
TEST("a failed Convert drops the progress message and warns")
{
    auto d = Open(L"a.jpg");
    g_saveResult = false;
    DoOpenConvertDialog(nullptr);
    fake::dialogAnswer = d + L"\\out";
    Key(VK_RETURN);
    CHECK(g_viewState.toastText == L"Converting…");
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(g_viewState.toastText.empty() && g_viewState.noticeKind == 1);
    fake::registry.clear();
}
TEST("Convert writes the photo it was opened for even if the view moves behind the dialog")
{
    auto d = Open(L"a.jpg");
    DoOpenConvertDialog(nullptr);
    fake::dialogAnswer = d + L"\\out";
    static std::wstring gone;
    gone = d + L"\\a.jpg";
    fake::duringDialog = [] { DeleteFileW(gone.c_str()); Timer_DirChange(nullptr); Pump(WM_DECODE_DONE); };
    DoConvertConfirmed(nullptr);
    REQUIRE(Pump(WM_SAVE_DONE));
    REQUIRE(g_saves.size() == 1);
    CHECK(Shown() == 'b');
    CHECK(g_saves[0].pixels[0] == 'a' && g_saves[0].source == gone);
}
TEST("a copy made with Save As stays on screen when the original disappears")
{
    auto d = Open(L"a.jpg");
    Key(VK_OEM_6);
    fake::dialogAnswer = d + L"\\z.png";
    fake::dialogFilter = 2;
    DoSaveAs(nullptr);
    REQUIRE(Pump(WM_SAVE_DONE));
    WriteText(d + L"\\z.png", "z");
    DeleteFileW((d + L"\\a.jpg").c_str());
    Timer_DirChange(nullptr);
    CHECK(g_edit.filePath == d + L"\\z.png");
    Key(VK_RIGHT); REQUIRE(Pump(WM_DECODE_DONE));
    CHECK(Shown() == 'b');
}
TEST("an emptied folder clears the view, keeps the settings and shows a new file")
{
    auto d = Open(L"a.jpg", { L"a.jpg" });
    g_viewState.showInfoPanel = true;
    g_viewState.showThumbStrip = false;
    g_viewState.locationConsent = LocationConsent::Disabled;
    DeleteFileW((d + L"\\a.jpg").c_str());
    Timer_DirChange(nullptr);
    CHECK(g_screen.empty() && g_edit.filePath.empty() && fake::title == L"Lumina");
    WriteText(d + L"\\n.jpg", "n");
    Timer_DirChange(nullptr);
    REQUIRE(Pump(WM_DECODE_DONE));
    CHECK(Shown() == 'n');
    CHECK(g_viewState.imageIndex == 1 && g_viewState.imageTotal == 1);
    CHECK(g_viewState.showInfoPanel && !g_viewState.showThumbStrip);
    CHECK(g_viewState.locationConsent == LocationConsent::Disabled);
}
TEST("an unsaved edit survives its folder being emptied")
{
    auto d = Open(L"a.jpg", { L"a.jpg" });
    Key(VK_OEM_6);
    DeleteFileW((d + L"\\a.jpg").c_str());
    Timer_DirChange(nullptr);
    CHECK(g_edit.isDirty && g_viewState.editDirty && Shown() == 'a');
    DoSave(nullptr);
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(g_saves.size() == 1 && g_saves[0].path == d + L"\\a.jpg");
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
TEST("resizing averages what it covers, keeps flat areas flat and stays inside the range")
{
    UINT w = 64, h = 64;
    std::vector<uint8_t> p;
    for (UINT i = 0; i < w * h; ++i) { const uint8_t v = (i % w + i / w) % 2 ? 255 : 0; p.insert(p.end(), { v, v, v, 255 }); }
    ResizePixels(p, w, h, 9, 7);
    CHECK(w == 9 && h == 7 && p.size() == 9 * 7 * 4);
    for (size_t i = 0; i < p.size(); i += 4) CHECK(p[i] > 110 && p[i] < 145 && p[i + 3] == 255);

    std::vector<uint8_t> e = { 0,0,0,255, 255,255,255,255 };
    w = 2; h = 1;
    ResizePixels(e, w, h, 8, 3);
    CHECK(w == 8 && h == 3 && e[0] == 0 && e[7 * 4] == 255);
    for (int x = 1; x < 8; ++x) CHECK(e[x * 4] >= e[(x - 1) * 4]);
}
TEST("Convert can shrink the copy, never enlarges, and a shrunk JPEG is not repacked")
{
    enum { JXL = 6 };
    fake::registry.clear();
    auto d = Open(L"a.jpg");
    g_repack = JpegRepack::ToJxl;
    g_edit.width = 2000; g_edit.height = 1000;
    g_edit.pixels.assign(2000 * 1000 * 4, 200);
    fake::dialogAnswer = d + L"\\out";
    auto convert = [&](int size) {
        DoOpenConvertDialog(nullptr);
        CHECK(g_viewState.convertSize == 0);
        SelectConvertFormat(JXL);
        g_viewState.convertSize = size;
        Key(VK_RETURN);
        return Pump(WM_SAVE_DONE);
    };
    REQUIRE(convert(4));
    CHECK(g_saves.back().w == 1280 && g_saves.back().h == 640 && !g_saveOpts.losslessJpeg);
    REQUIRE(convert(1));
    CHECK(g_saves.back().w == 2000 && g_saves.back().h == 1000 && g_saveOpts.losslessJpeg);
    CHECK(g_edit.width == 2000);
    CHECK(fake::suggested == L"a.jxl");
    fake::dialogAnswer.clear();
    auto suggested = [&](int format, int size) {
        DoOpenConvertDialog(nullptr);
        SelectConvertFormat(format);
        g_viewState.convertSize = size;
        Key(VK_RETURN);
        CloseConvertDialog(nullptr);
        return fake::suggested;
    };
    CHECK(suggested(0, 3) == L"a (1920).jpg");
    CHECK(suggested(0, 0) == L"a (copy).jpg");
    CHECK(suggested(0, 1) == L"a (copy).jpg");
    CHECK(suggested(1, 3) == L"a.png");
    fake::registry.clear();
}
static std::wstring StartBatch(std::initializer_list<const wchar_t*> files)
{
    enum { JXL = 6 };
    fake::registry.clear();
    auto d = Open(*files.begin(), files);
    g_repack = JpegRepack::ToJxl;
    DoOpenConvertDialog(nullptr);
    SelectConvertFormat(JXL);
    g_viewState.convertWholeFolder = true;
    return d;
}
TEST("a whole folder of JPEGs becomes JXL copies, existing ones and failures are counted")
{
    auto d = StartBatch({ L"a.jpg", L"A.jpeg", L"bad.jpg", L"c.JPG", L"e.jpg", L"n.png" });
    CHECK(g_viewState.convertFolderJpegs == 5);
    CreateDirectoryW((d + L"\\JXL").c_str(), nullptr);
    WriteText(d + L"\\JXL\\c.jxl", "keep");
    CopyFileTimes(d + L"\\c.JPG", d + L"\\JXL\\c.jxl");
    WriteText(d + L"\\JXL\\e.jxl", "stale");
    CopyFileTimes(d + L"\\c.JPG", d + L"\\JXL\\e.jxl");
    Sleep(20);
    WriteText(d + L"\\e.jpg", "edited later");
    WriteText(d + L"\\a.jpg", "aaaa");
    const FILETIME old = { 1u << 30, 30000000 };
    HANDLE hf = CreateFileW((d + L"\\a.jpg").c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    SetFileTime(hf, &old, nullptr, &old);
    CloseHandle(hf);
    g_blockSave = true;
    Key(VK_RETURN);
    CHECK(g_batchRunning && !g_viewState.showConvertDialog && fake::title.find(L"Converting") == std::wstring::npos);
    CHECK(g_viewState.toastText == L"Converting 1 of 5 (Esc to stop)");
    g_blockSave = false;
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(!g_batchRunning && !g_isSaving);
    CHECK(g_batchSources.size() == 3);
    CHECK(Exists(d + L"\\JXL\\a.jxl") && ReadAll(d + L"\\JXL\\c.jxl") == "keep" && !Exists(d + L"\\JXL\\bad.jxl"));
    CHECK(Exists(d + L"\\JXL\\a.jpg.jxl"));
    CHECK(ReadAll(d + L"\\JXL\\e.jxl") == "stale");
    CHECK(ReadAll(d + L"\\a.jpg") == "aaaa" && Exists(d + L"\\A.jpeg") && Exists(d + L"\\c.JPG"));
    CHECK(g_viewState.toastText.starts_with(L"2 photos saved in the JXL folder"));
    CHECK(g_viewState.toastText.ends_with(L"1 already there · 1 skipped, a different JXL has that name · 1 could not be converted"));
    WIN32_FILE_ATTRIBUTE_DATA s{}, t{};
    GetFileAttributesExW((d + L"\\a.jpg").c_str(), GetFileExInfoStandard, &s);
    GetFileAttributesExW((d + L"\\JXL\\a.jpg.jxl").c_str(), GetFileExInfoStandard, &t);
    CHECK(s.ftLastWriteTime.dwLowDateTime == 1u << 30 && CompareFileTime(&s.ftLastWriteTime, &t.ftLastWriteTime) == 0);
    fake::registry.clear();
}
TEST("Esc stops a folder conversion after the current photo, closing the window does too")
{
    StartBatch({ L"a.jpg", L"b.jpg", L"c.jpg" });
    g_blockSave = true;
    Key(VK_RETURN);
    Sleep(50);
    Key(VK_ESCAPE);
    CHECK(fake::destroys == 0 && g_viewState.toastText == L"Stopping…");
    g_blockSave = false;
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(g_batchSources.size() == 1 && fake::destroys == 0);
    CHECK(g_viewState.toastText.starts_with(L"Stopped. 1 photo saved"));

    StartBatch({ L"a.jpg", L"b.jpg", L"c.jpg" });
    g_blockSave = true;
    Key(VK_RETURN);
    Sleep(50);
    CloseViewer(nullptr);
    CHECK(fake::destroys == 0);
    g_blockSave = false;
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(g_batchSources.size() == 1 && fake::destroys == 1);
    fake::registry.clear();
}
TEST("edits refused during a folder conversion say why, and progress does not cover that up")
{
    StartBatch({ L"a.jpg", L"b.jpg" });
    g_blockSave = true;
    Key(VK_RETURN);
    Key(VK_OEM_6);
    CHECK(!g_edit.isDirty && g_viewState.toastText.starts_with(L"Still converting the folder"));
    On_WM_BATCH_PROGRESS(nullptr, 1, 2);
    CHECK(g_viewState.toastText.starts_with(L"Still converting"));
    g_refusedUntilMs = 0;
    On_WM_BATCH_PROGRESS(nullptr, 1, 2);
    CHECK(g_viewState.toastText.starts_with(L"Converting 2 of 2"));
    Key(VK_DELETE);
    CHECK(!g_viewState.showDeleteConfirmDialog && g_viewState.toastText.starts_with(L"Still converting"));
    Key(VK_ESCAPE);
    CHECK(g_viewState.toastText == L"Stopping…");
    g_blockSave = false;
    REQUIRE(Pump(WM_SAVE_DONE));
    CHECK(g_viewState.toastText.starts_with(L"Stopped."));
    Key(VK_OEM_6);
    CHECK(g_edit.isDirty);
    fake::registry.clear();
}
TEST("the folder option is only offered for a lossless JPEG to JXL copy of several photos")
{
    StartBatch({ L"a.jpg", L"b.jpg" });
    CHECK(OffersWholeFolder(g_viewState));
    g_viewState.convertLosslessJpeg = false;
    CHECK(!OffersWholeFolder(g_viewState));
    g_viewState.convertLosslessJpeg = true;
    SelectConvertFormat(1);
    CHECK(!OffersWholeFolder(g_viewState));
    CloseConvertDialog(nullptr);
    StartBatch({ L"a.jpg", L"n.png" });
    CHECK(!OffersWholeFolder(g_viewState));
}
TEST("save format follows the extension")
{
    CHECK(GetFormatFromPath(L"a.TIF") == L"TIFF");
    CHECK(GetFormatFromPath(L"a.heif") == L"HEIC");
    CHECK(GetFormatFromPath(L"a.webp") == L"WebP");
    CHECK(GetFormatFromPath(L"a.PNG") == L"PNG");
    CHECK(GetFormatFromPath(L"a") == L"JPEG");
}
TEST("portable settings and location cache stay beside the executable")
{
    auto dir = Open(L"a.jpg");
    auto exe = dir + L"\\Lumina.exe";
    CHECK(PortableDataDirectory(exe).empty());
    WriteText(dir + L"\\portable.flag");
    g_portableData = PortableDataDirectory(exe);
    CHECK(g_portableData == dir + L"\\data");
    fake::registry = {{L"ShowInfoPanel", 0}};
    g_viewState.showInfoPanel = true;
    g_viewState.locationConsent = LocationConsent::Disabled;
    SaveSettings();
    Settings s(true);
    s.Set(L"WindowX", -10);
    int x = 0;
    CHECK(s.Get(L"WindowX", x) && x == -10);
    g_viewState = ViewState{};
    LoadSettings();
    CHECK(g_viewState.showInfoPanel && g_viewState.locationConsent == LocationConsent::Disabled);
    CHECK(GetLocationCachePath() == dir + L"\\data\\location_cache.txt");
    SaveLocationCache();
    CHECK(GetFileAttributesW(GetLocationCachePath().c_str()) != INVALID_FILE_ATTRIBUTES);
    g_portableData = dir + L"\\portable.flag";
    SaveSettings();
    LoadSettings();
    CHECK(g_viewState.showInfoPanel);
    CHECK(fake::registry.size() == 1 && fake::registry.at(L"ShowInfoPanel") == 0);
    g_portableData.clear();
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

// Plays for a minute with a timer that only fires on 15.625 ms ticks; returns the average time per frame.
static double PlayedFrameMs(int frameMs)
{
    g_frameMs = frameMs;
    g_framesAdvanced = 0;
    g_animDueMs = frameMs;
    double now = 0, wait = frameMs;
    while (now < 60000)
    {
        now = std::ceil((now + wait) / 15.625) * 15.625;
        wait = AdvanceAnimation(now);
    }
    return now / g_framesAdvanced;
}
TEST("animations keep their own speed on a coarse timer")
{
    for (int ms : { 10, 20, 30, 40, 80, 100, 500 })
        CHECK(std::abs(PlayedFrameMs(ms) - ms) < ms * 0.01);
}
TEST("a stalled animation resumes without racing through the missed frames")
{
    g_frameMs = 40;
    g_framesAdvanced = 0;
    g_animDueMs = 40;
    CHECK(AdvanceAnimation(60000) == 40);
    CHECK(g_framesAdvanced == 1);
}

int main()
{
    QueryPerformanceFrequency(&g_qpcFreq);
    g_renderer = new Renderer(nullptr);
    int rc = RunAll();
    ExitProcess(rc);
}
