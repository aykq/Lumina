#pragma once
#include <windows.h>
#include <cstdio>
#include <string>
#include <vector>
#include <fstream>
#include <filesystem>

struct TestCase { const char* name; void (*fn)(); bool knownBug; };
inline std::vector<TestCase>& Tests() { static std::vector<TestCase> t; return t; }
inline int g_failedChecks = 0;
inline bool g_setupFailed = false;
inline bool g_quiet = false;
struct Reg { Reg(const char* n, void (*f)(), bool k) { Tests().push_back({ n, f, k }); } };

#define TEST_IMPL(id, name, bug) static void id(); static Reg CAT(reg_, id)(name, id, bug); static void id()
#define CAT2(a, b) a##b
#define CAT(a, b) CAT2(a, b)
#define TEST(name) TEST_IMPL(CAT(test_, __LINE__), name, false)
#define KNOWN_BUG(name) TEST_IMPL(CAT(test_, __LINE__), name, true)
#define CHECK(x) do { if (!(x)) { ++g_failedChecks; if (!g_quiet) printf("    failed %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)
#define REQUIRE(x) do { if (!(x)) { ++g_failedChecks; g_setupFailed = true; printf("    setup failed %s:%d  %s\n", __FILE__, __LINE__, #x); return; } } while (0)

inline std::vector<std::wstring>& TempDirs() { static std::vector<std::wstring> d; return d; }
inline std::wstring NewTempDir()
{
    static int n = 0;
    wchar_t base[MAX_PATH];
    GetTempPathW(MAX_PATH, base);
    std::wstring d = std::wstring(base) + L"lumina-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++n);
    CreateDirectoryW(d.c_str(), nullptr);
    TempDirs().push_back(d);
    return d;
}
inline void WriteText(const std::wstring& p, const std::string& s = "x") { std::ofstream(p.c_str(), std::ios::binary) << s; }
inline std::string ReadAll(const std::wstring& p)
{
    std::ifstream f(p.c_str(), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}
inline bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
inline std::wstring NameOf(const std::wstring& p) { auto s = p.find_last_of(L"\\/"); return s == std::wstring::npos ? p : p.substr(s + 1); }

inline int RunAll()
{
    int pass = 0, fail = 0, known = 0;
    for (auto& t : Tests())
    {
        g_failedChecks = 0;
        g_setupFailed = false;
        g_quiet = t.knownBug && !getenv("SHOW_KNOWN");
        t.fn();
        if (!t.knownBug && !g_failedChecks) { ++pass; printf("ok        %s\n", t.name); }
        else if (!t.knownBug) { ++fail; printf("FAIL      %s\n", t.name); }
        else if (g_setupFailed) { ++fail; printf("FAIL      %s (setup)\n", t.name); }
        else if (g_failedChecks) { ++known; printf("KNOWN BUG %s\n", t.name); }
        else { ++fail; printf("FAIL      %s (known bug now passes, promote to TEST)\n", t.name); }
        fflush(stdout);
    }
    std::error_code ec;
    for (auto& d : TempDirs()) std::filesystem::remove_all(d, ec);
    printf("# pass %d  fail %d  known-bug %d\n", pass, fail, known);
    fflush(stdout);
    return fail ? 1 : 0;
}
