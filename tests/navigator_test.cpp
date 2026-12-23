#include "check.h"
#include "FolderNavigator.h"

static std::wstring Folder(std::initializer_list<const wchar_t*> names)
{
    auto d = NewTempDir();
    for (auto n : names) WriteText(d + L"\\" + n);
    return d;
}
static std::wstring Listing(FolderNavigator& nav)
{
    std::wstring s;
    for (int i = -nav.index(); i < nav.total() - nav.index(); ++i) s += NameOf(nav.peek_at_linear(i)) + L"|";
    return s;
}

TEST("lists supported images only, in Explorer order, skipping folders")
{
    auto d = Folder({ L"img10.jpg", L"img2.JPG", L"img1.png", L"notes.txt", L"movie.mp4", L"noext" });
    CreateDirectoryW((d + L"\\folder.jpg").c_str(), nullptr);
    FolderNavigator nav(d + L"\\img1.png");
    CHECK(Listing(nav) == L"img1.png|img2.JPG|img10.jpg|");
}
TEST("every extension the README lists is navigable")
{
    auto d = Folder({ L"a.jpg", L"b.jpeg", L"c.png", L"d.bmp", L"e.gif", L"f.tif", L"g.tiff", L"h.ico",
                      L"i.webp", L"j.heic", L"k.heif", L"l.jxl", L"m.avif" });
    FolderNavigator nav(d + L"\\a.jpg");
    CHECK(nav.total() == 13);
}
TEST("opening a file starts at that file, path compare ignores case")
{
    auto d = Folder({ L"a.jpg", L"b.jpg", L"c.jpg" });
    FolderNavigator nav(d + L"\\B.JPG");
    CHECK(nav.index() == 1);
    CHECK(NameOf(nav.current()) == L"b.jpg");
}
TEST("next and prev wrap at both ends")
{
    auto d = Folder({ L"a.jpg", L"b.jpg", L"c.jpg" });
    FolderNavigator nav(d + L"\\c.jpg");
    CHECK(NameOf(nav.next()) == L"a.jpg");
    CHECK(NameOf(nav.prev()) == L"c.jpg");
    CHECK(NameOf(nav.prev()) == L"b.jpg");
    CHECK(NameOf(nav.peek_next()) == L"c.jpg");
    CHECK(NameOf(nav.peek_prev()) == L"a.jpg");
    CHECK(NameOf(nav.jump(-2)) == L"c.jpg");
    CHECK(nav.peek_at_linear(1).empty());
    CHECK(nav.peek_at_linear(-3).empty());
}
TEST("deleted current file moves to the file that took its place")
{
    auto d = Folder({ L"a.jpg", L"b.jpg", L"c.jpg" });
    FolderNavigator nav(d + L"\\b.jpg");
    DeleteFileW((d + L"\\b.jpg").c_str());
    CHECK(NameOf(nav.refresh()) == L"c.jpg");
    CHECK(nav.total() == 2);
}
TEST("deleted last file moves to the previous one, then empties")
{
    auto d = Folder({ L"a.jpg", L"b.jpg" });
    FolderNavigator nav(d + L"\\b.jpg");
    DeleteFileW((d + L"\\b.jpg").c_str());
    CHECK(NameOf(nav.refresh()) == L"a.jpg");
    DeleteFileW((d + L"\\a.jpg").c_str());
    CHECK(nav.refresh().empty());
    CHECK(nav.empty());
    CHECK(nav.current().empty());
    CHECK(nav.next().empty());
    CHECK(nav.peek_at(3).empty());
}
TEST("deleting the last of several files lands on its neighbour, not the start")
{
    auto d = Folder({ L"a.jpg", L"b.jpg", L"c.jpg" });
    FolderNavigator nav(d + L"\\c.jpg");
    DeleteFileW((d + L"\\c.jpg").c_str());
    CHECK(NameOf(nav.refresh()) == L"b.jpg");
}
TEST("files added or renamed outside keep the current file selected")
{
    auto d = Folder({ L"b.jpg", L"c.jpg" });
    FolderNavigator nav(d + L"\\c.jpg");
    WriteText(d + L"\\a.jpg");
    MoveFileW((d + L"\\b.jpg").c_str(), (d + L"\\z.jpg").c_str());
    CHECK(NameOf(nav.refresh()) == L"c.jpg");
    CHECK(Listing(nav) == L"a.jpg|c.jpg|z.jpg|");
}
TEST("non-ASCII names are listed and matched")
{
    auto d = Folder({ L"\x015F\x0131.jpg", L"a.jpg" });
    FolderNavigator nav(d + L"\\\x015F\x0131.jpg");
    CHECK(nav.index() == 1);
}
TEST("a path written with a forward slash still selects the opened file")
{
    auto d = Folder({ L"a.jpg", L"b.jpg" });
    FolderNavigator nav(d + L"/b.jpg");
    CHECK(nav.index() == 1);
}

TEST("a kept missing file stays selected, next and prev go to its own neighbours")
{
    const std::initializer_list<const wchar_t*> abc = { L"a.jpg", L"b.jpg", L"c.jpg" };
    struct { const wchar_t *gone, *next, *prev; } cases[] = {
        { L"a.jpg", L"b.jpg", L"c.jpg" }, { L"b.jpg", L"c.jpg", L"a.jpg" }, { L"c.jpg", L"a.jpg", L"b.jpg" } };
    for (auto& c : cases)
        for (bool forward : { true, false })
        {
            auto d = Folder(abc);
            FolderNavigator nav(d + L"\\" + c.gone);
            DeleteFileW((d + L"\\" + c.gone).c_str());
            nav.refresh(true);
            nav.refresh(true);
            CHECK(NameOf(nav.selected()) == c.gone);
            CHECK(NameOf(forward ? nav.next() : nav.prev()) == (forward ? c.next : c.prev));
            CHECK(nav.selected() == nav.current());
        }
}
TEST("a kept missing file that comes back is selected again")
{
    auto d = Folder({ L"a.jpg", L"b.jpg", L"c.jpg" });
    FolderNavigator nav(d + L"\\b.jpg");
    DeleteFileW((d + L"\\b.jpg").c_str());
    nav.refresh(true);
    WriteText(d + L"\\b.jpg");
    CHECK(NameOf(nav.refresh()) == L"b.jpg");
    CHECK(NameOf(nav.next()) == L"c.jpg");
}

int main() { return RunAll(); }
