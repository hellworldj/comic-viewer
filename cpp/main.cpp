// 连续看图工具 · C++ 原生版 v3.7.0（Win7 SP1 / 10 / 11 x64）
// Win32 + WIC 解码 + GDI 双缓冲 + 内置 zip/cbz 解压（miniz）
// 默认单栏浏览图；双击切三栏（目录树 / 缩略图 / 浏览图）
#define _WIN32_WINNT 0x0601
#define WINVER 0x0601
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlguid.h>
#include <knownfolders.h>
#include <commctrl.h>
#include <wincodec.h>
#include <dbghelp.h>
#include <string>
#include <map>
#include <vector>
#include <deque>
#include <set>
#include <mutex>
#include <atomic>
#include <condition_variable>
#include <thread>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <fstream>
#include "version.h"          // 版本号唯一来源（窗口标题 / 关于框 / log / exe 属性共用）
#include "third_party/miniz.h"
#include <webp/decode.h>
#include <webp/demux.h>
#include <webp/encode.h>
#include <archive.h>            // libarchive：7z / rar / cbr 进程内直读（不落盘解压）
#include <archive_entry.h>

// ---------------------------------------------------------------- 小工具
template <class T> struct Com {
    T* p;
    Com() : p(nullptr) {}
    ~Com() { if (p) p->Release(); }
    T** operator&() { return &p; }
    T* operator->() const { return p; }
    operator T*() const { return p; }
};

static IWICImagingFactory* g_wic = nullptr;

static std::wstring ExeDir() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring s(buf);
    size_t k = s.find_last_of(L'\\');
    return k == std::wstring::npos ? std::wstring(L".") : s.substr(0, k);
}

static std::wstring Join(const std::wstring& a, const wchar_t* b) {
    if (a.empty()) return b;
    if (a.back() == L'\\') return a + b;
    return a + L"\\" + b;
}

static std::wstring IniPath();

// ---------------------------------------------------------------- 缓存目录
// 缩略图库、目录表、尺寸缓存、递归扫描进度以前都散在 exe 旁边，文件一多就看不出来哪个是哪个。
// 现在统一收进一个目录：默认 exe\cache，可以在 ini 的 [app] cachedir 里改成任意绝对路径
// （或者相对 exe 的路径）。目录不存在会逐级创建，建不出来就退回 exe\cache 兜底。
static bool DirExistsW(const std::wstring& d) {
    DWORD a = GetFileAttributesW(d.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

static void EnsureDirTree(const std::wstring& dir) {
    if (dir.empty()) return;
    // 从第 3 个字符往后找分隔符逐级创建（跳过 "C:" 或 "\\\\" 这种开头）
    size_t start = 2;
    if (dir.size() > 2 && dir[0] == L'\\' && dir[1] == L'\\') start = 2;
    for (size_t i = start; i < dir.size(); i++) {
        if (dir[i] != L'\\' && dir[i] != L'/') continue;
        std::wstring part = dir.substr(0, i);
        if (part.size() >= 2 && part[1] == L':') {
            if (part.size() == 2) continue;              // 盘符根已经存在
        }
        CreateDirectoryW(part.c_str(), nullptr);
    }
    CreateDirectoryW(dir.c_str(), nullptr);
}

static std::wstring g_cacheDir;

static std::wstring CacheDir() {
    if (!g_cacheDir.empty()) return g_cacheDir;
    wchar_t buf[1024];
    ZeroMemory(buf, sizeof(buf));
    GetPrivateProfileStringW(L"app", L"cachedir", L"", buf, 1024, IniPath().c_str());
    std::wstring d = buf;
    if (d.empty()) d = Join(ExeDir(), L"cache");
    else if (!(d.size() >= 2 && d[1] == L':') && d.compare(0, 2, L"\\\\") != 0)
        d = Join(ExeDir(), d.c_str());               // 相对路径按 exe 目录解析
    EnsureDirTree(d);
    if (!DirExistsW(d)) d = Join(ExeDir(), L"cache");
    EnsureDirTree(d);
    if (!DirExistsW(d)) return ExeDir();              // 连 cache 都建不出来：退回旧行为
    g_cacheDir = d;
    return g_cacheDir;
}

// 第一次启用缓存目录时，把 exe 旁边散的旧缓存文件整体搬进去，不然等于白建一遍缓存
static void MigrateCacheToDir() {
    std::wstring cd = CacheDir();
    if (cd.empty() || _wcsicmp(cd.c_str(), ExeDir().c_str()) == 0) return;
    const wchar_t* names[] = { L"thumbdb2.dat", L"thumbdb2.idx", L"sizecache.dat", L"offscanprog.ini" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        std::wstring o = Join(ExeDir(), names[i]);
        std::wstring n = Join(cd, names[i]);
        if (GetFileAttributesW(o.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        if (GetFileAttributesW(n.c_str()) != INVALID_FILE_ATTRIBUTES) continue;
        MoveFileW(o.c_str(), n.c_str());              // 搬失败（被占用）就留旧文件，不影响使用
    }
    for (int i = 0; i < 50; i++) {
        wchar_t nm[32];
        swprintf(nm, 32, L"thumbdir_%02d.idx", i);
        std::wstring o = Join(ExeDir(), nm);
        std::wstring n = Join(cd, nm);
        if (GetFileAttributesW(o.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        if (GetFileAttributesW(n.c_str()) != INVALID_FILE_ATTRIBUTES) continue;
        MoveFileW(o.c_str(), n.c_str());
    }
}

// 临时诊断日志：exe 目录 log.txt
static int g_logFlag = -1;      // 设环境变量 READER_LOG=1 才写 log.txt，正式使用时零开销
static void LogL(const std::wstring& s) {
    if (g_logFlag < 0) g_logFlag = GetEnvironmentVariableW(L"READER_LOG", nullptr, 0) > 0 ? 1 : 0;
    if (!g_logFlag) return;
    FILE* fp = nullptr;
    std::wstring p = Join(ExeDir(), L"log.txt");
    _wfopen_s(&fp, p.c_str(), L"a, ccs=UTF-8");
    if (!fp) return;
    fwprintf(fp, L"%ls\n", s.c_str());
    fclose(fp);
}

// 卡顿打点：任何一段同步操作超过 600ms 就往 exe 目录 stall.log 记一行（不受 READER_LOG 开关影响）。
// 只在真卡的时候写，平时一条不写，方便用户报「又卡了」时能直接定位是哪一段。
static void PerfMark(const char* tag, DWORD t0, DWORD limit = 600) {
    DWORD ms = GetTickCount() - t0;
    if (ms < limit) return;
    FILE* fp = nullptr;
    _wfopen_s(&fp, Join(ExeDir(), L"stall.log").c_str(), L"a, ccs=UTF-8");
    if (!fp) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    fwprintf(fp, L"%04d-%02d-%02d %02d:%02d:%02d [%lu ms] %hs\n",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, ms, tag);
    fclose(fp);
}

// ---------------------------------------------------------------- 诊断日志（崩溃 / 卡顿）
// exe 目录下三个东西：
//   stall.log            慢操作（>600ms）、界面连续几秒没响应、单张图读取超时
//   crash_<时间>.log     崩溃现场：异常码、出错地址、所在模块、当时在干什么、最近动作链
//   crash_<时间>.dmp     迷你转储，可以拿 WinDbg / Visual Studio 直接打开看调用栈
// 这套东西平时只有几十字节的写入，不影响正常看图的性能。
static std::mutex g_diagM;
static std::wstring g_curOp;                  // 当前正在执行的耗时操作（给卡顿/崩溃日志做上下文）
static std::vector<std::wstring> g_crumbs;    // 最近一串动作，崩溃时一起吐出来
static volatile LONG g_uiTick = 0;            // UI 线程心跳（GetTickCount）

static std::wstring NowStamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t b[64];
    swprintf(b, 64, L"%04d-%02d-%02d %02d:%02d:%02d.%03d",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return b;
}

static std::wstring NowTag() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t b[32];
    swprintf(b, 32, L"%04d%02d%02d-%02d%02d%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return b;
}

static void DiagAppendFile(const std::wstring& path, const std::wstring& line) {
    FILE* fp = nullptr;
    _wfopen_s(&fp, path.c_str(), L"a, ccs=UTF-8");
    if (!fp) return;
    fwprintf(fp, L"%ls\n", line.c_str());
    fclose(fp);
}

static void DiagAppend(const wchar_t* file, const std::wstring& line) {
    DiagAppendFile(Join(ExeDir(), file), line);
}

static void DiagCrumb(const std::wstring& s) {
    std::unique_lock<std::mutex> lk(g_diagM);
    g_crumbs.push_back(NowStamp().substr(11) + L"  " + s);
    if (g_crumbs.size() > 60) g_crumbs.erase(g_crumbs.begin(), g_crumbs.begin() + (g_crumbs.size() - 60));
}

static void DiagOp(const std::wstring& s) {
    std::unique_lock<std::mutex> lk(g_diagM);
    g_curOp = s;
}

static std::wstring DiagOpText() {
    std::unique_lock<std::mutex> lk(g_diagM);
    return g_curOp;
}

static std::wstring DiagCrumbText() {
    std::unique_lock<std::mutex> lk(g_diagM);
    std::wstring out;
    for (size_t i = 0; i < g_crumbs.size(); i++) out += L"    " + g_crumbs[i] + L"\n";
    return out;
}

// 当前操作如果超过 limitMs 就记一条 stall.log（读图、探尺寸、缩略图解码都用它）
static void OpDone(const std::wstring& what, DWORD t0, DWORD limitMs = 400) {
    DWORD ms = GetTickCount() - t0;
    if (ms < limitMs) return;
    DiagAppend(L"stall.log", NowStamp() + L" [" + std::to_wstring(ms) + L" ms] " + what +
                               L"  当前操作=" + DiagOpText());
}

// 界面线程当前在干什么：卡死日志里直接写出来，不用再猜是哪个函数把界面堵住了
static std::mutex g_uiOpM;
static std::wstring g_uiOp;
static void UiOp(const std::wstring& s) {
    std::unique_lock<std::mutex> lk(g_uiOpM);
    g_uiOp = s;
}
static void UiOpDone() { std::unique_lock<std::mutex> lk(g_uiOpM); g_uiOp.clear(); }
static std::wstring UiOpText() { std::unique_lock<std::mutex> lk(g_uiOpM); return g_uiOp; }

// 只在界面线程用：进函数记一笔，出去清掉；嵌套时只记最外层那个
static int g_uiOpDepth = 0;
struct UiScoped {
    bool own;
    explicit UiScoped(const std::wstring& s) { own = (g_uiOpDepth++ == 0); if (own) UiOp(s); }
    ~UiScoped() { if (--g_uiOpDepth == 0 && own) UiOpDone(); }
};

// 界面卡死看门狗：UI 线程每秒打一次心跳，连续 4 秒没心跳就记一条，并带上当时在干什么
static DWORD WINAPI DiagWatchdog(LPVOID) {
    DWORD lastLog = 0;
    for (;;) {
        Sleep(800);
        DWORD now = GetTickCount();
        DWORD hb = (DWORD)InterlockedCompareExchange(&g_uiTick, 0, 0);
        if (hb == 0) continue;
        DWORD gap = now - hb;
        if (gap > 4000 && hb != lastLog) {
            lastLog = hb;
            DiagAppend(L"stall.log", NowStamp() + L" [UI 无响应 " + std::to_wstring(gap) + L" ms] 界面操作=" +
                                       UiOpText() + L"  后台操作=" + DiagOpText());
        }
    }
}

static void DiagWriteCrash(EXCEPTION_POINTERS* ep) {
    std::wstring tag = NowTag();
    std::wstring logPath = Join(ExeDir(), (L"crash_" + tag + L".log").c_str());
    std::wstring dumpPath = Join(ExeDir(), (L"crash_" + tag + L".dmp").c_str());
    std::wstring body;
    DWORD code = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0;
    void* addr = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr;
    wchar_t b[128];
    body += L"时间        " + NowStamp() + L"\n";
    swprintf(b, 128, L"异常代码    0x%08X\n", code);
    body += b;
    swprintf(b, 128, L"出错地址    %p\n", addr);
    body += b;
    if (addr) {
        HMODULE mod = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)addr, &mod) && mod) {
            wchar_t path[MAX_PATH] = {0};
            GetModuleFileNameW(mod, path, MAX_PATH);
            body += L"所在模块    " + std::wstring(path) + L"\n";
        }
    }
    body += L"线程        " + std::to_wstring(GetCurrentThreadId()) + L"\n";
    body += L"当前操作    " + DiagOpText() + L"\n";
    body += L"进程/命令行 " + std::to_wstring(GetCurrentProcessId()) + L"\n";
    body += L"程序        " + std::wstring(ExeDir()) + L"\n";
    body += L"最近动作:\n" + DiagCrumbText();
    DiagAppendFile(logPath, body);

    HMODULE dbg = LoadLibraryW(L"dbghelp.dll");
    if (dbg) {
        typedef BOOL (WINAPI* PFN_MiniDumpWriteDump)(HANDLE, DWORD, HANDLE, int, const void*, const void*, const void*);
        PFN_MiniDumpWriteDump fn = (PFN_MiniDumpWriteDump)(void*)GetProcAddress(dbg, "MiniDumpWriteDump");
        if (fn) {
            HANDLE hFile = CreateFileW(dumpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                MINIDUMP_EXCEPTION_INFORMATION mei;
                mei.ThreadId = GetCurrentThreadId();
                mei.ExceptionPointers = ep;
                mei.ClientPointers = FALSE;
                // 2 = MiniDumpWithFullMemory 会写好几百 MB，这里只用「普通转储 + 异常信息」，
                // 调用栈照样看得全，文件一般只有几 MB
                fn(GetCurrentProcess(), GetCurrentProcessId(), hFile, 0 /* MiniDumpNormal */,
                   ep ? &mei : nullptr, nullptr, nullptr);
                CloseHandle(hFile);
            }
        }
    }
}

// 会要命的异常码：访问冲突、栈溢出、堆损坏、fail-fast、非法指令、除零
static bool DiagIsCrashCode(DWORD code) {
    switch (code) {
    case 0xC0000005:    // 访问冲突
    case 0xC00000FD:    // 栈溢出
    case 0xC0000374:    // 堆损坏
    case 0xC0000409:    // fail-fast
    case 0xC000001D:    // 非法指令
    case 0xC0000094:    // 除零
    case 0xC0000025:    // 不可继续的异常
        return true;
    default:
        return false;
    }
}

// 用向量化异常处理器：SetUnhandledExceptionFilter 在 Win10/11 上有 WER 抢在前面，
// 实测常常根本不被调用；VEH 一定会先收到。只对致命异常码记日志和转储，其余原样放行。
static LONG WINAPI DiagVeh(EXCEPTION_POINTERS* ep) {
    static volatile LONG writing = 0;
    if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (!DiagIsCrashCode(code)) return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedExchange(&writing, 1) != 0) return EXCEPTION_CONTINUE_SEARCH;   // 写日志时自己再崩，别递归
    DiagWriteCrash(ep);
    return EXCEPTION_CONTINUE_SEARCH;    // 照常交给系统/WER，进程该退还是退
}

static LONG WINAPI DiagCrashFilter(EXCEPTION_POINTERS* ep) {
    static volatile LONG writing = 0;
    if (InterlockedExchange(&writing, 1) == 0) DiagWriteCrash(ep);
    return EXCEPTION_EXECUTE_HANDLER;
}


static std::wstring FileNameOf(const std::wstring& p) {
    size_t k = p.find_last_of(L'\\');
    return k == std::wstring::npos ? p : p.substr(k + 1);
}

static std::wstring DirNameOf(const std::wstring& p) {
    size_t k = p.find_last_of(L'\\');
    return k == std::wstring::npos ? p : p.substr(0, k);
}

static std::wstring StemOf(const std::wstring& p) {
    std::wstring n = FileNameOf(p);
    size_t k = n.find_last_of(L'.');
    return k == std::wstring::npos ? n : n.substr(0, k);
}

static std::wstring LowerExt(const std::wstring& path) {
    size_t k = path.find_last_of(L'.');
    if (k == std::wstring::npos) return L"";
    std::wstring e = path.substr(k + 1);
    for (size_t i = 0; i < e.size(); i++) e[i] = towlower(e[i]);
    return e;
}

static bool IsImage(const std::wstring& name) {
    std::wstring e = LowerExt(name);
    return e == L"jpg" || e == L"jpeg" || e == L"jpe" || e == L"jfif" || e == L"png" ||
           e == L"bmp" || e == L"gif" || e == L"webp" || e == L"tif" || e == L"tiff" ||
           e == L"ico" || e == L"jxr" || e == L"wdp";
}

static bool IsArchiveName(const std::wstring& name) {
    std::wstring e = LowerExt(name);
    return e == L"zip" || e == L"cbz" || e == L"7z" || e == L"rar" || e == L"cbr";
}

static std::wstring HumanSize(unsigned long long n) {
    wchar_t b[64];
    if (n < 1024ULL) swprintf(b, 64, L"%I64u B", n);
    else if (n < 1024ULL * 1024) swprintf(b, 64, L"%.1f KB", (double)n / 1024.0);
    else if (n < 1024ULL * 1024 * 1024) swprintf(b, 64, L"%.1f MB", (double)n / 1048576.0);
    else swprintf(b, 64, L"%.2f GB", (double)n / 1073741824.0);
    return b;
}

static int NaturalCmp(const std::wstring& a, const std::wstring& b) {
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (iswdigit(a[i]) && iswdigit(b[j])) {
            size_t i2 = i, j2 = j;
            while (i2 < a.size() && iswdigit(a[i2])) i2++;
            while (j2 < b.size() && iswdigit(b[j2])) j2++;
            std::wstring na = a.substr(i, i2 - i), nb = b.substr(j, j2 - j);
            size_t za = na.find_first_not_of(L'0'); if (za == std::wstring::npos) za = na.size() - 1;
            size_t zb = nb.find_first_not_of(L'0'); if (zb == std::wstring::npos) zb = nb.size() - 1;
            std::wstring ta = na.substr(za), tb = nb.substr(zb);
            if (ta.size() != tb.size()) return ta.size() < tb.size() ? -1 : 1;
            int c = ta.compare(tb);
            if (c) return c < 0 ? -1 : 1;
            i = i2; j = j2;
            continue;
        }
        wchar_t ca = towlower(a[i]), cb = towlower(b[j]);
        if (ca != cb) return ca < cb ? -1 : 1;
        i++; j++;
    }
    size_t ra = a.size() - i, rb = b.size() - j;
    if (ra == rb) return 0;
    return ra < rb ? -1 : 1;
}

// 名字里带「第12话 / 第3回 / 第100章 / 第5集」这类章节编号？带了就是普通正片，
// 哪怕标题里恰好有「最后 / 完结」的字眼（如「第69话-阿姨的最后」）也不能算收尾章
static bool HasChapterNo(const std::wstring& n) {
    for (size_t i = 0; i + 1 < n.size(); i++) {
        if (n[i] != L'第') continue;
        size_t j = i + 1;
        if (j >= n.size() || !iswdigit((unsigned int)n[j])) continue;
        while (j < n.size() && iswdigit((unsigned int)n[j])) j++;
        return true;                      // 第 + 数字，后面跟什么都不管，都当编号
    }
    return false;
}

// 「最终话 / 最后 / 完结 / 大结局 / 终章」这类收尾章节一律排到所有正常章节之后
static bool IsFinalName(const std::wstring& raw) {
    std::wstring n = raw;
    for (size_t i = 0; i < n.size(); i++) n[i] = towlower(n[i]);
    if (HasChapterNo(n)) return false;    // 有「第N话」编号的永远是正片，不压到最后
    // 只取最后一段名字（压缩包里的子目录也算）
    const wchar_t* words[] = {
        L"最终", L"最后", L"完结", L"大结局", L"终章", L"最终话", L"最后话",
        L"最终回", L"最终章", L"完结篇", L"end", L"final"
    };
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (n.find(words[i]) != std::wstring::npos) return true;
    }
    return false;
}

static std::wstring Utf8ToWide(const char* s) {
    if (!s || !*s) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w(n > 1 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}

// zip 条目名：先按 UTF-8 严格解（新压缩包都带 UTF-8 标志位），
// 解不通就回退系统 ANSI 代码页（老压缩包的中文名多是 GBK）。
static std::wstring ZipNameToWide(const char* s) {
    if (!s || !*s) return L"";
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, nullptr, 0);
    if (n > 1) {
        std::wstring w(n - 1, L'\0');
        if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, &w[0], n) == n) return w;
    }
    n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (n <= 1) return L"";
    std::wstring w(n - 1, L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, -1, &w[0], n);
    return w;
}

// ---------------------------------------------------------------- DIB
struct Dib {
    HBITMAP hbm;
    void* bits;
    int w, h;
    Dib() : hbm(nullptr), bits(nullptr), w(0), h(0) {}
    int Bytes() const { return w * h * 4; }
    void Free() {
        if (hbm) { DeleteObject(hbm); hbm = nullptr; }
        bits = nullptr; w = h = 0;
    }
    Dib& operator=(Dib& o) {
        if (this == &o) return *this;
        Free();
        hbm = o.hbm; bits = o.bits; w = o.w; h = o.h;
        o.hbm = nullptr; o.bits = nullptr; o.w = o.h = 0;
        return *this;
    }
    // const 版本：不能窃取，只能共享句柄（Dib 没有析构函数，不会重复释放）
    // 主要用于 std::vector / std::deque 内部的搬移（比如按状态重排页面）
    Dib(const Dib& o) : hbm(o.hbm), bits(o.bits), w(o.w), h(o.h) {}
    Dib& operator=(const Dib& o) {
        if (this == &o) return *this;
        Free();
        hbm = o.hbm; bits = o.bits; w = o.w; h = o.h;
        return *this;
    }
    void TakeFrom(Dib& o) {
        if (this == &o) return;
        Free();
        hbm = o.hbm; bits = o.bits; w = o.w; h = o.h;
        o.hbm = nullptr; o.bits = nullptr; o.w = o.h = 0;
    }
};

static Dib MakeDib(int w, int h) {
    Dib d;
    if (w <= 0 || h <= 0) return d;
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    d.hbm = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    d.bits = bits; d.w = w; d.h = h;
    return d;
}

// DrawDib 定义见文件后半（依赖全局 g）

// ---------------------------------------------------------------- 缩略图磁盘缓存
static unsigned long long HashOf(const std::wstring& s) {
    unsigned long long h = 1469598103934665603ULL;
    for (size_t i = 0; i < s.size(); i++) {
        h ^= (unsigned long long)(unsigned short)s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static std::wstring ThumbCacheLegacyPath(unsigned long long h) {   // 旧版：thumbcache\ 单目录 bmp
    wchar_t b[64];
    swprintf(b, 64, L"%016llx.bmp", h);
    return Join(Join(ExeDir(), L"thumbcache"), b);
}

// 写 32bpp 自顶向下 BMP（用负高度标记）
static bool SaveBmp32(const std::wstring& path, Dib& d) {
    if (!d.hbm || !d.bits || d.w <= 0 || d.h <= 0) return false;
    BITMAPFILEHEADER fh;
    ZeroMemory(&fh, sizeof(fh));
    BITMAPINFOHEADER ih;
    ZeroMemory(&ih, sizeof(ih));
    ih.biSize = sizeof(ih);
    ih.biWidth = d.w;
    ih.biHeight = -d.h;
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    ih.biSizeImage = (DWORD)((size_t)d.w * d.h * 4);
    fh.bfType = 0x4D42;
    fh.bfOffBits = (DWORD)(sizeof(fh) + sizeof(ih));
    fh.bfSize = fh.bfOffBits + ih.biSizeImage;
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    bool ok = fwrite(&fh, sizeof(fh), 1, f) == 1 &&
              fwrite(&ih, sizeof(ih), 1, f) == 1 &&
              fwrite(d.bits, 1, (size_t)d.w * d.h * 4, f) == (size_t)d.w * d.h * 4;
    fclose(f);
    return ok;
}

static bool LoadBmp32(const std::wstring& path, Dib& out) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    BITMAPFILEHEADER fh;
    BITMAPINFOHEADER ih;
    if (fread(&fh, sizeof(fh), 1, f) != 1 || fh.bfType != 0x4D42 ||
        fread(&ih, sizeof(ih), 1, f) != 1 || ih.biBitCount != 32 || ih.biWidth <= 0) {
        fclose(f);
        return false;
    }
    int w = (int)ih.biWidth;
    int h = ih.biHeight < 0 ? -(int)ih.biHeight : (int)ih.biHeight;
    if (w < 1 || h < 1 || w > 4096 || h > 4096) { fclose(f); return false; }
    Dib d = MakeDib(w, h);
    if (!d.hbm) { fclose(f); return false; }
    size_t n = (size_t)w * h * 4;
    bool ok = fread(d.bits, 1, n, f) == n;
    fclose(f);
    if (!ok) { d.Free(); return false; }
    if (ih.biHeight > 0) {   // 自底向上，翻转成自顶向下
        std::vector<unsigned char> tmp(n);
        for (int r = 0; r < h; r++)
            memcpy(tmp.data() + (size_t)r * w * 4, (unsigned char*)d.bits + (size_t)(h - 1 - r) * w * 4, (size_t)w * 4);
        memcpy(d.bits, tmp.data(), n);
    }
    out = d;
    return true;
}

// ---------------------------------------------------------------- 缩略图数据库
// 旧缓存是 thumbcache\ 下几千个 bmp，几千个文件夹时目录节点太多、每次都要 fopen/stat。
// 这里改成追加式单文件库：thumbdb.dat 存像素块，thumbdb.idx 每行一条 (hash 偏移 字节数)，
// 启动时一次性读进内存 map，命中直接 seek 读，未命中再解码。旧 bmp 命中一次就顺带迁进来。
struct ThumbDb {
    std::mutex m;
    bool loaded;
    std::wstring dat, idx;
    std::map<unsigned long long, std::pair<long long, int>> at;   // hash -> (偏移, 像素字节数)
    FILE* rf;            // 读句柄常开：以前每命中一张就要 open/seek/read/close 一次，
                         // 几百张目录光开关文件就占掉大半时间
    long long rfSize;    // 句柄打开时文件有多大，库长过就重开一次（追加写后旧句柄可能读不到尾巴）
    ThumbDb() : loaded(false), rf(nullptr), rfSize(0) {}
};
static ThumbDb& TDB() {
    static ThumbDb db;
    return db;
}

static void ThumbDbEnsure(ThumbDb& db) {
    if (db.loaded) return;
    db.loaded = true;
    // 换新版库文件名：老库里 "ab" 模式取的 ftell 永远是 0，所有条目都指向第一块像素，
    // 命中就会把第一张的缩略图挂到别的页上去（串图）。老库不再读取，留给系统回收。
    db.dat = Join(CacheDir(), L"thumbdb2.dat");
    db.idx = Join(CacheDir(), L"thumbdb2.idx");
    FILE* f = _wfopen(db.idx.c_str(), L"rb");
    if (!f) return;
    char line[128];
    bool first = true;
    while (fgets(line, sizeof(line), f)) {
        if (first) {
            first = false;
            if (strncmp(line, "V2", 2) != 0) break;   // 没有版本头 → 索引不可信，整库不用
            continue;
        }
        unsigned long long h = 0;
        long long off = 0;
        int n = 0;
        if (sscanf(line, "%llx %lld %d", &h, &off, &n) == 3 && n > 0)
            db.at[h] = std::make_pair(off, n);
    }
    fclose(f);
}

static bool ThumbDbGet(unsigned long long h, Dib& out) {
    ThumbDb& db = TDB();
    std::unique_lock<std::mutex> lk(db.m);
    ThumbDbEnsure(db);
    std::map<unsigned long long, std::pair<long long, int>>::iterator it = db.at.find(h);
    if (it == db.at.end()) return false;
    long long off = it->second.first;
    int bytes = it->second.second;
    // 读句柄常开，文件长了（追加写）就重开一次，保证尾巴上的新条目也能读到
    WIN32_FILE_ATTRIBUTE_DATA fa;
    long long sz = -1;
    if (GetFileAttributesExW(db.dat.c_str(), GetFileExInfoStandard, &fa))
        sz = ((long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    if (db.rf && (sz < 0 || sz > db.rfSize)) {
        fclose(db.rf);
        db.rf = nullptr;
    }
    if (!db.rf) {
        db.rf = _wfopen(db.dat.c_str(), L"rb");
        if (!db.rf) return false;
        db.rfSize = sz;
    }
    bool ok = false;
    int hdr[2] = { 0, 0 };
    if (_fseeki64(db.rf, off, SEEK_SET) == 0 && fread(hdr, 8, 1, db.rf) == 1) {
        int w = hdr[0], hh = hdr[1];
        if (w > 0 && hh > 0 && w <= 4096 && hh <= 4096 &&
            (int)((size_t)w * (size_t)hh * 4) == bytes) {
            Dib d = MakeDib(w, hh);
            if (d.hbm && fread(d.bits, 1, (size_t)bytes, db.rf) == (size_t)bytes) {
                out = d;
                ok = true;
            }
        }
    }
    return ok;
}

static void ThumbDbPut(unsigned long long h, Dib& d) {
    if (!d.hbm || !d.bits || d.w <= 0 || d.h <= 0) return;
    ThumbDb& db = TDB();
    std::unique_lock<std::mutex> lk(db.m);
    ThumbDbEnsure(db);
    if (db.at.count(h)) return;
    if (db.dat.empty()) return;
    // 库太大就别再长了，直接清空重建（缩略图缓存本来可再生）
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(db.dat.c_str(), GetFileExInfoStandard, &fa)) {
        unsigned long long sz = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
        if (sz > 160ULL * 1024 * 1024) {
            if (db.rf) { fclose(db.rf); db.rf = nullptr; db.rfSize = 0; }
            DeleteFileW(db.dat.c_str());
            DeleteFileW(db.idx.c_str());
            db.at.clear();
        }
    }
    FILE* f = _wfopen(db.dat.c_str(), L"ab");
    if (!f) return;
    // 追加模式打开时 CRT 的文件位置还在 0，不先 seek 到末尾就算错偏移，整库会互相覆盖
    _fseeki64(f, 0, SEEK_END);
    long long off = (long long)_ftelli64(f);
    if (off < 0) off = 0;
    int hdr[2] = { d.w, d.h };
    size_t bytes = (size_t)d.w * (size_t)d.h * 4;
    bool ok = fwrite(hdr, 8, 1, f) == 1 && fwrite(d.bits, 1, bytes, f) == bytes;
    fclose(f);
    if (!ok) return;
    db.at[h] = std::make_pair(off, (int)bytes);
    FILE* fi = _wfopen(db.idx.c_str(), L"ab");
    if (fi) {
        _fseeki64(fi, 0, SEEK_END);
        long long isz = (long long)_ftelli64(fi);
        if (isz <= 0) fputs("V2\n", fi);          // 空索引先写版本头，老格式的索引一律不认
        fprintf(fi, "%016llx %lld %d\n", h, off, (int)bytes);
        fclose(fi);
    }
}

// 原图被改写（批量旋转 / 翻转覆盖原文件）后，缩略图库里的旧像素不能再信：整库清掉重生成
static void ClearThumbDb() {
    ThumbDb& db = TDB();
    std::unique_lock<std::mutex> lk(db.m);
    ThumbDbEnsure(db);
    db.at.clear();
    if (db.rf) { fclose(db.rf); db.rf = nullptr; db.rfSize = 0; }
    DeleteFileW(db.dat.c_str());
    DeleteFileW(db.idx.c_str());
}

static bool ThumbLoad(unsigned long long h, Dib& out) {
    if (ThumbDbGet(h, out)) return true;
    Dib c;                                   // 旧 bmp 缓存：命中就导入新库
    if (LoadBmp32(ThumbCacheLegacyPath(h), c)) {
        ThumbDbPut(h, c);
        out = c;
        return true;
    }
    return false;
}
static void ThumbSave(unsigned long long h, Dib& d) { ThumbDbPut(h, d); }

// ---------------------------------------------------------------- 数据
// 一本“书”的来源：普通目录、内置 zip/cbz、或 7z/rar 解压出来的目录
struct Source {
    int kind;               // 0 目录 1 zip 2 解压目录
    std::wstring path;      // 目录路径 / 压缩包路径 / 解压目录
    std::wstring label;     // 状态栏用的名字
    std::wstring origin;    // 连读扫描用的原始路径（解压目录也回到原包）
    int arc;                // kind==1 时 g.zips 下标
};

struct ZipArc {
    mz_zip_archive z;
    std::vector<char> buf;      // 已不用（改为随机访问），保留以兼容旧代码
    std::wstring path;
    HANDLE h;                   // 持续打开的包文件句柄
    std::mutex ioM;             // 串行化 seek+read（解码线程与 UI 线程共用）
    bool open;

    ZipArc() : h(INVALID_HANDLE_VALUE), open(false) { ZeroMemory(&z, sizeof(z)); }
};

// libarchive 打开的一个 7z / rar / cbr：直接读包内条目到内存，不解压到磁盘。
// 条目按「第几个非目录条目」编号；顺序读时往下跳，往回读就重开包从头数（rar/7z 不能随机定位）
struct LibArc {
    std::wstring path;
    struct archive* a;
    int cur;                    // 已经从包里读过多少个非目录条目（0 = 还没开始）
    std::mutex m;               // 同一个包可能被探测线程和正图线程一起读
    LibArc() : a(nullptr), cur(0) {}
};

struct Page {
    std::wstring name;
    std::wstring fmt;
    std::wstring sizeText;
    std::wstring fsPath;    // 磁盘文件；zip 条目时为空
    int zipIdx;             // zip 条目序号，-1 表示不是 zip
    int libArc;             // libarchive 包下标（7z/rar/cbr），-1 表示不是
    int libIdx;             // 该包内「第几个非目录条目」，0 起
    int zipArc;             // 所属 g.zips 下标
    int srcIdx;             // 所属 source 下标
    int frameIdx;           // 多页 gif/tiff 的帧号（0 起）
    int rot;                // 阅读视角旋转，0..3 = 0/90/180/270 度
    int natW, natH;         // 已按 EXIF 摆正后的原始像素
    int orientation;
    bool failed;
    int dispW, dispH, y;
    int decW, decH;         // 最近一次整页解码出来的真实像素尺寸（用于校准宽高比）
    Dib dib;                // 不分片的整页位图
    int decodedW;
    std::deque<Dib> bands;  // 分片位图
    std::vector<char> bandReady, bandPend;
    int bandCount;          // 0 = 不分片
    int bandDispH;          // 每片显示高
    int bandsDone;
    Dib thumb;
    bool thumbFailed;
    int probePend;          // 尺寸探测已投到后台，等结果回来
    int thumbOrient;        // 这张缩略图是按哪个 EXIF 方向解出来的（0 = 还没有缩略图）
    Page() : zipIdx(-1), libArc(-1), libIdx(-1), zipArc(-1), srcIdx(0), frameIdx(0), rot(0), natW(0), natH(0),
             orientation(1), failed(false), dispW(0), dispH(0), y(0), decW(0), decH(0), decodedW(0),
             bandCount(0), bandDispH(0), bandsDone(0), thumbFailed(false), probePend(0), thumbOrient(0) {}

    // natW/natH 存的是文件头里的原始像素（没按 EXIF 摆正）。
    // 显示宽高要比「rot 手动旋转 + autoExif 自动摆正」一起算，逻辑在 DspW/DspH（见下）
    int effW() const { return (rot & 1) ? natH : natW; }
    int effH() const { return (rot & 1) ? natW : natH; }
};

struct TreeNode {
    std::wstring path, name;
    int depth;
    bool expanded, hasSub;
    bool isFile = false;      // 压缩包文件节点（zip/cbz/7z/rar/cbr）
    bool isGroup = false;     // 分组节点（快速访问 / 此电脑），不是真实路径
    std::wstring iconKey;     // 取系统图标的路径或 shell 名（空则用 path）
};

// ---------------- 系统图标 / 盘符名称（直接借用 shell 的那套显示）
static std::map<std::wstring, HBITMAP>& IconMap() {
    static std::map<std::wstring, HBITMAP> m;
    return m;
}

// 目录统一用一张系统文件夹图标：几千个文件夹时不再逐个向 shell 要图（那会卡死几秒）
static HICON StockHIcon(SHSTOCKICONID id) {
    SHSTOCKICONINFO sii;
    ZeroMemory(&sii, sizeof(sii));
    sii.cbSize = sizeof(sii);
    if (SUCCEEDED(SHGetStockIconInfo(id, SHGSI_ICON | SHGSI_SMALLICON, &sii))) return sii.hIcon;
    return nullptr;
}
static HICON FolderHIcon() {
    static HICON h = StockHIcon(SIID_FOLDER);
    return h;
}
static HICON ArcHIcon() {
    static HICON h = StockHIcon(SIID_STUFFEDFOLDER);
    return h;
}

static HBITMAP IconFor(const std::wstring& key, int px) {
    std::wstring ck = key + L"#" + std::to_wstring(px);
    std::map<std::wstring, HBITMAP>::iterator it = IconMap().find(ck);
    if (it != IconMap().end()) return it->second;
    HBITMAP out = nullptr;
    IShellItem* item = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(key.c_str(), nullptr, IID_PPV_ARGS(&item)) ) && item) {
        IShellItemImageFactory* f = nullptr;
        if (SUCCEEDED(item->QueryInterface(IID_PPV_ARGS(&f))) && f) {
            SIZE s = { px, px };
            HBITMAP hb = nullptr;
            if (SUCCEEDED(f->GetImage(s, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hb))) out = hb;
            f->Release();
        }
        item->Release();
    }
    IconMap()[ck] = out;
    return out;
}

static std::wstring DriveLabel(const std::wstring& root) {
    wchar_t vol[64] = { 0 }, fs[64] = { 0 };
    DWORD serial = 0, maxLen = 0, flags = 0;
    std::wstring name;
    UINT t = GetDriveTypeW(root.c_str());
    if (GetVolumeInformationW(root.c_str(), vol, 64, &serial, &maxLen, &flags, fs, 64) && vol[0])
        name = vol;
    else
        name = (t == DRIVE_REMOVABLE) ? L"可移动磁盘"
             : (t == DRIVE_FIXED)     ? L"本地磁盘"
             : (t == DRIVE_CDROM)     ? L"光盘"
             : (t == DRIVE_REMOTE)    ? L"网络驱动器"
             :                          L"磁盘";
    name += L" (";
    name += std::wstring(1, root[0]);
    name += L":)";
    return name;
}

// 缩略图网格里排在图片前面的「文件夹 / 压缩包」格子（像资源管理器那样显示）
struct GridExtra {
    std::wstring path, name;
    bool isDir;
    unsigned long long t;      // 修改时间（100ns），与图片用同一套排序口径
};

struct Job { int idx; int kind; int targetW; int gen; int band; };  // kind 0=正图 1=缩略图，band<0 整页

struct App {
    HWND hwnd;
    std::wstring dir;
    std::wstring rootDir;
    std::wstring arcLabel;

    std::vector<Page> pages;
    std::vector<GridExtra> extras;   // 缩略图网格里排在最前面的文件夹 / 压缩包
    int totalH, scroll, clientW, clientH, statusH;

    int fontLevel, batch;
    bool autoExif;
    int mode;
    int fixedW;

    int orgSep;        // 归类分隔符位掩码：1=空格 2=下划线 4=竖线
    int orgKeep;       // 归组后子目录名：1=保留原名（作者 漫画名） 0=只留漫画名
    int pageGap;       // 页与页之间的间距（像素，0 = 紧贴）
    int thumbGap;      // 缩略图格子之间的间距（像素，0 = 紧贴，格子更大更好点）
    int sortMode;      // 排序：0 名字升 1 名字降 2 修改时间升 3 修改时间降 4 按标记状态
    int markFilter;    // 标签筛选（只看文件夹/压缩包格子）：-2 不限  -1 只看未标记  >=0 只看该状态 id
    bool slowScan;     // 后台慢扫描：闲着的时候把整个目录的缩略图慢慢补出来
    bool offScanFollow; // 跟随文件夹：左树点哪个文件夹就对这个文件夹做递归慢扫描（含子目录）
    int offScanMs;     // 指定文件夹慢扫描的节奏：每缩完一张歇多少毫秒（0 = 全速不歇）
    int scanIdx;       // 慢扫描走到第几页（手动重扫归零，正常切换按记录续扫）
    int scanQueued;    // 本轮慢扫描已经投出去的张数（只用来出诊断日志）
    std::wstring scanLastName;   // 上次预读扫到的最后一页（按文件名记，目录里增删页也能对上）
    int scanSavedTotal;          // 上次记录时的页数，仅用于日志
    bool scanRestorePending;     // 等页表铺完再按文件名定位续扫位置
    int viewMode;      // 0 单栏 1 三栏
    int pane3Pct;      // 三栏窗口宽度占工作区的百分比（0 = 不按百分比，用记忆位置或自动撑开）
    RECT rect1, rect3; // 单栏 / 三栏各自的窗口位置，来回切换时各归各的
    bool hasRect1, hasRect3;
    int treeW, thumbW;
    bool treeWUser, thumbWUser;    // 宽度是否由用户手拖过（拖过的就不再随字号重算）
    int dragSplit;                 // 正在拖的分隔条：0 无 1 树/缩略图之间 2 缩略图/正图之间
    int dragX0, dragTree0, dragThumb0;
    int dragThumbPane;             // 正在缩略图栏里按住拖动滚动
    int dragThumbSb, dragThumbSbDy; // 正在拖缩略图栏右侧滚动条（鼠标相对滑块顶部的偏移）
    int dragThumbY0, dragThumbScroll0, dragThumbRow;
    int selIndex;                  // 手动选中的页（右键/点击缩略图），旋转作用在它上面
    int probeNext, probeTotal;     // 尺寸探测进度：probeNext < probeTotal 表示后台还在探
    int probeTick;                 // 探测计时器跑了几轮（每几轮才重排一次版面）
    bool layoutDirty;              // 视野外的页探回尺寸了：等计时器合并一次重排，别让下面的页一直扁着
    std::vector<unsigned char> multi;   // 缩略图多选标记（长度跟 pages 一致，1 = 选中）
    int multiAnchor;               // Shift 连选的起点

    std::vector<TreeNode> nodes;
    std::set<std::wstring> expanded;
    int treeScroll, thumbScroll;
    int treeScrollX;               // 左树横向滚动偏移（文件名太长时用）
    int treeContentW;              // 左树内容总宽（所有行名里最靠右的右沿）
    bool treeCWdirty;              // treeContentW 缓存失效（建树 / 换字体时置脏）
    int dragTreeSb, dragTreeSbDy;   // 正在拖左树竖滚动条（鼠标相对滑块顶部的偏移）
    int dragTreeHSb, dragTreeHSbDx; // 正在拖左树横滚动条（鼠标相对滑块左端的偏移）

    HFONT fontUI, fontSmall;
    int uiPx, smallPx, dpi, rowH;

    std::thread worker;
    std::vector<std::thread> workers;   // 解码线程池（数量 = decThreads，默认 4）
    int decThreads = 4;                 // ini [app] threads：1~8
    int cacheMB = 800;                  // ini [app] cachemb：解码缓存的字节上限（MB）
    std::mutex m;
    // zip 的读取（miniz extract）和「关包」（mz_zip_reader_end + 删对象）必须互斥：
    // 以前回上级目录时 UI 线程直接 CloseAllZips，后台解码线程正在同一个包里抽条目，
    // 结果是 miniz 内部状态被同时读和销毁 → 访问冲突，看几张压缩包就崩。
    // 约定加锁顺序：先 m，再 zipM；只拿 zipM 的地方不许回头去拿 m。
    std::mutex zipM;
    std::condition_variable cv;
    std::deque<Job> q;
    bool quit;
    int gen;
    int dumpOnPaint = 0;    // 调试：环境变量 READER_DUMP 存在时每次绘制后存 dump.bmp
    std::vector<char> pendPage, pendThumb;

    HDC backDC;
    HBITMAP backBM;
    int backW, backH;
    unsigned char* backBits = nullptr;   // DIB section 像素缓冲，抓帧直接读，绕开 GetPixel

    std::wstring stFile, stInfo, stPage, stZoom;
    std::wstring stMark;                 // 来自 TabExplorerC 的标记文字（图标 + 名称）
    COLORREF stMarkCol = 0;              // 标记颜色
    std::wstring stHint;

    std::vector<ZipArc*> zips;     // 所有打开过的 zip/cbz（连读时要多个并存）
    std::vector<LibArc*> libarcs;  // 所有打开过的 7z/rar/cbr（libarchive 直读）
    std::vector<Source> sources;   // 当前播放列表：当前书 + 连读追加的下一本
    int curSrc;
    int chainIdx;                  // 连读链上「现在这本」在 sources 里的下标；curSrc 只在打开时置 0，不跟着连读走
    bool continueNext;             // 漫画模式：读完这本书自动接下一个文件夹（/压缩包）
    bool showHidden;               // 连隐藏文件、隐藏文件夹一起列出来
    bool rememberLast;             // 启动时沿用上次的目录和窗口大小；关掉则每次都用默认目录 + 右侧 1/5 窗口
    bool singleInst;               // 单开：重复启动/双击文件都进已有那个窗口，不再开新窗口
    std::wstring startDir;         // 「默认目录」；空 = 用系统文档目录
    int thumbFit;                  // 缩略图显示方式：0 适应窗口 1 保持原图比例 2 保持窗口宽度 3 保持最佳宽高比
    bool appending;                // 正在追加，防重入
    int zoomPct;                   // mode==2 时的缩放百分比 40..400
    int posPage;                   // 上次读到的页
    bool pendingRestore;           // 启动后第一次加载时跳到 posPage
    std::wstring posDir;           // 上次属于哪个目录（换目录就不跳页）

    // 分批喂入：打开目录先只取前几张，滚到接近底部再补几张，避免大目录一次全读卡住
    std::vector<std::wstring> feedNames;   // 当前正在喂的那一层里还没取的文件名
    size_t feedNext = 0;
    std::vector<std::wstring> feedSubs;    // 目录本身没图时，待扫的子目录（相对 g.dir）
    size_t feedSubIdx = 0;
    std::wstring feedCurDir;               // 正在喂的目录全路径
    std::wstring feedCurRel;               // 相对 g.dir 的显示前缀
    bool feedRecursive = false;
    bool feedDone = true;
    bool feedBusy = false;                 // 防重入

    // 全屏 / 幻灯片 / 拖动 / 放大镜
    bool fullscreen = false;
    DWORD preStyle = 0;
    RECT preRect = { 0, 0, 0, 0 };
    int preViewMode = 0;                   // 进全屏前的三栏/单栏状态，退出时还原
    bool slideshow = false;
    int slideMs = 3000;                    // 幻灯片间隔（毫秒）
    bool magnifyOn = false;                // 放大镜开关
    int magZoom = 20;                      // 放大镜倍数 ×10（15=1.5 倍，20=2 倍，60=6 倍）
    int totalImgs = 0;                     // 当前来源的图片总数（用来提示「共 N 张，先显示前 M 张」）
    int visThumbFirst = 0;                 // 缩略图当前可见区间（滚出这个区间的解码任务直接丢弃）
    int visThumbLast = 0;
    int visPageFirst = 0;                  // 正图当前可见区间（滚动后过期的整页任务直接丢弃）
    int visPageLast = 0;
    int dragPage = 0;                      // 正在按住页面拖动滚动
    int dragY0 = 0, dragScroll0 = 0;
    bool dragMoved = false;
    int magX = -1, magY = -1;              // 最近一次鼠标在正图区的客户区坐标（放大镜用它，避免 DPI 缩放换算错位）

    App() : hwnd(nullptr), totalH(0), scroll(0), clientW(0), clientH(0), statusH(26),
            fontLevel(2), batch(10), autoExif(true), mode(0), fixedW(1400),
            orgSep(7), orgKeep(1), pageGap(8), thumbGap(6),
            viewMode(0), pane3Pct(0), hasRect1(false), hasRect3(false),
            treeW(280), thumbW(220), treeWUser(false), thumbWUser(false),
            dragSplit(0), dragX0(0), dragTree0(0), dragThumb0(0), dragThumbPane(0), dragThumbSb(0), dragThumbSbDy(0), dragThumbY0(0), dragThumbScroll0(0), dragThumbRow(0), selIndex(-1), probeNext(-1), probeTotal(0), probeTick(0), layoutDirty(false), multiAnchor(-1),
            treeScroll(0), thumbScroll(0), treeScrollX(0), treeContentW(0), treeCWdirty(true),
            dragTreeSb(0), dragTreeSbDy(0), dragTreeHSb(0), dragTreeHSbDx(0), slowScan(true), scanIdx(0), scanQueued(0), scanSavedTotal(0), scanRestorePending(false), offScanFollow(false), offScanMs(300),
            fontUI(nullptr), fontSmall(nullptr), uiPx(14), smallPx(13), dpi(96), rowH(24),
            quit(false), gen(0), backDC(nullptr), backBM(nullptr), backW(0), backH(0),
            stHint(L"滚轮连续看图 · 双击切三栏 · 右键出菜单 · 拖图片/压缩包进来直接打开"),
            curSrc(0), chainIdx(0), continueNext(false), showHidden(false), rememberLast(false), singleInst(false), appending(false), zoomPct(100), posPage(0), markFilter(-2),
            pendingRestore(true) {
        ZeroMemory(&rect1, sizeof(rect1));
        ZeroMemory(&rect3, sizeof(rect3));
    }
};

static App g;

// 一页「显示时」的宽高：手动旋转（rot）和 EXIF 自动摆正（autoExif，只对方向 5~8 生效）
// 各决定一次是否把宽高对调。排版、缩略图、状态栏都必须走这两个函数，
// 否则要么版面按竖的算而像素是横的（预览被拉长），要么缩略图与正图方向不一致。
static bool ExifSwaps(const Page& p) {
    return g.autoExif && p.orientation >= 5 && p.orientation <= 8;
}
static int DspW(const Page& p) { return ((p.rot & 1) != 0) != ExifSwaps(p) ? p.natH : p.natW; }
static int DspH(const Page& p) { return ((p.rot & 1) != 0) != ExifSwaps(p) ? p.natW : p.natH; }

// 左树「定位文件夹」小面板：Ctrl+F 打开，边打边在当前目录的子树里找
static bool g_findOn = false;
static std::wstring g_findText;
static std::vector<std::wstring> g_findHits;
static int g_findCur = -1;

static inline unsigned BlendPx(unsigned a, unsigned b, int t) {   // t: 0..255
    int ar = (int)((a >> 16) & 0xFF), ag = (int)((a >> 8) & 0xFF), ab = (int)(a & 0xFF);
    int br = (int)((b >> 16) & 0xFF), bg = (int)((b >> 8) & 0xFF), bb = (int)(b & 0xFF);
    int r = ar + (((br - ar) * t) >> 8);
    int g2 = ag + (((bg - ag) * t) >> 8);
    int b2 = ab + (((bb - ab) * t) >> 8);
    return 0xFF000000u | ((unsigned)r << 16) | ((unsigned)g2 << 8) | (unsigned)b2;
}

// 把 DIB 像素双线性缩放写入 back buffer（GDI 位图绘制失败时的兜底）
static void DrawDibSoft(int x, int y, int w, int h, const Dib& d) {
    if (!d.bits || d.w <= 0 || d.h <= 0 || w <= 0 || h <= 0) return;
    if (!g.backBits || g.backW <= 0 || g.backH <= 0) return;
    int bw = g.backW, bh = g.backH;
    const unsigned char* src = (const unsigned char*)d.bits;
    unsigned char* dst = g.backBits;
    int x0 = x < 0 ? 0 : x, x1 = x + w;
    if (x1 > bw) x1 = bw;
    int y0 = y < 0 ? 0 : y, y1 = y + h;
    if (y1 > bh) y1 = bh;
    if (x1 <= x0 || y1 <= y0) return;
    for (int py = y0; py < y1; py++) {
        long long syf = ((long long)(py - y) * d.h << 16) / h;
        int sy0 = (int)(syf >> 16);
        int ty = (int)((syf >> 8) & 0xFF);
        if (sy0 >= d.h) sy0 = d.h - 1;
        int sy1 = sy0 + 1 < d.h ? sy0 + 1 : d.h - 1;
        const unsigned* r0 = (const unsigned*)(src + (size_t)sy0 * d.w * 4);
        const unsigned* r1 = (const unsigned*)(src + (size_t)sy1 * d.w * 4);
        unsigned* drow = (unsigned*)(dst + (size_t)py * bw * 4);
        for (int px = x0; px < x1; px++) {
            long long sxf = ((long long)(px - x) * d.w << 16) / w;
            int sx0 = (int)(sxf >> 16);
            int tx = (int)((sxf >> 8) & 0xFF);
            if (sx0 >= d.w) sx0 = d.w - 1;
            int sx1 = sx0 + 1 < d.w ? sx0 + 1 : d.w - 1;
            unsigned c = BlendPx(BlendPx(r0[sx0], r0[sx1], tx), BlendPx(r1[sx0], r1[sx1], tx), ty);
            drow[px] = c;
        }
    }
}

// 优先走 GDI（HALFTONE 缩小质量最好），失败再退回软件缩放
static void DrawDib(HDC dc, int x, int y, int w, int h, const Dib& d) {
    if (!d.bits || d.w <= 0 || d.h <= 0 || w <= 0 || h <= 0) return;
    if (d.hbm) {
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP ob = (HBITMAP)SelectObject(mem, d.hbm);
        if (ob) {
            SetStretchBltMode(dc, HALFTONE);
            SetBrushOrgEx(dc, 0, 0, nullptr);
            BOOL ok = (w == d.w && h == d.h)
                          ? BitBlt(dc, x, y, w, h, mem, 0, 0, SRCCOPY)
                          : StretchBlt(dc, x, y, w, h, mem, 0, 0, d.w, d.h, SRCCOPY);
            SelectObject(mem, ob);
            DeleteDC(mem);
            if (ok) return;
        } else {
            DeleteDC(mem);
        }
    }
    DrawDibSoft(x, y, w, h, d);
}

// 用「中心裁切 + 等比铺满」把整张位图填进 w×h 框里：比例不变，只是把两边多余的裁掉。
// 缩略图里特别宽扁/竖长的图按比例整张塞进小格子会细成一根线，这时用它铺满格子。
static void DrawDibCrop(HDC dc, int x, int y, int w, int h, const Dib& d) {
    if (!d.hbm || !d.bits || d.w <= 0 || d.h <= 0 || w <= 0 || h <= 0) return;
    int sw = d.w, sh = d.h;
    double k = (double)d.w / (double)d.h;
    double box = (double)w / (double)h;
    if (k > box) { sw = (int)((double)d.h * box); if (sw < 1) sw = 1; }
    else if (k < box) { sh = (int)((double)d.w / box); if (sh < 1) sh = 1; }
    int sx = (d.w - sw) / 2, sy = (d.h - sh) / 2;
    if (sx < 0) sx = 0;
    if (sy < 0) sy = 0;
    if (sx + sw > d.w) sw = d.w - sx;
    if (sy + sh > d.h) sh = d.h - sy;
    HDC mem = CreateCompatibleDC(dc);
    if (!mem) return;
    HBITMAP ob = (HBITMAP)SelectObject(mem, d.hbm);
    if (ob) {
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, nullptr);
        StretchBlt(dc, x, y, w, h, mem, sx, sy, sw, sh, SRCCOPY);
        SelectObject(mem, ob);
    }
    DeleteDC(mem);
}

// 宽铺满：宽度一定占满 w，高度按原比例算；比 w×h 更高的图上下居中裁掉，更扁的就垂直居中留白。
// 无论哪种，缩放比例都是 w/原图宽，不会变形（ACDSee 的「保持窗口宽度」）。
static void DrawDibFillWidth(HDC dc, int x, int y, int w, int h, const Dib& d) {
    if (!d.hbm || !d.bits || d.w <= 0 || d.h <= 0 || w <= 0 || h <= 0) return;
    int dhDraw = (int)((double)w * (double)d.h / (double)d.w + 0.5);
    if (dhDraw < 1) dhDraw = 1;
    HDC mem = CreateCompatibleDC(dc);
    if (!mem) return;
    HBITMAP ob = (HBITMAP)SelectObject(mem, d.hbm);
    if (ob) {
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, nullptr);
        if (dhDraw <= h) {
            StretchBlt(dc, x, y + (h - dhDraw) / 2, w, dhDraw, mem, 0, 0, d.w, d.h, SRCCOPY);
        } else {
            long long need = (long long)h * d.w / w;    // 框高对应多少源像素
            int sh = need < d.h ? (int)need : d.h;
            if (sh < 1) sh = 1;
            int sy = (d.h - sh) / 2;
            if (sy < 0) sy = 0;
            if (sy + sh > d.h) sh = d.h - sy;
            StretchBlt(dc, x, y, w, h, mem, 0, sy, d.w, sh, SRCCOPY);
        }
        SelectObject(mem, ob);
    }
    DeleteDC(mem);
}

// 前置声明
static void BuildTree();
static void GotoPage(int idx);
static void UpdateStatusText();
static void LoadDir(const std::wstring& dir, const std::wstring* jumpTo);
static void SyncThumbs();
static void FollowThumbScroll();
static int TopPageIndex();
static void Evict();
static void SaveConfig();
static void PaintMagnifier(HDC dc);
static void ToggleFullscreen();
static void SlideTick();
static void SetSlideshow(bool on);
static void RefreshCurrent();
static void ExpandAncestors(const std::wstring& dir);
static void ToggleViewMode();
static void CollapseToBranch(const std::wstring& dir);
static void FeedIfNearEnd();
static void SortExtrasByMark();
static bool ExtraPassesMarkFilter(const GridExtra& x);   // 标签筛选：文件夹/压缩包格子过不过
static std::wstring MarkFilterLabel();                   // 当前筛选条件的显示名

// ---------------------------------------------------------------- WIC
// 阅读视角旋转用的变换（rot: 1=左转90 2=180 3=右转90）
// rot 存的是「顺时针」次数：1 = 右转 90，3 = 左转 90（逆时针）。
// 以前 1 映射成 Rotate270，导致按「左转」出来的画面是右转，方向正好反着。
static WICBitmapTransformOptions RotToTransform(int rot) {
    if (rot == 1) return WICBitmapTransformRotate90;
    if (rot == 2) return WICBitmapTransformRotate180;
    if (rot == 3) return WICBitmapTransformRotate270;
    return WICBitmapTransformRotate0;
}

static bool OrientToTransform(int orient, WICBitmapTransformOptions* opt) {
    switch (orient) {
    case 2: *opt = WICBitmapTransformFlipHorizontal; return true;
    case 3: *opt = WICBitmapTransformRotate180; return true;
    case 4: *opt = WICBitmapTransformFlipVertical; return true;
    case 5: *opt = (WICBitmapTransformOptions)(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal); return true;
    case 6: *opt = WICBitmapTransformRotate90; return true;
    case 7: *opt = (WICBitmapTransformOptions)(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal); return true;
    case 8: *opt = WICBitmapTransformRotate270; return true;
    default: return false;
    }
}

// 把一次旋转套到 source 上；失败就保持原样
static void ApplyRotate(IWICBitmapSource** src, WICBitmapTransformOptions opt) {
    if (opt == WICBitmapTransformRotate0) return;
    Com<IWICBitmapFlipRotator> rot;
    if (SUCCEEDED(g_wic->CreateBitmapFlipRotator(&rot)) && SUCCEEDED(rot->Initialize(*src, opt))) {
        IWICBitmapSource* ns = rot.p;
        ns->AddRef();
        (*src)->Release();
        *src = ns;
    }
}

// targetW: 目标显示宽；band>=0 时只解码该分片
static bool DecodeFrameEx(IWICBitmapSource* fr, int targetW, int orient, int rot,
                          int band, int bandShownH, int fullShownH, Dib& out) {
    UINT cw = 0, ch = 0;
    if (FAILED(fr->GetSize(&cw, &ch)) || cw == 0 || ch == 0) return false;

    IWICBitmapSource* src = fr;
    src->AddRef();

    // 旋转不再挂在解码链的最前面。WIC 的 FlipRotator 一旦套在 scaler 前面，
    // 每次 CopyPixels 都要重解一遍整张 JPEG：一张竖拍手机照片（旋转后 4096 宽、
    // 要缩到 3392）能卡十几秒，界面就一直停在「读取中」。改成先缩放到目标尺寸、
    // 最后再旋转一次，代价只有一次小图旋转。带镜像的 EXIF 方向不多，仍走老顺序。
    WICBitmapTransformOptions optA = WICBitmapTransformRotate0, optB = WICBitmapTransformRotate0;
    bool hasA = OrientToTransform(orient, &optA);
    optB = RotToTransform(rot);
    bool hasB = true;
    int degA = 0, degB = 0;
    bool flip = false;
    if (hasA && optA != WICBitmapTransformRotate0) {
        if ((int)optA <= 3) degA = (int)optA * 90;
        else flip = true;
    }
    if (hasB && optB != WICBitmapTransformRotate0) {
        if ((int)optB <= 3) degB = (int)optB * 90;
        else flip = true;
    }
    if (flip) {
        if (hasA) ApplyRotate(&src, optA);
        if (hasB) ApplyRotate(&src, optB);
    }
    int deg = (degA + degB) % 360;

    UINT sw = 0, sh = 0;
    if (FAILED(src->GetSize(&sw, &sh)) || sw == 0 || sh == 0) { src->Release(); return false; }
    int W, H;
    if (flip) {
        W = (int)sw; H = (int)sh;
    } else if (deg == 90 || deg == 270) {
        W = (int)sh; H = (int)sw;   // 旋转后的宽高互换
    } else {
        W = (int)sw; H = (int)sh;
    }

    // 目标宽比原图宽时也要真的放大：分片（band）是先把整图缩到 tw 再按显示高比例切片，
    // 如果这里不放大（tw 被夹回原图宽），片子的纵向比例就和显示高度对不上，
    // 放大显示的长图会被纵向拉长（「图片部分被拉长了」就是这么来的）。
    int tw = (targetW > 0) ? targetW : W;
    if (tw < 1) tw = 1;
    if (tw > 8192) tw = 8192;

    int thFull = (int)((long long)H * tw / W);      // 整图缩到 tw 宽之后的高
    if (thFull < 1) thFull = 1;

    const long long kMaxPix = 48LL * 1000 * 1000;
    if ((long long)tw * thFull > kMaxPix) {
        double k = sqrt((double)kMaxPix / ((double)tw * (double)thFull));
        tw = (int)(tw * k);
        thFull = (int)(thFull * k);
        if (tw < 1) tw = 1;
        if (thFull < 1) thFull = 1;
    }

    // 先整体缩放到显示宽，再裁分片。
    // 反过来（先裁后缩）会让 WIC 每取一片都重新解码整张 JPEG，一片能卡好几秒；
    // 先缩小的图再裁剪代价小得多。
    int srcW = (int)sw, srcH = (int)sh;
    int scaleW = tw, scaleH = thFull;
    if (!flip && (deg == 90 || deg == 270)) { scaleW = thFull; scaleH = tw; }   // 旋转前坐标
    if (scaleW != srcW || scaleH != srcH) {
        Com<IWICBitmapScaler> sc;
        // 以前用 Fant（4）高质量插值，缩一张 4000×3000 的照片要一两秒，换成线性（2）
        if (SUCCEEDED(g_wic->CreateBitmapScaler(&sc)) &&
            SUCCEEDED(sc->Initialize(src, scaleW, scaleH, (WICBitmapInterpolationMode)2))) {
            IWICBitmapSource* ns = sc.p;
            ns->AddRef();
            src->Release();
            src = ns;
        }
    }
    if (!flip) ApplyRotate(&src, (WICBitmapTransformOptions)(deg / 90));

    int y0 = 0, hh = thFull;
    if (band >= 0 && fullShownH > 0 && bandShownH > 0) {
        int d0 = band * bandShownH;
        int d1 = d0 + bandShownH;
        if (d1 > fullShownH) d1 = fullShownH;
        if (d0 > fullShownH) d0 = fullShownH;
        y0 = (int)((long long)d0 * thFull / fullShownH);
        int y1 = (int)((long long)d1 * thFull / fullShownH);
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > thFull) y1 = thFull;
        if (y0 > thFull) y0 = thFull;
        hh = y1 - y0;
        if (hh > 0 && y0 + hh <= thFull) {
            Com<IWICBitmapClipper> clip;
            WICRect rc = { 0, y0, tw, hh };
            if (SUCCEEDED(g_wic->CreateBitmapClipper(&clip)) && SUCCEEDED(clip->Initialize(src, &rc))) {
                IWICBitmapSource* ns = clip.p;
                ns->AddRef();
                src->Release();
                src = ns;
            }
        }
    }

    Com<IWICFormatConverter> conv;
    {
        // 把前面那条 clipper/scaler 链先落成一张可读位图再转换，不然 WIC 会在
        // 每层包装里反复重解 JPEG，一次 CopyPixels 能卡好几秒。
        Com<IWICBitmap> cache;
        if (SUCCEEDED(g_wic->CreateBitmapFromSource(src, WICBitmapCacheOnLoad, &cache))) {
            IWICBitmapSource* ns = cache.p;
            ns->AddRef();
            src->Release();
            src = ns;
        }
    }
    if (FAILED(g_wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(src, GUID_WICPixelFormat32bppBGR, WICBitmapDitherTypeNone,
                                nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        src->Release();
        return false;
    }

    UINT outW = 0, outH = 0;
    conv->GetSize(&outW, &outH);
    Dib d = MakeDib((int)outW, (int)outH);
    src->Release();
    if (!d.hbm) return false;
    WICRect rc = { 0, 0, (INT)outW, (INT)outH };
    if (FAILED(conv->CopyPixels(&rc, outW * 4, outW * outH * 4, (BYTE*)d.bits))) {
        d.Free();
        return false;
    }
    out = d;
    return true;
}

static bool DecodeFrame(IWICBitmapFrameDecode* fr, int targetW, int orient, Dib& out) {
    return DecodeFrameEx(fr, targetW, orient, 0, -1, 0, 0, out);
}

static int ReadOrientation(IWICBitmapFrameDecode* fr) {
    int orient = 1;
    Com<IWICMetadataQueryReader> mr;
    if (SUCCEEDED(fr->GetMetadataQueryReader(&mr))) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(mr->GetMetadataByName(L"System.Photo.Orientation", &v)) &&
            v.vt == VT_UI2 && v.uiVal >= 1 && v.uiVal <= 8)
            orient = (int)v.uiVal;
        PropVariantClear(&v);
    }
    return orient;
}

static bool WicOpenFile(const std::wstring& path, int frame, Com<IWICBitmapDecoder>& dec, int& w, int& h, int& orient) {
    if (!g_wic) return false;
    Com<IWICStream> st;
    if (FAILED(g_wic->CreateStream(&st))) return false;
    if (FAILED(st->InitializeFromFilename(path.c_str(), GENERIC_READ))) return false;
    if (FAILED(g_wic->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnDemand, &dec)))
        return false;
    Com<IWICBitmapFrameDecode> fr;
    if (FAILED(dec->GetFrame((UINT)frame, &fr))) return false;
    UINT cw = 0, ch = 0;
    if (FAILED(fr->GetSize(&cw, &ch))) return false;
    w = (int)cw; h = (int)ch;
    orient = ReadOrientation(fr);
    if (orient != 1) LogL(L"WicOpenFile orient=" + std::to_wstring(orient) + L" " + path);
    return true;
}

static bool WicOpenMem(const unsigned char* data, size_t n, int frame, Com<IWICBitmapDecoder>& dec, int& w, int& h, int& orient) {
    if (!g_wic || !data || n < 32) return false;
    Com<IWICStream> st;
    if (FAILED(g_wic->CreateStream(&st))) return false;
    if (FAILED(st->InitializeFromMemory((BYTE*)data, (DWORD)n))) return false;
    if (FAILED(g_wic->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnDemand, &dec)))
        return false;
    Com<IWICBitmapFrameDecode> fr;
    if (FAILED(dec->GetFrame((UINT)frame, &fr))) return false;
    UINT cw = 0, ch = 0;
    if (FAILED(fr->GetSize(&cw, &ch))) return false;
    w = (int)cw; h = (int)ch;
    orient = ReadOrientation(fr);
    return true;
}

static bool ZipEntryData(int arc, int idx, std::vector<unsigned char>& out) {
    std::lock_guard<std::mutex> zl(g.zipM);   // 和 CloseAllZips 互斥，别在别人关包时抽条目
    if (arc < 0 || arc >= (int)g.zips.size() || !g.zips[arc]->open) return false;
    size_t len = 0;
    void* p = mz_zip_reader_extract_to_heap(&g.zips[arc]->z, (mz_uint)idx, &len, 0);
    if (!p) return false;
    out.assign((unsigned char*)p, (unsigned char*)p + len);
    mz_free(p);
    return true;
}

// ---------------------------------------------------------------- libarchive（7z / rar / cbr）
static std::mutex g_libM;        // 包列表本身：加包 / 关包 与后台读互斥（关包时等它读完再删）
static void LibArcClose(LibArc* L) {
    if (!L) return;
    if (L->a) { archive_read_free(L->a); L->a = nullptr; }
    L->cur = 0;
}

static int LibArcFind(const std::wstring& path) {
    for (size_t i = 0; i < g.libarcs.size(); i++)
        if (_wcsicmp(g.libarcs[i]->path.c_str(), path.c_str()) == 0) return (int)i;
    return -1;
}

// 新开（或复位）一个包，停在第一个条目之前
static bool LibArcOpen(LibArc* L) {
    LibArcClose(L);
    struct archive* a = archive_read_new();
    archive_read_support_format_7zip(a);
    archive_read_support_format_rar(a);
    archive_read_support_format_rar5(a);
    archive_read_support_filter_all(a);
    if (archive_read_open_filename_w(a, L->path.c_str(), 64 * 1024) != ARCHIVE_OK) {
        const char* es = archive_error_string(a);
        LogL(L"libarchive 打不开 " + L->path + L" : " + (es ? Utf8ToWide(es) : L"?"));
        archive_read_free(a);
        return false;
    }
    L->a = a;
    L->cur = 0;
    return true;
}

static int AddLibArc(const std::wstring& path) {
    std::lock_guard<std::mutex> gl(g_libM);
    int i = LibArcFind(path);
    if (i >= 0) return i;
    LibArc* L = new LibArc();
    L->path = path;
    g.libarcs.push_back(L);
    return (int)g.libarcs.size() - 1;
}

static void CloseAllLibArcs() {
    std::lock_guard<std::mutex> gl(g_libM);
    for (size_t i = 0; i < g.libarcs.size(); i++) {
        {
            std::lock_guard<std::mutex> lk(g.libarcs[i]->m);
            LibArcClose(g.libarcs[i]);
        }
        delete g.libarcs[i];
    }
    g.libarcs.clear();
}

// 条目名：libarchive 给的是 UTF-8，转成宽字符再判断是不是图片
static std::wstring LibEntryNameW(struct archive_entry* e) {
    const char* n = archive_entry_pathname_utf8(e);
    if (!n) n = archive_entry_pathname(e);
    return n ? Utf8ToWide(n) : std::wstring();
}

// 读第 idx 个非目录条目的内容到内存（顺序往下跳，往回读就重开包）
static bool LibArcEntryBytes(int ai, int idx, std::vector<unsigned char>& out) {
    out.clear();
    if (ai < 0 || ai >= (int)g.libarcs.size() || idx < 0) return false;
    std::lock_guard<std::mutex> gl(g_libM);        // 防止 CloseAllLibArcs 把对象删掉
    LibArc* L = g.libarcs[ai];
    std::lock_guard<std::mutex> lk(L->m);
    if (!L->a || L->cur > idx) { if (!LibArcOpen(L)) return false; }

    struct archive_entry* e = nullptr;
    while (L->cur < idx) {
        int r = archive_read_next_header(L->a, &e);
        if (r != ARCHIVE_OK) { LibArcClose(L); return false; }
        archive_read_data_skip(L->a);
        if (archive_entry_filetype(e) != AE_IFDIR) L->cur++;
    }
    int r = archive_read_next_header(L->a, &e);
    while (r == ARCHIVE_OK && archive_entry_filetype(e) == AE_IFDIR)
        r = archive_read_next_header(L->a, &e);
    if (r != ARCHIVE_OK) { LibArcClose(L); return false; }

    long long sz = (long long)archive_entry_size(e);
    if (sz <= 0 || sz > 512LL * 1024 * 1024) { archive_read_data_skip(L->a); return false; }
    out.resize((size_t)sz);
    size_t got = 0;
    while (got < out.size()) {
        long long n = archive_read_data(L->a, out.data() + got, out.size() - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    L->cur = idx + 1;
    if (got != out.size()) {
        LogL(L"libarchive 读条目不完整 " + L->path + L" #" + std::to_wstring(idx));
        out.clear();
        LibArcClose(L);
        return false;
    }
    return true;
}

static bool PageImageBytes(const Page& p, std::vector<unsigned char>& out) {
    out.clear();
    if (p.libArc >= 0) return LibArcEntryBytes(p.libArc, p.libIdx, out);   // 7z / rar / cbr 进程内直读
    if (p.zipIdx >= 0) return ZipEntryData(p.zipArc, p.zipIdx, out);
    DWORD t0 = GetTickCount();
    HANDLE h = CreateFileW(p.fsPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        OpDone(L"打开文件失败 " + p.fsPath, t0, 200);
        return false;
    }
    LARGE_INTEGER sz;
    GetFileSizeEx(h, &sz);
    if (sz.QuadPart <= 0 || sz.QuadPart > 512LL * 1024 * 1024) { CloseHandle(h); return false; }
    out.resize((size_t)sz.QuadPart);
    size_t got = 0;
    while (got < out.size()) {
        size_t left = out.size() - got;
        DWORD chunk = (DWORD)(left > 0x10000000 ? 0x10000000 : left);
        DWORD rd = 0;
        if (!ReadFile(h, out.data() + got, chunk, &rd, nullptr) || rd == 0) break;
        got += rd;
    }
    CloseHandle(h);
    bool ok = got == out.size();
    // 读一张图超过 250ms 就记一条：能直接看出是哪个盘/哪个文件慢
    OpDone((ok ? L"读图 " : L"读图不完整 ") + p.fsPath + L" " + std::to_wstring(sz.QuadPart / 1024) + L"KB", t0, 250);
    return ok;
}

static bool IsWebpPage(const Page& p) {
    if (LowerExt(p.name) == L"webp") return true;
    if (LowerExt(p.fsPath) == L"webp") return true;
    if (LowerExt(p.fmt) == L"webp") return true;
    return false;
}

// 自带 libwebp 解码（不依赖系统 WIC，Win7 也能解），输出 WIC 位图供后续缩放/裁剪/旋转复用
static bool WebpDecodeBitmap(const unsigned char* data, size_t n, Com<IWICBitmap>& bmp) {
    if (!data || n < 32 || !g_wic) return false;
    // 先走 libwebpdemux 的动画解码器取第 1 帧：动画 webp（VP8X + ANIM）用 WebPDecode 解不出来，
    // 静态 webp 也会被它当成单帧处理，所以统一走这里最稳。
    {
        WebPData d;
        d.bytes = data;
        d.size = n;
        WebPAnimDecoderOptions opt;
        WebPAnimDecoderOptionsInit(&opt);
        opt.color_mode = MODE_BGRA;
        opt.use_threads = 0;
        WebPAnimDecoder* dec = WebPAnimDecoderNew(&d, &opt);
        if (dec) {
            WebPAnimInfo info;
            ZeroMemory(&info, sizeof(info));
            unsigned char* buf = nullptr;
            int ts = 0;
            bool got = WebPAnimDecoderGetInfo(dec, &info) != 0 &&
                       info.canvas_width > 0 && info.canvas_height > 0 &&
                       (long long)info.canvas_width * (long long)info.canvas_height <= 200LL * 1000 * 1000;
            if (got) got = WebPAnimDecoderGetNext(dec, &buf, &ts) != 0 && buf != nullptr;
            bool ok = false;
            if (got) {
                HRESULT hr = g_wic->CreateBitmapFromMemory(
                    (UINT)info.canvas_width, (UINT)info.canvas_height, GUID_WICPixelFormat32bppBGRA,
                    (UINT)(info.canvas_width * 4),
                    (UINT)((size_t)info.canvas_width * info.canvas_height * 4), buf, &bmp);
                ok = SUCCEEDED(hr);
            }
            WebPAnimDecoderDelete(dec);
            if (ok) return true;
            LogL(L"WEBP anim decode fail, fallback: bytes=" + std::to_wstring((unsigned long long)n));
        }
    }
    int w = 0, h = 0;
    if (!WebPGetInfo(data, n, &w, &h) || w <= 0 || h <= 0) return false;
    if ((long long)w * h > 200LL * 1000 * 1000) return false;
    unsigned char* px = WebPDecodeBGRA(data, n, &w, &h);
    if (!px) return false;
    HRESULT hr = g_wic->CreateBitmapFromMemory((UINT)w, (UINT)h, GUID_WICPixelFormat32bppBGRA,
                                               (UINT)(w * 4), (UINT)((size_t)w * h * 4), px, &bmp);
    WebPFree(px);
    return SUCCEEDED(hr);
}

static bool WebpProbeSize(const std::vector<unsigned char>& data, int* w, int* h) {
    if (data.size() < 32) return false;
    return WebPGetInfo(data.data(), data.size(), w, h) != 0;
}

static bool GifDecodeBitmap(const std::vector<unsigned char>& data, Com<IWICBitmap>& bmp);

static bool IsGifExt(const Page& p) {
    if (LowerExt(p.name) == L"gif") return true;
    if (LowerExt(p.fsPath) == L"gif") return true;
    if (LowerExt(p.fmt) == L"gif") return true;
    return false;
}

static bool DecodePage(const Page& p, int targetW, int orient, int band, Dib& out) {
    if (IsGifExt(p)) {
        // gif 用自带的解码器取首帧：WIC 的 gif 帧不带偏移、透明区还画成黑块
        std::vector<unsigned char> data;
        if (PageImageBytes(p, data)) {
            Com<IWICBitmap> bmp;
            if (GifDecodeBitmap(data, bmp))
                return DecodeFrameEx(bmp.p, targetW, orient, p.rot, band, p.bandDispH, p.dispH, out);
        }
    }
    if (IsWebpPage(p)) {
        std::vector<unsigned char> data;
        if (PageImageBytes(p, data)) {
            Com<IWICBitmap> bmp;
            if (WebpDecodeBitmap(data.data(), data.size(), bmp))
                return DecodeFrameEx(bmp.p, targetW, orient, p.rot, band, p.bandDispH, p.dispH, out);
        }
    }
    bool ok = false;
    if (p.libArc >= 0 && p.libIdx >= 0) {
        // libarchive 包（7z/rar/cbr/zip）里的条目：按编号取出条目字节后走内存解码
        std::vector<unsigned char> data;
        if (LibArcEntryBytes(p.libArc, p.libIdx, data)) {
            Com<IWICBitmapDecoder> dec;
            int w = 0, h = 0, o = 1;
            if (WicOpenMem(data.data(), data.size(), p.frameIdx, dec, w, h, o)) {
                Com<IWICBitmapFrameDecode> fr;
                if (SUCCEEDED(dec->GetFrame((UINT)p.frameIdx, &fr)))
                    ok = DecodeFrameEx(fr, targetW, orient, p.rot, band, p.bandDispH, p.dispH, out);
            }
        }
    } else if (p.zipIdx >= 0) {
        std::vector<unsigned char> data;
        if (ZipEntryData(p.zipArc, p.zipIdx, data)) {
            Com<IWICBitmapDecoder> dec;
            int w = 0, h = 0, o = 1;
            if (WicOpenMem(data.data(), data.size(), p.frameIdx, dec, w, h, o)) {
                Com<IWICBitmapFrameDecode> fr;
                if (SUCCEEDED(dec->GetFrame((UINT)p.frameIdx, &fr)))
                    ok = DecodeFrameEx(fr, targetW, orient, p.rot, band, p.bandDispH, p.dispH, out);
            }
        }
    } else {
        Com<IWICBitmapDecoder> dec;
        int w = 0, h = 0, o = 1;
        if (WicOpenFile(p.fsPath, p.frameIdx, dec, w, h, o)) {
            Com<IWICBitmapFrameDecode> fr;
            if (SUCCEEDED(dec->GetFrame((UINT)p.frameIdx, &fr)))
                ok = DecodeFrameEx(fr, targetW, orient, p.rot, band, p.bandDispH, p.dispH, out);
        }
    }
    if (ok) { LogL(L"Decode OK [" + p.name + L"] zip=" + std::to_wstring(p.zipIdx)); return true; }
    LogL(L"Decode FAIL [" + p.name + L"] zip=" + std::to_wstring(p.zipIdx) + L" arc=" + std::to_wstring(p.zipArc));
    // 系统 WIC 解不了这个文件（Win7 没有 WebP 解码器 / 被改名的 webp）时，回退到自带 libwebp
    std::vector<unsigned char> data;
    if (PageImageBytes(p, data)) {
        Com<IWICBitmap> bmp;
        if (WebpDecodeBitmap(data.data(), data.size(), bmp))
            return DecodeFrameEx(bmp.p, targetW, orient, p.rot, band, p.bandDispH, p.dispH, out);
    }
    return false;
}

// ---------------------------------------------------------------- 解码线程
static bool ProbeOneRaw(Page& p, int& frames);   // 只读文件头拿尺寸

static void WorkerLoop() {
    // 解码线程必须自己初始化 COM：WIC 是 COM 组件，不初始化的话每次调用都要
    // 走一遍隐式跨 apartment 的慢路径，一张 4000×3000 的照片能卡好几秒，
    // 界面就一直停在「读取中」。这里用 MTA，解码线程和 UI 线程互不阻塞。
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(g.m);
            while (!g.quit && g.q.empty()) g.cv.wait(lk);
            if (g.quit) { CoUninitialize(); return; }
            // 取任务：整页（kind=0）永远优先于缩略图。以前是一条 FIFO 混排，
            // 缩略图栏一次能投几十个任务，当前这张大图排在队尾，就一直「读取中」。
            size_t pick = 0;
            int bestPri = 99;
            for (size_t k = 0; k < g.q.size(); k++) {
                int pri = g.q[k].kind == 0 ? 0 : (g.q[k].kind == 2 ? 1 : 2);   // 正图 > 尺寸探测 > 缩略图
                if (pri < bestPri) { bestPri = pri; pick = k; if (pri == 0) break; }
            }
            job = g.q[pick];
            g.q.erase(g.q.begin() + pick);
            // 缩略图任务不再按「在不在可见区」丢弃：后台铺满本来就是有意去缩屏幕外的格子。
            // 只有这张已经缩好了才跳过，省一次解码。
            if (job.kind == 1 && job.idx >= 0 && job.idx < (int)g.pages.size() &&
                g.pages[job.idx].thumb.hbm) {
                if (job.idx < (int)g.pendThumb.size()) g.pendThumb[job.idx] = 0;
                continue;
            }
            // 整页任务同理：滚动很快时队列里会攒下已经滚过去的大图，白解码好几秒
            if (job.kind == 0 && (job.idx < g.visPageFirst || job.idx > g.visPageLast)) {
                if (job.idx >= 0 && job.idx < (int)g.pendPage.size()) g.pendPage[job.idx] = 0;
                if (job.idx >= 0 && job.idx < (int)g.pages.size() && job.band >= 0) {
                    Page& pg = g.pages[job.idx];
                    if (job.band < (int)pg.bandPend.size()) pg.bandPend[job.band] = 0;
                }
                continue;
            }
            if (job.gen != g.gen || job.idx < 0 || job.idx >= (int)g.pages.size()) continue;
        }

        // 尺寸探测：只读文件头，不画图。放在后台线程做，界面线程就不再碰慢盘。
        if (job.kind == 2) {
            Page cp;
            {
                std::unique_lock<std::mutex> lk(g.m);
                if (job.gen != g.gen || job.idx < 0 || job.idx >= (int)g.pages.size()) continue;
                Page& pg = g.pages[job.idx];
                if (pg.natW > 0 || pg.natH > 0) { pg.probePend = 0; continue; }
                cp.fsPath = pg.fsPath; cp.zipIdx = pg.zipIdx; cp.zipArc = pg.zipArc;
    cp.libArc = pg.libArc; cp.libIdx = pg.libIdx;
                cp.name = pg.name; cp.fmt = pg.fmt; cp.sizeText = pg.sizeText;
            }
            int frames = 1;
            DWORD tp = GetTickCount();
            bool ok = ProbeOneRaw(cp, frames);
            OpDone(L"探尺寸(后台) " + (cp.fsPath.empty() ? cp.name : cp.fsPath), tp, 350);
            {
                std::unique_lock<std::mutex> lk(g.m);
                if (job.gen == g.gen && job.idx >= 0 && job.idx < (int)g.pages.size()) {
                    Page& pg = g.pages[job.idx];
                    pg.probePend = 0;
                    bool orientChanged = (cp.orientation != pg.orientation) || (pg.natW <= 0 && cp.natW > 0);
                    if (ok && cp.natW > 0 && cp.natH > 0) {
                        pg.natW = cp.natW; pg.natH = cp.natH; pg.orientation = cp.orientation;
                    } else if (pg.natW <= 0 && pg.natH <= 0) {
                        pg.natW = 400; pg.natH = 600;    // 探不出来就按 4:3 占位，别留 0 把版面撑坏
                    }
                    // 方向刚探出来 / 变了：之前按默认方向解出来的大图与缩略图都作废，重解一遍
                    if (orientChanged && ok && cp.orientation >= 5) {
                        pg.dib.Free();
                        for (size_t b = 0; b < pg.bands.size(); b++) pg.bands[b].Free();
                        pg.bands.clear(); pg.bandReady.clear(); pg.bandPend.clear();
                        pg.bandCount = 0;
                        pg.decodedW = 0; pg.decW = 0; pg.decH = 0;
                        pg.thumb.Free(); pg.thumbOrient = 0; pg.thumbFailed = false;
                        if (job.idx < (int)g.pendPage.size()) g.pendPage[(size_t)job.idx] = 0;
                        if (job.idx < (int)g.pendThumb.size()) g.pendThumb[(size_t)job.idx] = 0;
                    }
                }
            }
            PostMessageW(g.hwnd, WM_APP + 6, (WPARAM)job.idx, 0);
            continue;
        }
        std::wstring cacheKey;
        Page src;               // 只带来源信息，整页拷贝会连位图一起搬
        {
            std::unique_lock<std::mutex> lk(g.m);
            if (job.gen != g.gen || job.idx >= (int)g.pages.size()) continue;
            Page& pg = g.pages[job.idx];
            if (job.kind == 0 && job.band >= 0) {
                if (job.band >= pg.bandCount) continue;
                if (!pg.bandReady.empty() && pg.bandReady[job.band]) continue;
            }
            src.fsPath = pg.fsPath;
            src.name = pg.name;
            src.fmt = pg.fmt;
            src.zipIdx = pg.zipIdx;
            src.zipArc = pg.zipArc;
            src.libArc = pg.libArc;
            src.libIdx = pg.libIdx;
            src.frameIdx = pg.frameIdx;
            src.rot = pg.rot;
            src.bandDispH = pg.bandDispH;
            src.dispH = pg.dispH;
            src.orientation = g.autoExif ? pg.orientation : 1;
            if (job.kind == 1) {
                wchar_t b[32];
                swprintf(b, 32, L"|%d|%d", pg.rot, job.targetW);
                std::lock_guard<std::mutex> zl(g.zipM);   // 取包路径也在这把锁下，防止和 CloseAllZips 撞车
                std::wstring srcKey;
                if (pg.libArc >= 0 && pg.libArc < (int)g.libarcs.size()) srcKey = g.libarcs[pg.libArc]->path + L"#" + pg.name;
                else if (pg.zipIdx >= 0 && pg.zipArc >= 0 && pg.zipArc < (int)g.zips.size()) srcKey = g.zips[pg.zipArc]->path + L"#" + pg.name;
                else srcKey = pg.fsPath;
                cacheKey = srcKey + L"|" + pg.sizeText + b + (g.autoExif ? L"|e" : L"|n")
                            + std::to_wstring(src.orientation);   // 方向也进键：e1 和 e6 不是同一张缩略图
            }
        }

        Dib d;
        bool ok = false;
        bool fromCache = false;      // 命中 thumbdb2：只是把 RAW 从库里读出来建位图，没有重新解码
        DWORD tDec = GetTickCount();
        std::wstring what = (job.kind == 1 ? L"缩略图 " : L"整页 ") +
                            (src.fsPath.empty() ? (src.libArc >= 0 ? L"包条目" : (src.zipArc >= 0 ? L"zip条目" : L"?")) : src.fsPath);
        DiagOp(what);
        if (job.kind == 1 && !cacheKey.empty()) {
            Dib c;
            if (ThumbLoad(HashOf(cacheKey), c)) { d = c; ok = true; fromCache = true; }
        }
        if (!ok) ok = DecodePage(src, job.targetW, src.orientation, job.band, d);
        if (ok && job.kind == 1 && !cacheKey.empty()) ThumbSave(HashOf(cacheKey), d);
        OpDone(what + (ok ? (fromCache ? L" 缓存命中" : L" 解码完成") : L" 解码失败"), tDec, 500);
        DiagOp(L"");

        int ratioFix = 0;
        {
            std::unique_lock<std::mutex> lk(g.m);
            if (job.gen == g.gen && job.idx >= 0 && job.idx < (int)g.pages.size()) {
                Page& pg = g.pages[job.idx];
                if (job.kind == 0) {
                    if (job.band >= 0) {
                        if (job.band < (int)pg.bandPend.size()) pg.bandPend[job.band] = 0;
                        if (ok && job.band < (int)pg.bands.size()) {
                            pg.bands[job.band].Free();
                            pg.bands[job.band] = d;
                            if (job.band < (int)pg.bandReady.size()) pg.bandReady[job.band] = 1;
                            int done = 0;
                            for (int k = 0; k < (int)pg.bandReady.size(); k++)
                                if (pg.bandReady[k]) done++;
                            pg.bandsDone = done;
                            if (done >= pg.bandCount) {
                                pg.decodedW = job.targetW;
                                pg.failed = false;
                                if (job.idx < (int)g.pendPage.size()) g.pendPage[job.idx] = 0;
                            }
                        } else {
                            pg.failed = true;
                            pg.decodedW = 0;
                            if (job.idx < (int)g.pendPage.size()) g.pendPage[job.idx] = 0;
                        }
                    } else {
                        int dw = d.w, dh = d.h;       // 必须在移动之前取宽高，否则被搬空成 0
                        pg.dib.Free();
                        pg.dib = d;
                        // decodedW 记「按哪一档目标宽解出来的」，不能用解出来的像素宽：
                        // 小图（gif、图标）按原像素解出来比请求窄，PageReady 就永远判不齐，
                        // 于是解一次 → 重排一次 → 再解一次，界面直接卡成假死。
                        pg.decodedW = ok ? (job.targetW > 0 ? job.targetW : dw) : 0;
                        pg.decW = ok ? dw : 0;
                        pg.decH = ok ? dh : 0;
                        pg.failed = !ok;
                        if (job.idx < (int)g.pendPage.size()) g.pendPage[job.idx] = 0;
                        ratioFix = ok;
                    }
                } else {
                    pg.thumb.Free();
                    pg.thumb = d;
                    pg.thumbOrient = src.orientation;
                    pg.thumbFailed = !ok;
                    if (job.idx < (int)g.pendThumb.size()) g.pendThumb[job.idx] = 0;
                    PostMessageW(g.hwnd, WM_APP + 2, (WPARAM)job.idx, 0);
                }
            } else {
                d.Free();
            }
        }
        PostMessageW(g.hwnd, WM_APP + 1, (WPARAM)job.idx, 0);
        if (ratioFix) PostMessageW(g.hwnd, WM_APP + 4, (WPARAM)job.idx, 0);   // 用真实像素比例重排一次
    }
}

// ---------------------------------------------------------------- 布局
// 目录树 + 缩略图栏现在是否占位。全屏看图时 ToggleFullscreen 会把 viewMode 临时
// 置 0，所以这里跟 viewMode 一致即可；单独留个名字是为了以后好改。
static bool PanesShown() { return g.viewMode != 0; }
static int PaneLeftWidth() { return g.viewMode ? (g.treeW + g.thumbW) : 0; }
static int AreaX() { return PaneLeftWidth(); }
static int AreaW() { return g.clientW - PaneLeftWidth(); }
static int PageAreaH() { return g.clientH - g.statusH; }
// 缩略图栏按网格排：单格有最小宽，栏拖得越宽列数越多
static int ThumbPad() { return MulDiv(8, g.dpi, 96); }
static int ThumbGapPx() { return MulDiv(g.thumbGap, g.dpi, 96); }   // 缩略图格子间距，可在右键菜单里调（0 = 紧贴，好点）
static int ThumbMinCellW() { return MulDiv(108, g.dpi, 96); }
static int ThumbSbW() { return MulDiv(12, g.dpi, 96); }   // 缩略图栏右侧滚动条的宽度
static int ThumbCols() {
    int inner = g.thumbW - 2 * ThumbPad() - ThumbSbW();
    int gap = ThumbGapPx();
    if (inner < 1) return 1;
    int c = (inner + gap) / (ThumbMinCellW() + gap);
    return c < 1 ? 1 : c;
}
static int ThumbCellW() {
    int inner = g.thumbW - 2 * ThumbPad() - ThumbSbW();
    int gap = ThumbGapPx();
    int c = ThumbCols();
    int w = (inner - (c - 1) * gap) / c;
    return w < 40 ? 40 : w;
}
static int ThumbImgW() {          // 缩略图位图目标宽（缓存 key 也用它）
    int w = ThumbCellW() - ThumbPad() * 2;
    return w < 32 ? 32 : w;
}
static int ExtraCount() { return g.viewMode ? (int)g.extras.size() : 0; }
static int GridCount() { return ExtraCount() + (int)g.pages.size(); }
static int ThumbRows() {
    int c = ThumbCols();
    int n = GridCount();
    return (n + c - 1) / c;
}
static int ThumbImgH() {
    int cellW = ThumbCellW();
    int imgH = (int)(cellW * 0.78);
    return imgH < 40 ? 40 : imgH;
}
static int ThumbCellH() { return ThumbImgH() + g.smallPx + MulDiv(20, g.dpi, 96); }

// 缩略图栏顶部的「返回上级」条：只有当前目录不是根目录（C:\ 这种）才出现
static std::wstring ParentOfDir(const std::wstring& d) {
    if (d.empty()) return L"";
    std::wstring p = DirNameOf(d);
    if (p == d || p.empty()) return L"";
    if (p.size() == d.size()) return L"";
    return p;
}
static bool CanGoUpDir() { return !ParentOfDir(g.dir).empty(); }
static int ThumbBackH() { return CanGoUpDir() ? MulDiv(30, g.dpi, 96) : 0; }

// 单张缩略图该按多宽的位图去解码。默认按格子宽就够；但特别宽扁/特别竖长的图，
// 按格子宽解出来只有十几像素高（或几像素宽），后面再怎么放大都是糊的、还会被
// 看成「压扁了」。遇到这种就先按「高度也够 imgH」反算一个更宽的位图。
static int ThumbTargetW(const Page& p) {
    int base = ThumbImgW();
    int imgH = ThumbImgH();
    if (p.natW > 0 && p.natH > 0 && imgH > 0) {
        double k = (double)DspW(p) / (double)(DspH(p) > 0 ? DspH(p) : 1);      // 宽高比（按显示方向算）
        if (k > 2.5) {                                    // 宽扁图：给足高度
            int need = (int)((double)imgH * k);
            if (need > base) base = need;
        } else if (k < 0.4) {                             // 竖长图：给足宽度的两倍，裁切后不糊
            int need = (int)((double)(ThumbImgW() * 2) / 1.0);
            if (need > base) base = need;
        }
        int cap = ThumbImgW() * 4;
        if (cap < 320) cap = 320;
        if (base > cap) base = cap;
    }
    return base < 32 ? 32 : base;
}

static const int kBandDispH = 1200;     // 每片显示高（逻辑像素）
static const int kBandTrigger = 2400;   // 显示高超过这个才分片

static void FreePageBands(Page& p) {
    for (size_t i = 0; i < p.bands.size(); i++) p.bands[i].Free();
    p.bands.clear();
    p.bandReady.clear();
    p.bandPend.clear();
    p.bandsDone = 0;
}

// 两栏宽度必须和窗口匹配。窗口缩窄、或者从单栏切回三栏时，树 + 缩略图栏
// 可能加起来比客户区还宽，那样正图区就只剩十几个像素——所有页被压成一根
// 16px 的细竖条（就是用户截图里那条「细线」）。任何重排前先收一次。
static void ClampPanes() {
    if (!g.viewMode) return;
    int minTree = MulDiv(110, g.dpi, 96);
    int minThumb = MulDiv(150, g.dpi, 96);   // 缩略图栏本身也别被压成一条缝
    int minPage = MulDiv(300, g.dpi, 96);
    if (g.clientW / 2 > minPage) minPage = g.clientW / 2;
    int maxLeft = g.clientW - minPage;
    if (maxLeft < minTree + minThumb) maxLeft = minTree + minThumb;
    if (g.treeW + g.thumbW > maxLeft) {
        int t = maxLeft - g.treeW;
        if (t >= minThumb) {
            g.thumbW = t;
        } else {
            g.thumbW = minThumb;
            g.treeW = maxLeft - g.thumbW;
            if (g.treeW < minTree) g.treeW = minTree;
        }
    }
}

static void LayoutPages() {
    ClampPanes();
    int areaW = AreaW();
    if (areaW < 40) areaW = 40;
    int gp = g.pageGap;
    if (gp < 0) gp = 0;
    if (gp > 60) gp = 60;
    int availW = areaW - 2 * gp;
    if (availW < 16) availW = 16;
    int uniform = 0;
    if (g.mode == 3) {
        // 统一宽度：先找已探测页里最窄的那张，全部照它显示（大图缩、窄图不放大）
        for (size_t i = 0; i < g.pages.size(); i++) {
            int w = DspW(g.pages[i]);
            if (w < 64) continue;      // 几十像素宽的（多半是探测异常或图里的细边）不参与定基准
            if (uniform == 0 || w < uniform) uniform = w;
        }
        if (uniform <= 0) uniform = availW;
        // 基准再窄也留个下限，否则一张怪图就能把整本压成一根 16px 宽的长条。
        // 另外按用户要求：统一宽度至少占画图区宽度的 60%，不能因为某一张窄图把整本缩成小条。
        int floorW = MulDiv(160, g.dpi, 96);
        int floor60 = (int)((long long)availW * 60 / 100);
        if (floor60 > floorW) floorW = floor60;
        if (uniform < floorW) uniform = floorW;
        if (uniform > availW) uniform = availW;    // 最窄那张都比视口宽，就只能铺满视口
    }
    int y = gp;                       // 顶部同样留 gp，0 时第一张紧贴窗口上沿
    // 还没探出尺寸的页拿「最近一张已知页」的宽高比占位：整本漫画通常同比例，
    // 用固定的 4:3 占位会让后面的页看着被压扁（探回来之前就先按同书比例撑着）
    int prevEw = 0, prevEh = 0;
    for (size_t i = 0; i < g.pages.size(); i++) {
        Page& p = g.pages[i];
        int ew = DspW(p);
        int eh = DspH(p);
        // 尺寸探测出错（宽或高为 0，或者宽只有十几像素却高得离谱）时不要硬算：
        // 那样这一页会变成一条贯穿整屏的细线，还把它后面的页挤开。按视口宽 4:3 占位。
        if (ew <= 0 || eh <= 0 || (ew < 32 && eh > 8 * ew)) {
            ew = availW;
            eh = (prevEw > 0 && prevEh > 0) ? (int)((long long)availW * prevEh / prevEw)
                                            : (int)((long long)availW * 3 / 4);
            if (eh < 16) eh = 16;
        } else {
            prevEw = ew;
            prevEh = eh;
        }
        // 已经解码出整页位图时，以真实像素的宽高比为准：EXIF 头与解码结果对不上时
        // 再按 natW/natH 算就会把图拉宽或压扁。
        if (g.mode == 0 && p.bandCount == 0 && p.decW > 0 && p.decH > 0) {
            ew = p.decW;
            eh = p.decH;
        }
        int dw;
        if (g.mode == 2) dw = (int)((long long)ew * g.zoomPct / 100);
        else if (g.mode == 3) dw = (uniform < ew) ? uniform : ew;   // 统一宽度：宽图缩到基准，比基准窄的图不放大（放大后整张变得又细又长）
        else if (g.mode == 1) dw = g.fixedW;
        else if (g.mode == 4) {
            dw = availW;                       // 适应窗口宽度：宽度正好铺满，高度超过一屏就往下滚
        } else if (g.mode == 5) {
            // 适应窗口高度：按可用高度等比放大 / 缩小，宽度可能超出窗口被裁掉
            int availH5 = PageAreaH() - 2 * gp;
            if (availH5 < 16) availH5 = 16;
            dw = (eh > 0) ? (int)((long long)availH5 * ew / eh) : availW;
            if (dw < 16) dw = 16;
        } else {
            // 适应窗口（ACDSee 的「最佳宽高比」）：按原图宽高比把整页塞进预览区，
            // 宽和高都不能超，图小于窗口时也放大到刚好占满一边，其它页跟着同比例显示。
            dw = availW;
            int availH = PageAreaH() - 2 * gp;
            if (availH < 16) availH = 16;
            if (eh > 0) {
                int dwByH = (int)((long long)availH * ew / eh);
                if (dwByH < 16) dwByH = 16;
                if (dw > dwByH) dw = dwByH;
            }
        }
        if (dw < 16) dw = 16;
        double k = (double)dw / ew;
        int dh = (int)(eh * k);
        if (dh < 16) dh = 16;
        if (i == 0) {
            wchar_t lb[220];
            swprintf(lb, 220, L"layout mode=%d ew=%d eh=%d dw=%d dh=%d areaW=%d areaH=%d nat=%dx%d orient=%d exif=%d",
                     g.mode, ew, eh, dw, dh, areaW, PageAreaH(),
                     p.natW, p.natH, p.orientation, g.autoExif ? 1 : 0);
            LogL(lb);
        }
        p.dispW = dw; p.dispH = dh; p.y = y;

        int nb = dh > kBandTrigger ? (dh + kBandDispH - 1) / kBandDispH : 0;
        // 分片位图是按「解码时的显示宽」切好的，显示宽一变（换看图模式 / 拉分隔条 / 缩放）
        // 就得整页重解，否则旧片子按新宽度贴上去，纵向比例对不上 → 看着被压扁或被拉长。
        // 只比 bandCount 不够：从 3000px 高换到 5000px 高时片数可能不变，比例却变了。
        bool widthChanged = (nb > 0 || p.bandCount > 0) && p.decodedW > 0 && p.decodedW != dw;
        if (nb != p.bandCount || widthChanged) {
            std::unique_lock<std::mutex> lk(g.m);
            p.dib.Free();
            FreePageBands(p);
            p.decodedW = 0;
            p.bandCount = nb;
            p.bandDispH = nb > 0 ? kBandDispH : 0;
            if (nb > 0) {
                p.bands.resize(nb);
                p.bandReady.assign(nb, 0);
                p.bandPend.assign(nb, 0);
            }
            lk.unlock();
        }
        y += dh + gp;
    }
    g.totalH = y > 0 ? y : gp;
    // 适应窗口且整本都没占满一屏时，把内容垂直居中（ACDSee 看图就是画在窗口正中）
    if (g.mode == 0 && !g.pages.empty() && g.totalH < PageAreaH()) {
        int extra = (PageAreaH() - g.totalH) / 2;
        for (size_t i = 0; i < g.pages.size(); i++) g.pages[i].y += extra;
        g.totalH = PageAreaH();
    }
}

static int MaxScroll() {
    int m = g.totalH - PageAreaH();
    return m > 0 ? m : 0;
}

static int TreeViewH();   // 定义在后面；滚到底时按「扣掉横向条之后」的可视高度算，最后一行别被横条盖住

static int MaxTreeScroll() {
    int m = (int)g.nodes.size() * g.rowH - TreeViewH();
    return m > 0 ? m : 0;
}

static int MaxThumbScroll() {
    int visH = PageAreaH() - ThumbBackH();       // 顶部「返回上级」条不参与滚动
    if (visH < 1) visH = 1;
    int m = ThumbRows() * ThumbCellH() - visH;
    return m > 0 ? m : 0;
}

// 缩略图栏右侧的滚动条：只有内容高过可视区才出现（和预览区那条一样是竖条）
static bool ThumbSbVisible() { return g.viewMode && MaxThumbScroll() > 0; }
static int ThumbSbX() { return g.treeW + g.thumbW - ThumbSbW(); }
static void ThumbSbMetrics(int& top, int& trackH, int& thumbY, int& thumbH) {
    top = ThumbBackH();
    trackH = PageAreaH() - ThumbBackH();
    if (trackH < 1) trackH = 1;
    int total = ThumbRows() * ThumbCellH();
    if (total < 1) total = 1;
    int vis = trackH;
    thumbH = (int)((long long)trackH * vis / total);
    if (thumbH < MulDiv(28, g.dpi, 96)) thumbH = MulDiv(28, g.dpi, 96);
    if (thumbH > trackH) thumbH = trackH;
    int maxScroll = MaxThumbScroll();
    thumbY = top;
    if (maxScroll > 0) thumbY = top + (int)((long long)(trackH - thumbH) * g.thumbScroll / maxScroll);
}
static bool ThumbSbHit(int x, int y) {
    if (!ThumbSbVisible()) return false;
    if (x < ThumbSbX() || x >= ThumbSbX() + ThumbSbW()) return false;
    return y >= ThumbBackH() && y < PageAreaH();
}

static void UpdateScrollBar() {
    SCROLLINFO si;
    ZeroMemory(&si, sizeof(si));
    si.cbSize = sizeof(si);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0;
    si.nMax = g.totalH > 0 ? g.totalH - 1 : 0;
    si.nPage = PageAreaH() > 0 ? PageAreaH() : 1;
    si.nPos = g.scroll;
    SetScrollInfo(g.hwnd, SB_VERT, &si, TRUE);
}

static void ScrollTo(int pos) {
    int m = MaxScroll();
    if (pos < 0) pos = 0;
    if (pos > m) pos = m;
    if (pos == g.scroll) { UpdateScrollBar(); FeedIfNearEnd(); return; }
    g.scroll = pos;
    UpdateScrollBar();
    InvalidateRect(g.hwnd, nullptr, FALSE);
    FollowThumbScroll();          // 正图往下翻时，缩略图栏跟着滚到同一行
    FeedIfNearEnd();
}

// 让缩略图栏跟着正图当前顶部那一页走（只在这个调用点做，用户自己滚缩略图时不受影响）
static void FollowThumbScroll() {
    if (!g.viewMode || g.pages.empty()) return;
    int idx = TopPageIndex();
    if (idx < 0) return;
    int cols = ThumbCols();
    if (cols < 1) cols = 1;
    int want = ((idx + ExtraCount()) / cols) * ThumbCellH();
    int m = MaxThumbScroll();
    if (want > m) want = m;
    if (want < 0) want = 0;
    if (want == g.thumbScroll) { SyncThumbs(); return; }
    g.thumbScroll = want;
    SyncThumbs();
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

static int TopPageIndex() {
    if (g.pages.empty()) return -1;
    for (size_t i = 0; i < g.pages.size(); i++)
        if (g.pages[i].y + g.pages[i].dispH > g.scroll) return (int)i;
    return (int)g.pages.size() - 1;
}

// 视口中线所在的页：动图一滚到画面中间就开始读，不用等它顶到上沿
static int CenterPageIndex() {
    if (g.pages.empty()) return -1;
    int mid = g.scroll + PageAreaH() / 2;
    if (mid < g.scroll) mid = g.scroll;
    for (size_t i = 0; i < g.pages.size(); i++)
        if (g.pages[i].y + g.pages[i].dispH > mid) return (int)i;
    return (int)g.pages.size() - 1;
}

static bool PageReady(Page& p, int want) {
    if (p.bandCount > 0) {
        if (p.decodedW != want) return false;
        if (p.bandsDone < p.bandCount) return false;
        for (int b = 0; b < (int)p.bandReady.size(); b++)
            if (!p.bandReady[b]) return false;
        return true;
    }
    return p.dib.hbm && p.decodedW == want;
}

static void SyncVisible() {
    if (g.pages.empty()) return;
    Evict();                 // 先把屏幕外的大图释放掉，否则下面按内存预算一算就超，页永远投不出去
    int top = g.scroll, bottom = g.scroll + PageAreaH();
    int ahead = g.batch > 0 ? g.batch : 6;
    long long budget = (long long)g.cacheMB * 1000 * 1000;   // 上限可调：ini [app] cachemb，默认 800MB
    long long used = 0;
    std::unique_lock<std::mutex> lk(g.m);    if ((int)g.pendPage.size() != (int)g.pages.size())
        g.pendPage.assign(g.pages.size(), 0);
    for (size_t i = 0; i < g.pages.size(); i++) {
        used += g.pages[i].dib.Bytes();
        for (size_t b = 0; b < g.pages[i].bands.size(); b++) used += g.pages[i].bands[b].Bytes();
    }
    int counted = 0;
    int firstVis = -1, lastVis = -1;
    for (size_t i = 0; i < g.pages.size(); i++) {
        Page& p = g.pages[i];
        if (p.y > bottom) break;
        if (p.y + p.dispH >= top) { if (firstVis < 0) firstVis = (int)i; lastVis = (int)i; }
    }
    if (firstVis < 0) firstVis = 0;
    if (lastVis < firstVis) lastVis = firstVis;
    g.visPageFirst = firstVis - 2;
    if (g.visPageFirst < 0) g.visPageFirst = 0;
    g.visPageLast = lastVis + ahead + 2;
    for (size_t i = 0; i < g.pages.size(); i++) {
        Page& p = g.pages[i];
        if (p.y > bottom || p.y + p.dispH < top) continue;
        if (counted++ > ahead) break;
        int want = p.dispW < 16 ? 16 : p.dispW;
        if (PageReady(p, want)) continue;
        if (p.failed) continue;
        // 尺寸/EXIF 方向还没探出来就先别解大图：这时表里 orientation 还是 1，
        // 解出来是躺倒的，版面却按摆正后的宽高算，图就被拉长（尺寸探测排在队列最前面，等的这一下很短）
        if (g.autoExif && p.natW <= 0 && p.natH <= 0 && !p.probePend) continue;
        if (g.pendPage[i]) continue;
        bool force = (int)i == firstVis;      // 当前顶部这一页不看预算，必须读出来
        if (p.bandCount > 0) {
            for (int b = 0; b < p.bandCount; b++) {
                if (b >= (int)p.bandReady.size()) continue;
                if (p.bandReady[b]) continue;
                if (b < (int)p.bandPend.size() && p.bandPend[b]) continue;
                long long need = (long long)want * kBandDispH * 4;
                if (!force && used + need > budget) continue;
                used += need;
                p.bandPend[b] = 1;
                Job jb = { (int)i, 0, want, g.gen, b };
                g.q.push_back(jb);
            }
        } else {
            long long need = (long long)want * want * 4;
            if (!force && used + need > budget) continue;
            used += need;
            g.pendPage[i] = 1;
            Job jb = { (int)i, 0, want, g.gen, -1 };
            g.q.push_back(jb);
        }
    }
    g.cv.notify_all();
}

static void SyncThumbs() {
    if (!g.viewMode || g.pages.empty()) return;
    int cellH = ThumbCellH();
    int cols = ThumbCols();
    int firstRow = g.thumbScroll / cellH;
    int lastRow = (g.thumbScroll + (PageAreaH() - ThumbBackH())) / cellH + 1;
    if (firstRow < 0) firstRow = 0;
    int e = ExtraCount();
    int first = firstRow * cols - e;            // 网格格子号换算成页号（前面的文件夹格子没有缩略图）
    int last = (lastRow + 1) * cols - e;
    if (first < 0) first = 0;
    if (last > (int)g.pages.size()) last = (int)g.pages.size();
    if (last < first) last = first;
    std::unique_lock<std::mutex> lk(g.m);
    g.visThumbFirst = first;
    g.visThumbLast = last;
    if ((int)g.pendThumb.size() != (int)g.pages.size())
        g.pendThumb.assign(g.pages.size(), 0);
    for (int i = first; i < last; i++) {
        Page& p = g.pages[i];
        // 尺寸还没探出方向前先别解：这时表里 orientation 还是默认 1，
        // 解出来是躺倒的图，之后还要重解一遍（缓存键也会带着错的 e1）
        if (p.natW <= 0 && p.natH <= 0) continue;
        int wantOrient = g.autoExif ? p.orientation : 1;
        bool stale = p.thumb.hbm && p.thumbOrient != wantOrient;   // 方向变了（EXIF 探测刚回来 / 开关切换）
        if (stale) { p.thumb.Free(); p.thumbFailed = false; }
        if (p.thumb.hbm || p.thumbFailed) continue;
        if (g.pendThumb[i]) continue;
        g.pendThumb[i] = 2;
        Job jb = { i, 1, ThumbTargetW(p), g.gen, -1 };
        g.q.push_back(jb);
    }
    g.cv.notify_all();
}

// 兜底自愈：顶部这一页还没解出来，队列里却没有它的任务（标志位卡住 / 任务被丢弃）
// 就清掉卡住的标志重投一遍。正常流程走不到这里，走到会往 log 记一行。
static void HealCurrentPage() {
    if (!PanesShown() || g.pages.empty()) return;
    int idx = TopPageIndex();
    if (idx < 0 || idx >= (int)g.pages.size()) return;
    bool queued = false, stuck = false;
    {
        std::unique_lock<std::mutex> lk(g.m);
        Page& p = g.pages[idx];
        int want = p.dispW < 16 ? 16 : p.dispW;
        if (PageReady(p, want) || p.failed) return;
        for (size_t k = 0; k < g.q.size(); k++)
            if (g.q[k].kind == 0 && g.q[k].idx == idx) { queued = true; break; }
        bool pend = idx < (int)g.pendPage.size() && g.pendPage[idx] != 0;
        bool bandPend = false;
        for (size_t b = 0; b < p.bandPend.size(); b++) if (p.bandPend[b]) bandPend = true;
        if ((pend || bandPend) && !queued) {
            if (idx < (int)g.pendPage.size()) g.pendPage[idx] = 0;
            for (size_t b = 0; b < p.bandPend.size(); b++) p.bandPend[b] = 0;
            stuck = true;
        }
    }
    if (queued) return;
    LogL(stuck ? L"heal page: stuck flag idx=" + std::to_wstring(idx)
              : L"heal page: requeue idx=" + std::to_wstring(idx));
    SyncVisible();
}

// ---------------------------------------------------------------- 自带 GIF 逐帧解码
// 系统 WIC 把 gif 帧切成"局部小矩形"，偏移藏在 /imgdesc 里（无名项、取不出来），
// 靠它合帧必然错位。所以自己按 GIF89a 解：LZW 展开索引 + 按 disposal 合成到整块画布。
struct GifAnim {
    std::vector<unsigned char> data;
    size_t pos;
    size_t afterHeader;
    int W, H;
    int gplCount;                    // 全局调色板颜色数（0 = 没有）
    unsigned char gpl[768];
    std::vector<unsigned char> canvas;   // BGRA，整幅画布
    std::vector<unsigned char> snap;     // disposal=3 用的备份
    int pendDisposal;
    int pendL, pendT, pendR, pendB;
    bool hasPend;
    bool eof;
    int delayMs;
    GifAnim() : pos(0), afterHeader(0), W(0), H(0), gplCount(0), pendDisposal(0),
                pendL(0), pendT(0), pendR(0), pendB(0), hasPend(false), eof(false), delayMs(100) {}
};

static bool GifSkipSubBlocks(GifAnim& a) {
    while (a.pos < a.data.size()) {
        unsigned char n = a.data[a.pos++];
        if (!n) return true;
        a.pos += n;
    }
    a.eof = true;
    return false;
}

static bool GifCollectSubBlocks(GifAnim& a, std::vector<unsigned char>& out) {
    out.clear();
    while (a.pos < a.data.size()) {
        unsigned char n = a.data[a.pos++];
        if (!n) return true;
        if (a.pos + n > a.data.size()) break;
        out.insert(out.end(), a.data.begin() + a.pos, a.data.begin() + a.pos + n);
        a.pos += n;
    }
    a.eof = true;
    return false;
}

// 标准 GIF LZW 展开；npix = 本帧像素数（宽 × 高）
static bool GifLzw(const unsigned char* src, size_t n, int minCode, int npix, std::vector<unsigned char>& out) {
    if (!src || npix <= 0 || minCode < 2 || minCode > 11) return false;
    out.assign((size_t)npix, 0);
    int clear = 1 << minCode;
    int eoi = clear + 1;
    int codeSize = minCode + 1;
    int next = eoi + 1;
    std::vector<int> prefix(4096, -1), suffix(4096, 0);
    std::vector<unsigned char> stack(4096, 0);
    for (int i = 0; i < clear && i < 4096; i++) suffix[i] = (unsigned char)i;

    size_t bitPos = 0;
    int written = 0;
    int old = -1;
    unsigned char first = 0;
    bool haveOld = false;
    while (written < npix) {
        int code = 0;
        bool gotBit = false;
        for (int b = 0; b < codeSize; b++) {
            size_t byte = (bitPos + (size_t)b) >> 3;
            if (byte >= n) { gotBit = false; break; }
            if ((src[byte] >> ((bitPos + (size_t)b) & 7)) & 1) code |= (1 << b);
            gotBit = true;
        }
        if (!gotBit) break;
        bitPos += (size_t)codeSize;
        if (code == clear) {
            codeSize = minCode + 1;
            next = eoi + 1;
            old = -1;
            haveOld = false;
            continue;
        }
        if (code == eoi) break;
        int sp = 0, c = 0;
        unsigned char firstOfCode = 0;
        if (!haveOld) {
            if (code >= clear || code >= 4096) break;
            out[written++] = suffix[code];
            first = suffix[code];
            old = code;
            haveOld = true;
            continue;
        }
        if (code < next) {
            c = code;
        } else {
            stack[sp++] = first;
            c = old;
        }
        while (c >= clear && sp < 4095) {
            if (c >= next) { sp = -1; break; }
            stack[sp++] = suffix[c];
            c = prefix[c];
        }
        if (sp < 0) break;
        if (c >= 0 && c < 4096) stack[sp++] = suffix[c];
        firstOfCode = stack[sp - 1];
        for (int k = sp - 1; k >= 0 && written < npix; k--) out[written++] = stack[k];
        if (next < 4096) {
            prefix[next] = old;
            suffix[next] = firstOfCode;
            next++;
            if (next == (1 << codeSize) && codeSize < 12) codeSize++;
        }
        first = firstOfCode;
        old = code;
    }
    return written > 0;
}

static bool GifAnimLoad(GifAnim& a, std::vector<unsigned char>& bytes) {
    a.data.swap(bytes);
    a.pos = 0;
    a.eof = false;
    a.hasPend = false;
    a.pendDisposal = 0;
    a.delayMs = 100;
    a.snap.clear();
    if (a.data.size() < 14) return false;
    if (a.data[0] != 'G' || a.data[1] != 'I' || a.data[2] != 'F') return false;
    a.W = a.data[6] | (a.data[7] << 8);
    a.H = a.data[8] | (a.data[9] << 8);
    int packed = a.data[10];
    a.gplCount = (packed & 0x80) ? (1 << ((packed & 7) + 1)) : 0;
    a.pos = 13;
    if (a.gplCount > 0) {
        size_t need = (size_t)a.gplCount * 3;
        if (a.pos + need > a.data.size()) return false;
        memcpy(a.gpl, &a.data[a.pos], need);
        a.pos += need;
    }
    if (a.W <= 0 || a.H <= 0 || a.W > 20000 || a.H > 20000) return false;
    a.afterHeader = a.pos;
    a.canvas.assign((size_t)a.W * a.H * 4, 0);
    return true;
}

static void GifAnimRewind(GifAnim& a) {
    a.pos = a.afterHeader;
    a.eof = false;
    a.hasPend = false;
    a.pendDisposal = 0;
    a.delayMs = 100;
    a.snap.clear();
    std::fill(a.canvas.begin(), a.canvas.end(), (unsigned char)0);
}

static bool GifAnimDrawFrame(GifAnim& a, int gceDelay, int gceTrans, int gceDisposal, bool hasGce) {
    if (a.pos + 9 > a.data.size()) return false;
    int left = a.data[a.pos] | (a.data[a.pos + 1] << 8);
    int top = a.data[a.pos + 2] | (a.data[a.pos + 3] << 8);
    int fw = a.data[a.pos + 4] | (a.data[a.pos + 5] << 8);
    int fh = a.data[a.pos + 6] | (a.data[a.pos + 7] << 8);
    int packed = a.data[a.pos + 8];
    a.pos += 9;
    unsigned char lct[768];
    int lctCount = 0;
    if (packed & 0x80) {
        lctCount = 1 << ((packed & 7) + 1);
        if (a.pos + (size_t)lctCount * 3 > a.data.size()) return false;
        memcpy(lct, &a.data[a.pos], (size_t)lctCount * 3);
        a.pos += (size_t)lctCount * 3;
    }
    bool interlace = (packed & 0x40) != 0;
    if (fw <= 0 || fh <= 0 || a.pos >= a.data.size()) return false;
    int minCode = a.data[a.pos++];
    std::vector<unsigned char> comp;
    if (!GifCollectSubBlocks(a, comp)) return false;
    std::vector<unsigned char> idx((size_t)fw * fh, 0);
    if (!GifLzw(comp.data(), comp.size(), minCode, fw * fh, idx)) return false;

    // 上一帧的 disposal 在新帧画上去之前生效
    if (a.hasPend) {
        if (a.pendDisposal == 2) {
            for (int y = a.pendT; y < a.pendB; y++) {
                if (y < 0 || y >= a.H) continue;
                unsigned char* row = &a.canvas[(size_t)y * a.W * 4];
                int x0 = a.pendL < 0 ? 0 : a.pendL;
                int x1 = a.pendR > a.W ? a.W : a.pendR;
                if (x1 > x0) memset(row + (size_t)x0 * 4, 0, (size_t)(x1 - x0) * 4);
            }
        } else if (a.pendDisposal == 3 && a.snap.size() == a.canvas.size()) {
            a.canvas = a.snap;
        }
        a.hasPend = false;
    }
    if (gceDisposal == 3) a.snap = a.canvas;

    const unsigned char* pal = (lctCount > 0) ? lct : a.gpl;
    int palCount = (lctCount > 0) ? lctCount : a.gplCount;

    std::vector<int> order;
    order.reserve((size_t)fh);
    if (interlace) {
        static const int start[4] = { 0, 4, 2, 1 };
        static const int step[4] = { 8, 8, 4, 2 };
        for (int p = 0; p < 4; p++)
            for (int y = start[p]; y < fh; y += step[p]) order.push_back(y);
    } else {
        for (int y = 0; y < fh; y++) order.push_back(y);
    }

    int x0 = left < 0 ? 0 : left;
    int y0 = top < 0 ? 0 : top;
    int x1 = left + fw > a.W ? a.W : left + fw;
    int y1 = top + fh > a.H ? a.H : top + fh;
    for (size_t k = 0; k < order.size(); k++) {
        int dy = top + order[k];
        if (dy < y0 || dy >= y1) continue;
        const unsigned char* src = &idx[(size_t)order[k] * fw];
        unsigned char* dst = &a.canvas[(size_t)dy * a.W * 4];
        for (int x = x0; x < x1; x++) {
            int sx = x - left;
            int ci = src[sx];
            if (hasGce && ci == gceTrans) continue;      // 透明像素保持底下的内容
            if (ci >= palCount) ci = 0;
            unsigned char* d = dst + (size_t)x * 4;
            d[0] = pal[ci * 3 + 2];   // B
            d[1] = pal[ci * 3 + 1];   // G
            d[2] = pal[ci * 3 + 0];   // R
            d[3] = 255;
        }
    }

    a.pendL = x0; a.pendT = y0; a.pendR = x1; a.pendB = y1;
    a.pendDisposal = gceDisposal;
    a.hasPend = true;
    a.delayMs = (gceDelay > 0) ? gceDelay * 10 : 100;
    if (a.delayMs < 20) a.delayMs = 20;
    return true;
}

// 解下一帧；返回 false 表示这轮放完了（调用方自行 rewind）
static bool GifAnimNext(GifAnim& a) {
    if (a.canvas.empty()) return false;
    int gceDelay = 0, gceTrans = -1, gceDisposal = 0;
    bool hasGce = false;
    while (a.pos < a.data.size()) {
        unsigned char b = a.data[a.pos++];
        if (b == 0x21) {
            if (a.pos >= a.data.size()) break;
            unsigned char label = a.data[a.pos++];
            if (label == 0xF9) {
                if (a.pos >= a.data.size()) break;
                unsigned char n = a.data[a.pos++];
                if (n >= 4 && a.pos + 4 <= a.data.size()) {
                    unsigned char p = a.data[a.pos];
                    gceDelay = a.data[a.pos + 1] | (a.data[a.pos + 2] << 8);
                    gceTrans = a.data[a.pos + 3];
                    gceDisposal = (p >> 2) & 7;
                    hasGce = (p & 1) != 0;
                }
                a.pos += n;
                GifSkipSubBlocks(a);
            } else {
                GifSkipSubBlocks(a);
            }
            continue;
        }
        if (b == 0x2C) return GifAnimDrawFrame(a, gceDelay, gceTrans, gceDisposal, hasGce);
        if (b == 0x3B) { a.eof = true; return false; }
    }
    a.eof = true;
    return false;
}

// 画布是 BGRA，透明处按白底合成：StretchDIBits 不认 alpha，直接画会出黑块
static void GifFlattenWhite(const GifAnim& a, std::vector<unsigned char>& out) {
    int W = a.W, H = a.H;
    out.assign((size_t)W * H * 4, 0);
    const unsigned char* s = a.canvas.data();
    unsigned char* d = out.data();
    for (size_t i = 0, n = (size_t)W * H; i < n; i++) {
        int al = s[i * 4 + 3];
        unsigned char* o = d + i * 4;
        if (al >= 255) {
            o[0] = s[i * 4 + 0]; o[1] = s[i * 4 + 1]; o[2] = s[i * 4 + 2];
        } else {
            int inv = 255 - al;
            o[0] = (unsigned char)((s[i * 4 + 0] * al + 255 * inv) / 255);
            o[1] = (unsigned char)((s[i * 4 + 1] * al + 255 * inv) / 255);
            o[2] = (unsigned char)((s[i * 4 + 2] * al + 255 * inv) / 255);
        }
        o[3] = 255;
    }
}

static bool GifDecodeBitmap(const std::vector<unsigned char>& data, Com<IWICBitmap>& bmp) {
    if (!g_wic || data.empty()) return false;
    GifAnim a;
    std::vector<unsigned char> copy = data;
    if (!GifAnimLoad(a, copy)) return false;
    if (!GifAnimNext(a)) return false;
    std::vector<unsigned char> flat;
    GifFlattenWhite(a, flat);
    if (getenv("READER_LOG")) {
        size_t vis = 0;
        for (size_t i = 0; i < (size_t)a.W * a.H; i++) if (a.canvas[i * 4 + 3]) vis++;
    }
    return SUCCEEDED(g_wic->CreateBitmapFromMemory((UINT)a.W, (UINT)a.H, GUID_WICPixelFormat32bppBGRA,
                                                   (UINT)(a.W * 4),
                                                   (UINT)((size_t)a.W * a.H * 4), flat.data(), &bmp));
}

// ---------------------------------------------------------------- 动画 webp 播放
// 只播"当前视野最上面那页"的动画：滚走/换页会自动换目标，碰到非动画就停。
struct AnimPlayer {
    int pageIdx;
    std::vector<unsigned char> data;
    WebPAnimDecoder* dec;
    Dib frame;
    int targetW;
    int lastTs;
    DWORD nextTick;
    int failIdx;    // 已判定"不是动图"的页，别反复探测
    AnimPlayer() : pageIdx(-1), dec(nullptr), targetW(0), lastTs(0), nextTick(0), failIdx(-99) {}
};
static AnimPlayer g_anim;

static void AnimClose() {
    if (g_anim.dec) { WebPAnimDecoderDelete(g_anim.dec); g_anim.dec = nullptr; }
    g_anim.data.clear();
    g_anim.frame.Free();
    g_anim.pageIdx = -1;
    g_anim.targetW = 0;
    g_anim.lastTs = 0;
    g_anim.nextTick = 0;
}

static bool AnimGrab(int idx) {
    if (idx < 0 || idx >= (int)g.pages.size()) return false;
    Page& p = g.pages[idx];
    if (!IsWebpPage(p) || p.bandCount > 0) return false;
    std::vector<unsigned char> data;
    if (!PageImageBytes(p, data)) return false;
    WebPData d;
    d.bytes = data.data();
    d.size = data.size();
    WebPAnimDecoderOptions opt;
    WebPAnimDecoderOptionsInit(&opt);
    opt.color_mode = MODE_BGRA;
    opt.use_threads = 0;
    WebPAnimDecoder* dec = WebPAnimDecoderNew(&d, &opt);
    if (!dec) return false;
    WebPAnimInfo info;
    ZeroMemory(&info, sizeof(info));
    if (!WebPAnimDecoderGetInfo(dec, &info) || info.frame_count <= 1 ||
        info.canvas_width <= 0 || info.canvas_height <= 0) {
        WebPAnimDecoderDelete(dec);   // 只有一帧，当静态图处理
        return false;
    }
    AnimClose();
    g_anim.pageIdx = idx;
    g_anim.dec = dec;
    g_anim.data.swap(data);
    g_anim.targetW = p.dispW > 16 ? p.dispW : 16;
    g_anim.lastTs = 0;
    g_anim.nextTick = 0;
    return true;
}

// 取下 1 帧画进 g_anim.frame，返回这帧该显示多久（毫秒），0 = 失败
static int AnimNextFrame() {
    if (!g_anim.dec || g_anim.pageIdx < 0 || g_anim.pageIdx >= (int)g.pages.size()) return 0;
    if (!WebPAnimDecoderHasMoreFrames(g_anim.dec)) WebPAnimDecoderReset(g_anim.dec);
    unsigned char* buf = nullptr;
    int ts = 0;
    if (!WebPAnimDecoderGetNext(g_anim.dec, &buf, &ts) || !buf) return 0;
    WebPAnimInfo info;
    ZeroMemory(&info, sizeof(info));
    if (!WebPAnimDecoderGetInfo(g_anim.dec, &info)) return 0;
    Com<IWICBitmap> bmp;
    if (!g_wic || FAILED(g_wic->CreateBitmapFromMemory(
                     (UINT)info.canvas_width, (UINT)info.canvas_height, GUID_WICPixelFormat32bppBGRA,
                     (UINT)(info.canvas_width * 4),
                     (UINT)((size_t)info.canvas_width * info.canvas_height * 4), buf, &bmp)))
        return 0;
    Page& p = g.pages[g_anim.pageIdx];
    Dib out;
    if (!DecodeFrameEx(bmp.p, g_anim.targetW, p.orientation, p.rot, -1, 0, 0, out)) return 0;
    g_anim.frame.Free();
    g_anim.frame = out;
    int delay = (g_anim.lastTs > 0 && ts > g_anim.lastTs) ? (ts - g_anim.lastTs) : 100;
    g_anim.lastTs = ts;
    if (delay < 30) delay = 30;
    if (delay > 1000) delay = 1000;
    return delay;
}

static void AnimTick() {
    if (!g.hwnd || !IsWindowVisible(g.hwnd)) return;
    if (g.pages.empty()) { if (g_anim.dec) AnimClose(); return; }
    int idx = CenterPageIndex();      // 以画面中线为准，动图不用等滚到上沿才开始读
    if (idx != g_anim.pageIdx) {
        if (idx == g_anim.failIdx) return;
        if (!AnimGrab(idx)) { if (g_anim.dec) AnimClose(); g_anim.failIdx = idx; return; }
        g_anim.failIdx = -99;
        LogL(L"anim grab page=" + std::to_wstring(idx) + L" scroll=" + std::to_wstring(g.scroll) +
             L" top=" + std::to_wstring(TopPageIndex()));
        int d0 = AnimNextFrame();
        if (!d0) { AnimClose(); return; }
        g_anim.nextTick = GetTickCount() + (DWORD)d0;
        InvalidateRect(g.hwnd, nullptr, FALSE);
        return;
    }
    if (!g_anim.dec) return;
    if (GetTickCount() < g_anim.nextTick) return;
    int d = AnimNextFrame();
    if (!d) { AnimClose(); return; }
    g_anim.nextTick = GetTickCount() + (DWORD)d;
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

// ---------------------------------------------------------------- gif 播放
// 视野里的 gif 页一起动（最多 4 页），滚走的自动收掉。自己合成帧，不依赖 WIC 的 gif 帧。
struct GifPlay {
    GifAnim gif;
    Dib cur;
    DWORD nextTick;
    GifPlay() : nextTick(0) {}
};
static std::map<int, GifPlay*> g_gifs;
static std::set<int> g_gifFail;      // 读过但不是动图（单帧 gif）或读不出来的页，别每 40ms 重读

static bool IsGifPage(const Page& p) {
    if (LowerExt(p.name) == L"gif" || LowerExt(p.fsPath) == L"gif" || LowerExt(p.fmt) == L"gif") return true;
    return false;
}

static bool GifBuildDib(int idx, GifPlay& pl) {
    if (idx < 0 || idx >= (int)g.pages.size() || !g_wic) return false;
    Page& p = g.pages[idx];
    int W = pl.gif.W, H = pl.gif.H;
    if (W <= 0 || H <= 0) return false;
    int tw = p.dispW > 16 ? p.dispW : 16;
    // 画布是 BGRA，透明处先按白底合成：StretchDIBits 不认 alpha，直接画会出黑块
    std::vector<unsigned char> flat;
    GifFlattenWhite(pl.gif, flat);
    Com<IWICBitmap> bmp;
    if (FAILED(g_wic->CreateBitmapFromMemory((UINT)W, (UINT)H, GUID_WICPixelFormat32bppBGRA,
                                             (UINT)(W * 4),
                                             (UINT)((size_t)W * H * 4), flat.data(), &bmp)))
        return false;
    Dib out;
    if (!DecodeFrameEx(bmp.p, tw, p.orientation, p.rot, -1, 0, 0, out)) return false;
    pl.cur.Free();
    pl.cur = out;
    return true;
}

static GifPlay* GifPlayOpen(int idx) {
    Page& p = g.pages[idx];
    if (p.bandCount > 0) return nullptr;
    std::vector<unsigned char> bytes;
    if (!PageImageBytes(p, bytes)) { LogL(L"gif open fail: read " + std::to_wstring(idx)); return nullptr; }
    GifPlay* pl = new GifPlay();
    if (!GifAnimLoad(pl->gif, bytes)) { delete pl; LogL(L"gif open fail: parse " + std::to_wstring(idx)); return nullptr; }
    if (!GifAnimNext(pl->gif)) { delete pl; LogL(L"gif open fail: frame1 " + std::to_wstring(idx)); return nullptr; }
    // 解到第 2 帧才算动图；单帧 gif 就让它继续走静态那套
    if (!GifAnimNext(pl->gif)) { delete pl; return nullptr; }
    if (!GifBuildDib(idx, *pl)) { delete pl; LogL(L"gif open fail: dib " + std::to_wstring(idx)); return nullptr; }
    pl->nextTick = GetTickCount() + (DWORD)pl->gif.delayMs;
    return pl;
}

static void GifCloseAll() {
    for (std::map<int, GifPlay*>::iterator it = g_gifs.begin(); it != g_gifs.end(); ++it) {
        it->second->cur.Free();
        delete it->second;
    }
    g_gifs.clear();
}

static void InvalidatePageRect(int idx) {
    if (!g.hwnd || idx < 0 || idx >= (int)g.pages.size()) return;
    Page& p = g.pages[idx];
    int paneX = AreaX(), paneW = AreaW();
    int y = p.y - g.scroll;
    int ax = paneX + (paneW - p.dispW) / 2;
    if (ax < paneX) ax = paneX;
    RECT r = { ax, y, ax + p.dispW, y + p.dispH };
    InvalidateRect(g.hwnd, &r, FALSE);
}

static bool GifPageVisible(int i) {
    if (i < 0 || i >= (int)g.pages.size()) return false;
    Page& p = g.pages[i];
    int top = g.scroll, bottom = g.scroll + PageAreaH();
    if (p.y < bottom && p.y + p.dispH > top) return true;
    if (g.viewMode) {   // 三栏模式下缩略图格子里露出来的也算「看得见」
        int cellH = ThumbCellH() > 0 ? ThumbCellH() : 1;
        int cols = ThumbCols() > 0 ? ThumbCols() : 1;
        int gridH = PageAreaH() - ThumbBackH();
        if (gridH < 1) gridH = 1;
        int r0 = g.thumbScroll / cellH;
        int r1 = (g.thumbScroll + gridH) / cellH + 1;
        int row = (i + ExtraCount()) / cols;
        if (row >= r0 && row <= r1) return true;
    }
    return false;
}

static void GifTick() {
    if (!g.hwnd || !IsWindowVisible(g.hwnd)) return;
    if (g.pages.empty()) { if (!g_gifs.empty()) GifCloseAll(); return; }
    DWORD now = GetTickCount();

    // 1) 看得见的 gif 页开播（缩略图格子露出来的也算）
    for (size_t i = 0; i < g.pages.size() && g_gifs.size() < 6; i++) {
        Page& p = g.pages[i];
        if (!GifPageVisible((int)i)) continue;
        if (!IsGifPage(p) || p.bandCount > 0) continue;
        if (g_gifs.count((int)i) || g_gifFail.count((int)i)) continue;
        GifPlay* pl = GifPlayOpen((int)i);
        if (pl) {
            g_gifs[(int)i] = pl;
        } else {
            g_gifFail.insert((int)i);
        }
    }

    // 2) 到点的播放器推下一帧；滚出视野的收掉
    std::vector<int> drop;
    for (std::map<int, GifPlay*>::iterator it = g_gifs.begin(); it != g_gifs.end(); ++it) {
        int idx = it->first;
        GifPlay* pl = it->second;
        if (!IsGifPage(g.pages[idx]) || !GifPageVisible(idx)) { drop.push_back(idx); continue; }
        if ((long long)(now - pl->nextTick) < 0) continue;
        if (!GifAnimNext(pl->gif)) {
            GifAnimRewind(pl->gif);        // 放完一轮，从头再来
            if (!GifAnimNext(pl->gif)) { drop.push_back(idx); continue; }
        }
        if (GifBuildDib(idx, *pl)) {
            pl->nextTick = now + (DWORD)pl->gif.delayMs;
            if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
        } else {
            drop.push_back(idx);
        }
    }
    for (size_t k = 0; k < drop.size(); k++) {
        std::map<int, GifPlay*>::iterator it = g_gifs.find(drop[k]);
        if (it == g_gifs.end()) continue;
        it->second->cur.Free();
        delete it->second;
        g_gifs.erase(it);
    }
}

static void Evict() {
    long long budget = (long long)g.cacheMB * 1000 * 1000;   // 上限可调：ini [app] cachemb，默认 800MB
    long long used = 0;
    int top = g.scroll, bottom = g.scroll + PageAreaH();
    for (size_t i = 0; i < g.pages.size(); i++) {
        used += g.pages[i].dib.Bytes();
        for (size_t b = 0; b < g.pages[i].bands.size(); b++) used += g.pages[i].bands[b].Bytes();
    }
    if (used <= budget) return;
    std::unique_lock<std::mutex> lk(g.m);
    for (size_t i = 0; i < g.pages.size() && used > budget / 2; i++) {
        Page& p = g.pages[i];
        if (p.y < bottom && p.y + p.dispH > top) continue;
        if (p.dib.hbm || !p.bands.empty()) {
            used -= p.dib.Bytes();
            p.dib.Free();
            for (size_t b = 0; b < p.bands.size(); b++) used -= p.bands[b].Bytes();
            FreePageBands(p);
            p.decodedW = 0;
        }
    }
}

// ---------------------------------------------------------------- 目录 / zip 加载
static bool PageLess(const std::wstring& a, const std::wstring& b) {
    bool fa = IsFinalName(a), fb = IsFinalName(b);
    if (fa != fb) return !fa;
    return NaturalCmp(a, b) < 0;
}

// 统一排序：名字 / 修改时间，各自可升可降（g.sortMode：0 名字升 1 名字降 2 时间升 3 时间降）
static bool NameLessMode(const std::wstring& a, unsigned long long at,
                         const std::wstring& b, unsigned long long bt) {
    int mode = g.sortMode;
    if (mode == 4) mode = 0;      // 「按标记状态」只给文件夹格子分组用，图片 / 压缩包一律按名字升序
    if (mode == 0 || mode == 1) {
        bool fa = IsFinalName(a), fb = IsFinalName(b);
        if (fa != fb) return !fa;                 // 「最终话」这类永远压到最后
        bool r = NaturalCmp(a, b) < 0;
        return (mode == 0) ? r : !r;
    }
    if (at != bt) return (mode == 2) ? (at < bt) : (at > bt);
    return NaturalCmp(a, b) < 0;                  // 修改时间相同就按名字定序，保证稳定
}

// 打开一本新的书（文件夹 / 压缩包）时，排序统一回落到「文件名升序」：
// 时间排序只是当次用的，换一本就回到名字序，新打开的缩略图永远从 p01 / 0001 开头；
// 已经手动选了名字降序的保持降序，不打断。
static void NormalizeSortOnOpen() {
    if (g.sortMode == 2 || g.sortMode == 3) g.sortMode = 0;
}

// 每个文件夹「离开时」用的排序记下来，回到上一层时照原样还回去：
// 上层按修改时间排的，进子文件夹看了几张纯图（自动变文件名序），返回来还是修改时间序。
static std::map<std::wstring, int> g_dirSort;

static std::wstring DirSortKey(const std::wstring& d) {
    std::wstring k = d;
    while (!k.empty() && (k.back() == L'\\' || k.back() == L'/')) k.pop_back();
    for (size_t i = 0; i < k.size(); i++) k[i] = towlower(k[i]);
    return k;
}

static void DirSortRemember(const std::wstring& dir, int mode) {
    if (dir.empty()) return;
    g_dirSort[DirSortKey(dir)] = mode;
}

// 没记过返回 -1（调用方就沿用当前排序）
static int DirSortRecall(const std::wstring& dir) {
    std::map<std::wstring, int>::const_iterator it = g_dirSort.find(DirSortKey(dir));
    return (it == g_dirSort.end()) ? -1 : it->second;
}

// 这次扫描是不是「还是当前这本」（换排序、刷新都会重扫同一个目录 / 包）。
// 是的话不能动排序 —— 否则刚点「修改时间降序」就被打回名字序，永远排不出时间序。
static bool ReopeningSameBook(int kind, const std::wstring& p) {
    if (g.sources.empty() || g.curSrc < 0 || g.curSrc >= (int)g.sources.size()) return false;
    const Source& s = g.sources[g.curSrc];
    if (s.kind != kind) return false;
    std::wstring a = (kind == 0) ? s.path : s.path;
    std::wstring b = p;
    while (!a.empty() && (a.back() == L'\\' || a.back() == L'/')) a.pop_back();
    while (!b.empty() && (b.back() == L'\\' || b.back() == L'/')) b.pop_back();
    if (a.empty() || b.empty()) return false;
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

// 枚举目录内容时要不要跳过这一项：默认跳过「点开头」和带隐藏属性的，
// 勾了「显示隐藏文件」就一律列出来
static bool SkipHiddenEntry(const WIN32_FIND_DATAW& fd) {
    if (g.showHidden) return false;
    if (fd.cFileName[0] == L'.') return true;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) return true;
    return false;
}

// 这一层里还有没有子文件夹 / 压缩包。有 = 「还有下一层」的那种目录，进去时排序保持不动；
// 没有 = 纯图片的一层，进去就按文件名排。找到第一个就停，几千个文件也不慢。
static bool HasChildEntries(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    do {
        if (fd.cFileName[0] == L'.' && fd.cFileName[1] == 0) continue;
        if (SkipHiddenEntry(fd)) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { found = true; break; }
        if (IsArchiveName(fd.cFileName)) { found = true; break; }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

// 这次扫描是不是「从子目录点返回上级回到父目录」。返回上级只是往上看一层，
// 不算打开新书，排序得原样留着（不然刚按修改时间排好，往上翻一层就全乱回文件名序）。
static bool GoingUpToParent(const std::wstring& newDir) {
    if (g.sources.empty() || g.curSrc < 0 || g.curSrc >= (int)g.sources.size()) return false;
    std::wstring par = ParentOfDir(g.sources[g.curSrc].path);
    std::wstring b = newDir;
    while (!par.empty() && (par.back() == L'\\' || par.back() == L'/')) par.pop_back();
    while (!b.empty() && (b.back() == L'\\' || b.back() == L'/')) b.pop_back();
    if (par.empty() || b.empty()) return false;
    return _wcsicmp(par.c_str(), b.c_str()) == 0;
}

// 只列图片文件名（按当前排序规则），不取大小，纯字符串活儿，几千个文件也很快
static bool ListImageNames(const std::wstring& dir, std::vector<std::wstring>& names) {
    names.clear();
    struct Ent { std::wstring n; unsigned long long t; };
    std::vector<Ent> ents;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (SkipHiddenEntry(fd)) continue;
        if (!IsImage(fd.cFileName)) continue;
        Ent e;
        e.n = fd.cFileName;
        e.t = ((unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
        ents.push_back(e);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(ents.begin(), ents.end(), [](const Ent& a, const Ent& b) {
        return NameLessMode(a.n, a.t, b.n, b.t);
    });
    names.reserve(ents.size());
    for (size_t i = 0; i < ents.size(); i++) names.push_back(ents[i].n);
    return true;
}

// 网格格子用的统一大图标：文件夹一律用系统的标准文件夹图标，压缩包用「打包夹」
// （不用逐个目录向 shell 取，漫画目录里常见 desktop.ini 指到不存在的图标，取出来是个红感叹号）
static HICON BigStockHIcon(SHSTOCKICONID id) {
    SHSTOCKICONINFO sii;
    ZeroMemory(&sii, sizeof(sii));
    sii.cbSize = sizeof(sii);
    if (SUCCEEDED(SHGetStockIconInfo(id, SHGSI_ICON | SHGSI_LARGEICON, &sii))) return sii.hIcon;
    return nullptr;
}
static HICON BigFolderHIcon() {
    static HICON h = BigStockHIcon(SIID_FOLDER);
    return h;
}
static HICON BigArcHIcon() {
    static HICON h = BigStockHIcon(SIID_STUFFEDFOLDER);
    return h;
}

// 读桌面 ini：返回文件里的 "键=值" 文本（找不到给空串）。desktop.ini 可能是 ANSI、
// UTF-8 或 UTF-16LE，这里手动解析，避免 GetPrivateProfileStringW 对编码挑食。
static std::wstring DesktopIniValue(const std::wstring& iniPath, const std::wstring& key) {
    std::ifstream f(iniPath.c_str(), std::ios::binary);
    if (!f) return std::wstring();
    std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (raw.size() < 4) return std::wstring();
    std::wstring text;
    if (raw[0] == '\xFF' && raw[1] == '\xFE') {                 // UTF-16LE
        const wchar_t* p = (const wchar_t*)(raw.data() + 2);
        text.assign(p, (raw.size() - 2) / 2);
    } else {
        int n = MultiByteToWideChar(CP_UTF8, 0, raw.data(), (int)raw.size(), nullptr, 0);
        if (n > 0) {
            text.resize(n);
            MultiByteToWideChar(CP_UTF8, 0, raw.data(), (int)raw.size(), &text[0], n);
            // UTF-8 解出乱码时（含大量 \xEF\xBF\xBD）退回 ANSI
            if (text.find(L'\xFFFD') != std::wstring::npos) {
                n = MultiByteToWideChar(CP_ACP, 0, raw.data(), (int)raw.size(), nullptr, 0);
                text.resize(n);
                MultiByteToWideChar(CP_ACP, 0, raw.data(), (int)raw.size(), &text[0], n);
            }
        }
    }
    size_t pos = 0;
    while (pos < text.size()) {
        size_t e = text.find_first_of(L"\r\n", pos);
        if (e == std::wstring::npos) e = text.size();
        std::wstring line = text.substr(pos, e - pos);
        pos = e + 1;
        size_t eq = line.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring k = line.substr(0, eq);
        size_t b = k.find_first_not_of(L" \t");
        size_t e2 = k.find_last_not_of(L" \t");
        if (b == std::wstring::npos) continue;
        k = k.substr(b, e2 - b + 1);
        if (_wcsicmp(k.c_str(), key.c_str()) != 0) continue;
        std::wstring v = line.substr(eq + 1);
        b = v.find_first_not_of(L" \t");
        e2 = v.find_last_not_of(L" \t");
        if (b == std::wstring::npos) return std::wstring();
        return v.substr(b, e2 - b + 1);
    }
    return std::wstring();
}

// 目录自带图标：解析 desktop.ini 的 IconResource（或旧式 IconFile + IconIndex），
// 取出图标；解析不出来返回 nullptr，调用方退回系统文件夹图标。
static HICON FolderCustomIcon(const std::wstring& dir) {
    static std::map<std::wstring, HICON> cache;
    std::map<std::wstring, HICON>::iterator it = cache.find(dir);
    if (it != cache.end()) return it->second;

    HICON result = nullptr;
    std::wstring ini = Join(dir, L"desktop.ini");
    if (GetFileAttributesW(ini.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::wstring res = DesktopIniValue(ini, L"IconResource");
        std::wstring file, idxText;
        if (!res.empty()) {
            size_t comma = res.rfind(L',');
            if (comma != std::wstring::npos) {
                std::wstring tail = res.substr(comma + 1);
                bool numeric = !tail.empty();
                for (size_t i = 0; i < tail.size(); i++) {
                    if (!iswdigit(tail[i]) && !(i == 0 && tail[i] == L'-')) { numeric = false; break; }
                }
                if (numeric) { file = res.substr(0, comma); idxText = tail; }
            }
            if (file.empty()) file = res;
        } else {
            file = DesktopIniValue(ini, L"IconFile");
            idxText = DesktopIniValue(ini, L"IconIndex");
        }
        if (!file.empty()) {
            wchar_t expanded[MAX_PATH * 2];
            if (ExpandEnvironmentStringsW(file.c_str(), expanded, MAX_PATH * 2) > 0)
                file = expanded;
            // 相对路径按 desktop.ini 所在目录解析
            if (file.size() > 1 && file[0] != L'\\' && file[1] != L':')
                file = Join(dir, file.c_str());
            int idx = 0;
            if (!idxText.empty()) idx = _wtoi(idxText.c_str());
            HICON big = nullptr, small = nullptr;
            if (SUCCEEDED(SHDefExtractIconW(file.c_str(), idx, 0, &big, &small, 48)) && big) {
                result = big;
                if (small) DestroyIcon(small);
            } else if (GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES) {
                // 不是图标资源但文件存在（少见）：按普通图片当图标画不出来，就放弃
            }
        }
    }
    cache[dir] = result;
    return result;
}

// 网格里文件夹/压缩包格子用的图标：直接向 shell 要一张大图标（自带透明，画的时候不用愁黑底）
static HICON ShellIconFor(const std::wstring& path) {
    static std::map<std::wstring, HICON> m;
    std::map<std::wstring, HICON>::iterator it = m.find(path);
    if (it != m.end()) return it->second;
    SHFILEINFOW sfi;
    ZeroMemory(&sfi, sizeof(sfi));
    HICON ic = nullptr;
    DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) attr = FILE_ATTRIBUTE_NORMAL;
    DWORD flags = SHGFI_ICON | SHGFI_LARGEICON;
    if (attr & FILE_ATTRIBUTE_DIRECTORY) flags |= SHGFI_USEFILEATTRIBUTES;   // 目录只按属性取标准文件夹图标，不逐个向 shell 解析
    if (SHGetFileInfoW(path.c_str(), attr, &sfi, sizeof(sfi), flags) && sfi.hIcon)
        ic = sfi.hIcon;
    m[path] = ic;
    return ic;
}

// 缩略图网格里排在最前面的文件夹和压缩包（跟目录树一样遵守「显示隐藏文件」开关）
static void CollectExtras(const std::wstring& dir, std::vector<GridExtra>& out) {
    out.clear();
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<GridExtra> dirs, arcs;
    do {
        if (fd.cFileName[0] == L'.' && fd.cFileName[1] == 0) continue;
        if (SkipHiddenEntry(fd)) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            GridExtra x;
            x.path = Join(dir, n.c_str());
            x.name = n;
            x.isDir = true;
            x.t = ((unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
            dirs.push_back(x);
        } else if (IsArchiveName(fd.cFileName)) {
            GridExtra x;
            x.path = Join(dir, fd.cFileName);
            x.name = fd.cFileName;
            x.isDir = false;
            x.t = ((unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
            arcs.push_back(x);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    // 文件夹 / 压缩包也按当前排序规则（名字升/降、修改时间升/降）排，跟图片一致
    auto less = [](const GridExtra& a, const GridExtra& b) { return NameLessMode(a.name, a.t, b.name, b.t); };
    std::sort(dirs.begin(), dirs.end(), less);
    std::sort(arcs.begin(), arcs.end(), less);
    for (size_t i = 0; i < dirs.size(); i++) out.push_back(dirs[i]);
    for (size_t i = 0; i < arcs.size(); i++) out.push_back(arcs[i]);
    // 标签筛选：只保留命中的文件夹 / 压缩包（「按标记状态」排序在筛选之后再做，组序不变）
    if (g.markFilter != -2 && !out.empty()) {
        std::vector<GridExtra> keep;
        keep.reserve(out.size());
        for (size_t i = 0; i < out.size(); i++)
            if (ExtraPassesMarkFilter(out[i])) keep.push_back(out[i]);
        out.swap(keep);
    }
}

// 「按标记状态」：只把最前面那一串文件夹格子按 TabExplorer 的 [status] 段归组，
// 同组保持原来的名字序，没标记的排最后；图片页不动（图片永远按文件名走）
static void SortExtrasByMark();

static void MakePage(const std::wstring& dir, const std::wstring& file, const std::wstring& rel, Page& p) {    p.name = rel.empty() ? file : (rel + L"/" + file);
    p.fsPath = Join(dir, file.c_str());
    std::wstring e = LowerExt(file);
    for (size_t k = 0; k < e.size(); k++) e[k] = towupper(e[k]);
    p.fmt = e;
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(p.fsPath.c_str(), GetFileExInfoStandard, &fa)) {
        unsigned long long sz = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
        p.sizeText = HumanSize(sz);
    }
}

// limit：最多建几页（-1 = 全要）；rest：剩下的文件名交回去，等滚动时再取
static bool ListImages(const std::wstring& dir, std::vector<Page>& out, size_t limit = (size_t)-1,
                       std::vector<std::wstring>* rest = nullptr) {
    out.clear();
    std::vector<std::wstring> names;
    if (!ListImageNames(dir, names)) return false;
    size_t cnt = limit < names.size() ? limit : names.size();
    for (size_t i = 0; i < cnt; i++) {
        Page p;
        MakePage(dir, names[i], L"", p);
        out.push_back(p);
    }
    if (rest) {
        rest->clear();
        for (size_t i = cnt; i < names.size(); i++) rest->push_back(names[i]);
    }
    return true;
}

static void ListImagesRecursive(const std::wstring& dir, const std::wstring& rel, std::vector<Page>& out, int depth = 12) {
    if (depth <= 0) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<std::wstring> subs;
    struct FEnt { std::wstring n; unsigned long long t; };
    std::vector<FEnt> files;
    do {
        if (SkipHiddenEntry(fd)) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { subs.push_back(fd.cFileName); continue; }
        FEnt e;
        e.n = fd.cFileName;
        e.t = ((unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
        files.push_back(e);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(subs.begin(), subs.end(), [](const std::wstring& a, const std::wstring& b) {
        bool fa = IsFinalName(a), fb = IsFinalName(b);
        if (fa != fb) return !fa;
        return NaturalCmp(a, b) < 0;
    });
    std::sort(files.begin(), files.end(), [](const FEnt& a, const FEnt& b) {
        return NameLessMode(a.n, a.t, b.n, b.t);
    });
    for (size_t i = 0; i < files.size(); i++) {
        if (!IsImage(files[i].n)) continue;
        Page p;
        p.name = rel.empty() ? files[i].n : (rel + L"/" + files[i].n);
        p.fsPath = Join(dir, files[i].n.c_str());
        std::wstring e = LowerExt(files[i].n);
        for (size_t k = 0; k < e.size(); k++) e[k] = towupper(e[k]);
        p.fmt = e;
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (GetFileAttributesExW(p.fsPath.c_str(), GetFileExInfoStandard, &fa)) {
            unsigned long long sz = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
            p.sizeText = HumanSize(sz);
        }
        out.push_back(p);
    }
    for (size_t i = 0; i < subs.size(); i++)
        ListImagesRecursive(Join(dir, subs[i].c_str()), rel.empty() ? subs[i] : (rel + L"/" + subs[i]), out, depth - 1);
}

// ---------------------------------------------------------------- 分批喂页
// 打开目录不再一次把所有图片都建成页：先 5 张，滚到快到底部再补 5 张；
// 目录本身没图时，按子目录一个一个往下喂，也是 5 张一批。
static const int kFirstBatch = 5;

static std::wstring RelToPath(const std::wstring& base, const std::wstring& rel) {
    std::wstring p = rel;
    for (size_t i = 0; i < p.size(); i++) if (p[i] == L'/') p[i] = L'\\';
    return Join(base, p.c_str());
}

static std::vector<std::wstring> ListSubDirs(const std::wstring& dir);

static void CollectSubDirs(const std::wstring& dir, const std::wstring& rel,
                           std::vector<std::wstring>& out, int depth) {
    if (depth <= 0) return;
    std::vector<std::wstring> subs = ListSubDirs(dir);
    for (size_t i = 0; i < subs.size(); i++) {
        std::wstring r = rel.empty() ? subs[i] : (rel + L"/" + subs[i]);
        out.push_back(r);
        CollectSubDirs(Join(dir, subs[i].c_str()), r, out, depth - 1);
    }
}

static void FeedReset() {
    g.feedNames.clear();
    g.feedNext = 0;
    g.feedSubs.clear();
    g.feedSubIdx = 0;
    g.feedCurDir.clear();
    g.feedCurRel.clear();
    g.feedRecursive = false;
    g.feedDone = true;
    g.feedBusy = false;
}

// 换到下一个候选子目录；没图的子目录直接跳过
static bool FeedLoadNextSub() {
    while (g.feedSubIdx < g.feedSubs.size()) {
        std::wstring rel = g.feedSubs[g.feedSubIdx++];
        std::wstring full = RelToPath(g.dir, rel);
        std::vector<std::wstring> names;
        ListImageNames(full, names);
        if (names.empty()) continue;
        g.feedCurDir = full;
        g.feedCurRel = rel;
        g.feedNames.swap(names);
        g.feedNext = 0;
        return true;
    }
    return false;
}

// 往 g.pages 里补最多 want 页，返回真正补了几页
static int FeedMore(int want) {
    if (g.feedDone) return 0;
    int added = 0;
    while (added < want) {
        if (g.feedNext >= g.feedNames.size()) {
            if (!g.feedRecursive || !FeedLoadNextSub()) { g.feedDone = true; break; }
            continue;
        }
        Page p;
        MakePage(g.feedCurDir, g.feedNames[g.feedNext++], g.feedCurRel, p);
        g.pages.push_back(p);
        added++;
    }
    // 按标记状态排序交给定时器统一收口（这里只做数据，不在这里排，避免目录还没就位）
    return added;
}

// 双击图片打开时：判断目标图是否已经在 g.pages 里
static bool PagesContainPath(const std::wstring& path) {
    for (size_t i = 0; i < g.pages.size(); i++) {
        if (_wcsicmp(g.pages[i].fsPath.c_str(), path.c_str()) == 0) return true;
    }
    return false;
}

static void CloseAllZips() {
    std::lock_guard<std::mutex> zl(g.zipM);   // 等后台这一条解码抽完再关，避免 miniz 状态被同时销毁
    for (size_t i = 0; i < g.zips.size(); i++) {
        if (g.zips[i]->open) { mz_zip_reader_end(&g.zips[i]->z); g.zips[i]->open = false; }
        if (g.zips[i]->h != INVALID_HANDLE_VALUE) { CloseHandle(g.zips[i]->h); g.zips[i]->h = INVALID_HANDLE_VALUE; }
        g.zips[i]->buf.clear();
        delete g.zips[i];
    }
    g.zips.clear();
    CloseAllLibArcs();          // 7z/rar 的包句柄一起放掉
}

// miniz 的自定义随机读回调：按偏移 ReadFile，不落整包内存
static size_t ZipReadCB(void* opaque, mz_uint64 ofs, void* buf, size_t n) {
    ZipArc* a = (ZipArc*)opaque;
    if (!a || a->h == INVALID_HANDLE_VALUE || n == 0) return 0;
    std::lock_guard<std::mutex> lk(a->ioM);
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)ofs;
    if (!SetFilePointerEx(a->h, li, nullptr, FILE_BEGIN)) return 0;
    size_t got = 0;
    while (got < n) {
        size_t left = n - got;
        DWORD chunk = (DWORD)(left > 0x10000000 ? 0x10000000 : left);
        DWORD rd = 0;
        if (!ReadFile(a->h, (char*)buf + got, chunk, &rd, nullptr) || rd == 0) break;
        got += rd;
    }
    return got;
}

// 打开一个 zip/cbz，返回 g.zips 下标，失败 -1
// 从文件随机访问（miniz 自定义 IO），不再把整包读进内存，>1GB 也可打开
static int AddZip(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return -1;
    LARGE_INTEGER sz;
    GetFileSizeEx(f, &sz);
    if (sz.QuadPart <= 0) { CloseHandle(f); return -1; }

    ZipArc* a = new ZipArc();
    a->h = f;
    a->path = path;
    a->z.m_pRead = ZipReadCB;
    a->z.m_pIO_opaque = a;
    if (!mz_zip_reader_init(&a->z, (mz_uint64)sz.QuadPart, 0)) {
        CloseHandle(f);
        delete a;
        return -1;
    }
    a->open = true;
    {
        std::lock_guard<std::mutex> zl(g.zipM);   // g.zips 的增删都在这把锁下面，后台线程不会读到半截
        g.zips.push_back(a);
        return (int)g.zips.size() - 1;
    }
}

static bool ListZipImages(int arc, std::vector<Page>& out) {
    out.clear();
    std::lock_guard<std::mutex> zl(g.zipM);
    if (arc < 0 || arc >= (int)g.zips.size() || !g.zips[arc]->open) return false;
    struct Ent { std::wstring name; int idx; unsigned long long usize; unsigned long long t; };
    std::vector<Ent> ents;
    int n = (int)mz_zip_reader_get_num_files(&g.zips[arc]->z);
    for (int i = 0; i < n; i++) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&g.zips[arc]->z, (mz_uint)i, &st)) continue;
        if (st.m_is_directory) continue;
        std::wstring name = ZipNameToWide(st.m_filename);
        if (!IsImage(name)) continue;
        std::wstring low = name;
        for (size_t k = 0; k < low.size(); k++) low[k] = towlower(low[k]);
        if (low.find(L"__macosx") != std::wstring::npos) continue;
        Ent e; e.name = name; e.idx = i; e.usize = (unsigned long long)st.m_uncomp_size;
        e.t = (unsigned long long)st.m_time;   // 压缩包内条目的时间，供「按修改时间」排序
        ents.push_back(e);
    }
    std::sort(ents.begin(), ents.end(), [](const Ent& a, const Ent& b) {
        return NameLessMode(a.name, a.t, b.name, b.t);
    });
    for (size_t i = 0; i < ents.size(); i++) {
        Page p;
        p.name = ents[i].name;
        p.zipIdx = ents[i].idx;
        p.zipArc = arc;
        std::wstring e = LowerExt(ents[i].name);
        for (size_t k = 0; k < e.size(); k++) e[k] = towupper(e[k]);
        p.fmt = e;
        p.sizeText = HumanSize(ents[i].usize);
        out.push_back(p);
    }
    return true;
}

// 7z / rar / cbr：列出图片条目。编号必须和 LibArcEntryBytes 的「非目录条目序号」完全一致，
// 否则读的时候会错位（这次统一用「遇到第几个非目录条目」当下标）
static bool ListLibImages(int ai, std::vector<Page>& out) {
    out.clear();
    if (ai < 0 || ai >= (int)g.libarcs.size()) return false;
    std::lock_guard<std::mutex> gl(g_libM);
    LibArc* L = g.libarcs[ai];
    std::lock_guard<std::mutex> lk(L->m);
    if (!LibArcOpen(L)) return false;
    struct Ent { std::wstring name; int idx; unsigned long long usize; unsigned long long t; };
    std::vector<Ent> ents;
    struct archive_entry* e = nullptr;
    int nonDir = 0;
    int r = archive_read_next_header(L->a, &e);
    while (r == ARCHIVE_OK) {
        bool isDir = (archive_entry_filetype(e) == AE_IFDIR);
        std::wstring name = isDir ? std::wstring() : LibEntryNameW(e);
        archive_read_data_skip(L->a);
        if (!isDir) {
            if (!name.empty() && IsImage(name)) {
                std::wstring low = name;
                for (size_t k = 0; k < low.size(); k++) low[k] = towlower(low[k]);
                if (low.find(L"__macosx") == std::wstring::npos) {
                    Ent en;
                    en.name = name;
                    en.idx = nonDir;
                    en.usize = (unsigned long long)archive_entry_size(e);
                    en.t = (unsigned long long)archive_entry_mtime(e);
                    ents.push_back(en);
                }
            }
            nonDir++;
        }
        r = archive_read_next_header(L->a, &e);
    }
    L->cur = nonDir;
    // 加密包 / 半截包：直接判定打不开，避免列出页面后一片解码失败
    if (archive_read_has_encrypted_entries(L->a) == 1) {
        LogL(L"libarchive 包已加密，跳过");
        return false;
    }
    if (r != ARCHIVE_EOF) {
        LogL(L"libarchive 包读到一半出错，判定为损坏，跳过");
        return false;
    }
    std::sort(ents.begin(), ents.end(), [](const Ent& a, const Ent& b) {
        return NameLessMode(a.name, a.t, b.name, b.t);
    });
    for (size_t i = 0; i < ents.size(); i++) {
        Page p;
        p.name = ents[i].name;
        p.libArc = ai;
        p.libIdx = ents[i].idx;
        std::wstring ex = LowerExt(ents[i].name);
        for (size_t k = 0; k < ex.size(); k++) ex[k] = towupper(ex[k]);
        p.fmt = ex;
        p.sizeText = HumanSize(ents[i].usize);
        out.push_back(p);
    }
    return true;
}
// 探测单页真实尺寸/朝向；frames 回传帧数，多帧展开交给调用方
// ---------------------------------------------------------------- 尺寸缓存
// E: 这种慢盘（网络盘/WSL 挂载）上，一张一张读文件头探尺寸能慢到几秒/几十张，
// 每次换目录重探一遍就会「未响应」。这里把探到的原始宽高按「路径+文件大小」存盘，
// 下次进同一个目录直接命中，不用再碰磁盘。
static std::map<std::wstring, long long> g_szc;   // key -> w | h<<16 | orient<<32
static std::mutex g_szcM;      // g_szc 既被界面线程查、也被后台探测线程写，得加锁
static bool g_szcLoaded = false;
static bool g_szcDirty = false;

static std::wstring SizeCachePath() { return Join(CacheDir(), L"sizecache.dat"); }

static void SizeCacheLoad() {
    if (g_szcLoaded) return;
    g_szcLoaded = true;
    FILE* f = nullptr;
    if (_wfopen_s(&f, SizeCachePath().c_str(), L"rb") != 0 || !f) return;
    int n = 0;
    if (fread(&n, 4, 1, f) != 1 || n <= 0 || n > 2000000) { fclose(f); return; }
    for (int i = 0; i < n; i++) {
        int len = 0;
        if (fread(&len, 4, 1, f) != 1 || len <= 0 || len > 8192) { fclose(f); return; }
        std::wstring k((size_t)len, L'\0');
        if (fread(&k[0], 2, (size_t)len, f) != (size_t)len) { fclose(f); return; }
        long long v = 0;
        if (fread(&v, 8, 1, f) != 1) { fclose(f); return; }
        g_szc[k] = v;
    }
    fclose(f);
}

static void SizeCacheSave() {
    if (!g_szcDirty) return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, SizeCachePath().c_str(), L"wb") != 0 || !f) return;
    std::unique_lock<std::mutex> lk(g_szcM);
    int n = (int)g_szc.size();
    fwrite(&n, 4, 1, f);
    for (auto& kv : g_szc) {
        int len = (int)kv.first.size();
        fwrite(&len, 4, 1, f);
        fwrite(kv.first.c_str(), 2, (size_t)len, f);
        fwrite(&kv.second, 8, 1, f);
    }
    fclose(f);
    g_szcDirty = false;
}

static std::wstring SizeKeyOf(const Page& p) { return p.fsPath + L"|" + p.sizeText; }

static bool SizeCacheApply(Page& p) {
    if (p.fsPath.empty() || p.sizeText.empty()) return false;
    std::unique_lock<std::mutex> lk(g_szcM);
    auto it = g_szc.find(SizeKeyOf(p));
    if (it == g_szc.end()) return false;
    long long v = it->second;
    int w = (int)(v & 0xFFFF), h = (int)((v >> 16) & 0xFFFF), o = (int)((v >> 32) & 0xF);
    if (w <= 0 || h <= 0) return false;
    if (o >= 5 && o <= 8) { int t = w; w = h; h = t; }   // 缓存里存的是摆正后的尺寸，取回来还原成文件头原始尺寸
    p.natW = w; p.natH = h; p.orientation = o > 0 ? o : 1;
    return true;
}

static void SizeCacheStore(const Page& p) {
    if (p.fsPath.empty() || p.sizeText.empty()) return;
    if (p.natW <= 0 || p.natH <= 0 || p.failed) return;
    int w = p.natW, h = p.natH;
    if (p.orientation >= 5 && p.orientation <= 8) { int t = w; w = h; h = t; }   // 缓存统一存摆正后的尺寸
    if (w > 0xFFFF) w = 0xFFFF;
    if (h > 0xFFFF) h = 0xFFFF;
    long long v = (long long)w | ((long long)h << 16) | ((long long)(p.orientation & 0xF) << 32);
    std::wstring k = SizeKeyOf(p);
    std::unique_lock<std::mutex> lk(g_szcM);
    auto it = g_szc.find(k);
    if (it != g_szc.end() && it->second == v) return;
    g_szc[k] = v;
    g_szcDirty = true;
}

static bool ProbeOneRaw(Page& p, int& frames);

static bool ProbeOne(Page& p, int& frames) {
    frames = 1;
    if (SizeCacheApply(p)) return true;
    DWORD t0 = GetTickCount();
    bool ok = ProbeOneRaw(p, frames);
    // 探一张尺寸超过 350ms 记一条（慢盘上就是这类文件在拖后腿）
    OpDone(L"探尺寸 " + (p.fsPath.empty() ? p.name : p.fsPath), t0, 350);
    return ok;
}

static bool ProbeOneRaw(Page& p, int& frames) {
    frames = 1;
    int w = 0, h = 0, o = 1;
    bool ok = false;
    if (IsWebpPage(p)) {
        std::vector<unsigned char> data;
        if (PageImageBytes(p, data)) {
            int ww = 0, hh = 0;
            if (WebpProbeSize(data, &ww, &hh) && ww > 0 && hh > 0) {
                w = ww; h = hh; o = 1; frames = 1; ok = true;
            }
        }
        if (ok) {
            p.natW = w; p.natH = h; p.orientation = o;
            SizeCacheStore(p);
            return true;
        }
        // webp 自己探不出来就往下走系统 WIC，别一上来就判死
    }
    if (p.zipIdx >= 0) {
        std::vector<unsigned char> data;
        if (ZipEntryData(p.zipArc, p.zipIdx, data)) {
            Com<IWICBitmapDecoder> dec;
            ok = WicOpenMem(data.data(), data.size(), 0, dec, w, h, o);
            if (ok) {
                UINT n = 1;
                if (SUCCEEDED(dec->GetFrameCount(&n)) && n > 1) frames = (int)n;
            }
        }
    } else {
        Com<IWICBitmapDecoder> dec;
        ok = WicOpenFile(p.fsPath, 0, dec, w, h, o);
        if (ok) {
            UINT n = 1;
            if (SUCCEEDED(dec->GetFrameCount(&n)) && n > 1) frames = (int)n;
        }
    }
    if (!ok) {
        std::vector<unsigned char> data;
        int ww = 0, hh2 = 0;
        if (PageImageBytes(p, data) && WebpProbeSize(data, &ww, &hh2) && ww > 0 && hh2 > 0) {
            w = ww; h = hh2; o = 1; frames = 1; ok = true;
        }
    }
    if (!ok || w <= 0 || h <= 0) {
        p.natW = 400; p.natH = 600; p.failed = true;
        return false;
    }
    // natW/natH 存文件头里的原始像素；是否按 EXIF 对调由 DspW/DspH 显示时再算
    p.natW = w; p.natH = h; p.orientation = o;
    SizeCacheStore(p);
    return true;
}

static bool NeedSyncProbe(const Page& p) {
    // 只有「必须知道帧数才能拆页」的格式才在界面线程同步读文件头；
    // jpg/png/gif 之类不查尺寸也能先按 4:3 占位，交给后台线程慢慢补。
    return p.fmt == L"TIF" || p.fmt == L"TIFF" || p.fmt == L"WEBP";
}

static void ProbeRange(std::vector<Page>& pages) {
    UiScoped op(L"ProbeRange 探尺寸");
    std::vector<Page> out;
    out.reserve(pages.size());
    for (size_t i = 0; i < pages.size(); i++) {
        Page p = pages[i];
        int frames = 1;
        if (!NeedSyncProbe(p) && !SizeCacheApply(p)) {
            out.push_back(p);       // 尺寸先留空，ProbeTick 会把探测任务投给后台线程
            continue;
        }
        if (!ProbeOne(p, frames)) {
            out.push_back(p);
            continue;
        }
        // GIF 不再拆成多页：整页交给自带的 gif 播放器逐帧动起来；
        // tif 多页和动画 webp 仍按帧铺开
        bool multi = frames > 1 && (p.fmt == L"TIF" || p.fmt == L"TIFF" || p.fmt == L"WEBP");
        if (multi) {
            for (int f = 0; f < frames; f++) {
                Page q = p;
                q.frameIdx = f;
                wchar_t b[64];
                swprintf(b, 64, L" [%d/%d]", f + 1, frames);
                q.name = p.name + b;
                out.push_back(q);
            }
        } else {
            out.push_back(p);
        }
    }
    pages.swap(out);
}

// 批次追加进来的新页只补尺寸，不展开多帧：保证 g.pages 索引与 feed 顺序一致
static void ProbeAppend(std::vector<Page>& pages, size_t from) {
    if (from >= pages.size()) return;
    for (size_t i = from; i < pages.size(); i++) {
        Page& p = pages[i];
        if (p.natW > 0 && p.natH > 0) continue;
        SizeCacheApply(p);          // 命中缓存就直接用；没命中留给后台 ProbeTick，别在界面线程读盘
    }
}

static void ClearPages() {
    AnimClose();
    GifCloseAll();
    g_gifFail.clear();
    g_anim.failIdx = -99;
    g.totalImgs = 0;
    g.probeNext = -1;
    g.probeTotal = 0;
    g.layoutDirty = false;
    if (g.hwnd) { KillTimer(g.hwnd, 13); KillTimer(g.hwnd, 11); }
    {
        std::unique_lock<std::mutex> lk(g.m);
        g.gen++;
        g.q.clear();
        g.pendPage.clear();
        g.pendThumb.clear();
        for (size_t i = 0; i < g.pages.size(); i++) {
            g.pages[i].dib.Free();
            g.pages[i].thumb.Free();
            for (size_t b = 0; b < g.pages[i].bands.size(); b++) g.pages[i].bands[b].Free();
            g.pages[i].bands.clear();
            g.pages[i].bandReady.clear();
            g.pages[i].bandPend.clear();
        }
        g.pages.clear();
    }
    g.scroll = 0;
    g.thumbScroll = 0;
    g.totalH = 0;
}

static void RelayoutAndRedraw() {
    LayoutPages();
    int m = MaxScroll();
    if (g.scroll > m) g.scroll = m;
    UpdateScrollBar();
    UpdateStatusText();
    InvalidateRect(g.hwnd, nullptr, FALSE);
    Evict();
    SyncVisible();
    SyncThumbs();
}

static bool ThumbGap() {
    for (size_t i = 0; i < g.pages.size(); i++)
        if (!g.pages[i].thumb.hbm && !g.pages[i].thumbFailed) return true;
    return false;
}

// 后台铺缩略图：打开文件夹先投 20 张，之后每秒再投 20 张，一路铺下去。
// 以前只缩「当前屏幕里那几格」，翻到目录深处永远是空灰块；现在缩略图是按顺序
// 从第一张开始的，切文件夹后放着不管它自己就会长满整本目录。
static int QueueThumbJobs(int maxCount) {
    if (g.pages.empty()) return 0;
    std::unique_lock<std::mutex> lk(g.m);
    if ((int)g.pendThumb.size() != (int)g.pages.size())
        g.pendThumb.assign(g.pages.size(), 0);
    if (g.q.size() > 60) return 0;              // 队列积压就先不投，别把正图排到后面
    long long used = 0;
    for (size_t i = 0; i < g.pages.size(); i++) used += g.pages[i].thumb.Bytes();
    if (used > 120LL * 1000 * 1000) return 0;   // 缩略图内存上限（约 120MB）
    int queued = 0;
    // 从「现在看的地方」往外铺，而不是永远从第 0 页开始铺：
    // 300 页的大目录滚到第 40 页时，从 0 开始铺等于把解码线程全花在看不见的页上。
    int center = TopPageIndex();
    if (center < 0) center = 0;
    int n = (int)g.pages.size();
    for (int d = 0; d < n && queued < maxCount; d++) {
        for (int sgn = 0; sgn < 2 && queued < maxCount; sgn++) {
            if (d == 0 && sgn == 1) continue;
            int i = sgn == 0 ? center + d : center - d;
            if (i < 0 || i >= n) continue;
            if (d > 100) continue;              // 只铺当前页 ±100，再远就等滚过去现缩
            Page& p = g.pages[i];
            if (p.thumb.hbm || p.thumbFailed) continue;
            if (g.pendThumb[i]) continue;
            g.pendThumb[i] = 2;
            Job jb = { i, 1, ThumbTargetW(p), g.gen, -1 };
            g.q.push_back(jb);
            queued++;
        }
    }
    if (queued) g.cv.notify_all();
    return queued;
}

// 库里要是已经有这一页的缩略图，就直接挂到页上，不走队列也不算「解一遍」。
// 键必须跟 worker 里那套逐字对齐（路径 + 大小文本 + |rot|targetW + |e/n + 方向），
// 差一个字符就查不中，等于白预热。压缩包里的页键里带 #条目名、还要拿 zipM 锁，这里跳过。
static bool ThumbTryCache(Page& p) {
    if (p.fsPath.empty() || p.sizeText.empty()) return false;
    wchar_t b[32];
    swprintf(b, 32, L"|%d|%d", p.rot, ThumbTargetW(p));
    int orient = g.autoExif ? p.orientation : 1;
    std::wstring key = p.fsPath + L"|" + p.sizeText + b + (g.autoExif ? L"|e" : L"|n") +
                       std::to_wstring(orient);
    Dib c;
    if (!ThumbLoad(HashOf(key), c)) return false;
    p.thumb.Free();
    p.thumb = c;
    return true;
}

// 后台慢扫描：正常使用时 Timer 6 每秒铺 20 张，但只铺当前页 ±100 张。
// 「慢扫描」是另一路：整套目录从第 0 页走到最后一页，一次只投 1 张、
// 队列里还有别的活就整拍跳过，专门用来在没人动的时候把那本厚目录慢慢缩完。
// 缩完的会进 thumbdb2.dat 缓存，下次打开同一本就是秒出。
static int ScanMissingCount() {
    int miss = 0;
    for (size_t i = 0; i < g.pages.size(); i++) {
        const Page& p = g.pages[i];
        if (p.thumb.hbm || p.thumbFailed) continue;
        if (p.natW <= 0 && p.natH <= 0) continue;     // 还没探出方向：这一趟先不算
        miss++;
    }
    return miss;
}

static std::wstring IniPath();

// 预读进度按目录分开记：段名用目录路径的哈希，值是「上次扫到的最后一页文件名」。
// 用文件名而不是页码，是因为同一个目录里插了新页会让后面的页码整体后移，
// 按页码续就会跳过一批没缩的图。
static unsigned long long ScanDirHash(const std::wstring& s) {
    unsigned long long h = 1469598103934665603ULL;
    for (size_t i = 0; i < s.size(); i++) {
        wchar_t c = s[i];
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
        h ^= (unsigned long long)(unsigned short)c;
        h *= 1099511628211ULL;
    }
    return h;
}

static std::wstring ScanSection(const std::wstring& dir) {
    wchar_t b[64];
    swprintf(b, 64, L"scan%016llx", ScanDirHash(dir));
    return b;
}

// ---------------------------------------------------------------- 每本书各自的阅读位置
// 以前只有一个全局 [app] pos：换一本看就把上一本的位置顶掉了，回到那本要从头翻。
// 现在按「书的身份」（目录全路径 / 压缩包全路径）分开记：
//   [pos%016llx]
//   p=顶部页序号   r=页内千分比（0..1000）   path=人类可读路径（只为看 ini 时好认）
// 记千分比而不是绝对像素，是因为换窗口大小 / 换看图模式后每页高度会变，
// 按比例还原才不会跳到别处。
static std::wstring PosSectionOf(const std::wstring& book) {
    wchar_t b[64];
    swprintf(b, 64, L"pos%016llx", ScanDirHash(book));
    return b;
}

// 当前这本书的身份：连读链上「现在这本」的原始路径（压缩包解出来的目录也回到包本身）
static std::wstring BookPathNow() {
    if (!g.sources.empty() && g.curSrc >= 0 && g.curSrc < (int)g.sources.size() &&
        !g.sources[g.curSrc].origin.empty())
        return g.sources[g.curSrc].origin;
    return g.dir;
}

// 把当前位置存进当前这本书的段里（换书 / 退出 / 关窗时调）
static void SavePosNow() {
    if (g.pages.empty()) return;
    std::wstring book = BookPathNow();
    if (book.empty()) return;
    std::wstring sec = PosSectionOf(book);
    std::wstring f = IniPath();
    int top = TopPageIndex();
    if (top < 0 || top >= (int)g.pages.size()) top = 0;
    int off = g.scroll - g.pages[top].y;
    int hh = g.pages[top].dispH > 0 ? g.pages[top].dispH : 1;
    int permil = (int)((long long)off * 1000 / hh);
    if (permil < 0) permil = 0;
    if (permil > 1000) permil = 1000;
    wchar_t b[32];
    swprintf(b, 32, L"%d", top);    WritePrivateProfileStringW(sec.c_str(), L"p", b, f.c_str());
    swprintf(b, 32, L"%d", permil); WritePrivateProfileStringW(sec.c_str(), L"r", b, f.c_str());
    WritePrivateProfileStringW(sec.c_str(), L"path", book.c_str(), f.c_str());
}

// 打开一本书后还原它自己的位置；没有记录就停在开头，返回 false
static bool RestorePosFor(const std::wstring& book) {
    if (book.empty() || g.pages.empty()) return false;
    std::wstring sec = PosSectionOf(book);
    std::wstring f = IniPath();
    int idx = (int)GetPrivateProfileIntW(sec.c_str(), L"p", 0, f.c_str());
    int permil = (int)GetPrivateProfileIntW(sec.c_str(), L"r", 0, f.c_str());
    if (idx < 0) idx = 0;
    if (idx >= (int)g.pages.size()) idx = (int)g.pages.size() - 1;
    int hh = g.pages[idx].dispH > 0 ? g.pages[idx].dispH : 1;
    if (permil < 0) permil = 0;
    if (permil > 1000) permil = 1000;
    int y = g.pages[idx].y + (int)((long long)permil * hh / 1000);
    ScrollTo(y);
    return true;
}

static void SaveScanProgress() {
    if (g.dir.empty()) return;
    int last = g.scanIdx - 1;
    if (g.scanRestorePending) return;                        // 还没定位，别写脏位置
    if (last < 0 || last >= (int)g.pages.size()) return;     // 刚绕回表头或表还空
    std::wstring sec = ScanSection(g.dir);
    std::wstring ini = IniPath();
    wchar_t b[64];
    swprintf(b, 64, L"%d", (int)g.pages.size());
    WritePrivateProfileStringW(sec.c_str(), L"total", b, ini.c_str());
    WritePrivateProfileStringW(sec.c_str(), L"last", g.pages[(size_t)last].name.c_str(), ini.c_str());
}

static void LoadScanProgress() {
    g.scanLastName.clear();
    g.scanSavedTotal = 0;
    g.scanRestorePending = false;
    if (g.dir.empty()) return;
    std::wstring sec = ScanSection(g.dir);
    std::wstring ini = IniPath();
    wchar_t buf[1024];
    ZeroMemory(buf, sizeof(buf));
    GetPrivateProfileStringW(sec.c_str(), L"last", L"", buf, 1024, ini.c_str());
    if (!buf[0]) return;
    g.scanLastName = buf;
    g.scanSavedTotal = (int)GetPrivateProfileIntW(sec.c_str(), L"total", 0, ini.c_str());
    g.scanRestorePending = true;
}

static void ClearScanProgress() {
    if (g.dir.empty()) return;
    WritePrivateProfileStringW(ScanSection(g.dir).c_str(), nullptr, nullptr, IniPath().c_str());
    g.scanRestorePending = false;
    g.scanLastName.clear();
}

static void SlowScanTick() {
    if (!g.hwnd) { return; }
    if (!g.slowScan || g.pages.empty()) { KillTimer(g.hwnd, 16); return; }
    // 续扫定位：页表还没铺完就等，铺完了再按上次那个文件名找回来
    if (g.scanRestorePending) {
        if (!g.feedDone) return;
        g.scanRestorePending = false;
        int at = -1;
        if (!g.scanLastName.empty()) {
            for (size_t i = 0; i < g.pages.size(); i++) {
                if (_wcsicmp(g.pages[i].name.c_str(), g.scanLastName.c_str()) == 0) { at = (int)i; break; }
            }
        }
        if (at >= 0) {
            g.scanIdx = at + 1;
            LogL(L"慢扫描 续扫：从第 " + std::to_wstring(at + 2) + L" 页接着走（上次扫到 " +
                 g.scanLastName + L"，本目录共 " + std::to_wstring(g.pages.size()) + L" 页）");
            g.stHint = L"预读续扫：第 " + std::to_wstring(at + 2) +
                L" / " + std::to_wstring(g.pages.size()) + L" 页起（已缩过的直接从缓存取）";
            InvalidateRect(g.hwnd, nullptr, FALSE);
        } else {
            g.scanIdx = 0;
            LogL(L"慢扫描 续扫：没找到上次那一页（目录变动过？），从头走");
        }
        g.scanLastName.clear();
    }
    std::unique_lock<std::mutex> lk(g.m);
    if (!g.q.empty()) return;                          // 队列里有正事（正图/可见缩略图）就让路
    // 顶部这页还没解出来：说明人正在看，先不抢解码线程
    int top = g.visPageFirst;
    if (top >= 0 && top < (int)g.pages.size()) {
        Page& tp = g.pages[(size_t)top];
        int want = tp.dispW < 16 ? 16 : tp.dispW;
        if (!tp.failed && !PageReady(tp, want)) return;
    }
    if ((int)g.pendThumb.size() != (int)g.pages.size())
        g.pendThumb.assign(g.pages.size(), 0);
    long long used = 0;
    for (size_t i = 0; i < g.pages.size(); i++) used += g.pages[i].thumb.Bytes();
    if (used > 200LL * 1000 * 1000) { KillTimer(g.hwnd, 16); return; }   // 内存到顶就收工
    int n = (int)g.pages.size();
    if (g.scanIdx < 0) g.scanIdx = 0;
    if (g.scanIdx >= n) g.scanIdx = g.feedDone ? 0 : n - 1;   // 页表还在长就先停在末尾，别把续扫位置冲掉
    // 一拍里先把「库里已经有」的页批量装进来：命中不占节拍、不进队列，
    // 否则整本都缩完了也要按 300ms 一张的速度走 90 秒，缓存就等于白建。
    int scanned = 0, queued = 0, warmed = 0;
    const int kPreloadPerTick = 40;
    while (scanned < n && warmed < kPreloadPerTick) {
        int i = g.scanIdx;
        g.scanIdx = (g.scanIdx + 1) % n;
        scanned++;
        Page& p = g.pages[(size_t)i];
        if (p.thumb.hbm || p.thumbFailed) continue;
        if (p.natW <= 0 && p.natH <= 0) continue;      // 方向还没探出来，下一轮再说
        if (g.pendThumb[(size_t)i]) continue;
        if (ThumbTryCache(p)) {                        // 库里已有：直接挂上，不投队列
            warmed++;
            if (warmed % 10 == 0) {
                long long u = 0;
                for (size_t k = 0; k < g.pages.size(); k++) u += g.pages[k].thumb.Bytes();
                if (u > 200LL * 1000 * 1000) { KillTimer(g.hwnd, 16); break; }
            }
            continue;
        }
        g.pendThumb[(size_t)i] = 2;                    // 库里没有：这一拍只投这一张（走慢节奏）
        Job jb = { i, 1, ThumbTargetW(p), g.gen, -1 };
        g.q.push_back(jb);
        queued++;
        break;
    }
    if (warmed) {
        // 装进来的页要重画；cached 快照也在用，交给消息循环去刷
        InvalidateRect(g.hwnd, nullptr, FALSE);
    }
    if (queued) {
        g.scanQueued++;
        if (g.scanQueued % 20 == 0) SaveScanProgress();   // 每 20 张落一次盘，断电最多退 20 张
        if (g.scanQueued % 100 == 0)
            LogL(L"慢扫描 已投 " + std::to_wstring(g.scanQueued) + L" 张，剩 " +
                 std::to_wstring(ScanMissingCount()) + L" 张未缩");
        g.cv.notify_all();
        return;
    }
    // 整趟走完一张都没投：目录还在长（页表没到头）就留着表继续扫新出来的页，
    // 真扫完了才停表；只是方向没探出来的话也留着表等探测。
    if (ScanMissingCount() == 0) {
        if (!g.feedDone) { g.scanIdx = 0; return; }
        SaveScanProgress();
        LogL(L"慢扫描完成 已投 " + std::to_wstring(g.scanQueued) + L" 张");
        KillTimer(g.hwnd, 16);
    }
}

// 打开另一本 / 换目录：resume=true 时按记录续扫，fasle 时从头
static void StartSlowScan(bool resume) {
    g.scanIdx = 0;
    g.scanQueued = 0;
    g.scanRestorePending = false;
    if (resume) LoadScanProgress();
    LogL(std::wstring(L"慢扫描 启动 on=") + (g.slowScan ? L"1" : L"0") + L" resume=" +
         (resume ? L"1" : L"0") + L" pages=" + std::to_wstring(g.pages.size()) +
         L" hwnd=" + std::to_wstring((long long)(size_t)g.hwnd));
    if (!g.hwnd) return;
    if (g.slowScan && !g.pages.empty()) SetTimer(g.hwnd, 16, 300, nullptr);
    else KillTimer(g.hwnd, 16);
}

// ---------------------------------------------------------------- 指定文件夹离线慢扫描
// 跟上面那套「跟着当前目录走」的慢扫描不是一回事：这里挑一个目录，开一条独立线程
// 从头到尾把缩略图算好写进 thumbdb2 缓存，完全不动当前正在看的 pages。
// 缓存键跟界面线程 worker 里那套逐字对齐（路径 + 大小文本 + |rot|targetW + |e/|n + 方向），
// 否则算出来的缩略图进库也命中不了。只支持普通文件夹，压缩包里的图不在这个范围内。
struct OffScan {
    std::thread th;
    std::atomic<bool> running, stop;
    std::atomic<int> done, bad, total;
    int targetW;
    bool exif;
    std::wstring dir, titleSave;
    bool notified;       // 完成提示弹过没有（避免同一轮重复弹）
    std::wstring resumeLast;   // 续扫点：上次最后做完的那个文件（全路径）
    bool skipping;             // 续扫时还在跳过续点之前的文件
    std::wstring lastDone;     // 本轮最后做完的文件（写进度的用）
    int resumeSkipped;         // 这一轮靠续点跳过了多少张（只用于状态条/日志）
    int skippedDirs;           // 靠目录表整目录跳过多少个目录
    int skippedFiles;          // 靠目录表整目录跳过多少张
    OffScan() : running(false), stop(false), notified(false), targetW(0), exif(true),
                skipping(false), resumeSkipped(0), skippedDirs(0), skippedFiles(0) { done = 0; bad = 0; total = 0; }
};
static OffScan g_off;

// 递归扫描的进度存在 exe 旁边的 offscanprog.ini 里，按「起始目录」分段落：
// 重开同一棵树时按最后做完的那个文件往后接着扫，前面已做完的连文件头都不再打开。
static std::wstring OffScanProgPath() { return Join(CacheDir(), L"offscanprog.ini"); }

static void SaveOffScanProgress(const std::wstring& last) {
    if (last.empty()) return;
    wchar_t sec[32];
    swprintf(sec, 32, L"%016llx", ScanDirHash(g_off.dir));
    std::wstring f = OffScanProgPath();
    WritePrivateProfileStringW(sec, L"root", g_off.dir.c_str(), f.c_str());
    WritePrivateProfileStringW(sec, L"last", last.c_str(), f.c_str());
    wchar_t b[32];
    swprintf(b, 32, L"%d", g_off.done.load());
    WritePrivateProfileStringW(sec, L"done", b, f.c_str());
}

static void LoadOffScanProgress() {
    g_off.resumeLast.clear();
    g_off.skipping = false;
    if (g_off.dir.empty()) return;
    wchar_t sec[32];
    swprintf(sec, 32, L"%016llx", ScanDirHash(g_off.dir));
    std::wstring f = OffScanProgPath();
    wchar_t buf[1024];
    ZeroMemory(buf, sizeof(buf));
    GetPrivateProfileStringW(sec, L"root", L"", buf, 1024, f.c_str());
    if (!buf[0] || _wcsicmp(buf, g_off.dir.c_str()) != 0) return;   // 哈希撞了别的目录就当没记录
    ZeroMemory(buf, sizeof(buf));
    GetPrivateProfileStringW(sec, L"last", L"", buf, 1024, f.c_str());
    if (!buf[0]) return;
    g_off.resumeLast = buf;
    g_off.skipping = true;
}

// ---------------------------------------------------------------- 目录级缓存索引
// 「这个文件夹的缩略图数据库读过没有」以前没法直接回答：只能把这个目录的每张图都算一遍
// 缓存键、拿去库里查，几百张目录就是几百次查找；递归扫描更是每进一个子目录都要把每张图的
// 文件头打开一次才知道做没做过。
// 这里加一张目录表：一个目录一行，记 图片总数 / 已入库数 / 目录最后修改时间。
// 磁盘上分 50 个片（片号 = 目录路径哈希 % 50），每片大约 40 条起步、写满了继续往后追加；
// 启动时把 50 片一次读进内存做成 map，运行时查一个目录是 O(1)，不需要跨片线性找，
// 分片只是为了让单个文件不至于长到几 MB 难维护。
// 目录 mtime 变过（里头新增/删掉/改名了文件）就把旧记录当废纸，下次重扫。
struct DirCacheRec { int total; int done; long long mtime; };
static std::map<std::wstring, DirCacheRec> g_dirrec;
static bool g_dirrecLoaded = false;

static std::wstring LowerPathKey(const std::wstring& s) {
    std::wstring r = s;
    for (size_t i = 0; i < r.size(); i++) if (r[i] >= L'A' && r[i] <= L'Z') r[i] = (wchar_t)(r[i] + 32);
    return r;
}

static long long DirMTime(const std::wstring& dir) {
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(dir.c_str(), GetFileExInfoStandard, &fa)) return -1;
    return ((long long)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
}

static std::wstring DirRecFile(int shard) {
    wchar_t n[64];
    swprintf(n, 64, L"thumbdir_%02d.idx", shard);
    return Join(CacheDir(), n);
}

static std::string WToUtf8Str(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    if (n) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

static void DirRecLoad() {
    if (g_dirrecLoaded) return;
    g_dirrecLoaded = true;
    for (int sh = 0; sh < 50; sh++) {
        std::wstring p = DirRecFile(sh);
        FILE* f = _wfopen(p.c_str(), L"rb");
        if (!f) continue;
        char line[4096];
        while (fgets(line, sizeof(line), f)) {
            int total = 0, done = 0, off = 0;
            long long mt = 0;
            // 格式：total|done|mtime|完整路径（路径放最后，文件名里不会有 '|'）
            if (sscanf(line, "%d|%d|%lld|%n", &total, &done, &mt, &off) != 3 || off <= 0) continue;
            std::string raw(line + off);
            while (!raw.empty() && (raw[raw.size() - 1] == '\n' || raw[raw.size() - 1] == '\r'))
                raw.erase(raw.size() - 1);
            std::wstring path = Utf8ToWide(raw.c_str());
            if (path.empty()) continue;
            DirCacheRec r;
            r.total = total;
            r.done = done;
            r.mtime = mt;
            g_dirrec[LowerPathKey(path)] = r;     // 同一目录追加过多次：最后一条为准
        }
        fclose(f);
    }
}

// 写一条（内存里同时更新）。同一目录反复扫会追加多条，文件长到 2MB 就把这一片重写压一遍。
static void DirRecPut(const std::wstring& dir, int total, int done) {
    DirRecLoad();
    std::wstring key = LowerPathKey(dir);
    DirCacheRec r;
    r.total = total;
    r.done = done;
    r.mtime = DirMTime(dir);
    g_dirrec[key] = r;
    std::wstring p = DirRecFile((int)(ScanDirHash(key) % 50));
    FILE* f = _wfopen(p.c_str(), L"ab");
    if (!f) return;
    std::string line = std::to_string(total) + "|" + std::to_string(done) + "|" +
                       std::to_string(r.mtime) + "|" + WToUtf8Str(dir) + "\n";
    fwrite(line.c_str(), 1, line.size(), f);
    long long sz = (long long)_ftelli64(f);
    fclose(f);
    if (sz > 2LL * 1024 * 1024) {
        // 压缩重写这一片：只留每个目录的最后一条
        FILE* w = _wfopen(p.c_str(), L"wb");
        if (!w) return;
        for (std::map<std::wstring, DirCacheRec>::iterator it = g_dirrec.begin(); it != g_dirrec.end(); ++it) {
            if ((int)(ScanDirHash(it->first) % 50) != (int)(ScanDirHash(key) % 50)) continue;
            std::string l = std::to_string(it->second.total) + "|" + std::to_string(it->second.done) + "|" +
                            std::to_string(it->second.mtime) + "|" + WToUtf8Str(it->first) + "\n";
            fwrite(l.c_str(), 1, l.size(), w);
        }
        fclose(w);
    }
}

// 整个目录都缩完了吗？文件数对得上、全部入过库、目录 mtime 没变才算「读过」
static bool DirRecIsCached(const std::wstring& dir, int fileCount, int* outTotal) {
    DirRecLoad();
    std::map<std::wstring, DirCacheRec>::iterator it = g_dirrec.find(LowerPathKey(dir));
    if (it == g_dirrec.end()) return false;
    const DirCacheRec& r = it->second;
    if (outTotal) *outTotal = r.total;
    if (r.total <= 0 || r.done < r.total) return false;
    if (r.total != fileCount) return false;          // 目录里文件数变了
    if (r.mtime != DirMTime(dir)) return false;      // 目录改动过，旧记录不作数
    return true;
}

// 取原始记录（不判断是否仍然有效），给「查缓存状态」用
static bool DirRecGet(const std::wstring& dir, DirCacheRec& out) {
    DirRecLoad();
    std::map<std::wstring, DirCacheRec>::iterator it = g_dirrec.find(LowerPathKey(dir));
    if (it == g_dirrec.end()) return false;
    out = it->second;
    return true;
}

// 单张：探方向 → 算缓存键 → 没命中就解码入库
static bool OffScanOne(const std::wstring& full) {
    Page p;
    MakePage(DirNameOf(full), FileNameOf(full), L"", p);
    p.name = FileNameOf(full);
    int w = 0, h = 0, o = 1;
    {
        Com<IWICBitmapDecoder> dec;
        if (!WicOpenFile(p.fsPath, 0, dec, w, h, o)) { g_off.bad++; return false; }
    }
    // natW/natH 存文件头原始像素（3.11.3 之后的约定），ThumbTargetW 自己按 autoExif 摆正
    p.natW = w;
    p.natH = h;
    p.orientation = o;
    p.rot = 0;
    int tw = ThumbTargetW(p);
    int orient = g_off.exif ? o : 1;
    wchar_t b[32];
    swprintf(b, 32, L"|%d|%d", 0, tw);
    std::wstring key = p.fsPath + L"|" + p.sizeText + b + (g_off.exif ? L"|e" : L"|n") +
                       std::to_wstring(orient);
    Dib hit;
    bool have = ThumbLoad(HashOf(key), hit);     // 库里已经有就跳过，不重算
    hit.Free();                                  // Dib 没有析构，必须自己还 GDI 位图
    if (!have) {
        Dib d;
        if (!DecodePage(p, tw, orient, -1, d)) { g_off.bad++; return false; }
        ThumbSave(HashOf(key), d);
        d.Free();
    }
    return true;
}

// 慢扫描的“歇一拍”：按 50ms 切片睡，中间随时能被停止键打断
static void OffScanSleep(int ms) {
    while (ms > 0 && !g_off.stop && !g.quit) {
        int k = ms > 50 ? 50 : ms;
        Sleep((DWORD)k);
        ms -= k;
    }
}

// 深度优先：一个目录的图先缩完，再钻进它的子目录。边数边缩，
// 所以总张数是慢慢涨上来的（状态条显示“已完成 / 已发现+”），不等人先统计一遍。
static void OffScanDir(const std::wstring& dir, int depth) {
    if (g_off.stop || g.quit || depth > 8) return;
    std::vector<std::wstring> names;
    ListImageNames(dir, names);
    // 目录表里这个目录已经「全缩完、且没改动过」：一张都不用打开，直接往下钻
    if (!g_off.skipping && DirRecIsCached(dir, (int)names.size(), nullptr)) {
        g_off.skippedDirs++;
        g_off.skippedFiles += (int)names.size();
        g_off.lastDone = names.empty() ? L"" : Join(dir, names[names.size() - 1].c_str());
        if (!g_off.lastDone.empty()) SaveOffScanProgress(g_off.lastDone);
    } else {
        int okCount = 0;
        for (size_t k = 0; k < names.size(); k++) {
            if (g_off.stop || g.quit) return;
            std::wstring full = Join(dir, names[k].c_str());
            if (g_off.skipping) {
                // 续扫：续点之前的都是上次做完的，连文件头都不打开，只按路径跳过
                if (_wcsicmp(full.c_str(), g_off.resumeLast.c_str()) == 0) g_off.skipping = false;
                g_off.resumeSkipped++;
                okCount++;
                continue;
            }
            g_off.total++;
            bool ok = OffScanOne(full);
            g_off.done++;
            if (ok) okCount++;
            g_off.lastDone = full;
            if ((g_off.done % 20) == 0) {
                SaveOffScanProgress(g_off.lastDone);      // 每 20 张落一次盘，强杀最多重做 20 张
                if (g.hwnd) PostMessageW(g.hwnd, WM_APP + 7, (WPARAM)0, 0);
            }
            // 节奏档：每张之间歇 g.offScanMs。这就是“慢”所在——全速时同一批活几秒干完，
            // 慢速时它退到后台，你翻页看大图基本感觉不到它在抢解码线程和磁盘。
            if (g.offScanMs > 0) {
                OffScanSleep(g.offScanMs);
                if (g_off.done % 20 == 0 && g.hwnd) PostMessageW(g.hwnd, WM_APP + 7, (WPARAM)0, 0);
            }
        }
        // 这一层做完（没被打断）就记一条目录记录：下次进来先看记录，整目录都缩过就连文件头都不开
        if (!g_off.stop && !g.quit && !names.empty() && okCount == (int)names.size())
            DirRecPut(dir, (int)names.size(), okCount);
    }
    // 再往下钻子目录（跳过隐藏目录，跟界面里“显示隐藏”设置一致）
    WIN32_FIND_DATAW fd;
    std::wstring pat = Join(dir, L"*");
    HANDLE hf = FindFirstFileW(pat.c_str(), &fd);
    if (hf == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.cFileName[0] == L'.' && (fd.cFileName[1] == 0 ||
            (fd.cFileName[1] == L'.' && fd.cFileName[2] == 0))) continue;
        if (!g.showHidden && (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN)) continue;
        std::wstring sub = Join(dir, fd.cFileName);
        OffScanDir(sub, depth + 1);
    } while (FindNextFileW(hf, &fd) && !g_off.stop && !g.quit);
    FindClose(hf);
}

static void OffScanThreadProc(std::wstring dir, int targetW) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    LogL(L"离线慢扫描 开始(含子目录) [" + dir + L"] targetW=" +
         std::to_wstring(targetW) + L" exif=" + std::to_wstring(g_off.exif ? 1 : 0) +
         L" 节拍=" + std::to_wstring(g.offScanMs) + L"ms" +
         (g_off.skipping ? (L" 续扫点=" + g_off.resumeLast) : L" 从头"));
    OffScanDir(dir, 0);
    // 续点那个文件被删了/改名了：整棵树都跳过了，等于什么都没做，补跑一轮全的
    if (g_off.skipping && g_off.done.load() == 0 && !g_off.stop && !g.quit) {
        LogL(L"离线慢扫描 续点没找到（文件被删或改名），本轮从头扫");
        g_off.skipping = false;
        g_off.resumeSkipped = 0;
        OffScanDir(dir, 0);
    }
    if (!g_off.lastDone.empty()) SaveOffScanProgress(g_off.lastDone);
    g_off.running = false;
    LogL(L"离线慢扫描 结束 成功=" + std::to_wstring(g_off.done.load()) + L" 失败=" +
         std::to_wstring(g_off.bad.load()) + L" 共 " + std::to_wstring(g_off.total.load()) +
         L" 续扫跳过=" + std::to_wstring(g_off.resumeSkipped) +
         L" 目录表跳过=" + std::to_wstring(g_off.skippedDirs) + L"个目录/" +
         std::to_wstring(g_off.skippedFiles) + L"张");
    if (g.hwnd) PostMessageW(g.hwnd, WM_APP + 7, (WPARAM)1, 0);
    CoUninitialize();
}

static void StartOffScan(const std::wstring& dir) {
    g_off.stop = true;                                // 先让上一轮退出来，否则下面的 join 会把界面卡住
    if (g_off.th.joinable()) g_off.th.join();
    g_off.stop = false;
    g_off.notified = false;
    g_off.done = 0;
    g_off.bad = 0;
    g_off.total = 0;
    g_off.dir = dir;
    g_off.exif = g.autoExif;
    g_off.targetW = 0;                                // 0 = 每张按自己的宽高比现算
    g_off.lastDone.clear();
    g_off.resumeSkipped = 0;
    g_off.skippedDirs = 0;
    g_off.skippedFiles = 0;
    LoadOffScanProgress();                            // 这个目录扫过就接着上次的位置，不用从第一张重来
    if (g.hwnd) {
        wchar_t t[512];
        GetWindowTextW(g.hwnd, t, 512);
        g_off.titleSave = t;
    }
    g_off.running = true;
    g_off.th = std::thread(OffScanThreadProc, dir, 0);
}

static void StopOffScan() {
    g_off.stop = true;
    if (g_off.th.joinable()) g_off.th.join();
    g_off.running = false;
    if (g.hwnd) UpdateStatusText();
}

// 每秒一拍：先让缩略图栏多长出 20 格（页表跟着目录走），再缩 20 张
static void ThumbFeedTick() {
    if (!g.hwnd || !g.viewMode || g.pages.empty()) return;
    // 当前这张整页还没解出来时，先别往队列里灌缩略图：
    // 300 页的大目录一开就铺满缩略图，解码线程被占满，正图就一直「读取中」。
    {
        int idx = TopPageIndex();
        if (idx >= 0 && idx < (int)g.pages.size()) {
            std::unique_lock<std::mutex> lk(g.m);
            Page& p = g.pages[idx];
            int want = p.dispW < 16 ? 16 : p.dispW;
            if (!PageReady(p, want)) return;
        }
    }
    if (!g.feedDone) {
        int keepScroll = g.scroll, keepThumb = g.thumbScroll;
        FeedMore(20);
        LayoutPages();
        g.scroll = keepScroll;
        g.thumbScroll = keepThumb;
        int ts = MaxThumbScroll();
        if (g.thumbScroll > ts) g.thumbScroll = ts;
        UpdateScrollBar();
    }
    int q = QueueThumbJobs(20);
    // 一个都没投出去：要么全缩完了，要么碰到内存上限；两种情况都停表，
    // 之后滚到哪由 SyncThumbs 补哪
    if (g.feedDone && q == 0) KillTimer(g.hwnd, 6);
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

static void KickThumbs() {
    if (!g.hwnd) return;
    if (!g.viewMode) {
        KillTimer(g.hwnd, 7);
        KillTimer(g.hwnd, 6);
        return;
    }
    if (ThumbGap()) {
        SyncThumbs();                            // 屏幕里那几格永远最优先
        SetTimer(g.hwnd, 7, 400, nullptr);
        QueueThumbJobs(20);                      // 打开文件夹立刻先来 20 张
        SetTimer(g.hwnd, 6, 1000, nullptr);      // 之后每秒 20 张往后面铺
    } else {
        KillTimer(g.hwnd, 7);
        KillTimer(g.hwnd, 6);
    }
}

// ---------------------------------------------------------------- 缩略图多选
// 多选标记与 pages 等长；换目录 / 刷新后长度会对不上，用 MultiEnsure 补齐
static void MultiEnsure() {
    int n = (int)g.pages.size();
    if ((int)g.multi.size() != n) g.multi.resize(n, 0);
}

static bool MultiGet(int i) {
    if (i < 0 || i >= (int)g.multi.size()) return false;
    return g.multi[i] != 0;
}

static void MultiSet(int i, bool v) {
    MultiEnsure();
    if (i < 0 || i >= (int)g.multi.size()) return;
    g.multi[i] = v ? 1 : 0;
}

static int MultiCount() {
    int n = 0;
    for (size_t i = 0; i < g.multi.size(); i++) if (g.multi[i]) n++;
    return n;
}

static void MultiClear() {
    g.multi.assign(g.pages.size(), 0);
    g.multiAnchor = -1;
}

// 取本次批量操作的目标页：有选中就用选中的，没选中就整本
static std::vector<int> BatchTargets(bool* usedAll) {
    std::vector<int> out;
    MultiEnsure();
    for (int i = 0; i < (int)g.pages.size(); i++) if (MultiGet(i)) out.push_back(i);
    if (out.empty()) {
        for (int i = 0; i < (int)g.pages.size(); i++) out.push_back(i);
        if (usedAll) *usedAll = true;
    } else if (usedAll) {
        *usedAll = false;
    }
    return out;
}

// ---------------------------------------------------------------- 三栏分隔条拖动
// 「返回上级」条命中：鼠标在缩略图栏顶部那条上
static bool ThumbBackHit(int x, int y) {
    if (!g.viewMode) return false;
    if (!CanGoUpDir()) return false;
    if (y < 0 || y >= ThumbBackH()) return false;
    return x >= g.treeW && x < g.treeW + g.thumbW;
}

// 缩略图命中：从坐标算出第几格（前面是文件夹/压缩包，后面是页），落在格子外返回 -1
static int ThumbHitTest(int x, int y) {
    if (!g.viewMode || GridCount() == 0) return -1;
    int cellW = ThumbCellW(), cellH = ThumbCellH(), cols = ThumbCols();
    int gap = ThumbGapPx(), pad = ThumbPad();
    int relX = x - g.treeW - pad;
    if (relX < 0) return -1;
    int col = relX / (cellW + gap);
    if (col >= cols) return -1;
    if (relX - col * (cellW + gap) >= cellW) return -1;   // 落在格间缝里
    int relY = y - ThumbBackH();                          // 顶部那条不算进网格
    if (relY < 0) return -1;
    int row = (relY + g.thumbScroll) / cellH;
    if (row < 0) return -1;
    int idx = row * cols + col;
    if (idx < 0 || idx >= GridCount()) return -1;
    return idx;
}

// 让某一格滚进可视区（方向键切换时用）
static void ScrollThumbToIndex(int pageIdx) {
    int rows = ThumbRows(), cols = ThumbCols();
    if (pageIdx < 0 || rows <= 0 || cols <= 0) return;
    int cellH = ThumbCellH();
    int visH = PageAreaH() - ThumbBackH();
    if (visH < cellH) visH = cellH;
    int cell = pageIdx + ExtraCount();       // 前面还有文件夹/压缩包格子，要跟着挪
    int row = cell / cols;
    int top = row * cellH, bottom = top + cellH;
    if (top < g.thumbScroll) g.thumbScroll = top;
    else if (bottom > g.thumbScroll + visH) g.thumbScroll = bottom - visH;
    int m = MaxThumbScroll();
    if (g.thumbScroll < 0) g.thumbScroll = 0;
    if (g.thumbScroll > m) g.thumbScroll = m;
    SyncThumbs();
}

// 点中网格里的文件夹 / 压缩包格子：文件夹就进去，压缩包直接读里面
static void OpenPath(const std::wstring& path);
static void OpenGridExtra(int idx) {
    if (idx < 0 || idx >= (int)g.extras.size()) return;
    std::wstring p = g.extras[idx].path;
    DiagCrumb(L"缩略图打开 " + p);
    if (g.extras[idx].isDir) {
        g.rootDir = p;
        ExpandAncestors(p);
        LoadDir(p, nullptr);
    } else {
        OpenPath(p);
    }
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

static int SplitHitTest(int x, int y) {
    if (!g.viewMode) return 0;
    if (y < 0 || y >= PageAreaH()) return 0;
    int tol = 4;
    if (x >= g.treeW - tol && x <= g.treeW + tol) return 1;
    if (x >= g.treeW + g.thumbW - tol && x <= g.treeW + g.thumbW + tol) return 2;
    return 0;
}

static void ApplySplitDrag(int x) {
    if (!g.viewMode || !g.dragSplit) return;
    int minTree = MulDiv(110, g.dpi, 96);
    int minThumb = MulDiv(150, g.dpi, 96);
    int minPage = MulDiv(300, g.dpi, 96);
    if (g.clientW / 3 > minPage) minPage = g.clientW / 3;
    int maxW;
    if (g.dragSplit == 1) {
        int w = g.dragTree0 + (x - g.dragX0);
        maxW = g.clientW - g.thumbW - minPage;
        if (maxW < minTree) maxW = minTree;
        if (w < minTree) w = minTree;
        if (w > maxW) w = maxW;
        g.treeW = w;
        g.treeWUser = true;
    } else {
        int w = g.dragThumb0 + (x - g.dragX0);
        maxW = g.clientW - g.treeW - minPage;
        if (maxW < minThumb) maxW = minThumb;
        if (w < minThumb) w = minThumb;
        if (w > maxW) w = maxW;
        g.thumbW = w;
        g.thumbWUser = true;
    }
    LayoutPages();          // 让正图区按新宽度重排（拖动中不排解码，松手才真正重解码）
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

static void EndSplitDrag() {
    if (!g.dragSplit) return;
    g.dragSplit = 0;
    ReleaseCapture();
    SaveConfig();
    RelayoutAndRedraw();
    KickThumbs();
}

static void DrawSplitBars(HDC dc, int areaH) {
    if (!g.viewMode) return;
    COLORREF c1 = (g.dragSplit == 1) ? RGB(0x1A, 0x73, 0xE8) : RGB(0xCD, 0xCD, 0xCD);
    COLORREF c2 = (g.dragSplit == 2) ? RGB(0x1A, 0x73, 0xE8) : RGB(0xCD, 0xCD, 0xCD);
    HBRUSH b1 = CreateSolidBrush(c1);
    HBRUSH b2 = CreateSolidBrush(c2);
    RECT r1 = { g.treeW - 2, 0, g.treeW + 1, areaH };
    RECT r2 = { g.treeW + g.thumbW - 2, 0, g.treeW + g.thumbW + 1, areaH };
    FillRect(dc, &r1, b1);
    FillRect(dc, &r2, b2);
    DeleteObject(b1);
    DeleteObject(b2);
}

static void FeedIfNearEnd() {
    if (g.feedDone || g.feedBusy || g.pages.empty()) return;
    int pa = PageAreaH();
    LogL(L"feedcheck scroll=" + std::to_wstring(g.scroll) + L" total=" + std::to_wstring(g.totalH) +
         L" pa=" + std::to_wstring(pa) + L" pages=" + std::to_wstring(g.pages.size()));
    if (g.totalH - (g.scroll + pa) > pa + pa / 2) return;   // 离底部还远就不读，省得白扫盘
    g.feedBusy = true;
    size_t before = g.pages.size();
    // 小图一屏能看十几二十张，一次只补 5 张会一直追不上滚动；按一屏的量补一批。
    int wantFeed = kFirstBatch * 4;
    int added = FeedMore(wantFeed);
    g.feedBusy = false;
    if (added <= 0) return;
    ProbeAppend(g.pages, before);      // 新页先补真实尺寸，否则布局只有默认 400×600 的怪尺寸
    int keep = g.scroll;
    LayoutPages();
    g.scroll = keep;
    UpdateScrollBar();
    UpdateStatusText();
    SyncVisible();
    SyncThumbs();
    KickThumbs();
    if (g.viewMode) {                  // 缩略图栏跟着当前页走，别让新读的图留在看不见的下方
        int cols = ThumbCols() > 0 ? ThumbCols() : 1;
        int want = ((TopPageIndex() + ExtraCount()) / cols) * ThumbCellH();
        int tm = MaxThumbScroll();
        if (want > tm) want = tm;
        if (want < 0) want = 0;
        g.thumbScroll = want;
    }
    InvalidateRect(g.hwnd, nullptr, FALSE);
    LogL(L"feed +" + std::to_wstring(added) + L" pages=" + std::to_wstring(g.pages.size()) +
         L" left=" + std::to_wstring(g.feedNames.size() - g.feedNext) +
         L" subs=" + std::to_wstring(g.feedSubs.size() - g.feedSubIdx) +
         L" newSize=" + std::to_wstring(g.pages[before].natW) + L"x" + std::to_wstring(g.pages[before].natH) +
         (g.feedDone ? L" done" : L""));
}

// 版面重排时别让画面乱跳：记住当前顶部的页和页内偏移，排完再把这页贴回顶部
static void RelayoutKeepTop() {
    int anchor = TopPageIndex();
    int off = 0, ah = 0;
    if (anchor >= 0 && anchor < (int)g.pages.size()) {
        off = g.scroll - g.pages[anchor].y;
        ah = g.pages[anchor].dispH;
        if (off < 0) off = 0;
        if (ah > 0 && off > ah) off = ah;
    }
    LayoutPages();
    if (anchor >= 0 && anchor < (int)g.pages.size()) {
        int y = g.pages[anchor].y + off;
        int m = MaxScroll();
        g.scroll = y < 0 ? 0 : (y > m ? m : y);
    } else {
        g.scroll = 0;
    }
    UpdateScrollBar();
    UpdateStatusText();
    SyncVisible();
    SyncThumbs();
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

// 尺寸探测：打开目录时只查缓存（纯内存），一个文件头都不在界面线程读；
// 没命中的页由计时器投给后台线程慢慢补。慢盘上「打开就卡成无响应」主要就是这里。
static void StartSizeProbe() {
    SizeCacheLoad();
    int n = (int)g.pages.size();
    int miss = 0;
    for (int i = 0; i < n; i++) {
        Page& p = g.pages[i];
        if (p.natW > 0 && p.natH > 0) continue;
        if (!SizeCacheApply(p)) miss++;
    }
    g.probeNext = 0;
    g.probeTotal = n;
    g.probeTick = 0;
    if (miss > 0 && g.hwnd) SetTimer(g.hwnd, 13, 20, nullptr);
}

// 尺寸探测：界面线程只「查缓存 + 投任务」，真正开文件读头的活交给后台解码线程。
// 以前是在界面线程里 WIC 开文件，慢盘（外接盘/休眠盘）上一张就能卡住界面几秒，
// 连续几张就是「无响应」→ Windows 直接把进程杀掉。
static void ProbeTick() {
    int n = (int)g.pages.size();
    if (g.probeNext < 0 || g.probeTotal <= 0 || g.probeNext >= g.probeTotal || g.probeNext >= n) {
        if (g.hwnd) KillTimer(g.hwnd, 13);
        g.probeNext = -1;
        return;
    }
    int i = g.probeNext;
    int enq = 0;
    {
        std::unique_lock<std::mutex> lk(g.m);
        while (i < g.probeTotal && i < n && enq < 6) {
            if (g.q.size() >= 200) break;       // 后台队列积压得离谱才停（探尺寸排在正图之后、缩略图之前，不会被挤掉）
            Page& p = g.pages[i];
            if (p.natW > 0 || p.natH > 0) { i++; continue; }
            if (p.probePend) { i++; continue; }
            if (SizeCacheApply(p)) { i++; continue; }     // 缓存命中，纯内存，不碰盘
            p.probePend = 1;
            Job jb = { i, 2, 0, g.gen, -1 };
            g.q.push_back(jb);
            i++; enq++;
        }
    }
    if (enq) g.cv.notify_all();
    g.probeNext = i;
    g.probeTick++;
    bool done = (i >= g.probeTotal || i >= n);
    if (done) {
        if (g.hwnd) KillTimer(g.hwnd, 13);
        g.probeNext = -1;
    }
    // 版面不用每拍重排：探测结果回来时（WM_APP+6）会重排一次
}

// 换书/换目录后把左树定位到当前这一本：祖先先展开，再把这一行滚进可视区（尽量居中）
static void RevealTreePath(const std::wstring& path) {
    if (path.empty() || g.nodes.empty()) return;
    int row = -1;
    for (size_t i = 0; i < g.nodes.size(); i++) {
        if (_wcsicmp(g.nodes[i].path.c_str(), path.c_str()) == 0) { row = (int)i; break; }
    }
    if (row < 0) return;
    int visH = PageAreaH();
    if (visH < 1) return;
    int top = row * g.rowH, bottom = top + g.rowH;
    if (top >= g.treeScroll && bottom <= g.treeScroll + visH) return;   // 已经在视野里就不动
    g.treeScroll = top - (visH - g.rowH) / 2;
    int m = MaxTreeScroll();
    if (g.treeScroll < 0) g.treeScroll = 0;
    if (g.treeScroll > m) g.treeScroll = m;
}

static void AfterLoad(const std::wstring* jumpToName) {
    LogL(L"AfterLoad dir=[" + g.dir + L"] pages=" + std::to_wstring(g.pages.size()) +
         L" feedDone=" + std::to_wstring(g.feedDone ? 1 : 0));
    StartSizeProbe();
    g.selIndex = -1;
    MultiClear();          // 换目录 / 刷新后旧的选中不再有意义
    LayoutPages();
    g.scroll = 0;
    UpdateScrollBar();
    UpdateStatusText();
    BuildTree();
    RevealTreePath(g.dir);       // 读到下一本 / 上一本时，左树跟着定位到这一本
    InvalidateRect(g.hwnd, nullptr, FALSE);
    SyncVisible();
    SyncThumbs();
    KickThumbs();
    StartSlowScan(true);          // 换书/换目录：按本目录记录的位置续扫，没记录就从头
    if (jumpToName) {
        for (size_t i = 0; i < g.pages.size(); i++) {
            if (_wcsicmp(g.pages[i].name.c_str(), jumpToName->c_str()) == 0 ||
                _wcsicmp(g.pages[i].fsPath.c_str(), jumpToName->c_str()) == 0) {
                ScrollTo(g.pages[i].y);
                if (g.viewMode) {
                    g.thumbScroll = (((int)i + ExtraCount()) / ThumbCols()) * ThumbCellH();
                    int tm = MaxThumbScroll();
                    if (g.thumbScroll > tm) g.thumbScroll = tm;
                }
                UpdateStatusText();
                break;
            }
        }
    }
    if (!jumpToName && g.pendingRestore) {
        // 每本书各自的位置：有记录就回到那本书上次看到的地方（页内位置按千分比还原），
        // 没记录就停在开头。以前那个全局 [app] pos 不再用，同一本不会再被别的书顶掉。
        g.pendingRestore = false;
        RestorePosFor(BookPathNow());
    }
}

static void ResetSources() {
    CloseAllZips();
    g.sources.clear();
    g.curSrc = 0;
    g.chainIdx = 0;
}

static void PushSource(int kind, const std::wstring& path, const std::wstring& label, const std::wstring& origin, int arc) {
    Source s;
    s.kind = kind;
    s.path = path;
    s.label = label;
    s.origin = origin;
    s.arc = arc;
    g.sources.push_back(s);
}

static void NoImagesText(const std::wstring& what) {
    g.stFile = what;
    g.stInfo = g.dir;
    g.stPage.clear();
    g.stZoom.clear();
    BuildTree();
    UpdateScrollBar();
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

static void LoadDir(const std::wstring& dir, const std::wstring* jumpTo) {
    UiScoped op(L"LoadDir 打开目录 " + dir);
    DWORD tLoad = GetTickCount();
    DiagCrumb(L"打开目录 " + dir);
    bool sameBook = ReopeningSameBook(0, dir);   // 得在 ResetSources 之前问
    bool goUp = !sameBook && GoingUpToParent(dir);   // 返回上级：排序留着
    // 离开当前目录前，把它当时的排序记下来，等会儿返回上一层要按原样还回去
    std::wstring prevDir;
    if (!sameBook && !g.sources.empty() && g.curSrc >= 0 && g.curSrc < (int)g.sources.size() &&
        g.sources[g.curSrc].kind == 0)
        prevDir = g.sources[g.curSrc].path;
    ClearPages();
    ResetSources();
    if (!sameBook) {
        if (!prevDir.empty()) DirSortRemember(prevDir, g.sortMode);
        if (goUp) {
            int back = DirSortRecall(dir);                 // 回上一层：还原那一层原来的排序
            if (back >= 0) g.sortMode = back;
        } else if (!HasChildEntries(dir)) {
            NormalizeSortOnOpen();                         // 纯图片的一层：文件名序
        }
        // 目录里还有子文件夹：进去时保持当前排序（文件夹始终排在最上面）
        DiagCrumb(L"排序=" + std::to_wstring(g.sortMode) + L" sameBook=" + std::to_wstring(sameBook ? 1 : 0) +
                  L" up=" + std::to_wstring(goUp ? 1 : 0));
        LogL(L"[sort] dir=" + dir + L" mode=" + std::to_wstring(g.sortMode) +
             L" up=" + std::to_wstring(goUp ? 1 : 0) + L" same=" + std::to_wstring(sameBook ? 1 : 0));
    }
    g.dir = dir;
    g.rootDir = dir;
    CollapseToBranch(dir);      // 切文件夹时把上一支收起，树里只留当前这一支
    ExpandAncestors(dir);
    g.arcLabel.clear();
    CollectExtras(dir, g.extras);
    SortExtrasByMark();         // 选中「按标记状态」时，文件夹格子按 TabExplorer 的标记归组
    PushSource(0, dir, FileNameOf(dir), dir, -1);
    FeedReset();
    g.feedCurDir = dir;
    // 图多的目录不能一上来就全建页：几千张时探测尺寸会把界面卡在「读取中」。
    // 策略：先扫一遍文件名拿总数（很快），超过 1000 张就只先建排序前 100 页，
    // 剩下的名字留在 feedNames，滚动到底再一页页续；1000 张以内仍是最初的 5 页。
    {
        std::vector<std::wstring> names;
        ListImageNames(dir, names);
        g.totalImgs = (int)names.size();
        size_t first = names.size() > 1200 ? 200 : names.size();   // 建页只是取文件名+文件大小，很便宜；再大的目录才分批（几千张才会一次探测卡住）
        if (first > names.size()) first = names.size();
        for (size_t i = 0; i < first; i++) {
            Page pg;
            MakePage(dir, names[i], L"", pg);
            g.pages.push_back(pg);
        }
        g.feedNames.assign(names.begin() + first, names.end());
        g.feedDone = g.feedNames.empty();
    }
    // 双击某张图打开：目标图很可能排在首批之后，继续往后喂页直到它出现，
    // 除非目标图在很后面 —— 那种情况宁可从第一张看起，也不要把几千页全建出来。
    if (jumpTo && !g.pages.empty()) {
        int guard = 0;
        while (!g.feedDone && !PagesContainPath(*jumpTo) && g.pages.size() < 400 && guard++ < 8)
            FeedMore(64);
    }
    if (g.pages.empty()) {
        // 这个目录自己没图片，就保持空着：缩略图栏不塞任何东西，也不自动去挖子目录
        // （以前漫画模式会往下收 1~3 层子目录的图，结果点「返回上级」到一本没有图的上级目录时，
        //  缩略图里突然灌进一堆别的书的图，看着像加载错了。接下一本只在读完当前这本时才发生。）
        g.feedRecursive = false;
        g.feedDone = true;
        // 但下面的子文件夹和压缩包照旧要在网格里列出来，方便继续往下点
        if (!g.extras.empty()) {
            AfterLoad(jumpTo);
            PerfMark("LoadDir(只有文件夹)", tLoad);
            return;
        }
    }
    if (g.pages.empty()) {
        NoImagesText(L"这里没有图片，点左边的文件夹继续往下找");
        return;
    }
    if (!g.pages.empty()) LogL(L"LoadDir pages=" + std::to_wstring(g.pages.size()) +
                               L" feedLeft=" + std::to_wstring(g.feedNames.size()) +
                               L" subs=" + std::to_wstring(g.feedSubs.size()) +
                               (g.feedDone ? L" done" : L""));
    AfterLoad(jumpTo);
    PerfMark("LoadDir(整本重扫+探测)", tLoad);
}

static bool LoadZipFile(const std::wstring& path) {
    bool sameBook = ReopeningSameBook(1, path);  // 换排序重扫同一个包时，排序得留着
    if (!sameBook) { SavePosNow(); g.pendingRestore = true; }   // 上一本的位置存下来，这本打开后按它自己的记录还原
    // 进压缩包前把外层目录当时的排序记下来，返回上级时还回去
    std::wstring prevDir;
    if (!sameBook && !g.sources.empty() && g.curSrc >= 0 && g.curSrc < (int)g.sources.size() &&
        g.sources[g.curSrc].kind == 0)
        prevDir = g.sources[g.curSrc].path;
    ClearPages();
    ResetSources();
    if (!sameBook) {
        if (!prevDir.empty()) DirSortRemember(prevDir, g.sortMode);
        NormalizeSortOnOpen();        // 真换了包才落回文件名序
    }
    g.extras.clear();
    g.dir = DirNameOf(path);
    g.arcLabel = FileNameOf(path);
    CollapseToBranch(g.dir);    // 进压缩包也算换文件夹，上一支同样收起
    ExpandAncestors(g.dir);
    int arc = AddZip(path);
    LogL(L"LoadZipFile [" + path + L"] AddZip=" + std::to_wstring(arc));
    if (arc < 0) {
        g.stFile = L"打不开这个压缩包";
        g.stInfo = path;
        BuildTree();
        UpdateScrollBar();
        InvalidateRect(g.hwnd, nullptr, FALSE);
        return false;
    }
    PushSource(1, path, FileNameOf(path), path, arc);
    ListZipImages(arc, g.pages);
    LogL(L"ListZipImages pages=" + std::to_wstring(g.pages.size()));
    if (g.pages.empty()) {
        g.stFile = L"压缩包里没有图片";
        g.stInfo = path;
        BuildTree();
        UpdateScrollBar();
        InvalidateRect(g.hwnd, nullptr, FALSE);
        return false;
    }
    AfterLoad(nullptr);
    return true;
}

// ---------------------------------------------------------------- 外部解压（7z / rar）
static std::wstring ProgDir(const wchar_t* envName) {
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(envName, buf, MAX_PATH);
    return (n > 0 && n < MAX_PATH) ? std::wstring(buf) : L"";
}

static std::wstring FindTool(const std::vector<std::wstring>& names) {
    std::vector<std::wstring> dirs;
    std::wstring pf = ProgDir(L"ProgramFiles");
    std::wstring pf86 = ProgDir(L"ProgramFiles(x86)");
    std::wstring pf64 = ProgDir(L"ProgramW6432");
    if (!pf.empty()) { dirs.push_back(pf + L"\\7-Zip"); dirs.push_back(pf + L"\\WinRAR"); }
    if (!pf86.empty()) { dirs.push_back(pf86 + L"\\7-Zip"); dirs.push_back(pf86 + L"\\WinRAR"); }
    if (!pf64.empty() && pf64 != pf) { dirs.push_back(pf64 + L"\\7-Zip"); dirs.push_back(pf64 + L"\\WinRAR"); }
    dirs.push_back(ExeDir());
    dirs.push_back(Join(ExeDir(), L"tools"));
    for (size_t d = 0; d < dirs.size(); d++)
        for (size_t i = 0; i < names.size(); i++) {
            std::wstring p = Join(dirs[d], names[i].c_str());
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
        }
    wchar_t pathBuf[8192];
    if (GetEnvironmentVariableW(L"PATH", pathBuf, 8192) > 0) {
        std::wstring ps(pathBuf);
        size_t start = 0;
        while (start < ps.size()) {
            size_t k = ps.find(L';', start);
            std::wstring one = ps.substr(start, (k == std::wstring::npos ? ps.size() : k) - start);
            start = (k == std::wstring::npos) ? ps.size() : k + 1;
            if (one.empty()) continue;
            for (size_t i = 0; i < names.size(); i++) {
                std::wstring p = Join(one, names[i].c_str());
                if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
            }
        }
    }
    return L"";
}

static std::wstring QuoteArg(const std::wstring& s) { return L"\"" + s + L"\""; }

static bool RunAndWait(const std::wstring& cmdline) {
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    ZeroMemory(&pi, sizeof(pi));
    std::vector<wchar_t> buf(cmdline.begin(), cmdline.end());
    buf.push_back(L'\0');
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi))
        return false;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return code == 0;
}

static bool DirHasFiles(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool has = false;
    do {
        if (SkipHiddenEntry(fd)) continue;
        has = true;
        break;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return has;
}

static std::wstring ExtractArchive(const std::wstring& arc, std::wstring* err) {
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(arc.c_str(), GetFileExInfoStandard, &fa)) {
        if (err) *err = L"文件不存在";
        return L"";
    }
    wchar_t tag[128];
    swprintf(tag, 128, L"%08x_%08x",
             (unsigned)fa.ftLastWriteTime.dwLowDateTime, (unsigned)fa.ftLastWriteTime.dwHighDateTime);

    std::wstring base = ExeDir() + L"\\extract_cache";
    std::wstring dest = base + L"\\" + StemOf(arc) + L"_" + tag;
    if (DirHasFiles(dest)) return dest;

    std::wstring unrar = FindTool({ L"UnRAR.exe", L"unrar.exe" });
    std::wstring sevenz = FindTool({ L"7z.exe", L"7za.exe", L"7zr.exe" });
    std::wstring winrar = FindTool({ L"WinRAR.exe", L"rar.exe" });

    CreateDirectoryW(base.c_str(), nullptr);
    CreateDirectoryW(dest.c_str(), nullptr);

    if (sevenz.empty() && winrar.empty() && unrar.empty()) {
        if (err) *err = L"没找到 7z.exe / WinRAR.exe / UnRAR.exe";
        return L"";
    }

    bool ok = false;
    std::wstring why;
    std::wstring ext = LowerExt(arc);

    if (!sevenz.empty()) {
        ok = RunAndWait(QuoteArg(sevenz) + L" x -y -bd -o" + QuoteArg(dest) + L" " + QuoteArg(arc));
        if (!ok) why = L"7z 解压失败";
    }
    if (!ok && !winrar.empty()) {
        ok = RunAndWait(QuoteArg(winrar) + L" x -y -ibck " + QuoteArg(arc) + L" " + QuoteArg(dest + L"\\"));
        if (!ok) why = L"WinRAR 解压失败";
    }
    if (!ok && !unrar.empty() && (ext == L"rar" || ext == L"cbr")) {
        ok = RunAndWait(QuoteArg(unrar) + L" x -y -o+ " + QuoteArg(arc) + L" " + QuoteArg(dest + L"\\"));
        if (!ok) why = L"UnRAR 解压失败";
    }

    if (!ok || !DirHasFiles(dest)) {
        if (err) *err = why.empty() ? L"解压后没有文件" : why;
        return L"";
    }
    return dest;
}

// 7z / rar / cbr：先用 libarchive 进程内直读（不落盘、不依赖外部 7z/WinRAR）；
// 只有 libarchive 打不开（比如少见的压缩方法 / 加密包）才退回外部解压到缓存的兜底路。
static bool LoadExtArchive(const std::wstring& path) {
    bool sameBook = ReopeningSameBook(3, path);
    if (!sameBook) { SavePosNow(); g.pendingRestore = true; }
    std::wstring prevDir;
    if (!sameBook && !g.sources.empty() && g.curSrc >= 0 && g.curSrc < (int)g.sources.size() &&
        g.sources[g.curSrc].kind == 0)
        prevDir = g.sources[g.curSrc].path;
    ClearPages();
    ResetSources();
    if (!sameBook) {
        if (!prevDir.empty()) DirSortRemember(prevDir, g.sortMode);
        NormalizeSortOnOpen();
    }
    g.extras.clear();
    g.dir = DirNameOf(path);
    g.arcLabel = FileNameOf(path);
    CollapseToBranch(g.dir);
    ExpandAncestors(g.dir);

    int ai = AddLibArc(path);
    if (ai >= 0 && ListLibImages(ai, g.pages) && !g.pages.empty()) {
        LogL(L"LoadExtArchive 直读 [" + path + L"] pages=" + std::to_wstring(g.pages.size()) +
             L" libarc=" + std::to_wstring(ai));
        PushSource(3, path, FileNameOf(path), path, ai);
        AfterLoad(nullptr);
        return true;
    }

    // 兜底：外部 7z / WinRAR / UnRAR 解到缓存目录再当文件夹读
    LogL(L"LoadExtArchive 直读失败，改用外部解压 [" + path + L"]");
    g.pages.clear();
    std::wstring err;
    std::wstring out = ExtractArchive(path, &err);
    if (out.empty()) {
        g.stFile = L"打不开这个压缩包";
        g.stInfo = err;
        BuildTree();
        UpdateScrollBar();
        InvalidateRect(g.hwnd, nullptr, FALSE);
        return false;
    }
    PushSource(2, out, FileNameOf(path), path, -1);
    ListImagesRecursive(out, L"", g.pages);
    if (g.pages.empty()) {
        g.stFile = L"压缩包里没有图片";
        g.stInfo = path;
        BuildTree();
        UpdateScrollBar();
        InvalidateRect(g.hwnd, nullptr, FALSE);
        return false;
    }
    AfterLoad(nullptr);
    return true;
}

static void OpenPath(const std::wstring& path) {
    LogL(L"OpenPath [" + path + L"]");
    DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) return;
    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        g.rootDir = path;
        ExpandAncestors(path);
        LoadDir(path, nullptr);
        return;
    }
    std::wstring ext = LowerExt(path);
    if (ext == L"zip" || ext == L"cbz") LoadZipFile(path);
    else if (ext == L"7z" || ext == L"rar" || ext == L"cbr") LoadExtArchive(path);
    else if (IsImage(path)) {
        g.dir = DirNameOf(path);
        if (g.rootDir.empty()) g.rootDir = g.dir;
        LoadDir(g.dir, &path);
    }
}

// ---------------------------------------------------------------- 目录树
static std::vector<std::wstring> ListSubDirs(const std::wstring& dir) {
    std::vector<GridExtra> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return std::vector<std::wstring>();
    do {
        if (SkipHiddenEntry(fd)) continue;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        GridExtra x;
        x.name = fd.cFileName;
        x.path = Join(dir, fd.cFileName);
        x.isDir = true;
        x.t = ((unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
        out.push_back(x);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    // 目录树始终按文件名（自然序）排，不跟缩略图的「修改时间」排序走：
    // 时间序是给图片挑顺序看的，目录树要的是位置稳定，翻书时别一边看一边换地方
    std::sort(out.begin(), out.end(), [](const GridExtra& a, const GridExtra& b) {
        bool fa = IsFinalName(a.name), fb = IsFinalName(b.name);
        if (fa != fb) return !fa;
        return NaturalCmp(a.name, b.name) < 0;
    });
    std::vector<std::wstring> names;
    names.reserve(out.size());
    for (size_t i = 0; i < out.size(); i++) names.push_back(out[i].name);
    return names;
}

static int CountSubDirs(const std::wstring& dir) {
    return (int)ListSubDirs(dir).size();
}

// ---------------------------------------------------------------- 「作者 漫画名」识别
// 分隔符可配置（空格 / 下划线 / 竖线），取最靠左的那个；返回位置，同时带回实际字符
static size_t SepPosOf(const std::wstring& name, wchar_t* outSep) {
    size_t best = std::wstring::npos;
    wchar_t bs = 0;
    const wchar_t cand[] = { L' ', L'_', L'|' };
    for (int i = 0; i < 3; i++) {
        if (!(g.orgSep & (1 << i))) continue;
        size_t k = name.find(cand[i]);
        if (k != std::wstring::npos && (best == std::wstring::npos || k < best)) { best = k; bs = cand[i]; }
    }
    if (outSep) *outSep = bs;
    return best;
}

// 文件夹名形如「作者<分隔符>漫画名」时取出作者；不像的返回空
static std::wstring AuthorOf(const std::wstring& name) {
    wchar_t sep = 0;
    size_t k = SepPosOf(name, &sep);
    if (k == std::wstring::npos || k == 0) return L"";
    std::wstring a = name.substr(0, k);
    while (!a.empty() && (a[a.size() - 1] == L' ')) a.erase(a.size() - 1);
    std::wstring t = name.substr(k + 1);
    while (!t.empty() && t[0] == L' ') t.erase(0, 1);
    if (t.empty() || a.empty() || a.size() > 24) return L"";
    std::wstring l;
    for (size_t i = 0; i < a.size(); i++) l.push_back((wchar_t)towlower((wint_t)a[i]));
    // 「Vol 01」「第 12 话」这类序列词不能当作者
    static const wchar_t* bad[] = { L"vol", L"vol.", L"ch", L"ch.", L"chapter", L"part", L"pt", L"ep", L"eps",
                                    L"season", L"s", L"no", L"no.", L"final", L"end", L"sp", L"ova",
                                    L"第", L"卷", L"话", L"册", L"集", L"篇", L"章", L"部", L"册子" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        if (l == bad[i]) return L"";
    bool hasWord = false, allDigit = true;
    for (size_t i = 0; i < a.size(); i++) {
        if (iswalpha(a[i]) || a[i] >= 0x2E80) hasWord = true;
        if (!iswdigit(a[i])) allDigit = false;
    }
    // 作者名允许纯数字（如「07 某漫画」），但至少 2 位，避免把「1 册」之类当作者
    if (!hasWord && !(allDigit && a.size() >= 2)) return L"";
    return a;
}

// 分隔符之后的漫画名
static std::wstring TitleOf(const std::wstring& name) {
    wchar_t sep = 0;
    size_t k = SepPosOf(name, &sep);
    if (k == std::wstring::npos) return name;
    size_t b = k + 1;
    while (b < name.size() && name[b] == L' ') b++;
    if (b >= name.size()) return name;
    return name.substr(b);
}

// 子目录/文件名里不能出现的字符，统一换成空格
static std::wstring SafeName(const std::wstring& s) {
    std::wstring o;
    for (size_t i = 0; i < s.size(); i++) {
        wchar_t c = s[i];
        if (c == L'|' || c == L'/' || c == L'\\' || c == L':' || c == L'*' || c == L'?' || c == L'"' ||
            c == L'<' || c == L'>') o.push_back(L' ');
        else o.push_back(c);
    }
    while (!o.empty() && o[o.size() - 1] == L' ') o.erase(o.size() - 1);
    while (!o.empty() && o[0] == L' ') o.erase(0, 1);
    return o;
}

// 目录里的压缩包（zip/cbz/7z/rar/cbr），要在左侧树里当文件节点列出来
static std::vector<std::wstring> ListArchiveFiles(const std::wstring& dir) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (SkipHiddenEntry(fd)) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!IsArchiveName(fd.cFileName)) continue;
        out.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(out.begin(), out.end(), [](const std::wstring& a, const std::wstring& b) {
        bool fa = IsFinalName(a), fb = IsFinalName(b);
        if (fa != fb) return !fa;
        return NaturalCmp(a, b) < 0;
    });
    return out;
}

static bool HasKids(const std::wstring& dir) {
    if (CountSubDirs(dir) > 0) return true;
    return !ListArchiveFiles(dir).empty();
}

// 该目录自身（不含子目录）有没有图片，用来决定点目录时要不要直接加载
static bool DirHasImages(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (SkipHiddenEntry(fd)) continue;
        if (IsImage(fd.cFileName)) { found = true; break; }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

// 系统的已知文件夹（桌面/下载/文档/图片/音乐/视频），中文系统也能拿到真实路径
static std::wstring KnownFolder(const GUID& id) {
    wchar_t* p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) out = p;
    if (p) CoTaskMemFree(p);
    return out;
}

// 顶层就列所有盘符（不用再先"选文件夹"，直接一层层点下去）
static std::vector<std::wstring> ListDrives() {    std::vector<std::wstring> out;
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; i++) {
        if (!(mask & (1u << i))) continue;
        wchar_t p[4] = { (wchar_t)(L'A' + i), L':', L'\\', 0 };
        UINT t = GetDriveTypeW(p);
        if (t == DRIVE_UNKNOWN || t == DRIVE_NO_ROOT_DIR) continue;
        out.push_back(std::wstring(p));
    }
    return out;
}

// 把某个目录的所有上级（一直到盘符根）都标记展开，树里就能看到它
static void ExpandAncestors(const std::wstring& dir) {
    if (dir.empty()) return;
    std::wstring p = dir;
    for (int guard = 0; guard < 40; guard++) {
        g.expanded.insert(p);
        size_t k = p.find_last_of(L'\\');
        if (k == std::wstring::npos || k == 0) break;
        std::wstring up = p.substr(0, k);
        if (up.size() == 2 && up[1] == L':') up += L'\\';      // E: → E:\
        if (up.size() <= 2) { g.expanded.insert(up); break; }
        if (up == p) break;
        p = up;
    }
}

// 左侧文件树只保留「当前这一支」：切到别的文件夹时把上一个文件夹收起，
// 免得一路点下去整棵树越摊越长、滚都滚不到当前这本。
// 快速访问 / 此电脑 / 盘符根这些入口节点保留用户原本的展开状态，不参与收起。
static void CollapseToBranch(const std::wstring& dir) {
    if (dir.empty()) return;
    std::set<std::wstring> keep;
    std::wstring removed;
    std::wstring p = dir;
    for (int guard = 0; guard < 40; guard++) {
        keep.insert(p);
        size_t k = p.find_last_of(L'\\');
        if (k == std::wstring::npos || k == 0) break;
        std::wstring up = p.substr(0, k);
        if (up.size() == 2 && up[1] == L':') up += L'\\';
        if (up.size() <= 2) { keep.insert(up); break; }
        if (up == p) break;
        p = up;
    }
    for (std::set<std::wstring>::iterator it = g.expanded.begin(); it != g.expanded.end(); ) {
        const std::wstring& key = *it;
        bool entry = (key == L"::quick" || key == L"::computer" ||
                      (key.size() == 3 && key[1] == L':' && key[2] == L'\\'));
        if (entry || keep.count(key)) { ++it; continue; }
        removed += FileNameOf(key);
        removed += L" ";
        it = g.expanded.erase(it);
    }
    if (!removed.empty())
        LogL(L"[tree] 收起上一支：" + removed + L"| 保留 " + std::to_wstring(g.expanded.size()) + L" 个");
}

static void WalkTree(const std::wstring& dir, int depth) {
    std::vector<std::wstring> subs = ListSubDirs(dir);
    // 「作者 漫画名」：同一层里同一作者出现 ≥2 次才收进作者节点，单个的不动（避免误判）
    std::map<std::wstring, std::vector<size_t> > byAuth;
    for (size_t i = 0; i < subs.size(); i++) {
        std::wstring a = AuthorOf(subs[i]);
        if (a.empty()) continue;
        byAuth[a].push_back(i);
    }
    std::map<std::wstring, bool> emitted;
    for (size_t i = 0; i < subs.size(); i++) {
        std::wstring a = AuthorOf(subs[i]);
        if (!a.empty() && byAuth[a].size() >= 2) {
            if (emitted[a]) continue;
            emitted[a] = true;
            LogL(L"author group [" + a + L"] n=" + std::to_wstring(byAuth[a].size()));
            TreeNode gn;
            gn.path = L"::author|" + dir + L"|" + a;
            gn.name = a + L"（" + std::to_wstring(byAuth[a].size()) + L"）";
            gn.depth = depth;
            gn.hasSub = true;
            gn.isGroup = true;
            gn.iconKey = L"::{59031A47-3F72-44A7-89C5-5595FE6B30EE}";   // 用户/作者图标
            gn.expanded = g.expanded.count(gn.path) > 0;
            g.nodes.push_back(gn);
            if (gn.expanded) {
                for (size_t k = 0; k < byAuth[a].size(); k++) {
                    std::wstring nm = subs[byAuth[a][k]];
                    TreeNode n;
                    n.path = Join(dir, nm.c_str());
                    n.name = nm;
                    n.depth = depth + 1;
                    n.hasSub = true;
                    n.expanded = g.expanded.count(n.path) > 0;
                    g.nodes.push_back(n);
                    if (n.expanded) WalkTree(n.path, depth + 2);
                }
            }
            continue;
        }
        std::wstring p = Join(dir, subs[i].c_str());
        TreeNode n;
        n.path = p;
        n.name = subs[i];
        n.depth = depth;
        n.hasSub = true;                     // 三角一律显示，展开时才真正读盘
        n.expanded = g.expanded.count(p) > 0;
        g.nodes.push_back(n);
        if (n.expanded) WalkTree(p, depth + 1);
    }
    // 同一层目录之后，列出这一层的压缩包（点一下就直接打开）
    std::vector<std::wstring> arcs = ListArchiveFiles(dir);
    for (size_t i = 0; i < arcs.size(); i++) {
        TreeNode n;
        n.path = Join(dir, arcs[i].c_str());
        n.name = arcs[i];
        n.depth = depth;
        n.hasSub = false;
        n.expanded = false;
        n.isFile = true;
        g.nodes.push_back(n);
    }
}

// 直接向 shell 要「快速访问」的那一份列表（含用户自己固定的文件夹 + 常用项），
// 就是资源管理器左边显示的那组，不是写死的六个标准文件夹
static std::vector<std::pair<std::wstring, std::wstring>> QuickAccessItems() {
    std::vector<std::pair<std::wstring, std::wstring>> out;
    PIDLIST_ABSOLUTE pidl = nullptr;
    IShellFolder* desk = nullptr;
    if (SUCCEEDED(SHGetDesktopFolder(&desk)) && desk) {
        DWORD eaten = 0;
        const wchar_t* names[2] = { L"::{679F85CB-0220-4080-B29B-5540CC05AAB6}",
                                    L"shell:::{679F85CB-0220-4080-B29B-5540CC05AAB6}" };
        for (int k = 0; k < 2 && !pidl; k++) {
            HRESULT h = desk->ParseDisplayName(nullptr, nullptr, (LPWSTR)names[k], &eaten, &pidl, nullptr);
            LogL(L"QA parse#" + std::to_wstring(k) + L" hr=" + std::to_wstring((long)h));
        }
    }
    if (!pidl) {
        HRESULT h2 = SHParseDisplayName(L"shell:::{679F85CB-0220-4080-B29B-5540CC05AAB6}", nullptr, &pidl, 0, nullptr);
        LogL(L"QA SHParse shell hr=" + std::to_wstring((long)h2));
    }
    if (!pidl) {
        if (desk) desk->Release();
        return out;
    }
    if (desk) desk->Release();
    IShellFolder* psf = nullptr;
    HRESULT hr = SHBindToObject(nullptr, pidl, nullptr, IID_PPV_ARGS(&psf));
    if (FAILED(hr) || !psf) {
        LogL(L"QA bind failed");
        CoTaskMemFree(pidl);
        return out;
    }
    IEnumIDList* en = nullptr;
    if (SUCCEEDED(psf->EnumObjects(nullptr, SHCONTF_FOLDERS, &en)) && en) {
        LPITEMIDLIST child = nullptr;
        while (en->Next(1, &child, nullptr) == S_OK && child) {
            PIDLIST_ABSOLUTE abs = ILCombine(pidl, child);
            std::wstring name, path;
            if (abs) {
                wchar_t buf[MAX_PATH * 2] = { 0 };
                if (SHGetPathFromIDListW(abs, buf)) path = buf;
                ILFree(abs);
            }
            SHFILEINFOW sfi;
            ZeroMemory(&sfi, sizeof(sfi));
            if (SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_DISPLAYNAME) && sfi.szDisplayName[0])
                name = sfi.szDisplayName;
            CoTaskMemFree(child);
            if (!path.empty() && !name.empty()) {
                out.push_back(std::make_pair(name, path));
                LogL(L"QA item: " + name + L" [" + path + L"]");
            }
            if (out.size() >= 40) break;
        }
        en->Release();
    }
    psf->Release();
    CoTaskMemFree(pidl);
    LogL(L"QA count=" + std::to_wstring(out.size()));
    return out;
}

static void BuildTree() {
    UiScoped op(L"BuildTree 建目录树");
    DWORD tBuild = GetTickCount();
    g.nodes.clear();

    // 快速访问：优先用 shell 里用户自己的那份（固定的文件夹、常用目录）；
    // 取不到时才退回系统的六个标准已知文件夹
    static const struct { const GUID* id; const wchar_t* name; } kQuick[] = {
        { &FOLDERID_Desktop,   L"桌面" },
        { &FOLDERID_Downloads, L"下载" },
        { &FOLDERID_Documents, L"文档" },
        { &FOLDERID_Pictures,  L"图片" },
        { &FOLDERID_Music,     L"音乐" },
        { &FOLDERID_Videos,    L"视频" },
    };
    {
        TreeNode grp;
        grp.name = L"快速访问";
        grp.path = L"::quick";
        grp.depth = 0;
        grp.hasSub = true;
        grp.isGroup = true;
        grp.iconKey = L"::{679F85CB-0220-4080-B29B-5540CC05AAB6}";   // 快速访问
        grp.expanded = g.expanded.count(L"::quick") > 0;
        g.nodes.push_back(grp);
        if (grp.expanded) {
            std::vector<std::pair<std::wstring, std::wstring>> items = QuickAccessItems();
            if (items.empty()) {
                for (size_t i = 0; i < sizeof(kQuick) / sizeof(kQuick[0]); i++) {
                    std::wstring p = KnownFolder(*kQuick[i].id);
                    if (p.empty()) continue;
                    items.push_back(std::make_pair(std::wstring(kQuick[i].name), p));
                }
            }
            for (size_t i = 0; i < items.size(); i++) {
                TreeNode n;
                n.path = items[i].second;
                n.name = items[i].first;
                n.iconKey = n.path;
                n.depth = 1;
                n.hasSub = true;
                n.expanded = g.expanded.count(n.path) > 0;
                g.nodes.push_back(n);
                if (n.expanded) WalkTree(n.path, 2);
            }
        }
    }

    // 此电脑（所有盘符）
    TreeNode pc;
    pc.name = L"此电脑";
    pc.depth = 0;
    pc.hasSub = true;
    pc.isGroup = true;
    pc.path = L"::computer";
    pc.iconKey = L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";           // 此电脑
    pc.expanded = g.expanded.count(L"::computer") > 0;
    g.nodes.push_back(pc);
    if (pc.expanded) {
        std::vector<std::wstring> drv = ListDrives();
        for (size_t i = 0; i < drv.size(); i++) {
            TreeNode n;
            n.path = drv[i];
            n.name = DriveLabel(drv[i]);                                // 8T (D:) / 本地磁盘 (C:)
            n.iconKey = drv[i];
            n.depth = 1;
            n.hasSub = true;
            n.expanded = g.expanded.count(drv[i]) > 0;
            g.nodes.push_back(n);
            if (n.expanded) WalkTree(drv[i], 2);
        }
    }

    int m = MaxTreeScroll();
    if (g.treeScroll > m) g.treeScroll = m;
    g.treeCWdirty = true;              // 行集合变了，内容宽得重算
    LogL(L"BuildTree nodes=" + std::to_wstring(g.nodes.size()) + L" ms=" + std::to_wstring(GetTickCount() - tBuild));
    LogL(std::wstring(L"[ver] v") + APP_VER_WSTR + L" " + APP_VER_DATE_WSTR + L" " + APP_VER_NOTE_WSTR);
}

static void ToggleNode(int idx) {
    if (idx < 0 || idx >= (int)g.nodes.size()) return;
    std::wstring p = g.nodes[idx].path;
    if (g.expanded.count(p)) g.expanded.erase(p);
    else g.expanded.insert(p);
    BuildTree();
    UpdateScrollBar();
    if (g.hwnd) {
        InvalidateRect(g.hwnd, nullptr, FALSE);
        UpdateWindow(g.hwnd);      // 立刻重画，点了就能看到展开/收起
    }
}

// ---------------------------------------------------------------- 绘制
static void EnsureBack(int w, int h) {
    if (w <= 0 || h <= 0) return;
    if (g.backDC && g.backW == w && g.backH == h) return;
    if (g.backBM) { DeleteObject(g.backBM); g.backBM = nullptr; }
    if (g.backDC) { DeleteDC(g.backDC); g.backDC = nullptr; }
    g.backBits = nullptr;
    HDC screen = GetDC(nullptr);
    g.backDC = CreateCompatibleDC(screen);
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;      // top-down，行序自顶向下
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    g.backBM = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    g.backBits = (unsigned char*)bits;
    SelectObject(g.backDC, g.backBM);
    g.backW = w; g.backH = h;
}

static void DrawTxt(HDC dc, HFONT f, COLORREF c, int x, int y, const std::wstring& s) {
    HFONT old = (HFONT)SelectObject(dc, f);
    SetTextColor(dc, c);
    SetBkMode(dc, TRANSPARENT);
    TextOutW(dc, x, y, s.c_str(), (int)s.size());
    SelectObject(dc, old);
}

static int TxtW(HDC dc, HFONT f, const std::wstring& s) {
    HFONT old = (HFONT)SelectObject(dc, f);
    SIZE sz = { 0, 0 };
    GetTextExtentPoint32W(dc, s.c_str(), (int)s.size(), &sz);
    SelectObject(dc, old);
    return sz.cx;
}

static std::wstring Ellipsize(HDC dc, HFONT f, std::wstring s, int maxW) {
    if (maxW <= 0) return L"";
    if (TxtW(dc, f, s) <= maxW) return s;
    while (!s.empty() && TxtW(dc, f, s + L"…") > maxW) s.resize(s.size() - 1);
    return s + L"…";
}

// ------------------------------------------------- TabExplorerC 标记联动（只读）
// TabExplorerC 把文件夹 / 文件的标记存在它自己 exe 旁边的 TabExplorerC.ini 里：
//   [status]  0=已完成  1=特殊  ……（可自定义，id 任意，图标和颜色按段内顺序取模 8）
//   [marks]   小写路径 = 颜色下标,状态id
// 这里按同一套规则读出来，在当前图片的状态栏和缩略图格子上显示同一个图标 + 名称 + 颜色。
struct TabMarkRow { int color; int status; };
struct TabStatusRow { int id; std::wstring name; };

static const COLORREF kTabStatusPal[8] = {
    RGB(25, 135, 60), RGB(206, 120, 20), RGB(105, 120, 150), RGB(30, 95, 190),
    RGB(140, 60, 180), RGB(20, 140, 145), RGB(186, 60, 90), RGB(120, 110, 60)
};
static const COLORREF kTabMarkPal[7] = {
    RGB(200, 45, 45), RGB(225, 120, 20), RGB(180, 145, 0), RGB(25, 135, 60),
    RGB(30, 90, 200), RGB(140, 60, 180), RGB(110, 110, 110)
};
static const wchar_t* kTabPrefix[8] = { L"✔", L"★", L"○", L"●", L"◆", L"■", L"▲", L"✦" };

static std::vector<TabStatusRow> g_tabSt;
static std::map<std::wstring, TabMarkRow> g_tabMk;
static std::wstring g_tabIni;
static ULONGLONG g_tabStamp = 0;
static DWORD g_tabCheckAt = 0;

// 找 TabExplorerC 的 ini：先看环境变量，再按常见部署位置挨个探，找到就记住
static std::wstring FindTabIni() {
    if (!g_tabIni.empty()) {
        if (GetFileAttributesW(g_tabIni.c_str()) != INVALID_FILE_ATTRIBUTES) return g_tabIni;
        g_tabIni.clear();
    }
    std::vector<std::wstring> c;
    wchar_t env[600] = { 0 };
    DWORD n = GetEnvironmentVariableW(L"TABEXPLORER_INI", env, 600);
    if (n > 0 && n < 600) c.push_back(env);
    c.push_back(L"C:\\tool\\tabexplorer\\TabExplorerC.ini");
    std::wstring e = ExeDir();
    c.push_back(Join(e, L"TabExplorerC.ini"));
    c.push_back(Join(e, L"..\\TabExplorerC.ini"));
    c.push_back(Join(e, L"..\\..\\TabExplorerC.ini"));
    for (size_t i = 0; i < c.size(); i++) {
        if (GetFileAttributesW(c[i].c_str()) != INVALID_FILE_ATTRIBUTES) { g_tabIni = c[i]; return g_tabIni; }
    }
    return L"";
}

// 读 [status] / [marks]。ini 一改就重读；没有改动时最多 1.5 秒探一次文件时间，
// 免得每帧几百个缩略图挨个去 stat 一次。
static void TabMarksLoad(bool force) {
    std::wstring f = FindTabIni();
    if (f.empty()) return;
    DWORD now = GetTickCount();
    if (!force && g_tabStamp != 0 && now - g_tabCheckAt < 1500) return;
    g_tabCheckAt = now;
    WIN32_FILE_ATTRIBUTE_DATA ad;
    if (!GetFileAttributesExW(f.c_str(), GetFileExInfoStandard, &ad)) return;
    ULONGLONG st = ((ULONGLONG)ad.ftLastWriteTime.dwHighDateTime << 32) | ad.ftLastWriteTime.dwLowDateTime;
    if (!force && st == g_tabStamp) return;
    g_tabStamp = st;
    g_tabSt.clear();
    g_tabMk.clear();
    std::vector<wchar_t> buf(256 * 1024, 0);
    DWORD n = GetPrivateProfileSectionW(L"status", buf.data(), (DWORD)buf.size(), f.c_str());
    for (wchar_t* p = buf.data(); n && *p; p += wcslen(p) + 1) {
        std::wstring line = p;
        size_t eq = line.find(L'=');
        if (eq == std::wstring::npos) continue;
        int id = _wtoi(line.substr(0, eq).c_str());
        std::wstring name = line.substr(eq + 1);
        if (name.empty()) continue;
        TabStatusRow r;
        r.id = id;
        r.name = name;
        g_tabSt.push_back(r);
    }
    std::fill(buf.begin(), buf.end(), 0);
    n = GetPrivateProfileSectionW(L"marks", buf.data(), (DWORD)buf.size(), f.c_str());
    for (wchar_t* p = buf.data(); n && *p; p += wcslen(p) + 1) {
        std::wstring line = p;
        size_t eq = line.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring k = line.substr(0, eq), v = line.substr(eq + 1);
        for (auto& ch : k) ch = (wchar_t)towlower(ch);
        int c = -1, s = -1;
        if (swscanf_s(v.c_str(), L"%d,%d", &c, &s) == 2) { g_tabMk[k] = TabMarkRow{ c, s }; }
    }
}

static const TabMarkRow* TabMarkAt(const std::wstring& path) {
    if (path.empty()) return nullptr;
    std::wstring k = path;
    for (auto& c : k) c = (wchar_t)towlower(c);
    while (k.size() > 3 && (k.back() == L'\\' || k.back() == L'/')) k.pop_back();
    std::map<std::wstring, TabMarkRow>::iterator it = g_tabMk.find(k);
    return it == g_tabMk.end() ? nullptr : &it->second;
}

// 当前这一页对应的标记：先看图片文件自己，再逐级往上看它所在的文件夹。
// 命中了就给出「图标 + 名称」和颜色，没命中返回 false。
static bool TabMarkForPage(const Page& p, std::wstring* textOut, COLORREF* colOut) {
    TabMarksLoad(false);
    if (g_tabMk.empty()) return false;
    std::vector<std::wstring> probe;
    if (!p.fsPath.empty()) probe.push_back(p.fsPath);
    std::wstring d = g.dir;
    int guard = 0;
    while (!d.empty() && guard++ < 24) {
        probe.push_back(d);
        size_t cut = d.find_last_of(L"\\/");
        if (cut == std::wstring::npos || cut < 2) break;
        std::wstring up = d.substr(0, cut);
        if (up.size() == 2 && up[1] == L':') { probe.push_back(up); break; }
        d = up;
    }
    for (size_t i = 0; i < probe.size(); i++) {
        const TabMarkRow* m = TabMarkAt(probe[i]);
        if (!m) continue;
        if (m->status >= 0) {
            int idx = -1;
            for (size_t k = 0; k < g_tabSt.size(); k++)
                if (g_tabSt[k].id == m->status) { idx = (int)k; break; }
            if (idx >= 0) {
                *textOut = std::wstring(kTabPrefix[idx % 8]) + L" " + g_tabSt[idx].name;
                *colOut = kTabStatusPal[idx % 8];
                return true;
            }
        }
        if (m->color >= 0 && m->color < 7) {   // 只标了颜色、没选状态：给一个色点
            *textOut = L"● 已标记";
            *colOut = kTabMarkPal[m->color];
            return true;
        }
    }
    return false;
}

// 只看这个路径自己（不做逐级向上的回溯）：左侧目录树的文件夹行用它
static bool TabMarkOfPath(const std::wstring& path, std::wstring* textOut, COLORREF* colOut) {
    if (path.empty()) return false;
    TabMarksLoad(false);
    const TabMarkRow* m = TabMarkAt(path);
    if (!m) return false;
    if (m->status >= 0) {
        int idx = -1;
        for (size_t k = 0; k < g_tabSt.size(); k++)
            if (g_tabSt[k].id == m->status) { idx = (int)k; break; }
        if (idx >= 0) {
            *textOut = std::wstring(kTabPrefix[idx % 8]) + L" " + g_tabSt[idx].name;
            *colOut = kTabStatusPal[idx % 8];
            return true;
        }
    }
    if (m->color >= 0 && m->color < 7) {
        *textOut = L"● 已标记";
        *colOut = kTabMarkPal[m->color];
        return true;
    }
    return false;
}

// ------------------------------------------------- TabExplorerC 标记写入（右键定义标签）
// [marks] 的键是「转小写 + 去掉末尾斜杠」的完整路径，和 TabExplorerC 自己写的一致。
static std::wstring TabMarkKeyOf(const std::wstring& path) {
    std::wstring k = path;
    for (auto& c : k) c = (wchar_t)towlower(c);
    while (k.size() > 3 && (k.back() == L'\\' || k.back() == L'/')) k.pop_back();
    return k;
}

// 写完强制刷一次 INI 缓存：TabExplorerC 那边靠文件时间感知变化，越早落盘越早同步
static void TabIniFlush(const std::wstring& f) {
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, f.c_str());
    g_tabStamp = 0;
    g_tabCheckAt = 0;
    TabMarksLoad(true);
}

static bool TabMarkWrite(const std::wstring& path, int color, int status) {
    std::wstring f = FindTabIni();
    if (f.empty() || path.empty()) return false;
    std::wstring k = TabMarkKeyOf(path);
    wchar_t v[32];
    swprintf(v, 32, L"%d,%d", color, status);
    bool ok = WritePrivateProfileStringW(L"marks", k.c_str(), v, f.c_str()) != 0;
    TabIniFlush(f);
    return ok;
}

static bool TabMarkErase(const std::wstring& path) {
    std::wstring f = FindTabIni();
    if (f.empty() || path.empty()) return false;
    std::wstring k = TabMarkKeyOf(path);
    bool ok = WritePrivateProfileStringW(L"marks", k.c_str(), nullptr, f.c_str()) != 0;
    TabIniFlush(f);
    return ok;
}

// 新建状态：id 取现有最大值 + 1（[status] 段里 id=名称）
static int TabStatusAdd(const std::wstring& name) {
    std::wstring f = FindTabIni();
    if (f.empty() || name.empty()) return -1;
    TabMarksLoad(true);
    int nid = 0;
    for (size_t i = 0; i < g_tabSt.size(); i++) if (g_tabSt[i].id >= nid) nid = g_tabSt[i].id + 1;
    wchar_t kb[32];
    swprintf(kb, 32, L"%d", nid);
    if (!WritePrivateProfileStringW(L"status", kb, name.c_str(), f.c_str())) return -1;
    TabIniFlush(f);
    return nid;
}

// 右键「标记」的目标：标记只打在文件夹 / 压缩包上（不打单张图片）。
// 在缩略图里对某个文件夹格子右键时，g.markOverride 先记下那个格子的路径，菜单命令据此写 ini。
static std::wstring g_markOverride;

static std::wstring MarkTargetPath() {
    if (!g_markOverride.empty()) return g_markOverride;
    return g.dir;
}

static std::wstring MarkTargetLabel() {
    std::wstring t = MarkTargetPath();
    if (t.empty()) return L"";
    return FileNameOf(t);
}

// 这个文件夹 / 压缩包是否通过当前标签筛选
static bool ExtraPassesMarkFilter(const GridExtra& x) {
    if (g.markFilter == -2) return true;
    TabMarksLoad(false);
    const TabMarkRow* m = TabMarkAt(x.path);
    if (g.markFilter == -1) return m == nullptr;
    if (!m) return false;
    return m->status == g.markFilter;
}

// 某个文件夹 / 压缩包自己的标记状态序号（[status] 段里的位置）；没标返回 -1
static int TabStatusOrderOfPath(const std::wstring& path) {
    TabMarksLoad(false);
    if (g_tabMk.empty() || path.empty()) return -1;
    const TabMarkRow* m = TabMarkAt(path);
    if (!m) return -1;
    if (m->status >= 0) {
        for (size_t k = 0; k < g_tabSt.size(); k++)
            if (g_tabSt[k].id == m->status) return (int)k;
    }
    if (m->color >= 0 && m->color < 7) return 90 + m->color;
    return -1;
}

// 「按标记状态」只排文件夹格子（缩略图网格最前面那一串），图片页完全不动
static void SortExtrasByMark() {
    if (g.sortMode != 4) return;
    int nd = 0;
    while (nd < (int)g.extras.size() && g.extras[(size_t)nd].isDir) nd++;
    if (nd < 2) return;
    TabMarksLoad(true);
    std::vector<std::pair<int, int>> ord((size_t)nd);
    for (int i = 0; i < nd; i++) {
        int k = TabStatusOrderOfPath(g.extras[(size_t)i].path);
        ord[(size_t)i] = std::make_pair(k < 0 ? 1000 : k, i);
    }
    std::stable_sort(ord.begin(), ord.end(),
                     [](const std::pair<int, int>& a, const std::pair<int, int>& b) { return a.first < b.first; });
    bool same = true;
    for (int i = 0; i < nd && same; i++) if (ord[(size_t)i].second != i) same = false;
    if (same) return;
    std::vector<GridExtra> ne(g.extras.size());
    for (int i = 0; i < nd; i++) ne[(size_t)i] = g.extras[(size_t)ord[(size_t)i].second];
    for (size_t i = (size_t)nd; i < g.extras.size(); i++) ne[i] = g.extras[i];
    g.extras.swap(ne);
}


// 两色按 t 混合，用来做标签的淡底
static COLORREF MixCol(COLORREF a, COLORREF b, double t) {
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    int r = (int)(GetRValue(a) * (1 - t) + GetRValue(b) * t + 0.5);
    int g2 = (int)(GetGValue(a) * (1 - t) + GetGValue(b) * t + 0.5);
    int b2 = (int)(GetBValue(a) * (1 - t) + GetBValue(b) * t + 0.5);
    return RGB(r, g2, b2);
}

// 在 (x,y) 处画一个「淡底 + 彩字」的小圆角标签，返回总宽度
static int DrawTag(HDC dc, HFONT f, const std::wstring& s, COLORREF col, int x, int y, int h) {
    if (s.empty()) return 0;
    int tw = TxtW(dc, f, s);
    RECT r = { x, y, x + tw + 14, y + h };
    HBRUSH b = CreateSolidBrush(MixCol(col, RGB(0xF7, 0xF7, 0xF7), 0.86));
    HGDIOBJ old = SelectObject(dc, b);
    HPEN pen = CreatePen(PS_SOLID, 1, MixCol(col, RGB(0xF7, 0xF7, 0xF7), 0.55));
    HGDIOBJ oldp = SelectObject(dc, pen);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, 7, 7);
    SelectObject(dc, oldp);
    SelectObject(dc, old);
    DeleteObject(pen);
    DeleteObject(b);
    int ty = y + (h - g.smallPx) / 2;
    DrawTxt(dc, f, col, x + 7, ty, s);
    return tw + 14;
}

static void UpdateStatusText() {
    int idx = TopPageIndex();
    if (idx >= 0 && idx < (int)g.pages.size()) {
        Page& p = g.pages[idx];
        g.stFile = p.name;
        g.stMark.clear();
        g.stMarkCol = 0;
        {
            std::wstring mk;
            COLORREF mkc = 0;
            if (TabMarkForPage(p, &mk, &mkc)) { g.stMark = mk; g.stMarkCol = mkc; }
        }
        wchar_t b[220];
        swprintf(b, 220, L"%dx%d   %ls   %ls", DspW(p), DspH(p), p.sizeText.c_str(), p.fmt.c_str());
        g.stInfo = b;
        if (g.totalImgs > (int)g.pages.size())
            swprintf(b, 220, L"第 %d/%d%ls 页（共 %d 张）", idx + 1, (int)g.pages.size(),
                     g.feedDone ? L"" : L"+", g.totalImgs);
        else
            swprintf(b, 220, L"第 %d/%d%ls 页", idx + 1, (int)g.pages.size(), g.feedDone ? L"" : L"+");
        g.stPage = b;
        if (p.rot == 1 || p.rot == 3) g.stPage += L"  ·  已旋转";
        else if (p.rot == 2) g.stPage += L"  ·  已倒转";
        if (g.markFilter != -2) g.stPage += L"  ·  筛选：" + MarkFilterLabel();
        std::wstring lab;
        if (p.srcIdx >= 0 && p.srcIdx < (int)g.sources.size()) lab = g.sources[p.srcIdx].label;
        if (lab.empty()) lab = g.arcLabel;
        if (!lab.empty()) g.stPage += L"  ·  " + lab;
        if (g.mode == 1) swprintf(b, 220, L"宽 %dpx", p.dispW);
        else if (g.mode == 3) swprintf(b, 220, L"统一宽 %dpx", p.dispW);
        else {
            int ew = DspW(p) > 0 ? DspW(p) : 1;
            int zoom = (int)(p.dispW * 100.0 / ew + 0.5);
            swprintf(b, 220, L"%d%%", zoom);
        }
        g.stZoom = b;
    } else {
        g.stMark.clear();
        g.stMarkCol = 0;
        if (g.dir.empty()) g.stFile = L"未打开图片";
        else if (!g.extras.empty())
            g.stFile = L"这里没有图片，下面是 " + std::to_wstring(g.extras.size()) + L" 个文件夹 / 压缩包";
        else g.stFile = L"这个位置没有图片";
        g.stInfo = g.dir;
        g.stPage.clear();
        g.stZoom.clear();
    }
}

// ---------------- 左树「定位文件夹」 ----------------
// 为什么是扫目录而不是只看树上的行：树里只画已经展开的那几支，而要找的文件夹
// 往往就藏在这一层没展开的子目录里。所以直接按名字在「当前目录的子树」里扫
// （最多 4 层、最多 3000 个候选），找到后 Enter 一开，树自然定位过去。
static std::wstring LowerOf(std::wstring s) {
    for (size_t i = 0; i < s.size(); i++) s[i] = towlower(s[i]);
    return s;
}

static void FindScanDirs(const std::wstring& root, const std::wstring& qLow, int depth,
                         std::vector<std::wstring>& out) {
    if ((int)out.size() >= 3000 || depth > 4) return;
    std::wstring pat = root;
    if (!pat.empty() && pat.back() != L'\\') pat += L'\\';
    pat += L"*";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.cFileName[0] == L'.' && (fd.cFileName[1] == 0 ||
            (fd.cFileName[1] == L'.' && fd.cFileName[2] == 0))) continue;
        if (SkipHiddenEntry(fd)) continue;
        std::wstring full = root;
        if (!full.empty() && full.back() != L'\\') full += L'\\';
        full += fd.cFileName;
        if (LowerOf(fd.cFileName).find(qLow) != std::wstring::npos) out.push_back(full);
        FindScanDirs(full, qLow, depth + 1, out);
    } while (FindNextFileW(h, &fd) && (int)out.size() < 3000);
    FindClose(h);
}

static int FindPanelHeaderH() { return g.rowH + 6; }

static int FindPanelRows() {
    int n = (int)g_findHits.size();
    if (n > 8) n = 8;
    if (n == 0 && !g_findText.empty()) n = 1;   // 一条「没找到」的提示行
    return n;
}

static void FindPanelBox(int w, int h, RECT* box) {
    int pad = 8, hd = FindPanelHeaderH(), rows = FindPanelRows();
    int want = g.uiPx * 30;                 // 树栏窄的时候面板往右探出去一点，像下拉框
    int wide = (w - pad > want) ? (w - pad) : want;
    box->left = pad;
    box->right = pad + wide;
    box->top = pad;
    box->bottom = pad + hd + rows * g.rowH + 6;
    if (box->bottom > h) box->bottom = h;
}

static int FindDepthOf(const std::wstring& path) {
    int d = 0;
    for (size_t i = 0; i < path.size(); i++) if (path[i] == L'\\') d++;
    return d;
}

static void TreeFindRefresh() {
    g_findHits.clear();
    g_findCur = -1;
    if (!g_findText.empty() && !g.dir.empty()) {
        std::wstring q = LowerOf(g_findText);
        FindScanDirs(g.dir, q, 0, g_findHits);
        if (g_findHits.size() > 1) {
            // 浅的先出来（更贴近现在看的这一层），同层里名字以它开头的排前面，再按名字
            std::stable_sort(g_findHits.begin(), g_findHits.end(),
                [&q](const std::wstring& a, const std::wstring& b) {
                    int da = FindDepthOf(a), db = FindDepthOf(b);
                    if (da != db) return da < db;
                    std::wstring na = LowerOf(FileNameOf(a)), nb = LowerOf(FileNameOf(b));
                    bool pa = na.compare(0, q.size(), q) == 0;
                    bool pb = nb.compare(0, q.size(), q) == 0;
                    if (pa != pb) return pa;
                    return na < nb;
                });
        }
    }
    if (!g_findHits.empty()) g_findCur = 0;
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

static void TreeFindPanel() {
    if (!g.viewMode) ToggleViewMode();   // 单栏没有树，先切三栏再定位
    g_findOn = true;
    g_findText.clear();
    g_findHits.clear();
    g_findCur = -1;
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

static void TreeFindOpen(int idx) {
    if (idx < 0 || idx >= (int)g_findHits.size()) return;
    std::wstring target = g_findHits[idx];
    g_findOn = false;
    g_findText.clear();
    g_findHits.clear();
    g_findCur = -1;
    LoadDir(target, nullptr);
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

// 面板命中：>=0 命中某一行，-2 落在面板空白里，-1 不在面板上
static int FindPanelRowAt(int x, int y) {
    if (!g_findOn || !g.viewMode) return -1;
    RECT box;
    FindPanelBox(g.treeW, PageAreaH(), &box);
    if (x < box.left || x >= box.right || y < box.top || y >= box.bottom) return -1;
    int top = box.top + FindPanelHeaderH();
    int idx = (y - top) / g.rowH;
    if (idx < 0 || idx >= FindPanelRows() || g_findHits.empty()) return -2;
    return idx;
}

static void PaintFindPanel(HDC dc, int w, int h) {
    if (!g_findOn) return;
    RECT box;
    FindPanelBox(w, h, &box);
    RECT sh = { box.left + 3, box.top + 3, box.right + 3, box.bottom + 3 };
    HBRUSH hsb = CreateSolidBrush(RGB(0xD5, 0xD5, 0xD5));
    FillRect(dc, &sh, hsb);
    DeleteObject(hsb);
    HBRUSH hb = CreateSolidBrush(RGB(0xFF, 0xFF, 0xFF));
    FillRect(dc, &box, hb);
    DeleteObject(hb);

    int hd = FindPanelHeaderH();
    RECT hr = { box.left + 1, box.top + 1, box.right - 1, box.top + hd };
    HBRUSH hhb = CreateSolidBrush(RGB(0xEA, 0xF2, 0xFC));
    FillRect(dc, &hr, hhb);
    DeleteObject(hhb);

    HPEN pen = CreatePen(PS_SOLID, 1, RGB(0x8F, 0xB6, 0xE0));
    HGDIOBJ op = SelectObject(dc, pen);
    HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, box.left, box.top, box.right, box.bottom);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(pen);

    int pad = 6;
    int maxW0 = (box.right - box.left) - 2 * pad;
    std::wstring hint = L"Enter / Esc";
    int hintW = TxtW(dc, g.fontSmall, hint);
    if (maxW0 < hintW + g.smallPx * 8) hintW = 0;   // 面板窄就不摆提示，正文优先
    std::wstring t = g_findText.empty() ? std::wstring(L"输入文件夹名字…") : (L"定位：" + g_findText + L"|");
    t = Ellipsize(dc, g.fontSmall, t, maxW0 - hintW - (hintW ? 8 : 0));
    DrawTxt(dc, g.fontSmall, g_findText.empty() ? RGB(0x9A, 0x9A, 0x9A) : RGB(0x1A, 0x4F, 0x8F),
            box.left + pad, box.top + (hd - g.smallPx) / 2, t);
    if (hintW)
        DrawTxt(dc, g.fontSmall, RGB(0x8C, 0x8C, 0x8C), box.right - pad - hintW,
                box.top + (hd - g.smallPx) / 2, hint);

    int rows = FindPanelRows();
    if (rows <= 0) return;
    if (g_findHits.empty()) {
        DrawTxt(dc, g.fontSmall, RGB(0x99, 0x99, 0x99), box.left + pad,
                box.top + hd + (g.rowH - g.smallPx) / 2, L"当前目录下没有名字包含它的文件夹");
        return;
    }
    for (int i = 0; i < rows; i++) {
        int y = box.top + hd + i * g.rowH;
        if (i == g_findCur) {
            RECT r = { box.left + 1, y, box.right - 1, y + g.rowH };
            HBRUSH sb = CreateSolidBrush(RGB(0xE3, 0xEF, 0xFA));
            FillRect(dc, &r, sb);
            DeleteObject(sb);
        }
        std::wstring name = FileNameOf(g_findHits[i]);
        std::wstring rel = g_findHits[i];
        if (!g.dir.empty() && rel.size() > g.dir.size() &&
            _wcsnicmp(rel.c_str(), g.dir.c_str(), g.dir.size()) == 0)
            rel = rel.substr(g.dir.size());
        while (!rel.empty() && (rel[0] == L'\\' || rel[0] == L'/')) rel.erase(0, 1);
        int maxW = (box.right - box.left) - 2 * pad;
        std::wstring nm = Ellipsize(dc, g.fontSmall, name, maxW);
        DrawTxt(dc, g.fontSmall, RGB(0x22, 0x22, 0x22), box.left + pad,
                y + (g.rowH - g.smallPx) / 2, nm);
        int used = TxtW(dc, g.fontSmall, nm) + 10;
        if (_wcsicmp(rel.c_str(), name.c_str()) != 0 && used + 30 < maxW) {
            std::wstring sub = Ellipsize(dc, g.fontSmall, rel, maxW - used);
            DrawTxt(dc, g.fontSmall, RGB(0x92, 0x92, 0x92), box.left + pad + used,
                    y + (g.rowH - g.smallPx) / 2, sub);
        }
    }
}

// ---------------- 左树的两条滚动条 ----------------
static int TreeSbPx() { return MulDiv(12, g.dpi, 96); }   // 滚动条厚度，和缩略图那条一致

// 内容总宽 = 每行「缩进 + 展开箭头 + 16px 图标 + 文字」的右沿最大值。结果缓存，建树时置脏
static int TreeContentW() {
    if (!g.treeCWdirty) return g.treeContentW;
    int maxW = 0;
    HDC dc = GetDC(nullptr);
    HGDIOBJ of = SelectObject(dc, g.fontSmall);
    for (size_t i = 0; i < g.nodes.size(); i++) {
        TreeNode& n = g.nodes[i];
        int pad = 8 + n.depth * (g.uiPx / 2 + 6);
        int w = pad + 13 + 16 + 4 + TxtW(dc, g.fontSmall, n.name) + 10;
        if (w > maxW) maxW = w;
    }
    SelectObject(dc, of);
    ReleaseDC(nullptr, dc);
    g.treeContentW = maxW;
    g.treeCWdirty = false;
    return maxW;
}

// 竖条占宽度、横条占高度，两者会互相挤：来回算两遍，结果稳定
static void TreeSbState(bool& v, bool& hh) {
    v = hh = false;
    if (!g.viewMode) return;
    int totalH = (int)g.nodes.size() * g.rowH;
    int totalW = TreeContentW();
    for (int it = 0; it < 2; it++) {
        int viewW = g.treeW - (v ? TreeSbPx() : 0);
        int viewH = PageAreaH() - (hh ? TreeSbPx() : 0);
        hh = totalW > viewW;
        v = totalH > viewH;
    }
}

static int TreeViewW() { bool v, hh; TreeSbState(v, hh); return g.treeW - (v ? TreeSbPx() : 0); }
static int TreeViewH() { bool v, hh; TreeSbState(v, hh); return PageAreaH() - (hh ? TreeSbPx() : 0); }
static int MaxTreeScrollX() { int m = TreeContentW() - TreeViewW(); return m > 0 ? m : 0; }
static void ClampTreeScrollX() {
    int m = MaxTreeScrollX();
    if (g.treeScrollX > m) g.treeScrollX = m;
    if (g.treeScrollX < 0) g.treeScrollX = 0;
}

static bool TreeVSbVisible() { bool v, hh; TreeSbState(v, hh); return v; }
static int TreeVSbX() { return g.treeW - TreeSbPx(); }
static void TreeVSbMetrics(int& trackH, int& thumbY, int& thumbH) {
    trackH = TreeViewH();
    if (trackH < 1) trackH = 1;
    int total = (int)g.nodes.size() * g.rowH;
    if (total < 1) total = 1;
    thumbH = (int)((long long)trackH * trackH / total);
    if (thumbH < MulDiv(28, g.dpi, 96)) thumbH = MulDiv(28, g.dpi, 96);
    if (thumbH > trackH) thumbH = trackH;
    int m = MaxTreeScroll();
    thumbY = 0;
    if (m > 0) thumbY = (int)((long long)(trackH - thumbH) * g.treeScroll / m);
}
static bool TreeVSbHit(int x, int y) {
    if (!TreeVSbVisible()) return false;
    if (x < TreeVSbX() || x >= TreeVSbX() + TreeSbPx()) return false;
    return y >= 0 && y < TreeViewH();
}

static bool TreeHSbVisible() { bool v, hh; TreeSbState(v, hh); return hh; }
static int TreeHSbY() { return PageAreaH() - TreeSbPx(); }
static void TreeHSbMetrics(int& trackW, int& thumbX, int& thumbW) {
    trackW = TreeViewW();
    if (trackW < 1) trackW = 1;
    int total = TreeContentW();
    if (total < 1) total = 1;
    thumbW = (int)((long long)trackW * trackW / total);
    if (thumbW < MulDiv(28, g.dpi, 96)) thumbW = MulDiv(28, g.dpi, 96);
    if (thumbW > trackW) thumbW = trackW;
    int m = MaxTreeScrollX();
    thumbX = 0;
    if (m > 0) thumbX = (int)((long long)(trackW - thumbW) * g.treeScrollX / m);
}
static bool TreeHSbHit(int x, int y) {
    if (!TreeHSbVisible()) return false;
    if (y < TreeHSbY() || y >= TreeHSbY() + TreeSbPx()) return false;
    return x >= 0 && x < TreeViewW();
}

static void PaintTree(HDC dc, int x0, int y0, int w, int h) {
    ClampTreeScrollX();
    bool vOn = false, hOn = false;
    TreeSbState(vOn, hOn);                 // 内容超宽 / 超高才挂那一条
    const int sbPx = TreeSbPx();
    int vw = w - (vOn ? sbPx : 0);
    int vh = h - (hOn ? sbPx : 0);
    if (vw < 1) vw = 1;
    if (vh < 1) vh = 1;

    RECT bg = { x0, y0, x0 + w, y0 + h };
    HBRUSH hb = CreateSolidBrush(RGB(0xFA, 0xFA, 0xFA));
    FillRect(dc, &bg, hb);
    DeleteObject(hb);

    int savedDC = SaveDC(dc);
    IntersectClipRect(dc, x0, y0, x0 + vw, y0 + vh);   // 行只画在不含滚动条的那块

    int rowH = g.rowH;
    int firstRow = g.treeScroll / rowH;
    int lastRow = (g.treeScroll + vh) / rowH + 1;
    if (lastRow > (int)g.nodes.size()) lastRow = (int)g.nodes.size();

    for (int i = firstRow; i < lastRow; i++) {
        TreeNode& n = g.nodes[i];
        int y = y0 + i * rowH - g.treeScroll;
        bool sel = n.isFile
            ? (!g.arcLabel.empty() && _wcsicmp(n.name.c_str(), g.arcLabel.c_str()) == 0 &&
               _wcsicmp(DirNameOf(n.path).c_str(), g.dir.c_str()) == 0)
            : (!g.dir.empty() && _wcsicmp(n.path.c_str(), g.dir.c_str()) == 0);
        if (sel) {
            RECT r = { x0, y, x0 + vw, y + rowH };
            HBRUSH hb2 = CreateSolidBrush(RGB(0xE3, 0xEF, 0xFA));
            FillRect(dc, &r, hb2);
            DeleteObject(hb2);
        }
        int pad = 8 + n.depth * (g.uiPx / 2 + 6) - g.treeScrollX;
        if (n.hasSub) {
            int ax = x0 + pad, ay = y + rowH / 2 - 4;
            POINT tri[3];
            if (n.expanded) { tri[0] = { ax, ay }; tri[1] = { ax + 9, ay }; tri[2] = { ax + 4, ay + 8 }; }
            else { tri[0] = { ax + 1, ay - 1 }; tri[1] = { ax + 1, ay + 8 }; tri[2] = { ax + 9, ay + 3 }; }
            HBRUSH tb = CreateSolidBrush(RGB(0x77, 0x77, 0x77));
            HGDIOBJ ob = SelectObject(dc, tb);
            Polygon(dc, tri, 3);
            SelectObject(dc, ob);
            DeleteObject(tb);
        }
        // 图标：目录/压缩包按类共用一张，只有盘符和特殊 shell 项才按路径取
        int ix = x0 + pad + 13;
        int ipx = 16, iy = y + (rowH - 16) / 2;
        bool drewIcon = false;
        HICON stock = nullptr;
        // 目录节点优先用该目录 desktop.ini 里指定的图标（和资源管理器一致）
        if (!n.isGroup && !n.isFile && !n.path.empty()) {
            HICON cust = FolderCustomIcon(n.path);
            if (cust) drewIcon = DrawIconEx(dc, ix, iy, cust, ipx, ipx, 0, nullptr, DI_NORMAL) != 0;
        }
        bool useShell = n.isGroup || (n.iconKey.size() == 3 && n.iconKey[1] == L':');   // 组节点/盘符数量少，按真实 shell 图标
        if (!drewIcon && !useShell) stock = n.isFile ? ArcHIcon() : FolderHIcon();
        if (stock) drewIcon = DrawIconEx(dc, ix, iy, stock, ipx, ipx, 0, nullptr, DI_NORMAL) != 0;
        HBITMAP ihb = nullptr;
        if (!drewIcon) {
            ihb = IconFor(n.iconKey.empty() ? n.path : n.iconKey, ipx);
            if (ihb) {
                HDC md = CreateCompatibleDC(dc);
                if (md) {
                    HGDIOBJ ob = SelectObject(md, ihb);
                    BLENDFUNCTION bf;
                    bf.BlendOp = AC_SRC_OVER; bf.BlendFlags = 0;
                    bf.SourceConstantAlpha = 255; bf.AlphaFormat = AC_SRC_ALPHA;
                    if (!AlphaBlend(dc, ix, iy, ipx, ipx, md, 0, 0, ipx, ipx, bf))
                        drewIcon = BitBlt(dc, ix, iy, ipx, ipx, md, 0, 0, SRCCOPY) != 0;
                    else drewIcon = true;
                    SelectObject(md, ob);
                    DeleteDC(md);
                }
            }
        }
        if (!drewIcon) {
            RECT ir = { ix + 3, iy + 3, ix + 11, iy + 13 };
            HBRUSH ib = CreateSolidBrush(n.isFile ? RGB(0xC9, 0xDF, 0xF5) : RGB(0xFF, 0xD9, 0x8C));
            FillRect(dc, &ir, ib);
            DeleteObject(ib);
            FrameRect(dc, &ir, (HBRUSH)GetStockObject(GRAY_BRUSH));
        }
        // 目录节点若有 TabExplorer 的标记，图标右上角盖一块状态色小角标
        std::wstring mkT;
        COLORREF mkC = 0;
        bool hasMk = (!n.isGroup && !n.isFile && !n.path.empty()) && TabMarkOfPath(n.path, &mkT, &mkC);
        if (hasMk) {
            TabMarksLoad(false);
            int cw = ipx / 2 + 1, chh = ipx / 2 + 1;
            if (cw < 7) cw = 7;
            if (chh < 7) chh = 7;
            int bx2 = ix + ipx - cw + 1, by2 = iy - 1;
            HBRUSH cb = CreateSolidBrush(mkC);
            HGDIOBJ ocb = SelectObject(dc, cb);
            HPEN cp = CreatePen(PS_SOLID, 1, RGB(0xFF, 0xFF, 0xFF));
            HGDIOBJ ocp = SelectObject(dc, cp);
            RoundRect(dc, bx2, by2, bx2 + cw, by2 + chh, 4, 4);
            SelectObject(dc, ocp);
            SelectObject(dc, ocb);
            DeleteObject(cp);
            DeleteObject(cb);
        }
        int tx = ix + ipx + 4;
        // 有横条时按内容宽画满（超出的部分被裁掉，靠横条推过去看），没横条还按可视宽省略
        int nameW = vw - (tx - x0) - 10;
        if (hasMk) nameW -= (TxtW(dc, g.fontSmall, mkT) + 16);
        if (nameW < 30) nameW = vw - (tx - x0) - 10;
        std::wstring t = hOn ? n.name
            : Ellipsize(dc, g.fontSmall, n.name, nameW);
        COLORREF tc = sel ? RGB(0x0B, 0x47, 0x8C)
                     : n.isFile ? RGB(0x0F, 0x62, 0xB6)
                     : n.isGroup ? RGB(0x00, 0x00, 0x00) : RGB(0x33, 0x33, 0x33);
        DrawTxt(dc, g.fontSmall, tc, tx, y + (rowH - g.smallPx) / 2, t);
        // 名字后面跟一块同色小牌，说清楚角标代表哪个状态
        if (hasMk && !hOn && nameW < vw - (tx - x0) - 10) {
            int cx3 = tx + TxtW(dc, g.fontSmall, t) + 4;
            DrawTag(dc, g.fontSmall, mkT, mkC, cx3, y + (rowH - g.smallPx) / 2 - 4, g.smallPx + 6);
        }
    }

    RestoreDC(dc, savedDC);

    // 竖向滚动条（树太高）
    if (vOn) {
        int trackH, thumbY, thumbH;
        TreeVSbMetrics(trackH, thumbY, thumbH);
        int bx = x0 + vw, bw = sbPx;
        RECT tr = { bx, y0, bx + bw, y0 + trackH };
        HBRUSH tb = CreateSolidBrush(RGB(0xF0, 0xF0, 0xF0));
        FillRect(dc, &tr, tb);
        DeleteObject(tb);
        RECT th = { bx + 2, y0 + thumbY, bx + bw - 2, y0 + thumbY + thumbH };
        HBRUSH thb = CreateSolidBrush(RGB(0xBF, 0xBF, 0xBF));
        FillRect(dc, &th, thb);
        DeleteObject(thb);
        int aw = bw / 2 - 1;
        int ax = bx + (bw - aw) / 2;
        POINT up[3] = { { ax, y0 + 4 }, { ax + aw, y0 + 4 }, { ax + aw / 2, y0 + 1 } };
        POINT dn[3] = { { ax, y0 + trackH - 5 }, { ax + aw, y0 + trackH - 5 }, { ax + aw / 2, y0 + trackH - 1 } };
        HBRUSH ab = CreateSolidBrush(RGB(0x88, 0x88, 0x88));
        HGDIOBJ ob = SelectObject(dc, ab);
        Polygon(dc, up, 3);
        Polygon(dc, dn, 3);
        SelectObject(dc, ob);
        DeleteObject(ab);
    }

    // 横向滚动条（文件名太长）
    if (hOn) {
        int trackW, thumbX, thumbW;
        TreeHSbMetrics(trackW, thumbX, thumbW);
        int by = y0 + vh, bh = sbPx;
        RECT tr = { x0, by, x0 + trackW, by + bh };
        HBRUSH tb = CreateSolidBrush(RGB(0xF0, 0xF0, 0xF0));
        FillRect(dc, &tr, tb);
        DeleteObject(tb);
        RECT th = { x0 + thumbX, by + 2, x0 + thumbX + thumbW, by + bh - 2 };
        HBRUSH thb = CreateSolidBrush(RGB(0xBF, 0xBF, 0xBF));
        FillRect(dc, &th, thb);
        DeleteObject(thb);
        int ah = bh / 2 - 1;
        int ay = by + (bh - ah) / 2;
        POINT lf[3] = { { x0 + 4, ay }, { x0 + 4, ay + ah }, { x0 + 1, ay + ah / 2 } };
        POINT rt[3] = { { x0 + trackW - 5, ay }, { x0 + trackW - 5, ay + ah }, { x0 + trackW - 1, ay + ah / 2 } };
        HBRUSH ab = CreateSolidBrush(RGB(0x88, 0x88, 0x88));
        HGDIOBJ ob = SelectObject(dc, ab);
        Polygon(dc, lf, 3);
        Polygon(dc, rt, 3);
        SelectObject(dc, ob);
        DeleteObject(ab);
    }

    HPEN pen = CreatePen(PS_SOLID, 1, RGB(0xDD, 0xDD, 0xDD));
    HGDIOBJ op = SelectObject(dc, pen);
    MoveToEx(dc, x0 + w - 1, y0, nullptr);
    LineTo(dc, x0 + w - 1, y0 + h);
    SelectObject(dc, op);
    DeleteObject(pen);

    PaintFindPanel(dc, w, h);       // 定位面板盖在树上面
}

static void PaintThumbs(HDC dc, int x0, int y0, int w, int h) {
    RECT bg = { x0, y0, x0 + w, y0 + h };
    HBRUSH hb = CreateSolidBrush(RGB(0xF3, 0xF3, 0xF3));
    FillRect(dc, &bg, hb);
    DeleteObject(hb);

    // 顶部「返回上级」条：不是根目录才有，点了就回到上一级文件夹
    int backH = ThumbBackH();
    if (backH > 0) {
        RECT bar = { x0, y0, x0 + w, y0 + backH };
        HBRUSH bb = CreateSolidBrush(RGB(0xEA, 0xEF, 0xF6));
        FillRect(dc, &bar, bb);
        DeleteObject(bb);
        HPEN bp = CreatePen(PS_SOLID, 1, RGB(0xC9, 0xD6, 0xE6));
        HGDIOBJ obp = SelectObject(dc, bp);
        MoveToEx(dc, x0, y0 + backH - 1, nullptr);
        LineTo(dc, x0 + w, y0 + backH - 1);
        SelectObject(dc, obp);
        DeleteObject(bp);
        std::wstring up = ParentOfDir(g.dir);
        std::wstring label = L"\x2191 返回上级  " + up;
        label = Ellipsize(dc, g.fontSmall, label, w - 2 * ThumbPad());
        DrawTxt(dc, g.fontSmall, RGB(0x1A, 0x4F, 0x8F), x0 + ThumbPad(), y0 + (backH - g.smallPx) / 2, label);
    }
    if (GridCount() == 0) return;

    int cellW = ThumbCellW(), cellH = ThumbCellH(), cols = ThumbCols();
    int gap = ThumbGapPx(), pad = ThumbPad();
    int imgW = ThumbImgW(), imgH = ThumbImgH();
    int cur = TopPageIndex();
    int gridTop = y0 + backH;
    int gridH = h - backH;
    if (gridH < 1) gridH = 1;

    int firstRow = g.thumbScroll / cellH;
    int lastRow = (g.thumbScroll + gridH) / cellH + 1;
    if (lastRow > ThumbRows()) lastRow = ThumbRows();
    int first = firstRow * cols;
    int last = lastRow * cols;
    int e = ExtraCount();

    // 网格只在「返回上级」条以下绘制，免得滚动时半截格子盖住那条
    int savedDC = SaveDC(dc);
    IntersectClipRect(dc, x0, gridTop, x0 + w, y0 + h);

    for (int cellIdx = first; cellIdx < last && cellIdx < GridCount(); cellIdx++) {
        int row = cellIdx / cols, col = cellIdx % cols;
        int cx = x0 + pad + col * (cellW + gap);
        int cy = gridTop + row * cellH - g.thumbScroll;
        // 前面这些格子是文件夹 / 压缩包：画系统图标 + 名字，没有图片缩略图
        if (cellIdx < e) {
            GridExtra& ex = g.extras[cellIdx];
            RECT ec = { cx, cy + 3, cx + cellW, cy + cellH - 3 };
            HBRUSH eb = CreateSolidBrush(RGB(0xFF, 0xFF, 0xFF));
            FillRect(dc, &ec, eb);
            DeleteObject(eb);
            HICON icon = nullptr;
            if (ex.isDir) {
                icon = FolderCustomIcon(ex.path);          // 先看该目录 desktop.ini 里指定的图标
                if (!icon) icon = BigFolderHIcon();
            } else {
                icon = BigArcHIcon();
            }
            if (!icon) icon = ShellIconFor(ex.path);
            if (icon) {
                int sz = imgH < 1 ? 1 : imgH;
                if (sz > imgW) sz = imgW;
                if (sz > imgH) sz = imgH;
                int ax = cx + (cellW - sz) / 2, ay = cy + 6 + (imgH - sz) / 2;
                DrawIconEx(dc, ax, ay, icon, sz, sz, 0, nullptr, DI_NORMAL);
            } else {
                RECT ir = { cx + (cellW - imgW) / 2, cy + 6, cx + (cellW - imgW) / 2 + imgW, cy + 6 + imgH };
                HBRUSH gb = CreateSolidBrush(RGB(0xDF, 0xDF, 0xDF));
                FillRect(dc, &ir, gb);
                DeleteObject(gb);
            }
            std::wstring cap = Ellipsize(dc, g.fontSmall, ex.name, cellW - 8);
            DrawTxt(dc, g.fontSmall, ex.isDir ? RGB(0x1A, 0x4F, 0x8F) : RGB(0x55, 0x55, 0x55),
                    cx + 4, cy + cellH - g.smallPx - 6, cap);
            // 文件夹缩略图图标右上角：贴一块 TabExplorer 的状态小牌（已完成 / 完结 / 韩漫 …）
            if (ex.isDir) {
                std::wstring mt;
                COLORREF mc = 0;
                if (TabMarkOfPath(ex.path, &mt, &mc)) {
                    int sz2 = imgH < 1 ? 1 : imgH;
                    if (sz2 > imgW) sz2 = imgW;
                    if (sz2 > imgH) sz2 = imgH;
                    int ax2 = cx + (cellW - sz2) / 2, ay2 = cy + 6 + (imgH - sz2) / 2;
                    std::wstring lbl = mt;
                    int bw3 = TxtW(dc, g.fontSmall, lbl) + 14;
                    if (bw3 > sz2 + 6) {                       // 图标太小：只留符号
                        size_t sp3 = mt.find(L' ');
                        if (sp3 != std::wstring::npos) lbl = mt.substr(0, sp3);
                        bw3 = TxtW(dc, g.fontSmall, lbl) + 14;
                    }
                    int bx3 = ax2 + sz2 - bw3 + 5;
                    int by3 = ay2 - 2;
                    if (bx3 < cx + 2) bx3 = cx + 2;
                    DrawTag(dc, g.fontSmall, lbl, mc, bx3, by3, g.smallPx + 6);
                }
            }
            continue;
        }
        int i = cellIdx - e;
        Page& p = g.pages[i];
        RECT cell = { cx, cy + 3, cx + cellW, cy + cellH - 3 };
        bool sel = (i == cur);
        bool marked = (i == g.selIndex);      // 手动选中（右键/单击缩略图）的那页
        bool msel = MultiGet((int)i);         // Ctrl / Shift 多选中的一格
        HBRUSH cb = CreateSolidBrush(msel ? RGB(0xE2, 0xF6, 0xE2)
                                   : sel ? RGB(0xDC, 0xEA, 0xFB)
                                   : marked ? RGB(0xFF, 0xF5, 0xDC) : RGB(0xFF, 0xFF, 0xFF));
        FillRect(dc, &cell, cb);
        DeleteObject(cb);
        if (msel) {
            HPEN sp = CreatePen(PS_SOLID, 2, RGB(0x28, 0xA7, 0x45));
            HGDIOBJ op = SelectObject(dc, sp);
            Rectangle(dc, cell.left, cell.top, cell.right, cell.bottom);
            SelectObject(dc, op);
            DeleteObject(sp);
        } else if (sel) {
            HPEN sp = CreatePen(PS_SOLID, 2, RGB(0x1A, 0x73, 0xE8));
            HGDIOBJ op = SelectObject(dc, sp);
            Rectangle(dc, cell.left, cell.top, cell.right, cell.bottom);
            SelectObject(dc, op);
            DeleteObject(sp);
        } else if (marked) {
            HPEN sp = CreatePen(PS_SOLID, 2, RGB(0xE8, 0x8A, 0x1A));
            HGDIOBJ op = SelectObject(dc, sp);
            Rectangle(dc, cell.left, cell.top, cell.right, cell.bottom);
            SelectObject(dc, op);
            DeleteObject(sp);
        }

        int ix = cx + (cellW - imgW) / 2;
        int iy = cy + 6;
        bool drew = false;
        std::unique_lock<std::mutex> lk(g.m);
        std::map<int, GifPlay*>::iterator gpi = g_gifs.find(i);
        Dib* th = (gpi != g_gifs.end() && gpi->second->cur.bits) ? &gpi->second->cur : &p.thumb;
        if (th->bits) {
            // 先按原图宽高比等比塞进格子（contain），四个边留白；
            // 要是缩完某一边不到格子的一半，那图就细得像根线了，
            // 这时改成「等比放大 + 居中裁掉两边」，让缩略图始终占满格子一半以上。
            double k = (double)th->w / (th->h > 0 ? th->h : 1);
            int dw, dh;
            if (k > (double)imgW / (double)imgH) {
                dw = imgW;
                dh = (int)(imgW / k + 0.5);
            } else {
                dh = imgH;
                dw = (int)(imgH * k + 0.5);
            }
            if (dw < 1) dw = 1;
            if (dh < 1) dh = 1;
            // 面积判定：正常比例的图画满格子时占比很高，保持完整显示不动它；
            // 只有扁平/竖长到「塞进去只剩一条」的（占比不足 40%），才等比放大后居中裁掉
            // 两边铺满格子——缩放比例仍然等于原图，只是视野变窄，绝不变形。
            double areaRatio = (double)dw * (double)dh / ((double)imgW * (double)imgH);
            int fit = g.thumbFit;
            if (fit < 0 || fit > 3) fit = 3;
            if (fit == 3 && areaRatio < 0.40) {
                DrawDibCrop(dc, ix, iy, imgW, imgH, *th);           // 最佳宽高比 + 极端比例：铺满格子
            } else if (fit == 2) {
                DrawDibFillWidth(dc, ix, iy, imgW, imgH, *th);      // 保持窗口宽度：宽度铺满，高的部分裁掉
            } else {
                int cx2 = 0, cy2 = 0, dw2 = dw, dh2 = dh;
                if (fit == 1) {
                    // 保持原图比例：小图不放大，按原图像素显示；大图照比例缩小
                    int nw = DspW(p), nh = DspH(p);
                    if (nw <= 0 || nh <= 0) { nw = th->w; nh = th->h; }
                    double s = (double)nw / (double)(nh > 0 ? nh : 1);
                    if ((double)nw <= (double)imgW && (double)nh <= (double)imgH) {
                        dw2 = nw < imgW ? nw : imgW;
                        dh2 = (int)(dw2 / s + 0.5);
                        if (dh2 > imgH) { dh2 = imgH; dw2 = (int)(dh2 * s + 0.5); }
                    }
                }
                cx2 = ix + (imgW - dw2) / 2;
                cy2 = iy + (imgH - dh2) / 2;
                DrawDib(dc, cx2, cy2, dw2, dh2, *th);              // 适应窗口 / 保持原图比例：完整显示
            }
            drew = true;
        }
        lk.unlock();
        if (!drew) {
            RECT ir = { ix, iy, ix + imgW, iy + imgH };
            HBRUSH gb = CreateSolidBrush(p.thumbFailed ? RGB(0xE8, 0xD5, 0xD5) : RGB(0xDF, 0xDF, 0xDF));
            FillRect(dc, &ir, gb);
            DeleteObject(gb);
        }
        std::wstring capName = FileNameOf(p.name);
        // 图片格子不再贴状态标记（只在文件夹格子上标）；状态栏和「按标记状态」排序照旧保留
        std::wstring cap = Ellipsize(dc, g.fontSmall, capName, cellW - 8);
        int capX = cx + 4;
        int capY = cy + cellH - g.smallPx - 6;
        DrawTxt(dc, g.fontSmall, RGB(0x55, 0x55, 0x55), capX, capY, cap);
    }
    RestoreDC(dc, savedDC);

    // 缩略图多了就在本栏右侧画一条竖向滚动条（和预览区那条同一套观感）
    if (ThumbSbVisible()) {
        int top, trackH, thumbY, thumbH;
        ThumbSbMetrics(top, trackH, thumbY, thumbH);
        int bx = ThumbSbX(), bw = ThumbSbW();
        RECT tr = { bx, top, bx + bw, top + trackH };
        HBRUSH tb = CreateSolidBrush(RGB(0xF0, 0xF0, 0xF0));
        FillRect(dc, &tr, tb);
        DeleteObject(tb);
        RECT th = { bx + 2, thumbY, bx + bw - 2, thumbY + thumbH };
        HBRUSH hb2 = CreateSolidBrush(RGB(0xBF, 0xBF, 0xBF));
        FillRect(dc, &th, hb2);
        DeleteObject(hb2);
        // 上下两个小箭头，提示这里能滚
        int aw = bw / 2 - 1;
        int ax = bx + (bw - aw) / 2;
        POINT up[3] = { { ax, top + 4 }, { ax + aw, top + 4 }, { ax + aw / 2, top + 1 } };
        POINT dn[3] = { { ax, top + trackH - 5 }, { ax + aw, top + trackH - 5 }, { ax + aw / 2, top + trackH - 1 } };
        HBRUSH ab = CreateSolidBrush(RGB(0x88, 0x88, 0x88));
        HGDIOBJ ob = SelectObject(dc, ab);
        Polygon(dc, up, 3);
        Polygon(dc, dn, 3);
        SelectObject(dc, ob);
        DeleteObject(ab);
    }

    HPEN pen = CreatePen(PS_SOLID, 1, RGB(0xDD, 0xDD, 0xDD));
    HGDIOBJ op = SelectObject(dc, pen);
    MoveToEx(dc, x0 + w - 1, y0, nullptr);
    LineTo(dc, x0 + w - 1, y0 + h);
    SelectObject(dc, op);
    DeleteObject(pen);
}

static void PaintPages(HDC dc, int x0, int y0, int w, int h) {
    for (size_t i = 0; i < g.pages.size(); i++) {
        Page& p = g.pages[i];
        int y = y0 + p.y - g.scroll;
        if (y > y0 + h || y + p.dispH < y0) continue;
        int ax = x0 + (w - p.dispW) / 2;
        if (ax < x0) ax = x0;

        RECT r = { ax, y, ax + p.dispW, y + p.dispH };
        FillRect(dc, &r, (HBRUSH)GetStockObject(WHITE_BRUSH));

        int drawn = 0;   // 0=没画 1=整页画出 2=画出部分分片
        std::map<int, GifPlay*>::iterator gi = g_gifs.find((int)i);
        if (gi != g_gifs.end() && gi->second->cur.bits && p.bandCount == 0) {
            DrawDib(dc, ax, y, p.dispW, p.dispH, gi->second->cur);
            drawn = 1;
        }
        bool animPage = (g_anim.pageIdx == (int)i && g_anim.frame.bits && p.bandCount == 0);
        if (!drawn && animPage) {
            DrawDib(dc, ax, y, p.dispW, p.dispH, g_anim.frame);
            drawn = 1;
        } else if (!drawn) {
            std::unique_lock<std::mutex> lk(g.m);
            if (p.bandCount > 0 && !p.bands.empty()) {
                for (int b = 0; b < (int)p.bands.size(); b++) {
                    if (b < (int)p.bandReady.size() && !p.bandReady[b]) continue;
                    Dib& bd = p.bands[b];
                    if (!bd.bits) continue;
                    int by = y + b * p.bandDispH;
                    int bh = (b + 1 == p.bandCount) ? (p.dispH - b * p.bandDispH) : p.bandDispH;
                    if (bh <= 0) continue;
                    if (by > y0 + h || by + bh < y0) continue;
                    DrawDib(dc, ax, by, p.dispW, bh, bd);
                    drawn = (p.bandsDone >= p.bandCount) ? 1 : 2;
                }
            } else if (p.dib.bits) {
                DrawDib(dc, ax, y, p.dispW, p.dispH, p.dib);
                drawn = 1;
            }
        }
        if (!drawn) {
            HBRUSH hb = CreateSolidBrush(RGB(0xE6, 0xE6, 0xE6));
            FillRect(dc, &r, hb);
            DeleteObject(hb);
            std::wstring t = p.failed ? L"读取失败" : L"读取中…";
            int tw = TxtW(dc, g.fontSmall, t);
            DrawTxt(dc, g.fontSmall, RGB(0x80, 0x80, 0x80),
                    ax + (p.dispW - tw) / 2, y + p.dispH / 2 - g.smallPx / 2, t);
        } else if (drawn == 2) {
            // 分片还在解码：底部留一条底色，避免误以为整页结束
            std::wstring t = L"读取中…";
            int tw = TxtW(dc, g.fontSmall, t);
            DrawTxt(dc, g.fontSmall, RGB(0x99, 0x99, 0x99),
                    ax + p.dispW - tw - 12, y + p.dispH - g.smallPx - 8, t);
        }

        wchar_t lbl[64];
        swprintf(lbl, 64, L"%d", (int)i + 1);
        std::wstring s = lbl;
        int lw = TxtW(dc, g.fontSmall, s);
        DrawTxt(dc, g.fontSmall, RGB(0xA8, 0xA8, 0xA8), ax + p.dispW - lw - 8, y + 6, s);
    }
}

static void DumpBack();   // 调试用，定义在后

static void PaintAll(HWND hwnd) {
    UiScoped uiOp(L"PaintAll 绘制");
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    if (g.clientW <= 0 || g.clientH <= 0) { EndPaint(hwnd, &ps); return; }
    EnsureBack(g.clientW, g.clientH);
    if (!g.backDC) { EndPaint(hwnd, &ps); return; }

    RECT all = { 0, 0, g.clientW, g.clientH };
    HBRUSH hbArea = CreateSolidBrush(RGB(0xF1, 0xF1, 0xF1));
    FillRect(g.backDC, &all, hbArea);
    DeleteObject(hbArea);

    int areaH = PageAreaH();
    if (g.viewMode) {
        PaintTree(g.backDC, 0, 0, g.treeW, areaH);
        PaintThumbs(g.backDC, g.treeW, 0, g.thumbW, areaH);
        PaintPages(g.backDC, AreaX(), 0, AreaW(), areaH);
        DrawSplitBars(g.backDC, areaH);
    } else {
        PaintPages(g.backDC, 0, 0, g.clientW, areaH);
    }

    RECT sb = { 0, areaH, g.clientW, g.clientH };
    HBRUSH hbS = CreateSolidBrush(RGB(0xF7, 0xF7, 0xF7));
    FillRect(g.backDC, &sb, hbS);
    DeleteObject(hbS);

    HPEN pen = CreatePen(PS_SOLID, 1, RGB(0xD2, 0xD2, 0xD2));
    HGDIOBJ op = SelectObject(g.backDC, pen);
    MoveToEx(g.backDC, 0, areaH, nullptr);
    LineTo(g.backDC, g.clientW, areaH);

    int ty = areaH + (g.statusH - g.smallPx) / 2;
    int x = 10;
    int rightLimit = g.clientW - 120;
    std::wstring f = Ellipsize(g.backDC, g.fontSmall, g.stFile, g.clientW / 3);
    DrawTxt(g.backDC, g.fontSmall, RGB(0x21, 0x21, 0x21), x, ty, f);
    x += TxtW(g.backDC, g.fontSmall, f) + 10;
    // TabExplorerC 里给这个文件夹标的「已完成 / 完结 / 下载中」之类，跟着图片一起显示
    if (!g.stMark.empty() && x < rightLimit - 30) {
        std::wstring mk = Ellipsize(g.backDC, g.fontSmall, g.stMark, g.clientW / 4);
        int th = g.smallPx + 6;
        int tw = DrawTag(g.backDC, g.fontSmall, mk, g.stMarkCol, x, ty - 4, th);
        x += tw + 12;
    }
    if (!g.stInfo.empty() && x < rightLimit) {
        std::wstring s = Ellipsize(g.backDC, g.fontSmall, g.stInfo, rightLimit - x - 16);
        DrawTxt(g.backDC, g.fontSmall, RGB(0x66, 0x66, 0x66), x, ty, s);
        x += TxtW(g.backDC, g.fontSmall, s) + 16;
    }
    if (x < rightLimit) {
        std::wstring pg = Ellipsize(g.backDC, g.fontSmall, g.stPage, rightLimit - x);
        DrawTxt(g.backDC, g.fontSmall, RGB(0x66, 0x66, 0x66), x, ty, pg);
    }

    if (!g.stZoom.empty()) {
        int rw = TxtW(g.backDC, g.fontSmall, g.stZoom);
        DrawTxt(g.backDC, g.fontSmall, RGB(0x66, 0x66, 0x66), g.clientW - rw - 20, ty, g.stZoom);
    } else {
        std::wstring hint = g.stHint;
        int hw2 = TxtW(g.backDC, g.fontSmall, hint);
        int hx = g.clientW - hw2 - 20;
        if (hx < x + 10) hx = x + 10;
        hint = Ellipsize(g.backDC, g.fontSmall, hint, g.clientW - hx - 20);
        DrawTxt(g.backDC, g.fontSmall, RGB(0x99, 0x99, 0x99), hx, ty, hint);
    }

    SelectObject(g.backDC, op);
    DeleteObject(pen);

    BitBlt(hdc, 0, 0, g.clientW, g.clientH, g.backDC, 0, 0, SRCCOPY);
    if (g.magnifyOn) PaintMagnifier(hdc);   // 贴屏后再画：从离屏位图取源，保证不被覆盖
    EndPaint(hwnd, &ps);
    if (g.dumpOnPaint) DumpBack();
}

// 调试用：从 DIB section 的像素缓冲直接取样（GetPixel 在 DDB/DWM 下会拿到陈旧或无效值）
static void DumpBack() {
    if (!g.backDC || !g.backBits || g.backW <= 0 || g.backH <= 0) return;
    int w = g.backW, h = g.backH, step = 2;
    int sw = w / step, sh = h / step;
    if (sw < 1 || sh < 1) return;
    GdiFlush();                     // GDI 批处理未 flush 时缓冲里还是旧像素
    int nonBlack = 0;
    std::vector<unsigned char> buf((size_t)sw * sh * 4, 0);
    for (int y = 0; y < sh; y++) {
        const unsigned char* row = g.backBits + (size_t)(y * step) * w * 4;
        for (int x = 0; x < sw; x++) {
            const unsigned char* p = row + (size_t)(x * step) * 4;
            unsigned char* q = &buf[((size_t)y * sw + x) * 4];
            q[0] = p[0]; q[1] = p[1]; q[2] = p[2]; q[3] = 255;
            if (p[0] || p[1] || p[2]) nonBlack++;
        }
    }
    BITMAPFILEHEADER fh;
    ZeroMemory(&fh, sizeof(fh));
    BITMAPINFOHEADER ih;
    ZeroMemory(&ih, sizeof(ih));
    ih.biSize = sizeof(ih);
    ih.biWidth = sw;
    ih.biHeight = -sh;
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    ih.biSizeImage = (DWORD)((size_t)sw * sh * 4);
    fh.bfType = 0x4D42;
    fh.bfOffBits = (DWORD)(sizeof(fh) + sizeof(ih));
    fh.bfSize = fh.bfOffBits + ih.biSizeImage;
    FILE* f = _wfopen(Join(ExeDir(), L"dump_small.bmp").c_str(), L"wb");
    if (f) {
        fwrite(&fh, sizeof(fh), 1, f);
        fwrite(&ih, sizeof(ih), 1, f);
        fwrite(buf.data(), 1, buf.size(), f);
        fclose(f);
    }
    LogL(L"DumpBack sample " + std::to_wstring(sw) + L"x" + std::to_wstring(sh) + L" nonBlack=" + std::to_wstring(nonBlack));
}

// ---------------------------------------------------------------- 配置
static std::wstring IniPath() { return Join(ExeDir(), L"config_cpp.ini"); }

// 系统「文档」目录（中文系统上是 %USERPROFILE%\Documents，不写死名字）
static std::wstring KnownDir(const KNOWNFOLDERID& id) {
    wchar_t* p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) {
        out = p;
        CoTaskMemFree(p);
    }
    return out;
}

static void SaveConfig() {
    SizeCacheSave();
    std::wstring f = IniPath();
    RECT r;
    GetWindowRect(g.hwnd, &r);
    wchar_t b[64];
    swprintf(b, 64, L"%d", r.left); WritePrivateProfileStringW(L"win", L"x", b, f.c_str());
    swprintf(b, 64, L"%d", r.top); WritePrivateProfileStringW(L"win", L"y", b, f.c_str());
    swprintf(b, 64, L"%d", r.right - r.left); WritePrivateProfileStringW(L"win", L"cx", b, f.c_str());
    swprintf(b, 64, L"%d", r.right - r.left); WritePrivateProfileStringW(L"win", L"cw", b, f.c_str());
    swprintf(b, 64, L"%d", r.bottom - r.top); WritePrivateProfileStringW(L"win", L"cy", b, f.c_str());
    WritePrivateProfileStringW(L"app", L"dir", g.dir.c_str(), f.c_str());
    swprintf(b, 64, L"%d", g.rememberLast ? 1 : 0); WritePrivateProfileStringW(L"app", L"remember", b, f.c_str());
    swprintf(b, 64, L"%d", g.singleInst ? 1 : 0); WritePrivateProfileStringW(L"app", L"single", b, f.c_str());
    WritePrivateProfileStringW(L"app", L"startdir", g.startDir.c_str(), f.c_str());
    WritePrivateProfileStringW(L"app", L"root", g.rootDir.c_str(), f.c_str());
    swprintf(b, 64, L"%d", g.fontLevel); WritePrivateProfileStringW(L"app", L"font", b, f.c_str());
    swprintf(b, 64, L"%d", g.batch); WritePrivateProfileStringW(L"app", L"batch", b, f.c_str());
    swprintf(b, 64, L"%d", g.decThreads); WritePrivateProfileStringW(L"app", L"threads", b, f.c_str());
    swprintf(b, 64, L"%d", g.cacheMB); WritePrivateProfileStringW(L"app", L"cachemb", b, f.c_str());
    swprintf(b, 64, L"%d", g.autoExif ? 1 : 0); WritePrivateProfileStringW(L"app", L"exif", b, f.c_str());
    swprintf(b, 64, L"%d", g.mode); WritePrivateProfileStringW(L"app", L"mode", b, f.c_str());
    swprintf(b, 64, L"%d", g.fixedW); WritePrivateProfileStringW(L"app", L"width", b, f.c_str());
    swprintf(b, 64, L"%d", g.viewMode); WritePrivateProfileStringW(L"app", L"view", b, f.c_str());
    SavePosNow();                 // 当前这本写进它自己的 [pos...] 段
    int top = TopPageIndex();
    if (top < 0) top = 0;
    swprintf(b, 64, L"%d", top); WritePrivateProfileStringW(L"app", L"pos", b, f.c_str());
    swprintf(b, 64, L"%d", g.continueNext ? 1 : 0); WritePrivateProfileStringW(L"app", L"comic", b, f.c_str());
    swprintf(b, 64, L"%d", g.continueNext ? 1 : 0); WritePrivateProfileStringW(L"app", L"cont", b, f.c_str());
    swprintf(b, 64, L"%d", g.showHidden ? 1 : 0); WritePrivateProfileStringW(L"app", L"hidden", b, f.c_str());
    swprintf(b, 64, L"%d", g.thumbFit); WritePrivateProfileStringW(L"app", L"thumbfit", b, f.c_str());
    swprintf(b, 64, L"%d", g.zoomPct); WritePrivateProfileStringW(L"app", L"zoom", b, f.c_str());
    swprintf(b, 64, L"%d", g.sortMode); WritePrivateProfileStringW(L"app", L"sort", b, f.c_str());
    swprintf(b, 64, L"%d", g.markFilter); WritePrivateProfileStringW(L"app", L"markfilter", b, f.c_str());
    swprintf(b, 64, L"%d", g.slideMs); WritePrivateProfileStringW(L"app", L"slide", b, f.c_str());
    swprintf(b, 64, L"%d", g.magnifyOn ? 1 : 0); WritePrivateProfileStringW(L"app", L"mag", b, f.c_str());
    swprintf(b, 64, L"%d", g.magZoom); WritePrivateProfileStringW(L"app", L"magzoom", b, f.c_str());
    swprintf(b, 64, L"%d", g.treeW); WritePrivateProfileStringW(L"app", L"treew", b, f.c_str());
    swprintf(b, 64, L"%d", g.thumbW); WritePrivateProfileStringW(L"app", L"thumbw", b, f.c_str());
    swprintf(b, 64, L"%d", g.orgSep); WritePrivateProfileStringW(L"app", L"orgsep", b, f.c_str());
    swprintf(b, 64, L"%d", g.orgKeep); WritePrivateProfileStringW(L"app", L"orgkeep", b, f.c_str());
    swprintf(b, 64, L"%d", g.pageGap); WritePrivateProfileStringW(L"app", L"gap", b, f.c_str());
    swprintf(b, 64, L"%d", g.thumbGap); WritePrivateProfileStringW(L"app", L"tgap", b, f.c_str());
    swprintf(b, 64, L"%d", g.slowScan ? 1 : 0); WritePrivateProfileStringW(L"app", L"slowscan", b, f.c_str());
    swprintf(b, 64, L"%d", g.offScanMs); WritePrivateProfileStringW(L"app", L"offscanms", b, f.c_str());
    swprintf(b, 64, L"%d", g.offScanFollow ? 1 : 0); WritePrivateProfileStringW(L"app", L"offscanfollow", b, f.c_str());
    // 三栏宽度按工作区百分比（0 = 不用百分比）；单栏 / 三栏各自的窗口位置分开记，
    // 来回切模式各回各的位置，单栏永远贴着最右边，不被三栏的宽度带走
    swprintf(b, 64, L"%d", g.pane3Pct); WritePrivateProfileStringW(L"app", L"pane3pct", b, f.c_str());
    RECT cr;
    if (GetWindowRect(g.hwnd, &cr) && !IsIconic(g.hwnd) && !IsZoomed(g.hwnd)) {
        if (g.viewMode) g.rect3 = cr; else g.rect1 = cr;
        if (g.viewMode) g.hasRect3 = true; else g.hasRect1 = true;
    }
    if (g.hasRect1) {
        swprintf(b, 64, L"%d", g.rect1.left);  WritePrivateProfileStringW(L"win", L"s1x", b, f.c_str());
        swprintf(b, 64, L"%d", g.rect1.top);   WritePrivateProfileStringW(L"win", L"s1y", b, f.c_str());
        swprintf(b, 64, L"%d", g.rect1.right - g.rect1.left);  WritePrivateProfileStringW(L"win", L"s1w", b, f.c_str());
        swprintf(b, 64, L"%d", g.rect1.bottom - g.rect1.top);  WritePrivateProfileStringW(L"win", L"s1h", b, f.c_str());
    }
    if (g.hasRect3) {
        swprintf(b, 64, L"%d", g.rect3.left);  WritePrivateProfileStringW(L"win", L"p3x", b, f.c_str());
        swprintf(b, 64, L"%d", g.rect3.top);   WritePrivateProfileStringW(L"win", L"p3y", b, f.c_str());
        swprintf(b, 64, L"%d", g.rect3.right - g.rect3.left);  WritePrivateProfileStringW(L"win", L"p3w", b, f.c_str());
        swprintf(b, 64, L"%d", g.rect3.bottom - g.rect3.top);  WritePrivateProfileStringW(L"win", L"p3h", b, f.c_str());
    }
}

static int IniInt(const wchar_t* sec, const wchar_t* key, int def) {
    return (int)GetPrivateProfileIntW(sec, key, def, IniPath().c_str());
}

static void LoadConfig() {
    std::wstring f = IniPath();
    wchar_t buf[1024];
    ZeroMemory(buf, sizeof(buf));
    GetPrivateProfileStringW(L"app", L"dir", L"", buf, 1024, f.c_str());
    g.dir = buf;
    g.posDir = buf;
    ZeroMemory(buf, sizeof(buf));
    GetPrivateProfileStringW(L"app", L"root", L"", buf, 1024, f.c_str());
    g.rootDir = buf;
    g.fontLevel = IniInt(L"app", L"font", 2);
    g.batch = IniInt(L"app", L"batch", 10);
    // 解码线程数与缓存上限（规格要求 4 线程 / 800MB 可调）
    g.decThreads = IniInt(L"app", L"threads", 4);
    if (g.decThreads < 1) g.decThreads = 1;
    if (g.decThreads > 8) g.decThreads = 8;
    g.cacheMB = IniInt(L"app", L"cachemb", 800);
    if (g.cacheMB < 100) g.cacheMB = 100;
    if (g.cacheMB > 4000) g.cacheMB = 4000;
    // 默认按 EXIF 摆正：手机拍的照片不这么做会躺倒，跟缩略图对不上；要还原可右键关掉
    g.autoExif = IniInt(L"app", L"exif", 1) != 0;
    LogL(std::wstring(L"boot autoExif=") + (g.autoExif ? L"1" : L"0") + L" ini=" + IniPath());
    g.mode = IniInt(L"app", L"mode", 0);
    g.fixedW = IniInt(L"app", L"width", 1400);
    g.viewMode = 0;   // 启动一律「浏览图」单栏，需要三栏双击/右键切换
    // 三栏宽度：占工作区百分比（0 = 不用）；单栏 / 三栏的窗口位置分别记着，切模式各回各的
    g.pane3Pct = IniInt(L"app", L"pane3pct", 0);
    if (g.pane3Pct < 0) g.pane3Pct = 0;
    if (g.pane3Pct > 95) g.pane3Pct = 95;
    {
        int w = IniInt(L"win", L"p3w", 0), h = IniInt(L"win", L"p3h", 0);
        if (w > 400 && h > 300) {
            g.rect3.left = IniInt(L"win", L"p3x", 0);
            g.rect3.top = IniInt(L"win", L"p3y", 0);
            g.rect3.right = g.rect3.left + w;
            g.rect3.bottom = g.rect3.top + h;
            g.hasRect3 = true;
        }
        w = IniInt(L"win", L"s1w", 0); h = IniInt(L"win", L"s1h", 0);
        if (w > 400 && h > 300) {
            g.rect1.left = IniInt(L"win", L"s1x", 0);
            g.rect1.top = IniInt(L"win", L"s1y", 0);
            g.rect1.right = g.rect1.left + w;
            g.rect1.bottom = g.rect1.top + h;
            g.hasRect1 = true;
        }
    }
    g.posPage = IniInt(L"app", L"pos", 0);
    g.continueNext = IniInt(L"app", L"cont", IniInt(L"app", L"comic", 0)) != 0;   // 漫画模式默认关：读完这本就停
    g.showHidden = IniInt(L"app", L"hidden", 0) != 0;    // 隐藏文件默认不列
    g.rememberLast = IniInt(L"app", L"remember", 0) != 0; // 默认不记：每次启动回到默认目录 + 右侧 1/5 竖栏
    g.singleInst = IniInt(L"app", L"single", 0) != 0;     // 默认多开：和以前一样，每启动一次多一个窗口
    ZeroMemory(buf, sizeof(buf));
    GetPrivateProfileStringW(L"app", L"startdir", L"", buf, 1024, f.c_str());
    g.startDir = buf;                                     // 空 = 用系统文档目录
    g.thumbFit = IniInt(L"app", L"thumbfit", 3);         // 缩略图显示方式，默认「保持最佳宽高比」
    g.zoomPct = IniInt(L"app", L"zoom", 100);
    g.orgSep = IniInt(L"app", L"orgsep", 7);      // 默认：空格 / 下划线 / 竖线 都识别
    g.orgKeep = IniInt(L"app", L"orgkeep", 1);    // 默认：组内保留原名「作者 漫画名」
    g.pageGap = IniInt(L"app", L"gap", 8);        // 页间距，0 = 图与图紧贴
    g.thumbGap = IniInt(L"app", L"tgap", 6);      // 缩略图格子间距，0 = 紧贴
    g.slowScan = IniInt(L"app", L"slowscan", 1) != 0;   // 后台慢扫描缩略图（闲时把整本慢慢缩完）
    g.offScanMs = IniInt(L"app", L"offscanms", 300);     // 递归慢扫描：每张之间歇多少毫秒
    g.offScanFollow = IniInt(L"app", L"offscanfollow", 0) != 0;   // 跟随文件夹：点哪个文件夹就递归扫哪个
    if (g.offScanMs < 0) g.offScanMs = 0;
    if (g.offScanMs > 3000) g.offScanMs = 3000;
    g.sortMode = IniInt(L"app", L"sort", 0);      // 0 名字升 1 名字降 2 时间升 3 时间降 4 按标记状态
    if (g.sortMode < 0 || g.sortMode > 4) g.sortMode = 0;
    g.markFilter = IniInt(L"app", L"markfilter", -2);   // 标签筛选：-2 全部  -1 只看未标记  >=0 该状态 id
    if (g.markFilter < -2) g.markFilter = -2;
    g.slideMs = IniInt(L"app", L"slide", 3000);
    if (g.slideMs < 500 || g.slideMs > 60000) g.slideMs = 3000;
    g.magnifyOn = IniInt(L"app", L"mag", 0) != 0;
    g.magZoom = IniInt(L"app", L"magzoom", 20);
    if (g.magZoom < 10 || g.magZoom > 80) g.magZoom = 20;
    if (g.orgSep < 1 || g.orgSep > 7) g.orgSep = 7;
    if (g.orgKeep != 0 && g.orgKeep != 1) g.orgKeep = 1;
    if (g.pageGap < 0) g.pageGap = 0;
    if (g.pageGap > 60) g.pageGap = 60;
    if (g.thumbGap < 0) g.thumbGap = 0;
    if (g.thumbGap > 64) g.thumbGap = 64;
    if (g.mode < 0 || g.mode > 3) g.mode = 0;
    if (g.viewMode != 0 && g.viewMode != 1) g.viewMode = 0;
    if (g.batch != 5 && g.batch != 10 && g.batch != 20) g.batch = 10;
    if (g.fontLevel < 1 || g.fontLevel > 4) g.fontLevel = 2;
    if (g.fixedW < 200) g.fixedW = 200;
    if (g.zoomPct < 10) g.zoomPct = 10;
    if (g.zoomPct > 1600) g.zoomPct = 1600;
    if (g.posPage < 0) g.posPage = 0;
    {
        int tw = IniInt(L"app", L"treew", 0);
        int th = IniInt(L"app", L"thumbw", 0);
        if (tw >= 120) { g.treeW = tw; g.treeWUser = true; }
        if (th >= 100) { g.thumbW = th; g.thumbWUser = true; }
    }
}

static void MakeFonts() {
    if (g.fontUI) DeleteObject(g.fontUI);
    if (g.fontSmall) DeleteObject(g.fontSmall);
    int basePx = 12 + (g.fontLevel - 1) * 2;
    g.uiPx = MulDiv(basePx, g.dpi, 96);
    g.smallPx = MulDiv(basePx - 1, g.dpi, 96);
    g.statusH = g.smallPx + 18;
    g.rowH = g.smallPx + 12;

    // 用户手拖过宽度就保留，没拖过才按字号给默认值
    if (!g.treeWUser) {
        g.treeW = MulDiv(250, g.dpi, 96) + (g.fontLevel - 2) * MulDiv(30, g.dpi, 96);
        if (g.treeW < 160) g.treeW = 160;
    }
    if (!g.thumbWUser) {
        g.thumbW = MulDiv(300, g.dpi, 96) + (g.fontLevel - 2) * MulDiv(26, g.dpi, 96);
        if (g.thumbW < 140) g.thumbW = 140;
    }

    LOGFONTW lf;
    ZeroMemory(&lf, sizeof(lf));
    lf.lfHeight = -g.uiPx;
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    wcscpy(lf.lfFaceName, L"Microsoft YaHei");
    g.fontUI = CreateFontIndirectW(&lf);

    LOGFONTW ls = lf;
    ls.lfHeight = -g.smallPx;
    g.fontSmall = CreateFontIndirectW(&ls);
}

// ---------------------------------------------------------------- 菜单
enum {
    IDM_OPEN_DIR = 1000, IDM_OPEN_FILE, IDM_FIT, IDM_FIXW, IDM_ZOOM_IN, IDM_ZOOM_OUT,
    IDM_B5, IDM_B10, IDM_B20, IDM_EXIF, IDM_F1, IDM_F2, IDM_F3, IDM_F4,
    IDM_3PANE, IDM_NEXT, IDM_PREV, IDM_EXIT,
    IDM_ROT_L, IDM_ROT_R, IDM_ROT_RESET, IDM_REFRESH, IDM_CONT, IDM_ZOOM_RESET,
    IDM_ROT_ALL0, IDM_FULLMENU, IDM_ORGANIZE, IDM_ORGSET,
    IDM_GAP0, IDM_GAP4, IDM_GAP8, IDM_GAP16, IDM_GAP24,
    IDM_TGAP_BASE,           // +0 紧贴  +1 窄  +2 标准  +3 宽，另有 +9 手动输入
    IDM_TGAP_MANUAL = IDM_TGAP_BASE + 9,
    IDM_SLOWSCAN,
    IDM_OFFSCAN_PICK, IDM_OFFSCAN_STOP, IDM_OFFSCAN_INFO, IDM_OFFSCAN_FOLLOW, IDM_DIRREC_INFO, IDM_CACHE_DIR, IDM_CACHE_OPEN,
    IDM_OFFSCAN_RATE_BASE = 1500,   // +0 很慢(800ms) +1 标准(300ms) +2 快(120ms) +3 全速(0)
    IDM_SORT_NAME_ASC = 1520, IDM_SORT_NAME_DESC, IDM_SORT_TIME_ASC, IDM_SORT_TIME_DESC, IDM_SORT_MARK,
    IDM_UNIW, IDM_FULL, IDM_SLIDE, IDM_SLIDE2, IDM_SLIDE3, IDM_SLIDE5, IDM_SLIDE8,
    IDM_ACTUAL, IDM_MAGNI, IDM_RENAME0, IDM_RENAME1, IDM_CONV_JPG, IDM_CONV_PNG,
    IDM_MAGZ15, IDM_MAGZ20, IDM_MAGZ30, IDM_MAGZ40, IDM_MAGZ60, IDM_HIDDEN,
    IDM_THFIT0, IDM_THFIT1, IDM_THFIT2, IDM_THFIT3,
    IDM_MULTI_ALL, IDM_MULTI_NONE, IDM_MULTI_INV,
    IDM_BATCH_L90, IDM_BATCH_R90, IDM_BATCH_FLIPV, IDM_BATCH_FLIPH, IDM_BATCH_JOIN,
    IDM_BATCH_EXT, IDM_BATCH_PREFIX, IDM_BATCH_SUFFIX, IDM_NEXTBOOK, IDM_STARTMEM, IDM_SETSTART,
    IDM_FIND, IDM_SINGLE, IDM_ABOUT,
    // 显示方式的三个「适应窗口」变体 + 缩放百分比
    IDM_FITW, IDM_FITH, IDM_ZP_BASE, IDM_ZPT_MANUAL = IDM_ZP_BASE + 12,
    // 标记（写 TabExplorerC.ini）与标签筛选
    IDM_MK_CLEAR = 1200, IDM_MK_NEW, IDM_MKF_ALL, IDM_MKF_NOMARK,
    IDM_EXTRA_OPEN,          // 1204：缩略图里右键文件夹 / 压缩包格子 → 打开它
    IDM_MK_BASE = 1240,      // +0..+19：按 [status] 段顺序套上状态 id
    IDM_MKF_BASE = 1280,     // +0..+19：同上，用来筛选
    IDM_MK_MAX = 20
};

// 按作者整理的命名/分隔规则设置框（自绘小窗口，无资源依赖）
struct OrgCfg { HWND cbSpace, cbUnder, cbPipe, cbKeepAll, cbKeepTitle; };

static LRESULT CALLBACK OrgCfgProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_CREATE) {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)l;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return 0;
    }
    if (msg == WM_COMMAND) {
        OrgCfg* c = (OrgCfg*)GetWindowLongPtrW(h, GWLP_USERDATA);
        int id = LOWORD(w);
        if (id == IDOK) {
            int sep = 0;
            if (c && SendMessageW(c->cbSpace, BM_GETCHECK, 0, 0) == BST_CHECKED) sep |= 1;
            if (c && SendMessageW(c->cbUnder, BM_GETCHECK, 0, 0) == BST_CHECKED) sep |= 2;
            if (c && SendMessageW(c->cbPipe, BM_GETCHECK, 0, 0) == BST_CHECKED) sep |= 4;
            if (!sep) {
                MessageBoxW(h, L"至少选一个分隔符。", L"归类设置", MB_OK | MB_ICONINFORMATION);
                return 0;
            }
            g.orgSep = sep;
            g.orgKeep = (c && SendMessageW(c->cbKeepAll, BM_GETCHECK, 0, 0) == BST_CHECKED) ? 1 : 0;
            SaveConfig();
            BuildTree();
            if (g.hwnd) { UpdateScrollBar(); InvalidateRect(g.hwnd, nullptr, FALSE); }
            LogL(L"orgset sep=" + std::to_wstring(g.orgSep) + L" keep=" + std::to_wstring(g.orgKeep));
            DestroyWindow(h);
            return 0;
        }
        if (id == IDCANCEL) { DestroyWindow(h); return 0; }
        return 0;
    }
    if (msg == WM_CLOSE) { DestroyWindow(h); return 0; }
    return DefWindowProcW(h, msg, w, l);
}

static void OrgCfgBox(HWND owner) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = OrgCfgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"ViewerOrgCfg";
        RegisterClassW(&wc);
        reg = true;
    }
    int u = g.uiPx > 0 ? g.uiPx : 16;
    int W = MulDiv(430, u, 16), H = MulDiv(320, u, 16);
    RECT orc;
    GetWindowRect(owner, &orc);
    int x = orc.left + ((orc.right - orc.left) - W) / 2, y = orc.top + ((orc.bottom - orc.top) - H) / 2;

    OrgCfg c = {};
    HWND h = CreateWindowExW(WS_EX_DLGMODALFRAME, L"ViewerOrgCfg", L"归类模式设置", WS_POPUP | WS_CAPTION | WS_SYSMENU,
                             x, y, W, H, owner, nullptr, GetModuleHandleW(nullptr), &c);
    if (!h) return;
    HFONT f = g.fontUI ? g.fontUI : (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    HDC hdc = GetDC(h);
    SelectObject(hdc, f);
    int txtH = MulDiv(18, u, 16);
    ReleaseDC(h, hdc);

    int px = MulDiv(18, u, 16), py = MulDiv(14, u, 16);
    int lh = MulDiv(26, u, 16);
#define MKSTATIC(text, xx, yy, ww, hh) CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE, xx, yy, ww, hh, h, nullptr, GetModuleHandleW(nullptr), nullptr)
#define MKBUTTON(text, id, xx, yy, ww, hh, st) CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | (st), xx, yy, ww, hh, h, (HMENU)(UINT_PTR)(id), GetModuleHandleW(nullptr), nullptr)
    HWND s1 = MKSTATIC(L"识别分隔符（可多选，取最靠左的那个）：", px, py, W - 2 * px, txtH);
    int y2 = py + lh;
    c.cbSpace = MKBUTTON(L"空格   作者 漫画名", 0, px + MulDiv(6, u, 16), y2, MulDiv(200, u, 16), txtH + 6, BS_AUTOCHECKBOX);
    y2 += lh + 2;
    c.cbUnder = MKBUTTON(L"下划线  作者_漫画名", 0, px + MulDiv(6, u, 16), y2, MulDiv(200, u, 16), txtH + 6, BS_AUTOCHECKBOX);
    y2 += lh + 2;
    c.cbPipe = MKBUTTON(L"竖线    作者|漫画名", 0, px + MulDiv(6, u, 16), y2, MulDiv(200, u, 16), txtH + 6, BS_AUTOCHECKBOX);
    y2 += lh + MulDiv(14, u, 16);
    HWND s2 = MKSTATIC(L"归到作者目录后，作品文件夹叫什么：", px, y2, W - 2 * px, txtH);
    y2 += lh;
    c.cbKeepAll = MKBUTTON(L"保留原名  青山刚昌\\青山刚昌 柯南", 0, px + MulDiv(6, u, 16), y2, MulDiv(330, u, 16), txtH + 6, BS_AUTORADIOBUTTON | WS_GROUP);
    y2 += lh + 2;
    c.cbKeepTitle = MKBUTTON(L"只留漫画名 青山刚昌\\柯南", 0, px + MulDiv(6, u, 16), y2, MulDiv(330, u, 16), txtH + 6, BS_AUTORADIOBUTTON);
    y2 += lh + MulDiv(12, u, 16);
    HWND s3 = MKSTATIC(L"示例：青山刚昌_柯南 或 青山刚昌|柯南  →  青山刚昌\\青山刚昌_柯南\n"
                       L"      竖线等 Windows 不允许的字符在落盘时会替换成空格。", px, y2, W - 2 * px, txtH * 2 + 4);
    int btnY = H - MulDiv(52, u, 16);
    MKBUTTON(L"确定", IDOK, W - MulDiv(190, u, 16), btnY, MulDiv(80, u, 16), MulDiv(26, u, 16), BS_DEFPUSHBUTTON);
    MKBUTTON(L"取消", IDCANCEL, W - MulDiv(100, u, 16), btnY, MulDiv(80, u, 16), MulDiv(26, u, 16), BS_PUSHBUTTON);
#undef MKSTATIC
#undef MKBUTTON
    for (HWND w2 = GetWindow(h, GW_CHILD); w2; w2 = GetWindow(w2, GW_HWNDNEXT)) SendMessageW(w2, WM_SETFONT, (WPARAM)f, 1);
    if (g.orgSep & 1) SendMessageW(c.cbSpace, BM_SETCHECK, BST_CHECKED, 0);
    if (g.orgSep & 2) SendMessageW(c.cbUnder, BM_SETCHECK, BST_CHECKED, 0);
    if (g.orgSep & 4) SendMessageW(c.cbPipe, BM_SETCHECK, BST_CHECKED, 0);
    SendMessageW(g.orgKeep ? c.cbKeepAll : c.cbKeepTitle, BM_SETCHECK, BST_CHECKED, 0);

    EnableWindow(owner, FALSE);
    ShowWindow(h, SW_SHOW);
    SetForegroundWindow(h);
    MSG m2;
    while (IsWindow(h) && GetMessageW(&m2, nullptr, 0, 0)) {
        if (!IsDialogMessageW(h, &m2)) { TranslateMessage(&m2); DispatchMessageW(&m2); }
    }
    if (IsWindow(h)) DestroyWindow(h);
    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
}

// ---------------------------------------------------------------- 单行文本输入框
// 程序里没有资源对话框，批量改扩展名这类操作要现填一个字，就自己造一个
static bool g_promptOk = false;
static HWND g_promptEdit = nullptr;

static LRESULT CALLBACK PromptProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_COMMAND) {
        int id = LOWORD(w);
        if (id == IDOK || id == IDOK + 100) {
            wchar_t buf[512] = {};
            if (g_promptEdit) GetWindowTextW(g_promptEdit, buf, 511);
            std::wstring* out = (std::wstring*)GetWindowLongPtrW(h, GWLP_USERDATA);
            if (out) *out = buf;
            g_promptOk = true;
            DestroyWindow(h);
            return 0;
        }
        if (id == IDCANCEL) { g_promptOk = false; DestroyWindow(h); return 0; }
        return 0;
    }
    if (msg == WM_CLOSE) { g_promptOk = false; DestroyWindow(h); return 0; }
    return DefWindowProcW(h, msg, w, l);
}

static bool PromptBox(HWND owner, const wchar_t* title, const wchar_t* label,
                      const std::wstring& defval, std::wstring& out) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = PromptProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"ViewerPrompt";
        RegisterClassW(&wc);
        reg = true;
    }
    int u = g.uiPx > 0 ? g.uiPx : 16;
    int W = MulDiv(420, u, 16), H = MulDiv(190, u, 16);
    RECT orc;
    GetWindowRect(owner, &orc);
    int x = orc.left + ((orc.right - orc.left) - W) / 2;
    int y = orc.top + ((orc.bottom - orc.top) - H) / 2;
    HFONT f = g.fontUI ? g.fontUI : (HFONT)GetStockObject(DEFAULT_GUI_FONT);

    g_promptOk = false;
    g_promptEdit = nullptr;
    HWND h = CreateWindowExW(WS_EX_DLGMODALFRAME, L"ViewerPrompt", title,
                             WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, W, H,
                             owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!h) return false;
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)&out);

    int px = MulDiv(18, u, 16), py = MulDiv(16, u, 16);
    HWND lb = CreateWindowExW(0, L"STATIC", label, WS_CHILD | WS_VISIBLE,
                              px, py, W - 2 * px, MulDiv(22, u, 16),
                              h, nullptr, GetModuleHandleW(nullptr), nullptr);
    g_promptEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", defval.c_str(),
                                   WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                   px, py + MulDiv(26, u, 16), W - 2 * px, MulDiv(28, u, 16),
                                   h, nullptr, GetModuleHandleW(nullptr), nullptr);
    int btnY = H - MulDiv(52, u, 16);
    HWND okb = CreateWindowExW(0, L"BUTTON", L"确定", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                               W - MulDiv(190, u, 16), btnY, MulDiv(80, u, 16), MulDiv(26, u, 16),
                               h, (HMENU)(UINT_PTR)IDOK, GetModuleHandleW(nullptr), nullptr);
    HWND nob = CreateWindowExW(0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                               W - MulDiv(100, u, 16), btnY, MulDiv(80, u, 16), MulDiv(26, u, 16),
                               h, (HMENU)(UINT_PTR)IDCANCEL, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(lb, WM_SETFONT, (WPARAM)f, 1);
    SendMessageW(g_promptEdit, WM_SETFONT, (WPARAM)f, 1);
    SendMessageW(okb, WM_SETFONT, (WPARAM)f, 1);
    SendMessageW(nob, WM_SETFONT, (WPARAM)f, 1);

    EnableWindow(owner, FALSE);
    ShowWindow(h, SW_SHOW);
    SetForegroundWindow(h);
    SetFocus(g_promptEdit);
    SendMessageW(g_promptEdit, EM_SETSEL, 0, -1);
    MSG m2;
    while (IsWindow(h) && GetMessageW(&m2, nullptr, 0, 0)) {
        if (!IsDialogMessageW(h, &m2)) { TranslateMessage(&m2); DispatchMessageW(&m2); }
    }
    if (IsWindow(h)) DestroyWindow(h);
    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
    return g_promptOk;
}

// 按作者整理：把「作者 漫画名」的文件夹移动到 <当前目录>\<作者>\<漫画名>
static void OrganizeByAuthor(HWND hwnd) {
    std::wstring dir = g.dir;
    std::vector<std::wstring> subs;
    std::map<std::wstring, std::vector<size_t> > byAuth;
    int totalGroups = 0, totalMoves = 0;
    // 先看当前目录；当前目录没有可归组的（可能是连读切到了子目录），退回打开时的根目录
    std::vector<std::wstring> cands;
    if (!dir.empty()) cands.push_back(dir);
    if (!g.rootDir.empty() && g.rootDir != dir) cands.push_back(g.rootDir);
    for (size_t c = 0; c < cands.size(); c++) {
        std::wstring d = cands[c];
        if (g.arcLabel.size() && FileNameOf(d) == g.arcLabel) continue;   // 压缩包内部目录不整理
        std::vector<std::wstring> ss = ListSubDirs(d);
        std::map<std::wstring, std::vector<size_t> > ba;
        for (size_t i = 0; i < ss.size(); i++) {
            std::wstring a = AuthorOf(ss[i]);
            if (!a.empty()) ba[a].push_back(i);
        }
        int grp = 0, mov = 0;
        for (std::map<std::wstring, std::vector<size_t> >::iterator it = ba.begin(); it != ba.end(); ++it) {
            if (it->second.size() < 2) continue;
            grp++;
            mov += (int)it->second.size();
        }
        if (mov > 0) { dir = d; subs = ss; byAuth = ba; totalGroups = grp; totalMoves = mov; break; }
    }
    LogL(L"organize dir=" + dir + L" groups=" + std::to_wstring(totalGroups) + L" moves=" + std::to_wstring(totalMoves));
    if (dir.empty() || !totalMoves) {
        MessageBoxW(hwnd, L"当前目录（以及打开时的根目录）里没找到「作者 漫画名」命名的文件夹。\n同一作者至少 2 个文件夹才会归组。",
                    L"按作者整理", MB_OK | MB_ICONINFORMATION);
        return;
    }
    std::wstring plan;
    int shownGroups = 0;
    for (std::map<std::wstring, std::vector<size_t> >::iterator it = byAuth.begin(); it != byAuth.end(); ++it) {
        if (it->second.size() < 2) continue;
        if (shownGroups++ >= 40) { plan += L"…（只显示前 40 组）\n"; break; }
        plan += L"【" + it->first + L"】\n";
        for (size_t k = 0; k < it->second.size() && k < 12; k++) {
            plan += L"    " + subs[it->second[k]] + L"  →  " + it->first + L"\\" +
                    SafeName(g.orgKeep ? subs[it->second[k]] : TitleOf(subs[it->second[k]])) + L"\n";
        }
        if (it->second.size() > 12)
            plan += L"    …共 " + std::to_wstring(it->second.size()) + L" 个\n";
    }
    std::wstring msg = L"将执行 " + std::to_wstring(totalMoves) + L" 次移动，新建 " + std::to_wstring(totalGroups) + L" 个作者目录：\n\n" +
                       plan + L"\n目录：" + dir + L"\n\n移动不可撤销，确认执行？";
    if (MessageBoxW(hwnd, msg.c_str(), L"按作者整理 - 预览", MB_OKCANCEL | MB_ICONWARNING) != IDOK) return;

    int okMoves = 0, errN = 0;
    std::wstring errs;
    for (std::map<std::wstring, std::vector<size_t> >::iterator it = byAuth.begin(); it != byAuth.end(); ++it) {
        if (it->second.size() < 2) continue;
        std::wstring adir = Join(dir, it->first.c_str());
        CreateDirectoryW(adir.c_str(), nullptr);
        for (size_t k = 0; k < it->second.size(); k++) {
            const std::wstring& nm = subs[it->second[k]];
            std::wstring oldP = Join(dir, nm.c_str());
            std::wstring base = g.orgKeep ? nm : TitleOf(nm);
            base = SafeName(base);
            if (base.empty()) { errN++; if (errN <= 8) errs += L"名字不合法：" + nm + L"\n"; continue; }
            std::wstring newP = Join(adir, base.c_str());
            if (GetFileAttributesW(newP.c_str()) != INVALID_FILE_ATTRIBUTES) {
                errN++;
                if (errN <= 8) errs += L"目标已存在：" + it->first + L"\\" + TitleOf(nm) + L"\n";
                continue;
            }
            if (MoveFileW(oldP.c_str(), newP.c_str())) okMoves++;
            else {
                errN++;
                if (errN <= 8) errs += L"移动失败：" + nm + L"\n";
            }
        }
    }
    std::wstring done = L"已移动 " + std::to_wstring(okMoves) + L" 个文件夹。";
    if (errN) done += L"\n跳过/失败 " + std::to_wstring(errN) + L" 个：\n" + errs;
    LogL(L"organize: ok=" + std::to_wstring(okMoves) + L" err=" + std::to_wstring(errN));
    BuildTree();
    if (g.hwnd) { UpdateScrollBar(); InvalidateRect(g.hwnd, nullptr, FALSE); }
    MessageBoxW(hwnd, done.c_str(), L"按作者整理", MB_OK | (errN ? MB_ICONWARNING : MB_ICONINFORMATION));
}

// ---------------------------------------------------------------- 全屏 / 幻灯片 / 放大镜
// 全屏 = 只看这一张：三栏（目录树 + 缩略图）临时收起，退出时还原成进来前的样子。
// 这样「双击缩略图打开」和「Esc 回到缩略图」就是同一个开关，和 ACDSee 3.1 的
// Browser / Viewer 两个窗口来回切换是同一套手感。
static void ToggleFullscreen() {
    if (!g.hwnd) return;
    int cur = TopPageIndex();
    if (cur < 0) cur = 0;
    if (!g.fullscreen) {
        g.preStyle = (DWORD)GetWindowLongPtrW(g.hwnd, GWL_STYLE);
        GetWindowRect(g.hwnd, &g.preRect);
        g.preViewMode = g.viewMode;
        g.viewMode = 0;
        MONITORINFO mi;
        ZeroMemory(&mi, sizeof(mi));
        mi.cbSize = sizeof(mi);
        RECT mr = g.preRect;
        HMONITOR mon = MonitorFromWindow(g.hwnd, MONITOR_DEFAULTTONEAREST);
        if (mon && GetMonitorInfoW(mon, &mi)) mr = mi.rcMonitor;
        SetWindowLongPtrW(g.hwnd, GWL_STYLE, (LONG_PTR)((g.preStyle & ~WS_OVERLAPPEDWINDOW) | WS_POPUP));
        SetWindowPos(g.hwnd, HWND_TOP, mr.left, mr.top, mr.right - mr.left, mr.bottom - mr.top,
                     SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOOWNERZORDER);
        g.fullscreen = true;
        g.selIndex = cur;
    } else {
        SetWindowLongPtrW(g.hwnd, GWL_STYLE, (LONG_PTR)g.preStyle);
        SetWindowPos(g.hwnd, HWND_TOP, g.preRect.left, g.preRect.top,
                     g.preRect.right - g.preRect.left, g.preRect.bottom - g.preRect.top,
                     SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOOWNERZORDER);
        g.fullscreen = false;
        g.viewMode = g.preViewMode;      // 回到三栏（如果进来时是三栏）
    }
    ShowWindow(g.hwnd, SW_SHOW);
    RelayoutAndRedraw();
    if (!g.fullscreen && PanesShown()) {
        // 落点：退出时看的那一张，缩略图跟着滚过去并选中，和 ACDSee 退出 Viewer
        // 回到 Browser 时那张被框选、Browser 也停在原处是一回事
        g.selIndex = cur;
        GotoPage(cur);
    }
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

static void SlideTick() {
    if (!g.slideshow) return;
    int t = TopPageIndex();
    if (t < 0) return;
    if (t + 1 < (int)g.pages.size() || !g.feedDone) GotoPage(t + 1);
    else GotoPage(0);            // 到头了从头再来
}

static void SetSlideshow(bool on) {
    g.slideshow = on;
    if (g.hwnd) {
        if (on) SetTimer(g.hwnd, 9, (UINT)g.slideMs, nullptr);
        else KillTimer(g.hwnd, 9);
        UpdateStatusText();
        InvalidateRect(g.hwnd, nullptr, FALSE);
    }
}

// 放大镜：光标处 2 倍局部放大，画成右上/左上自动避让的小方框
static void PaintMagnifier(HDC dc) {
    if (!g.magnifyOn || !g.hwnd) return;
    POINT pt;
    if (g.magX >= 0) {
        pt.x = g.magX;
        pt.y = g.magY;
    } else {
        if (!GetCursorPos(&pt)) return;
        ScreenToClient(g.hwnd, &pt);
    }
    int areaH = PageAreaH();
    if (pt.x < 0 || pt.y < 0 || pt.y >= areaH) return;
    int areaX = g.viewMode ? g.treeW + g.thumbW : 0;
    int areaW = g.viewMode ? (g.clientW - g.treeW - g.thumbW) : g.clientW;
    if (areaW < 40) return;
    if (g.viewMode && pt.x < areaX) return;

    int box = MulDiv(200, g.dpi, 96);
    int zoomX10 = g.magZoom > 0 ? g.magZoom : 20;

    std::unique_lock<std::mutex> lk(g.m);
    for (size_t i = 0; i < g.pages.size(); i++) {
        Page& p = g.pages[i];
        int y = p.y - g.scroll;
        if (pt.y < y || pt.y >= y + p.dispH) continue;
        int ax = areaX + (areaW - p.dispW) / 2;
        if (ax < areaX) ax = areaX;
        if (pt.x < ax || pt.x >= ax + p.dispW) return;
        if (p.dispW <= 0 || p.dispH <= 0) return;

        // 直接从已经画好的画面里抠一块来放大：分片长图、还没解码完的页也都能看清楚
        int sw = MulDiv(box, 10, zoomX10), sh = sw;
        if (sw > p.dispW) sw = p.dispW;
        if (sh > p.dispH) sh = p.dispH;
        if (sw < 8 || sh < 8) return;
        int s0x = pt.x - sw / 2, s0y = pt.y - sh / 2;
        if (s0x < ax) s0x = ax;
        if (s0y < y) s0y = y;
        if (s0x + sw > ax + p.dispW) s0x = ax + p.dispW - sw;
        if (s0y + sh > y + p.dispH) s0y = y + p.dispH - sh;

        int bx = pt.x + 26, by = pt.y + 26;
        if (bx + box > areaX + areaW) bx = pt.x - 26 - box;
        if (by + box > areaH) by = pt.y - 26 - box;
        if (bx < areaX) bx = areaX;
        if (by < 0) by = 0;

        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, box, box);
        HGDIOBJ ob = SelectObject(mem, bmp);
        HDC src = g.backDC ? g.backDC : dc;   // 源始终取离屏位图（窗口 DC 在 DWM 下读不到内容）
        if (ob) {
            SetStretchBltMode(mem, COLORONCOLOR);
            StretchBlt(mem, 0, 0, box, box, src, s0x, s0y, sw, sh, SRCCOPY);
            BitBlt(dc, bx, by, box, box, mem, 0, 0, SRCCOPY);
            SelectObject(mem, ob);
        }
        if (bmp) DeleteObject(bmp);
        DeleteDC(mem);

        HPEN pen = CreatePen(PS_SOLID, 2, RGB(0x2E, 0xD3, 0xB7));
        HGDIOBJ op = SelectObject(dc, pen);
        HGDIOBJ obr = SelectObject(dc, GetStockObject(NULL_BRUSH));   // 关键：空刷，否则白刷会盖掉放大内容
        Rectangle(dc, bx - 1, by - 1, bx + box + 1, by + box + 1);
        SelectObject(dc, obr);
        SelectObject(dc, op);
        DeleteObject(pen);
        return;
    }
}

// 按百分比缩放（内部走 mode=2「实际尺寸」那套像素缩放）：10% ~ 1600%
static const int kZPresets[12] = {1600, 800, 400, 200, 150, 100, 75, 66, 50, 33, 25, 10};

static void SetZoomPct(int pct) {
    if (pct < 10) pct = 10;
    if (pct > 1600) pct = 1600;
    g.mode = 2;
    g.zoomPct = pct;
    {
        std::unique_lock<std::mutex> lk(g.m);
        for (size_t i = 0; i < g.pages.size(); i++) { g.pages[i].dib.Free(); g.pages[i].decodedW = 0; }
    }
    RelayoutAndRedraw();
    SaveConfig();
}

static void ShowMenu(HWND hwnd) {
    POINT pt;
    GetCursorPos(&pt);
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_OPEN_DIR, L"打开文件夹…");
    AppendMenuW(m, MF_STRING, IDM_OPEN_FILE, L"打开文件…（图片 / zip / cbz / 7z / rar）");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g.fullscreen ? MF_CHECKED : 0), IDM_FULL, L"全屏（F11，Esc 退出前先退全屏）");
    HMENU subSl = CreatePopupMenu();
    AppendMenuW(subSl, MF_STRING | (g.slideshow ? MF_CHECKED : 0), IDM_SLIDE, L"开始 / 停止");
    AppendMenuW(subSl, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(subSl, MF_STRING | (g.slideMs == 2000 ? MF_CHECKED : 0), IDM_SLIDE2, L"每 2 秒");
    AppendMenuW(subSl, MF_STRING | (g.slideMs == 3000 ? MF_CHECKED : 0), IDM_SLIDE3, L"每 3 秒");
    AppendMenuW(subSl, MF_STRING | (g.slideMs == 5000 ? MF_CHECKED : 0), IDM_SLIDE5, L"每 5 秒");
    AppendMenuW(subSl, MF_STRING | (g.slideMs == 8000 ? MF_CHECKED : 0), IDM_SLIDE8, L"每 8 秒");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subSl, L"幻灯片（按间隔翻到下一页）");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    HMENU subBatch = CreatePopupMenu();
    AppendMenuW(subBatch, MF_STRING, IDM_RENAME0, L"批量重命名：目录名_001");
    AppendMenuW(subBatch, MF_STRING, IDM_RENAME1, L"批量重命名：纯序号 001");
    AppendMenuW(subBatch, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(subBatch, MF_STRING, IDM_CONV_JPG, L"批量转格式 → JPEG（converted 子目录）");
    AppendMenuW(subBatch, MF_STRING, IDM_CONV_PNG, L"批量转格式 → PNG（converted 子目录）");

    // 选中图片的批量操作（Ctrl 点选 / Shift 连选，没选就按整本处理）
    int multiN = MultiCount();
    wchar_t batchTitle[128];
    if (multiN > 0) swprintf(batchTitle, 128, L"选中图片（已选 %d 张，直接改原图）", multiN);
    else swprintf(batchTitle, 128, L"选中图片（未勾选，原地改不可用）");
    HMENU subSel = CreatePopupMenu();
    AppendMenuW(subSel, MF_STRING, IDM_MULTI_ALL, L"全选");
    AppendMenuW(subSel, MF_STRING, IDM_MULTI_NONE, L"取消选择");
    AppendMenuW(subSel, MF_STRING, IDM_MULTI_INV, L"反选");
    AppendMenuW(subSel, MF_SEPARATOR, 0, nullptr);
    UINT en2 = multiN > 0 ? MF_STRING : (MF_STRING | MF_GRAYED);
    AppendMenuW(subSel, en2, IDM_BATCH_L90, L"左旋转 90°（逆时针，直接改原图）");
    AppendMenuW(subSel, en2, IDM_BATCH_R90, L"右旋转 90°（顺时针，直接改原图）");
    AppendMenuW(subSel, en2, IDM_BATCH_FLIPV, L"上下翻转（垂直镜像，直接改原图）");
    AppendMenuW(subSel, en2, IDM_BATCH_FLIPH, L"左右对称（水平镜像，直接改原图）");
    AppendMenuW(subSel, en2, IDM_BATCH_JOIN, L"拼图（拼成一张 PNG）");
    AppendMenuW(subSel, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(subSel, en2, IDM_BATCH_EXT, L"批量改扩展名…");
    AppendMenuW(subSel, en2, IDM_BATCH_PREFIX, L"批量加前缀…");
    AppendMenuW(subSel, en2, IDM_BATCH_SUFFIX, L"批量加后缀…");
    AppendMenuW(subBatch, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(subBatch, MF_POPUP, (UINT_PTR)subSel, batchTitle);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subBatch, L"批量处理（重命名 / 转格式 / 旋转 / 拼图）");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g.viewMode ? MF_CHECKED : 0), IDM_3PANE, L"三栏模式（目录树 + 缩略图）");
    AppendMenuW(m, MF_STRING, IDM_PREV, L"上一张");
    AppendMenuW(m, MF_STRING, IDM_NEXT, L"下一张");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);

    HMENU subR = CreatePopupMenu();
    AppendMenuW(subR, MF_STRING, IDM_ROT_L, L"本页左转 90°（逆时针）");
    AppendMenuW(subR, MF_STRING, IDM_ROT_R, L"本页右转 90°（顺时针）");
    AppendMenuW(subR, MF_STRING, IDM_ROT_RESET, L"本页转回 0°");
    AppendMenuW(subR, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(subR, MF_STRING, IDM_ROT_ALL0, L"全部页转回 0°");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subR, L"旋转");

    AppendMenuW(m, MF_STRING, IDM_REFRESH, L"刷新（重扫当前目录 / 压缩包）");
    AppendMenuW(m, MF_STRING, IDM_FIND, L"定位文件夹…（在左树里按名字找，Ctrl+F）");
    AppendMenuW(m, MF_STRING, IDM_ORGANIZE, L"按作者整理…（「作者 漫画名」→ 作者\\原名）");
    AppendMenuW(m, MF_STRING, IDM_ORGSET, L"归类模式设置…（分隔符 / 组内命名）");
    AppendMenuW(m, MF_STRING | (g.continueNext ? MF_CHECKED : 0), IDM_CONT, L"漫画模式：读完自动接下一个文件夹");
    AppendMenuW(m, MF_STRING, IDM_NEXTBOOK, L"直接打开下一本（同目录下一项）");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g.rememberLast ? MF_CHECKED : 0), IDM_STARTMEM, L"启动：沿用上次的目录和窗口大小");
    AppendMenuW(m, MF_STRING | (g.singleInst ? MF_CHECKED : 0), IDM_SINGLE,
                L"只开一个窗口（再打开跳到已有窗口，勾掉=允许开多个）");
    {
        std::wstring def = g.startDir.empty() ? KnownDir(FOLDERID_Documents) : g.startDir;
        std::wstring lab = L"设置默认启动目录…（现在：" + (def.empty() ? std::wstring(L"文档") : def) + L"）";
        AppendMenuW(m, MF_STRING, IDM_SETSTART, lab.c_str());
    }
    AppendMenuW(m, MF_STRING | (g.showHidden ? MF_CHECKED : 0), IDM_HIDDEN, L"显示隐藏文件和隐藏文件夹");
    HMENU subTh = CreatePopupMenu();
    int thf = g.thumbFit;
    if (thf < 0 || thf > 3) thf = 3;
    AppendMenuW(subTh, MF_STRING | (thf == 0 ? MF_CHECKED : 0), IDM_THFIT0, L"适应窗口（整张等比塞进格子，留白）");
    AppendMenuW(subTh, MF_STRING | (thf == 1 ? MF_CHECKED : 0), IDM_THFIT1, L"保持原图比例（小图按像素显示，不放大）");
    AppendMenuW(subTh, MF_STRING | (thf == 2 ? MF_CHECKED : 0), IDM_THFIT2, L"保持窗口宽度（宽度铺满，高的部分裁掉）");
    AppendMenuW(subTh, MF_STRING | (thf == 3 ? MF_CHECKED : 0), IDM_THFIT3, L"保持最佳宽高比（完整显示，过小则铺满）");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subTh, L"缩略图显示方式");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_ZOOM_IN, L"放大");
    AppendMenuW(m, MF_STRING, IDM_ZOOM_OUT, L"缩小");
    AppendMenuW(m, MF_STRING | (g.mode == 0 ? MF_CHECKED : 0), IDM_FIT, L"适应窗口");
    AppendMenuW(m, MF_STRING | (g.mode == 4 ? MF_CHECKED : 0), IDM_FITW, L"适应窗口宽度（宽度铺满）");
    AppendMenuW(m, MF_STRING | (g.mode == 5 ? MF_CHECKED : 0), IDM_FITH, L"适应窗口高度（高度铺满）");
    AppendMenuW(m, MF_STRING | (g.mode == 1 ? MF_CHECKED : 0), IDM_FIXW, L"固定图片宽度");
    AppendMenuW(m, MF_STRING | (g.mode == 3 ? MF_CHECKED : 0), IDM_UNIW, L"统一宽度（全本同宽，大图缩到最窄那张）");
    AppendMenuW(m, MF_STRING, IDM_ACTUAL, L"原始大小 1:1（按像素看）");
    AppendMenuW(m, MF_STRING | (g.magnifyOn ? MF_CHECKED : 0), IDM_MAGNI, L"放大镜（跟随光标）");
    HMENU subMag = CreatePopupMenu();
    AppendMenuW(subMag, MF_STRING | (g.magZoom == 15 ? MF_CHECKED : 0), IDM_MAGZ15, L"1.5 倍");
    AppendMenuW(subMag, MF_STRING | (g.magZoom == 20 ? MF_CHECKED : 0), IDM_MAGZ20, L"2 倍");
    AppendMenuW(subMag, MF_STRING | (g.magZoom == 30 ? MF_CHECKED : 0), IDM_MAGZ30, L"3 倍");
    AppendMenuW(subMag, MF_STRING | (g.magZoom == 40 ? MF_CHECKED : 0), IDM_MAGZ40, L"4 倍");
    AppendMenuW(subMag, MF_STRING | (g.magZoom == 60 ? MF_CHECKED : 0), IDM_MAGZ60, L"6 倍");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subMag, L"放大镜倍数");
    AppendMenuW(m, MF_STRING, IDM_ZOOM_RESET, L"恢复 100%（Ctrl+滚轮可自由缩放）");

    HMENU subB = CreatePopupMenu();
    AppendMenuW(subB, MF_STRING | (g.batch == 5 ? MF_CHECKED : 0), IDM_B5, L"5 张");
    AppendMenuW(subB, MF_STRING | (g.batch == 10 ? MF_CHECKED : 0), IDM_B10, L"10 张");
    AppendMenuW(subB, MF_STRING | (g.batch == 20 ? MF_CHECKED : 0), IDM_B20, L"20 张");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subB, L"预读张数");

    HMENU subG = CreatePopupMenu();
    AppendMenuW(subG, MF_STRING | (g.pageGap == 0 ? MF_CHECKED : 0), IDM_GAP0, L"紧贴（0 像素）");
    AppendMenuW(subG, MF_STRING | (g.pageGap == 4 ? MF_CHECKED : 0), IDM_GAP4, L"小（4 像素）");
    AppendMenuW(subG, MF_STRING | (g.pageGap == 8 ? MF_CHECKED : 0), IDM_GAP8, L"标准（8 像素）");
    AppendMenuW(subG, MF_STRING | (g.pageGap == 16 ? MF_CHECKED : 0), IDM_GAP16, L"大（16 像素）");
    AppendMenuW(subG, MF_STRING | (g.pageGap == 24 ? MF_CHECKED : 0), IDM_GAP24, L"很大（24 像素）");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subG, L"图间距（正图上下）");

    HMENU subTG = CreatePopupMenu();
    AppendMenuW(subTG, MF_STRING | (g.thumbGap == 0 ? MF_CHECKED : 0), IDM_TGAP_BASE + 0, L"紧贴（0，最好点）");
    AppendMenuW(subTG, MF_STRING | (g.thumbGap == 2 ? MF_CHECKED : 0), IDM_TGAP_BASE + 1, L"很窄（2）");
    AppendMenuW(subTG, MF_STRING | (g.thumbGap == 6 ? MF_CHECKED : 0), IDM_TGAP_BASE + 2, L"标准（6）");
    AppendMenuW(subTG, MF_STRING | (g.thumbGap == 12 ? MF_CHECKED : 0), IDM_TGAP_BASE + 3, L"宽（12）");
    AppendMenuW(subTG, MF_SEPARATOR, 0, nullptr);
    {
        wchar_t lb[80];
        swprintf(lb, 80, L"手动输入像素…（现在 %d）", g.thumbGap);
        AppendMenuW(subTG, MF_STRING, IDM_TGAP_MANUAL, lb);
    }
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subTG, L"缩略图间距");
    AppendMenuW(m, MF_STRING | (g.slowScan ? MF_CHECKED : 0), IDM_SLOWSCAN,
                L"预读缩略图（闲着时把这一本慢慢缩完）");
    AppendMenuW(m, MF_STRING, IDM_OFFSCAN_PICK, L"递归慢扫描当前文件夹（含子目录）");
    AppendMenuW(m, MF_STRING | (g.offScanFollow ? MF_CHECKED : 0), IDM_OFFSCAN_FOLLOW,
                L"跟随文件夹：点哪个文件夹就递归扫哪个");
    AppendMenuW(m, MF_STRING | (g_off.running ? 0 : MF_GRAYED), IDM_OFFSCAN_STOP,
                L"停止递归慢扫描");
    {
        // 指定文件夹慢扫描的速度档：缩完一张歇多久。默认 300ms（约每秒 3 张），
        // 选「很慢」800ms 相当于边扫边给你留出看图的 CPU/磁盘。
        HMENU sr = CreatePopupMenu();
        struct { const wchar_t* t; int ms; } rts[4] = {
            { L"很慢（每张歇 800ms，约 1 秒 1 张）", 800 },
            { L"标准（每张歇 300ms，约 1 秒 3 张）", 300 },
            { L"快（每张歇 120ms）", 120 },
            { L"全速（不歇，赶时间）", 0 },
        };
        for (int k = 0; k < 4; k++)
            AppendMenuW(sr, MF_STRING | (g.offScanMs == rts[k].ms ? MF_CHECKED : 0),
                        IDM_OFFSCAN_RATE_BASE + k, rts[k].t);
        AppendMenuW(m, MF_POPUP, (UINT_PTR)sr, L"递归扫描速度");
    }
    {
        wchar_t ib[256];
        if (g_off.dir.empty()) swprintf(ib, 256, L"递归慢扫描：查看结果…");
        else swprintf(ib, 256, L"递归慢扫描结果…（%d/%d%s）", g_off.done.load(),
                      g_off.total.load(), g_off.bad.load() > 0 ? L"，有失败" : L"");
        AppendMenuW(m, MF_STRING, IDM_OFFSCAN_INFO, ib);
    }
    AppendMenuW(m, MF_STRING, IDM_DIRREC_INFO, L"这个文件夹的缩略图读过没有…");
    {
        // 缓存文件统一收在一个目录里（默认 exe\cache），菜单里直接显示位置、点一下就能换
        wchar_t lb[600];
        swprintf(lb, 600, L"缓存目录：%ls（点击更换）", CacheDir().c_str());
        AppendMenuW(m, MF_STRING, IDM_CACHE_DIR, lb);
        AppendMenuW(m, MF_STRING, IDM_CACHE_OPEN, L"打开缓存目录（缩略图库/目录表/尺寸缓存都在里面）");
    }

    HMENU subS = CreatePopupMenu();
    AppendMenuW(subS, MF_STRING | (g.sortMode == 0 ? MF_CHECKED : 0), IDM_SORT_NAME_ASC, L"名字升序（1→9、A→Z）");
    AppendMenuW(subS, MF_STRING | (g.sortMode == 1 ? MF_CHECKED : 0), IDM_SORT_NAME_DESC, L"名字降序（9→1、Z→A）");
    AppendMenuW(subS, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(subS, MF_STRING | (g.sortMode == 2 ? MF_CHECKED : 0), IDM_SORT_TIME_ASC, L"修改时间升序（旧→新）");
    AppendMenuW(subS, MF_STRING | (g.sortMode == 3 ? MF_CHECKED : 0), IDM_SORT_TIME_DESC, L"修改时间降序（新→旧）");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subS, L"排序");

    AppendMenuW(m, MF_STRING | (g.autoExif ? MF_CHECKED : 0), IDM_EXIF, L"自动纠正方向（EXIF）");

    HMENU subF = CreatePopupMenu();
    AppendMenuW(subF, MF_STRING | (g.fontLevel == 1 ? MF_CHECKED : 0), IDM_F1, L"小");
    AppendMenuW(subF, MF_STRING | (g.fontLevel == 2 ? MF_CHECKED : 0), IDM_F2, L"标准");
    AppendMenuW(subF, MF_STRING | (g.fontLevel == 3 ? MF_CHECKED : 0), IDM_F3, L"大");
    AppendMenuW(subF, MF_STRING | (g.fontLevel == 4 ? MF_CHECKED : 0), IDM_F4, L"超大");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subF, L"字号");

    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    {
        wchar_t ab[64];
        swprintf(ab, 64, L"关于 · v%s（%s）", APP_VER_STR, APP_VER_DATE);
        AppendMenuW(m, MF_STRING, IDM_ABOUT, ab);
    }
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"退出");
    TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(m);
}

// 缩略图上右键：本页小菜单 + 直接给出「选中图片」的批量入口（不用再钻进更多菜单里找）
static void AppendMarkMenus(HMENU m);          // 标记 / 标签筛选二级菜单（定义在后面）
static std::wstring MarkFilterLabel();          // 当前筛选条件的显示名

static void ShowPageMenu(HWND hwnd, int sx, int sy) {
    int idx = (g.selIndex >= 0) ? g.selIndex : TopPageIndex();
    int multiN = MultiCount();
    wchar_t title[128];
    if (multiN > 0)
        swprintf(title, 128, L"已选中 %d 张（共 %d 页）", multiN, (int)g.pages.size());
    else if (idx >= 0 && idx < (int)g.pages.size())
        swprintf(title, 80, L"第 %d 页", idx + 1);
    else
        wcscpy(title, L"本页");

    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | MF_DISABLED, 0, title);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    // 看图最常用的显示方式整组放到一级菜单最前面，不用再进「更多菜单…」翻
    AppendMenuW(m, MF_STRING | (g.mode == 0 ? MF_CHECKED : 0), IDM_FIT, L"适应窗口（整张等比塞进屏幕）");
    AppendMenuW(m, MF_STRING | (g.mode == 4 ? MF_CHECKED : 0), IDM_FITW, L"适应窗口宽度（宽度铺满，高的往下滚）");
    AppendMenuW(m, MF_STRING | (g.mode == 5 ? MF_CHECKED : 0), IDM_FITH, L"适应窗口高度（高度铺满，宽的裁掉）");
    AppendMenuW(m, MF_STRING | (g.mode == 1 ? MF_CHECKED : 0), IDM_FIXW, L"固定图片宽度（记住宽度，缩略图跟着同宽）");
    AppendMenuW(m, MF_STRING | (g.mode == 3 ? MF_CHECKED : 0), IDM_UNIW, L"统一宽度（全本同宽，大图缩到最窄那张）");
    AppendMenuW(m, MF_STRING | ((g.mode == 2 && g.zoomPct == 100) ? MF_CHECKED : 0), IDM_ACTUAL, L"实际尺寸 1:1（按像素看）");
    // 放大 / 缩小 / 百分比这一堆收进二级菜单，一级只留一行「缩放比例（现在 x%）」
    {
        HMENU subZ = CreatePopupMenu();
        AppendMenuW(subZ, MF_STRING, IDM_ZOOM_IN, L"放大（+ 或 Ctrl+滚轮）");
        AppendMenuW(subZ, MF_STRING, IDM_ZOOM_OUT, L"缩小（-）");
        AppendMenuW(subZ, MF_SEPARATOR, 0, nullptr);
        for (int zi = 0; zi < 12; zi++) {
            wchar_t zb[32];
            swprintf(zb, 32, L"%d%%", kZPresets[zi]);
            UINT zf = (g.mode == 2 && g.zoomPct == kZPresets[zi]) ? MF_CHECKED : 0;
            AppendMenuW(subZ, MF_STRING | zf, IDM_ZP_BASE + zi, zb);
        }
        AppendMenuW(subZ, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(subZ, MF_STRING, IDM_ZPT_MANUAL, L"手动输入百分比…");
        wchar_t zt[64];
        swprintf(zt, 64, L"缩放比例（现在 %d%%）", g.mode == 2 ? g.zoomPct : 100);
        AppendMenuW(m, MF_POPUP, (UINT_PTR)subZ, zt);
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    std::wstring s;
    // 这一组只改「当前这一页的显示方向」，不到磁盘
    s = L"仅本页：左转 90°（逆时针，只改显示）"; AppendMenuW(m, MF_STRING, IDM_ROT_L, s.c_str());
    s = L"仅本页：右转 90°（顺时针，只改显示）"; AppendMenuW(m, MF_STRING, IDM_ROT_R, s.c_str());
    s = L"仅本页：转回 0°";                       AppendMenuW(m, MF_STRING, IDM_ROT_RESET, s.c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    // 这一组是批量、直接写回原文件：必须先勾选，没勾选就置灰，避免误以为点了没反应
    wchar_t selTitle[128];
    if (multiN > 0) swprintf(selTitle, 128, L"选中 %d 张：直接改原图（左转 / 右转 / 翻转 / 拼图）", multiN);
    else swprintf(selTitle, 128, L"批量改原图（先在缩略图上 Ctrl / Shift 勾选，未勾选不可用）");
    HMENU subSel = CreatePopupMenu();
    UINT en = multiN > 0 ? MF_STRING : (MF_STRING | MF_GRAYED);
    AppendMenuW(subSel, en, IDM_BATCH_L90, L"左旋转 90°（逆时针）");
    AppendMenuW(subSel, en, IDM_BATCH_R90, L"右旋转 90°（顺时针）");
    AppendMenuW(subSel, en, IDM_BATCH_FLIPV, L"上下翻转（垂直镜像）");
    AppendMenuW(subSel, en, IDM_BATCH_FLIPH, L"左右对称（水平镜像）");
    AppendMenuW(subSel, en, IDM_BATCH_JOIN, L"拼图（拼成一张 PNG）");
    AppendMenuW(subSel, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(subSel, en, IDM_BATCH_EXT, L"改扩展名…");
    AppendMenuW(subSel, en, IDM_BATCH_PREFIX, L"加前缀…");
    AppendMenuW(subSel, en, IDM_BATCH_SUFFIX, L"加后缀…");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subSel, selTitle);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_MULTI_ALL, L"全选（Ctrl+A）");
    AppendMenuW(m, MF_STRING, IDM_MULTI_NONE, L"取消选择");
    AppendMenuW(m, MF_STRING, IDM_MULTI_INV, L"反选");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    s = L"刷新（重扫当前目录 / 压缩包）"; AppendMenuW(m, MF_STRING, IDM_REFRESH, s.c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    // 缩略图里直接切排序：名字 / 修改时间，各升各降
    HMENU subS = CreatePopupMenu();
    AppendMenuW(subS, MF_STRING | (g.sortMode == 0 ? MF_CHECKED : 0), IDM_SORT_NAME_ASC, L"名字升序（1→9、A→Z）");
    AppendMenuW(subS, MF_STRING | (g.sortMode == 1 ? MF_CHECKED : 0), IDM_SORT_NAME_DESC, L"名字降序（9→1、Z→A）");
    AppendMenuW(subS, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(subS, MF_STRING | (g.sortMode == 2 ? MF_CHECKED : 0), IDM_SORT_TIME_ASC, L"修改时间升序（旧→新）");
    AppendMenuW(subS, MF_STRING | (g.sortMode == 3 ? MF_CHECKED : 0), IDM_SORT_TIME_DESC, L"修改时间降序（新→旧）");
    AppendMenuW(subS, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(subS, MF_STRING | (g.sortMode == 4 ? MF_CHECKED : 0), IDM_SORT_MARK, L"按标记状态（只排文件夹格子）");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subS, L"排序");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMarkMenus(m);
    s = L"更多菜单…";                 AppendMenuW(m, MF_STRING, IDM_FULLMENU, s.c_str());
    TrackPopupMenu(m, TPM_RIGHTBUTTON, sx, sy, 0, hwnd, nullptr);
    DestroyMenu(m);
}

// 当前筛选条件的显示名（菜单标题用）
static std::wstring MarkFilterLabel() {
    if (g.markFilter == -2) return L"全部";
    if (g.markFilter == -1) return L"只看未标记";
    for (size_t i = 0; i < g_tabSt.size(); i++)
        if (g_tabSt[i].id == g.markFilter) return g_tabSt[i].name;
    return L"全部";
}

// 标记 / 标签筛选二级菜单：两边都挂在右键一级菜单，写完立刻生效（TabExplorerC.ini 是同一个文件）
static void AppendMarkMenus(HMENU m) {
    std::wstring tini = FindTabIni();
    std::wstring tgt = MarkTargetPath();
    std::wstring leaft = MarkTargetLabel();
    HMENU subMk = CreatePopupMenu();
    HMENU subFf = CreatePopupMenu();
    if (tini.empty()) {
        AppendMenuW(subMk, MF_STRING | MF_GRAYED, 0, L"没找到 TabExplorerC.ini（可用环境变量 TABEXPLORER_INI 指定）");
        AppendMenuW(subFf, MF_STRING | MF_GRAYED, 0, L"没找到 TabExplorerC.ini");
    } else {
        TabMarksLoad(true);
        const TabMarkRow* curM = TabMarkAt(tgt);
        int curStatus = curM ? curM->status : -1;
        int nst = (int)g_tabSt.size();
        if (nst > IDM_MK_MAX) nst = IDM_MK_MAX;
        AppendMenuW(subMk, MF_STRING, IDM_MK_NEW, L"新建标签…（写进 [status] 段）");
        AppendMenuW(subMk, MF_SEPARATOR, 0, nullptr);
        for (int i = 0; i < nst; i++) {
            wchar_t lb[160];
            swprintf(lb, 160, L"%ls %ls（id %d）", kTabPrefix[i % 8], g_tabSt[i].name.c_str(), g_tabSt[i].id);
            AppendMenuW(subMk, MF_STRING | (curStatus == g_tabSt[i].id ? MF_CHECKED : 0),
                        IDM_MK_BASE + i, lb);
        }
        AppendMenuW(subMk, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(subMk, MF_STRING | (curM ? 0 : MF_GRAYED), IDM_MK_CLEAR, L"清除标记");
        // 筛选：只看文件夹 / 压缩包格子，图片页不受影响
        AppendMenuW(subFf, MF_STRING | (g.markFilter == -2 ? MF_CHECKED : 0), IDM_MKF_ALL, L"全部显示（不筛选）");
        AppendMenuW(subFf, MF_STRING | (g.markFilter == -1 ? MF_CHECKED : 0), IDM_MKF_NOMARK, L"只看没有标记的");
        AppendMenuW(subFf, MF_SEPARATOR, 0, nullptr);
        for (int i = 0; i < nst; i++) {
            wchar_t lb[128];
            swprintf(lb, 128, L"只看「%ls」", g_tabSt[i].name.c_str());
            AppendMenuW(subFf, MF_STRING | (g.markFilter == g_tabSt[i].id ? MF_CHECKED : 0),
                        IDM_MKF_BASE + i, lb);
        }
    }
    wchar_t t1[200];
    if (!leaft.empty()) swprintf(t1, 200, L"标记「%ls」（写 TabExplorerC.ini）", leaft.c_str());
    else wcscpy(t1, L"标记（写 TabExplorerC.ini）");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subMk, t1);
    wchar_t t2[200];
    swprintf(t2, 200, L"标签筛选（现在：%ls）", MarkFilterLabel().c_str());
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subFf, t2);
}

// 缩略图里对文件夹 / 压缩包格子右键：这个格子的专属菜单（标记直接打在格子上，不打图片）
static void ShowExtraMenu(HWND hwnd, int sx, int sy, int idx) {
    if (idx < 0 || idx >= (int)g.extras.size()) return;
    g_markOverride = g.extras[(size_t)idx].path;      // 菜单还开着的时候命令会用到它
    HMENU m = CreatePopupMenu();
    wchar_t lb[600];
    swprintf(lb, 600, L"打开「%ls」", g.extras[(size_t)idx].name.c_str());
    AppendMenuW(m, MF_STRING, IDM_EXTRA_OPEN, lb);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMarkMenus(m);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_FULLMENU, L"更多菜单…");
    TrackPopupMenu(m, TPM_RIGHTBUTTON, sx, sy, 0, hwnd, nullptr);
    DestroyMenu(m);
    g_markOverride.clear();
}

// ---------------------------------------------------------------- 三栏一开，撑到旁边那扇窗口的边界
// 三栏要塞三个区，窗口常常只有半屏：右边（或左边）往往还摆着浏览器。切三栏时顺手把
// 本窗口的长边顶到邻窗的边界上——优先往右（右边缘咬住右邻窗的左沿），右边挤不出地方
// 就反过来往左长（左边缘咬住左邻窗的右沿）；哪边都没邻窗，就铺到当前显示器工作区。
// 只改宽度，上沿和高度不动；邻窗必须是同一块显示器、垂直方向有重叠、而且真的露在外面。
namespace {
struct NeighborCtx {
    HWND self;
    HMONITOR mon;
    RECT selfRc;
    LONG rightBound;             // 右邻窗左沿（含工作区右边界）
    LONG leftBound;              // 左邻窗右沿（含工作区左边界）
};

BOOL CALLBACK FindNeighborProc(HWND h, LPARAM lp) {
    NeighborCtx* c = (NeighborCtx*)lp;
    if (h == c->self || !IsWindowVisible(h) || IsIconic(h)) return TRUE;
    wchar_t cls[64] = { 0 };
    GetClassNameW(h, cls, 63);
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") ||
        !wcscmp(cls, L"Shell_TrayWnd") || !wcscmp(cls, L"Shell_SecondaryTrayWnd"))
        return TRUE;
    if (GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
    // 没标题的多是工具条、阴影、输入法之类的陪衬窗，别让它们挡住边界
    wchar_t title[8];
    if (GetWindowTextW(h, title, 4) <= 0) return TRUE;
    RECT r;
    if (!GetWindowRect(h, &r)) return TRUE;
    if (r.right - r.left < 160 || r.bottom - r.top < 160) return TRUE;   // 忽略小工具窗
    if (MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST) != c->mon) return TRUE;
    // 垂直方向要和本窗口有重叠才算「并排」；上下摞着的不算
    if (r.bottom <= c->selfRc.top + 16 || r.top >= c->selfRc.bottom - 16) return TRUE;

    LONG cy = c->selfRc.top + (c->selfRc.bottom - c->selfRc.top) / 2;
    bool isRight = (r.left >= c->selfRc.right - 24);
    bool isLeft = (r.right <= c->selfRc.left + 24);
    if (!isRight && !isLeft) return TRUE;
    // 得真看得见：拿这扇窗靠我们这一侧的边往里 40 像素、本窗口垂直中点上的最顶层窗口来验，
    // 被别的窗口整块盖住的（比如藏在浏览器后面的计算器）不算，免得窗口只长一点点
    POINT pt;
    pt.x = isRight ? (r.left + 40) : (r.right - 40);
    pt.y = cy;
    HWND top = WindowFromPoint(pt);
    if (top) {
        HWND root = GetAncestor(top, GA_ROOT);
        if (root != h) return TRUE;
    }
    if (isRight) { if (r.left < c->rightBound) c->rightBound = r.left; }
    else if (r.right > c->leftBound) c->leftBound = r.right;
    return TRUE;
}
} // namespace

static void ExpandForThreePane() {
    if (!g.hwnd || g.fullscreen) return;
    if (IsZoomed(g.hwnd) || IsIconic(g.hwnd)) return;        // 已最大化 / 最小化就不折腾
    RECT rc;
    if (!GetWindowRect(g.hwnd, &rc)) return;
    HMONITOR hm = MonitorFromWindow(g.hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hm, &mi)) return;

    NeighborCtx c;
    c.self = g.hwnd; c.mon = hm; c.selfRc = rc;
    c.rightBound = mi.rcWork.right; c.leftBound = mi.rcWork.left;
    EnumWindows(FindNeighborProc, (LPARAM)&c);

    const LONG GAP = 8;                                       // 留 8 像素缝，别贴死
    const LONG kNeed = 120;                                   // 少于这么多就别挪了，不值当
    const LONG kMinW = 820;                                   // 撑完至少得有这么宽，三个区才看得清

    // 往右：右边缘顶到右邻窗左沿
    LONG rightEdge = c.rightBound - GAP;
    if (rightEdge > mi.rcWork.right) rightEdge = mi.rcWork.right;
    LONG gainR = rightEdge - rc.right;
    if (gainR >= kNeed && rightEdge - rc.left >= kMinW) {
        BOOL ok = SetWindowPos(g.hwnd, nullptr, rc.left, rc.top, rightEdge - rc.left, rc.bottom - rc.top,
                               SWP_NOZORDER | SWP_NOACTIVATE);
        LogL(L"[expand] right to=" + std::to_wstring(rightEdge) + L" ok=" + std::to_wstring(ok ? 1 : 0));
        return;
    }
    // 往左：左边缘顶到左邻窗右沿，右边缘不动
    LONG leftEdge = c.leftBound + GAP;
    if (leftEdge < mi.rcWork.left) leftEdge = mi.rcWork.left;
    LONG gainL = rc.left - leftEdge;
    if (gainL >= kNeed && rc.right - leftEdge >= kMinW) {
        BOOL ok = SetWindowPos(g.hwnd, nullptr, leftEdge, rc.top, rc.right - leftEdge, rc.bottom - rc.top,
                               SWP_NOZORDER | SWP_NOACTIVATE);
        LogL(L"[expand] left to=" + std::to_wstring(leftEdge) + L" ok=" + std::to_wstring(ok ? 1 : 0));
    }
}

// 切三栏 / 单栏时在按 WM_SIZE 的自动重排，避免同一次切换排两遍版面导致画面抖
static bool g_inToggle = false;

// 切模式前先把当前窗口位置记到对应那一格里（单栏归 rect1、三栏归 rect3），
// 这样来回按 TAB 各回各的位置，单栏不会被三栏的宽度带到中间去。
static void RememberModeRect() {
    if (!g.hwnd || g.fullscreen || IsIconic(g.hwnd) || IsZoomed(g.hwnd)) return;
    RECT r;
    if (!GetWindowRect(g.hwnd, &r)) return;
    if (r.right - r.left < 400 || r.bottom - r.top < 300) return;
    if (g.viewMode) { g.rect3 = r; g.hasRect3 = true; }
    else { g.rect1 = r; g.hasRect1 = true; }
}

// 按当前模式把窗口摆回去：三栏优先用记忆位置，其次用配置里的「占工作区百分比」，
// 两者都没有才退回「撑到邻窗边界」的自动逻辑；单栏永远贴工作区右边，高度沿用记下的。
static void ApplyModeRect() {
    if (!g.hwnd || g.fullscreen) return;
    if (IsIconic(g.hwnd) || IsZoomed(g.hwnd)) return;

    RECT work = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0))
        work.right = GetSystemMetrics(SM_CXSCREEN), work.bottom = GetSystemMetrics(SM_CYSCREEN), work.left = work.top = 0;
    LONG ww = work.right - work.left, wh = work.bottom - work.top;

    RECT cur;
    if (!GetWindowRect(g.hwnd, &cur)) return;

    LONG x = cur.left, y = cur.top, w = cur.right - cur.left, h = cur.bottom - cur.top;
    bool decided = false;

    if (g.viewMode) {
        if (g.hasRect3 && g.rect3.right - g.rect3.left >= 500 && g.rect3.bottom - g.rect3.top >= 400) {
            x = g.rect3.left; y = g.rect3.top;
            w = g.rect3.right - g.rect3.left; h = g.rect3.bottom - g.rect3.top;
            decided = true;
        } else if (g.pane3Pct >= 25) {
            w = ww * g.pane3Pct / 100;                     // 三栏占屏幕宽度的百分比
            h = wh;
            x = work.left + (ww - w) / 2;                   // 居中摆，左右都留点余地
            y = work.top;
            decided = true;
        }
        if (!decided) { ExpandForThreePane(); return; }     // 什么都没配：按邻窗边界自动撑
    } else {
        if (g.hasRect1 && g.rect1.bottom - g.rect1.top >= 300) {
            h = g.rect1.bottom - g.rect1.top; y = g.rect1.top;
            if (g.rect1.right - g.rect1.left >= 360) w = g.rect1.right - g.rect1.left;
            decided = true;
        }
        x = work.right - w;                                 // 单栏永远贴最右边
    }
    if (!decided && !g.viewMode) { /* 单栏没记忆就保持原宽度，只把它推回右边 */ }

    if (w > ww) w = ww;
    if (h > wh) h = wh;
    if (w < 360) w = 360;
    if (h < 300) h = 300;
    if (y < work.top) y = work.top;
    if (y + h > work.bottom) y = work.bottom - h;
    if (x < work.left) x = work.left;
    if (x + w > work.right) x = work.right - w;
    if (x == cur.left && y == cur.top && w == cur.right - cur.left && h == cur.bottom - cur.top) return;
    SetWindowPos(g.hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    LogL(L"[mode] view=" + std::to_wstring(g.viewMode) + L" rect=" + std::to_wstring(x) + L"," +
         std::to_wstring(y) + L" " + std::to_wstring(w) + L"x" + std::to_wstring(h));
}

static void ToggleViewMode() {
    RememberModeRect();                                        // 先记住当前这一屏的位置
    g.viewMode = g.viewMode ? 0 : 1;
    // 摆窗口会触发 WM_SIZE，那边本来要整屏重排一次；这里先按住，等下面统一排一次，
    // 省得同一帧里排两遍、画面抖一下
    g_inToggle = true;
    ApplyModeRect();
    g_inToggle = false;
    LayoutPages();
    int m = MaxScroll();
    if (g.scroll > m) g.scroll = m;
    UpdateScrollBar();
    UpdateStatusText();
    BuildTree();
    InvalidateRect(g.hwnd, nullptr, FALSE);
    SyncVisible();
    SyncThumbs();
    KickThumbs();
}

static void GotoPage(int idx) {
    DiagCrumb(L"跳页 " + std::to_wstring(idx + 1) + L"/" + std::to_wstring(g.pages.size()));
    // 目标页还没喂出来（分批加载）就先补够，再跳
    while (!g.feedDone && (int)g.pages.size() <= idx) {
        if (FeedMore(kFirstBatch) <= 0) break;
        int keepScroll = g.scroll;
        LayoutPages();
        g.scroll = keepScroll;
        UpdateScrollBar();
    }
    if (idx < 0 || idx >= (int)g.pages.size()) return;
    ScrollTo(g.pages[idx].y);
    if (g.viewMode) {
        int cellH = ThumbCellH();
        g.thumbScroll = ((idx + ExtraCount()) / ThumbCols()) * cellH;
        int tm = MaxThumbScroll();
        if (g.thumbScroll > tm) g.thumbScroll = tm;
    }
    UpdateStatusText();
    Evict();
    SyncVisible();
    SyncThumbs();
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

static void DropDecoded() {
    std::unique_lock<std::mutex> lk(g.m);
    for (size_t i = 0; i < g.pages.size(); i++) {
        Page& p = g.pages[i];
        p.dib.Free();
        p.decodedW = 0;
        for (size_t b = 0; b < p.bands.size(); b++) p.bands[b].Free();
        p.bands.clear();
        p.bandReady.clear();
        p.bandPend.clear();
        p.bandsDone = 0;
        p.bandCount = 0;
        p.bandDispH = 0;
        if (i < g.pendPage.size()) g.pendPage[i] = 0;
    }
}

static void ResetOnePageDecoded(Page& p, int i) {
    p.dib.Free();
    FreePageBands(p);
    p.decodedW = 0;
    p.bandCount = -1;          // 强制 LayoutPages 重建分片表
    p.bandsDone = 0;
    p.failed = false;
    p.thumb.Free();
    p.thumbFailed = false;
    if (i >= 0 && i < (int)g.pendThumb.size()) g.pendThumb[i] = 0;
    if (i >= 0 && i < (int)g.pendPage.size()) g.pendPage[i] = 0;
}

// 只旋转「选中页」：优先用缩略图上手动选中的那页，没选就用正图区顶部那页
static void RotateCurrent(int delta) {
    if (g.pages.empty()) return;
    int idx = g.selIndex;
    if (idx < 0 || idx >= (int)g.pages.size()) idx = TopPageIndex();
    if (idx < 0 || idx >= (int)g.pages.size()) idx = 0;
    {
        std::unique_lock<std::mutex> lk(g.m);
        Page& p = g.pages[idx];
        p.rot = (delta == 0) ? 0 : ((p.rot + delta + 4) % 4);
        ResetOnePageDecoded(p, idx);
    }
    RelayoutAndRedraw();
    GotoPage(idx);
    g.selIndex = idx;
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

// 把所有页的旋转统一归零（误转整页时一键复原）
static void RotateAllReset() {
    if (g.pages.empty()) return;
    int idx = TopPageIndex();
    if (idx < 0) idx = 0;
    {
        std::unique_lock<std::mutex> lk(g.m);
        for (size_t i = 0; i < g.pages.size(); i++) {
            Page& p = g.pages[i];
            if (p.rot == 0) continue;
            p.rot = 0;
            ResetOnePageDecoded(p, (int)i);
        }
    }
    RelayoutAndRedraw();
    GotoPage(idx);
}

// ---------------------------------------------------------------- 批量处理
// ---------------------------------------------------------------- webp 写回
// 用户整本漫画多是 webp：以前批量改图只认 jpg/png，webp 全被「跳过」，
// 看起来就像「点了没反应」。这里用自带 libwebp 直接编码回 webp。
static bool WebpEncodeToFile(const std::wstring& path, Dib& d, int quality) {
    if (!d.hbm || !d.bits || d.w <= 0 || d.h <= 0) return false;
    unsigned char* out = nullptr;
    size_t outN = WebPEncodeBGRA((const unsigned char*)d.bits, d.w, d.h, d.w * 4,
                                 (float)quality, &out);
    if (!out || outN == 0) {
        // 有损编码失败就退回无损（体积大些，但至少不丢内容）
        outN = WebPEncodeLosslessBGRA((const unsigned char*)d.bits, d.w, d.h, d.w * 4, &out);
    }
    if (!out || outN == 0) return false;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    bool ok = false;
    if (h != INVALID_HANDLE_VALUE) {
        size_t wrote = 0;
        while (wrote < outN) {
            DWORD chunk = (DWORD)((outN - wrote) > 0x10000000 ? 0x10000000 : (outN - wrote));
            DWORD wr = 0;
            if (!WriteFile(h, out + wrote, chunk, &wr, nullptr) || wr == 0) break;
            wrote += wr;
        }
        ok = (wrote == outN);
        CloseHandle(h);
        if (!ok) DeleteFileW(path.c_str());
    }
    WebPFree(out);
    return ok;
}

static bool WicEncodeImage(const std::wstring& path, Dib& d, bool jpeg, int quality) {
    if (!g_wic || !d.hbm || !d.bits || d.w <= 0 || d.h <= 0) return false;
    Com<IWICStream> st;
    if (FAILED(g_wic->CreateStream(&st))) return false;
    if (FAILED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
    Com<IWICBitmapEncoder> enc;
    if (FAILED(g_wic->CreateEncoder(jpeg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng,
                                   nullptr, &enc))) return false;
    if (FAILED(enc->Initialize(st, WICBitmapEncoderNoCache))) return false;
    Com<IWICBitmapFrameEncode> fr;
    IPropertyBag2* props = nullptr;
    if (FAILED(enc->CreateNewFrame(&fr, &props))) return false;
    if (FAILED(fr->Initialize(props))) {
        if (props) props->Release();
        return false;
    }
    if (props) {
        if (jpeg && quality > 0) {
            PROPBAG2 pb;
            ZeroMemory(&pb, sizeof(pb));
            pb.pstrName = (LPOLESTR)L"ImageQualityLevel";
            VARIANT v;
            VariantInit(&v);
            v.vt = VT_R4;
            v.fltVal = (float)quality / 100.0f;
            props->Write(1, &pb, &v);
            VariantClear(&v);
        }
        props->Release();
    }
    Com<IWICBitmap> bmp;
    if (FAILED(g_wic->CreateBitmapFromMemory((UINT)d.w, (UINT)d.h, GUID_WICPixelFormat32bppBGRA,
                                            (UINT)(d.w * 4), (UINT)((size_t)d.w * d.h * 4),
                                            (BYTE*)d.bits, &bmp))) return false;
    Com<IWICFormatConverter> cv;
    if (FAILED(g_wic->CreateFormatConverter(&cv))) return false;
    if (FAILED(cv->Initialize(bmp, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone,
                              nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
    if (FAILED(fr->SetSize((UINT)d.w, (UINT)d.h))) return false;
    WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
    fr->SetPixelFormat(&pf);
    WICRect rc = { 0, 0, d.w, d.h };
    if (FAILED(fr->WriteSource(cv, &rc))) return false;
    if (FAILED(fr->Commit())) return false;
    return SUCCEEDED(enc->Commit());
}

static std::wstring UniqueOutPath(const std::wstring& dir, const std::wstring& stem, const wchar_t* ext) {
    for (int k = 0; k < 2000; k++) {
        wchar_t b[600];
        if (k == 0) swprintf(b, 600, L"%ls.%ls", stem.c_str(), ext);
        else swprintf(b, 600, L"%ls_%d.%ls", stem.c_str(), k + 1, ext);
        std::wstring p = Join(dir, b);
        if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) return p;
    }
    return L"";
}

static void PumpUi(HWND hwnd, const wchar_t* text) {
    SetWindowTextW(hwnd, text);
    MSG msg;
    for (int k = 0; k < 8 && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); k++) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static void BatchConvert(HWND hwnd, bool jpeg) {
    if (g.sources.empty() || g.pages.empty()) return;
    Source s = g.sources[g.curSrc];
    std::wstring outDir;
    if (s.kind == 1) {
        std::wstring nm = StemOf(s.origin) + L"_converted";
        outDir = Join(DirNameOf(s.origin), nm.c_str());
    } else {
        outDir = Join(s.path, L"converted");
    }
    if (!CreateDirectoryW(outDir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        MessageBoxW(hwnd, L"建不了输出目录（可能没有写权限）。", L"批量转格式", MB_ICONWARNING);
        return;
    }
    const wchar_t* extName = jpeg ? L"jpg" : L"png";
    wchar_t titleSave[512];
    GetWindowTextW(hwnd, titleSave, 512);
    int total = (int)g.pages.size();
    int doneN = 0, failN = 0;
    wchar_t buf[256];
    for (int i = 0; i < total; i++) {
        Page& p = g.pages[i];
        if (i % 16 == 0) {
            swprintf(buf, 256, L"批量转 %ls：%d / %d", extName, i, total);
            PumpUi(hwnd, buf);
        }
        std::wstring base = p.name;
        size_t cut = base.find_last_of(L"/\\");
        if (cut != std::wstring::npos) base = base.substr(cut + 1);
        std::wstring stem = StemOf(base);
        if (stem.empty()) stem = L"img";
        Dib d;
        if (!DecodePage(p, 0, g.autoExif ? p.orientation : 1, -1, d)) { failN++; continue; }
        std::wstring target = UniqueOutPath(outDir, stem, extName);
        if (!target.empty() && WicEncodeImage(target, d, jpeg, 92)) doneN++;
        else failN++;
        d.Free();
    }
    SetWindowTextW(hwnd, titleSave);
    swprintf(buf, 256, L"转完 %d 张，失败 %d 张。\n输出目录：\n%ls", doneN, failN, outDir.c_str());
    MessageBoxW(hwnd, buf, jpeg ? L"批量转 JPEG" : L"批量转 PNG", MB_ICONINFORMATION);
}

// style 0 = 目录名_001；style 1 = 纯序号 001（保留原扩展名）
static void BatchRename(HWND hwnd, int style) {
    if (g.sources.empty()) return;
    Source s = g.sources[g.curSrc];
    if (s.kind != 0) {
        MessageBoxW(hwnd, L"压缩包里的条目不能改名，先把包解压出来再重命名。", L"批量重命名", MB_ICONWARNING);
        return;
    }
    std::vector<std::wstring> names;
    if (!ListImageNames(s.path, names) || names.empty()) {
        MessageBoxW(hwnd, L"这个目录里没有可改名的图片。", L"批量重命名", MB_ICONINFORMATION);
        return;
    }
    std::sort(names.begin(), names.end(), [](const std::wstring& a, const std::wstring& b) {
        bool fa = IsFinalName(a), fb = IsFinalName(b);
        if (fa != fb) return !fa;
        return NaturalCmp(a, b) < 0;
    });
    std::wstring dirName = FileNameOf(s.path);
    if (dirName.empty()) dirName = L"img";
    int digits = 3;
    if (names.size() >= 1000) digits = 4;
    std::vector<std::wstring> targets;
    targets.reserve(names.size());
    for (size_t i = 0; i < names.size(); i++) {
        wchar_t num[16];
        swprintf(num, 16, L"%0*d", digits, (int)(i + 1));
        std::wstring ext = LowerExt(names[i]);
        std::wstring nn = (style == 0) ? (dirName + L"_" + std::wstring(num))
                                       : std::wstring(num);
        if (!ext.empty()) nn += L"." + ext;
        targets.push_back(nn);
    }
    bool same = true;
    for (size_t i = 0; i < names.size(); i++)
        if (names[i] != targets[i]) { same = false; break; }
    if (same) {
        MessageBoxW(hwnd, L"名字已经是这套规则了，不用改。", L"批量重命名", MB_ICONINFORMATION);
        return;
    }
    // 目标名不能撞上目录里没参与改名的文件
    std::set<std::wstring> involved;
    for (size_t i = 0; i < names.size(); i++) involved.insert(names[i]);
    for (size_t i = 0; i < targets.size(); i++) {
        if (GetFileAttributesW(Join(s.path, targets[i].c_str()).c_str()) != INVALID_FILE_ATTRIBUTES &&
            !involved.count(targets[i])) {
            std::wstring msg = L"目录里已经有 " + targets[i] + L"，为了不覆盖，先停下。";
            MessageBoxW(hwnd, msg.c_str(), L"批量重命名", MB_ICONWARNING);
            return;
        }
    }
    wchar_t head[512];
    swprintf(head, 512, L"把 %d 张图改名成：\n  %ls\n  %ls\n  %ls\n…\n（原名不保留，改完不自动撤销，继续？）",
             (int)names.size(), targets[0].c_str(),
             targets.size() > 1 ? targets[1].c_str() : L"",
             targets.size() > 2 ? targets[2].c_str() : L"");
    if (MessageBoxW(hwnd, head, L"批量重命名", MB_YESNO | MB_ICONQUESTION) != IDYES) return;

    // 两段式：先全改成临时名，避免互相占用
    int failN = 0;
    std::vector<std::wstring> tmps(names.size());
    for (size_t i = 0; i < names.size(); i++) {
        std::wstring ext = LowerExt(names[i]);
        wchar_t t[64];
        swprintf(t, 64, L"__rn_tmp_%d", (int)i);
        std::wstring tn = std::wstring(t);
        if (!ext.empty()) tn += L"." + ext;
        std::wstring from = Join(s.path, names[i].c_str()), to = Join(s.path, tn.c_str());
        if (MoveFileW(from.c_str(), to.c_str())) tmps[i] = tn;
        else { tmps[i] = L""; failN++; }
    }
    for (size_t i = 0; i < names.size(); i++) {
        if (tmps[i].empty()) continue;
        std::wstring from = Join(s.path, tmps[i].c_str()), to = Join(s.path, targets[i].c_str());
        if (!MoveFileW(from.c_str(), to.c_str())) failN++;
    }
    RefreshCurrent();
    wchar_t doneMsg[256];
    swprintf(doneMsg, 256, L"改完 %d 张，失败 %d 张。", (int)names.size() - failN, failN);
    MessageBoxW(hwnd, doneMsg, L"批量重命名", MB_ICONINFORMATION);
}

// ---------------------------------------------------------------- 批量改图（旋转 / 镜像 / 拼图）
// 直接动像素：源和目标都是 32bpp BGRA、行序自上而下，纯内存搬运，不依赖 WIC
static bool MakeDibRotated(const Dib& s, int quad, Dib& out) {
    if (!s.bits || s.w <= 0 || s.h <= 0) return false;
    int w = s.w, h = s.h;
    bool swap = (quad & 1) != 0;                     // 90 / 270 度要换宽高
    int ow2 = swap ? h : w, oh2 = swap ? w : h;
    Dib tmp = MakeDib(ow2, oh2);
    if (!tmp.bits) return false;
    out.TakeFrom(tmp);    const unsigned* sp = (const unsigned*)s.bits;
    unsigned* dp = (unsigned*)out.bits;
    if (quad == 2) {                                  // 180 度
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                dp[(h - 1 - y) * w + (w - 1 - x)] = sp[y * w + x];
    } else if (quad == 1) {                           // 顺时针 90（右转）：(x,y) → (h-1-y, x)
        int ow = h;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                dp[x * ow + (h - 1 - y)] = sp[y * w + x];
    } else {                                          // 逆时针 90（左转）：(x,y) → (y, w-1-x)
        int ow = h;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                dp[(w - 1 - x) * ow + y] = sp[y * w + x];
    }
    return true;
}

static bool MakeDibMirror(const Dib& s, bool vertical, Dib& out) {
    if (!s.bits || s.w <= 0 || s.h <= 0) return false;
    int w = s.w, h = s.h;
    Dib tmp = MakeDib(w, h);
    if (!tmp.bits) return false;
    out.TakeFrom(tmp);
    const unsigned* sp = (const unsigned*)s.bits;
    unsigned* dp = (unsigned*)out.bits;
    for (int y = 0; y < h; y++) {
        int sy = vertical ? (h - 1 - y) : y;          // 上下翻转 = 沿水平轴镜像
        for (int x = 0; x < w; x++) {
            int sx = vertical ? x : (w - 1 - x);      // 左右对称 = 沿竖直轴镜像
            dp[y * w + x] = sp[sy * w + sx];
        }
    }
    return true;
}

static std::wstring NorExt(std::wstring e) {
    while (!e.empty() && (e[0] == L'.' || e[0] == L' ')) e.erase(0, 1);
    while (!e.empty() && e[e.size() - 1] == L' ') e.erase(e.size() - 1);
    for (size_t i = 0; i < e.size(); i++) e[i] = (wchar_t)towlower(e[i]);
    return e;
}

// ---------------------------------------------------------------- 批量改图（后台线程执行）
// 以前整个「解码 → 旋转 → 编码 → 替换」循环跑在 UI 线程里：3 张 4000×3000 就要 1.3 秒，
// 几十张时 Windows 直接判「未响应」，右键、菜单全都没反应，用户只能以为程序卡死。
// 现在改图放工作线程，UI 只轮询进度、更新标题栏，窗口始终保持可重绘。
struct BatchItem {
    std::wstring path, name;
    int orient;
    int kind;          // 0=jpg 1=png 2=webp
};
static std::mutex g_bpM;
static std::vector<BatchItem> g_bpItems;
static std::atomic<int> g_bpDone(0), g_bpOkN(0), g_bpFailN(0);
static std::atomic<bool> g_bpFinish(false);
static std::atomic<bool> g_bpBusy(false);
static int g_bpOp = 0;
static int g_bpTotal = 0, g_bpSkip = 0;              // 本次任务总数 / 预先跳过的张数
static std::wstring g_bpTitle, g_bpDir;              // 原标题、开始时的目录（收尾时判断要不要刷新）

static DWORD WINAPI BatchPixThread(LPVOID) {
    // WIC 是 COM 组件，工作线程必须自己初始化，否则每张图都要走跨 apartment 的慢路径
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::vector<BatchItem> items;
    { std::lock_guard<std::mutex> lk(g_bpM); items = g_bpItems; }
    int op = g_bpOp;
    for (size_t k = 0; k < items.size(); k++) {
        const BatchItem& it = items[k];
        Page lp;                       // 局部 Page，不碰全局 g.pages（那是 UI 线程的东西）
        lp.name = it.name;
        lp.fsPath = it.path;
        lp.orientation = it.orient;
        lp.rot = 0;                    // 只按文件原始方向 + EXIF 摆正来算，避免把阅读时手动转的角度重复写进去
        Dib src;
        if (!DecodePage(lp, 0, it.orient, -1, src)) {
            g_bpFailN.fetch_add(1);
        } else {
            Dib out;
            bool okPix = (op == 2 || op == 3)
                             ? MakeDibMirror(src, op == 2, out)
                             : MakeDibRotated(src, op == 0 ? 3 : 1, out);
            bool ok = false;
            if (okPix && out.hbm) {
                // 先写同目录临时文件，成功后再原子替换原图；任何一步失败都保住原文件
                std::wstring tmp = it.path + L".pvtmp";
                DeleteFileW(tmp.c_str());
                bool enc = it.kind == 0 ? WicEncodeImage(tmp, out, true, 95)
                                       : it.kind == 1 ? WicEncodeImage(tmp, out, false, 95)
                                                      : WebpEncodeToFile(tmp, out, 95);
                if (enc) {
                    if (MoveFileExW(tmp.c_str(), it.path.c_str(), MOVEFILE_REPLACE_EXISTING)) ok = true;
                    else DeleteFileW(tmp.c_str());
                }
            }
            if (ok) g_bpOkN.fetch_add(1); else g_bpFailN.fetch_add(1);
            out.Free();
            src.Free();
        }
        g_bpDone.store((int)k + 1);
    }
    CoUninitialize();
    g_bpFinish.store(true);
    // 通知 UI 线程收尾：绝不能在这里碰窗口/全局页表，那些都是主线程的
    if (g.hwnd) PostMessageW(g.hwnd, WM_APP + 3, 0, 0);
    return 0;
}

// op: 0 左转 90，1 右转 90，2 上下翻转，3 左右对称（都是直接写回原文件）
static void BatchPixels(HWND hwnd, int op) {
    if (g_bpBusy.load()) {
        MessageBoxW(hwnd, L"上一批还在后台处理，等它跑完（标题栏有进度）再来一次。", L"批量改图", MB_ICONINFORMATION);
        return;
    }
    if (g.pages.empty() || g.sources.empty()) return;
    Source s = g.sources[g.curSrc];
    if (s.kind != 0) {
        MessageBoxW(hwnd, L"压缩包里的图不能直接改，先解压出来再批量处理。", L"批量改图", MB_ICONWARNING);
        return;
    }
    bool usedAll = false;
    std::vector<int> t = BatchTargets(&usedAll);
    if (t.empty()) return;
    if (usedAll) {
        // 原地覆盖不可逆，绝不允许「没勾选就整本改一遍」
        MessageBoxW(hwnd, L"这个操作会覆盖原文件，必须先勾选要处理的图片（Ctrl / Shift 多选）。\n\n没勾选时不会对整本执行。",
                    L"批量改图", MB_ICONWARNING);
        return;
    }
    const wchar_t* opName = op == 0 ? L"左转 90°" : op == 1 ? L"右转 90°" : op == 2 ? L"上下翻转" : L"左右对称";
    wchar_t ask[512];
    swprintf(ask, 512, L"对 %d 张图做「%ls」，结果直接写回原文件（先写临时文件再替换，中途出错不会写坏原图）。\n\n"
                       L"这是覆盖操作，原图会被改掉，建议先备份。继续？",
             (int)t.size(), opName);
    if (MessageBoxW(hwnd, ask, L"批量改图", MB_YESNO | MB_ICONWARNING) != IDYES) return;

    // 先在工作线程外把任务表排好：格式判断、EXIF 方向都只读全局状态，绝不能让工作线程碰 g.pages
    std::vector<BatchItem> items;
    int preSkip = 0;
    for (size_t k = 0; k < t.size(); k++) {
        int i = t[k];
        if (i < 0 || i >= (int)g.pages.size()) { preSkip++; continue; }
        Page& p = g.pages[i];
        if (p.zipIdx >= 0) { preSkip++; continue; }
        std::wstring base = p.name;
        size_t cut = base.find_last_of(L"/\\");
        if (cut != std::wstring::npos) base = base.substr(cut + 1);
        std::wstring ext = LowerExt(base);
        int kind = -1;
        if (ext == L"jpg" || ext == L"jpeg") kind = 0;
        else if (ext == L"png") kind = 1;
        else if (ext == L"webp") kind = 2;
        if (kind < 0) { preSkip++; continue; }   // gif / bmp / tif 原地写不回同格式，跳过
        BatchItem it;
        it.path = p.fsPath;
        it.name = p.name;
        it.orient = g.autoExif ? p.orientation : 1;
        it.kind = kind;
        items.push_back(it);
    }
    if (items.empty()) {
        MessageBoxW(hwnd, L"选中的图里没有能原地保存的（jpg / png / webp 可以直接写回原文件）。", L"批量改图", MB_ICONWARNING);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_bpM);
        g_bpItems = items;
    }
    g_bpOp = op;
    DiagCrumb(L"批量处理开始 op=" + std::to_wstring(op) + L" 共" + std::to_wstring(items.size()) + L"张");
    g_bpDone.store(0); g_bpOkN.store(0); g_bpFailN.store(0);
    g_bpFinish.store(false);
    g_bpBusy.store(true);
    g_bpTotal = (int)items.size();
    g_bpSkip = preSkip;
    g_bpDir = g.dir;
    wchar_t titleSave[512];
    GetWindowTextW(hwnd, titleSave, 512);
    g_bpTitle = titleSave;
    HANDLE ht = CreateThread(nullptr, 0, BatchPixThread, nullptr, 0, nullptr);
    if (ht) CloseHandle(ht);
    // 关键：立刻返回消息泵，绝不在这里原地等线程。
    // 以前是 while(!g_bpFinish) 只放行 WM_PAINT 的死等循环，大图里一跑几十秒，
    // 窗口不处理鼠标/菜单，用户看到的就是「卡死、右键没反应」。
    // 现在只挂一个 100ms 定时器刷标题进度，图片处理时照样能浏览、能右键（批量项会提示正在处理）。
    SetTimer(hwnd, 10, 100, nullptr);
    wchar_t buf[256];
    swprintf(buf, 256, L"批量处理中 0 / %d …", g_bpTotal);
    SetWindowTextW(hwnd, buf);
}

// 批量改扩展名：只改文件名后缀，不动像素内容
static void BatchChangeExt(HWND hwnd) {
    if (g.pages.empty() || g.sources.empty()) return;
    Source s = g.sources[g.curSrc];
    if (s.kind != 0) {
        MessageBoxW(hwnd, L"压缩包里的条目不能改名。", L"批量改扩展名", MB_ICONWARNING);
        return;
    }
    bool usedAll = false;
    std::vector<int> t = BatchTargets(&usedAll);
    if (t.empty()) return;
    std::wstring ext;
    if (!PromptBox(hwnd, L"批量改扩展名", L"新扩展名（不用带点，例如 jpg、png、webp）：", L"jpg", ext)) return;
    ext = NorExt(ext);
    if (ext.empty()) return;
    wchar_t ask[512];
    swprintf(ask, 512, L"把 %d 张图的扩展名改成 .%ls？\n\n注意：这只改名字，不会真的转换图片格式；"
                       L"有些程序会因此认不出来。要转格式请用「批量转格式」。",
             (int)t.size(), ext.c_str());
    if (MessageBoxW(hwnd, ask, L"批量改扩展名", MB_YESNO | MB_ICONQUESTION) != IDYES) return;

    int doneN = 0, skipN = 0, failN = 0;
    for (size_t k = 0; k < t.size(); k++) {
        int i = t[k];
        if (i < 0 || i >= (int)g.pages.size()) continue;
        Page& p = g.pages[i];
        if (p.zipIdx >= 0) { failN++; continue; }
        std::wstring base = p.name;
        size_t cut = base.find_last_of(L"/\\");
        std::wstring rel = (cut != std::wstring::npos) ? base.substr(0, cut + 1) : L"";
        std::wstring nm = (cut != std::wstring::npos) ? base.substr(cut + 1) : base;
        std::wstring oldExt = LowerExt(nm);
        if (oldExt == ext) { skipN++; continue; }
        std::wstring stem = StemOf(nm);
        std::wstring from = p.fsPath;
        std::wstring to = Join(DirNameOf(p.fsPath), (stem + L"." + ext).c_str());
        if (GetFileAttributesW(to.c_str()) != INVALID_FILE_ATTRIBUTES) { skipN++; continue; }
        if (MoveFileW(from.c_str(), to.c_str())) doneN++; else failN++;
    }
    RefreshCurrent();
    wchar_t buf[256];
    swprintf(buf, 256, L"改好 %d 张，跳过 %d 张（已是该扩展名或目标重名），失败 %d 张。", doneN, skipN, failN);
    MessageBoxW(hwnd, buf, L"批量改扩展名", MB_ICONINFORMATION);
}

// 批量给选中项加前缀 / 后缀（扩展名保留）
static void BatchAffix(HWND hwnd, bool prefix) {
    if (g.pages.empty() || g.sources.empty()) return;
    Source s = g.sources[g.curSrc];
    if (s.kind != 0) {
        MessageBoxW(hwnd, L"压缩包里的条目不能改名。", L"批量改文件名", MB_ICONWARNING);
        return;
    }
    bool usedAll = false;
    std::vector<int> t = BatchTargets(&usedAll);
    if (t.empty()) return;
    std::wstring affix;
    if (!PromptBox(hwnd, prefix ? L"批量加前缀" : L"批量加后缀",
                   prefix ? L"加在文件名前面的字：" : L"加在文件名后面的字：",
                   prefix ? L"漫画_" : L"_scan", affix)) return;
    if (affix.empty()) return;

    int doneN = 0, failN = 0;
    for (size_t k = 0; k < t.size(); k++) {
        int i = t[k];
        if (i < 0 || i >= (int)g.pages.size()) continue;
        Page& p = g.pages[i];
        if (p.zipIdx >= 0) { failN++; continue; }
        std::wstring base = p.name;
        size_t cut = base.find_last_of(L"/\\");
        std::wstring nm = (cut != std::wstring::npos) ? base.substr(cut + 1) : base;
        std::wstring stem = StemOf(nm), ext = LowerExt(nm);
        std::wstring nn = prefix ? (affix + stem) : (stem + affix);
        if (!ext.empty()) nn += L"." + ext;
        std::wstring from = p.fsPath;
        std::wstring to = Join(DirNameOf(p.fsPath), nn.c_str());
        if (GetFileAttributesW(to.c_str()) != INVALID_FILE_ATTRIBUTES) { failN++; continue; }
        if (MoveFileW(from.c_str(), to.c_str())) doneN++; else failN++;
    }
    RefreshCurrent();
    wchar_t buf[256];
    swprintf(buf, 256, L"改好 %d 张，失败 %d 张（重名或没权限）。", doneN, failN);
    MessageBoxW(hwnd, buf, L"批量改文件名", MB_ICONINFORMATION);
}

// 拼图：把选中的图按网格拼成一张 PNG，落在当前目录
static void BatchJoin(HWND hwnd) {
    if (g.pages.empty() || g.sources.empty()) return;
    Source s = g.sources[g.curSrc];
    bool usedAll = false;
    std::vector<int> t = BatchTargets(&usedAll);
    if ((int)t.size() < 2) {
        MessageBoxW(hwnd, L"拼图至少要 2 张：在缩略图栏 Ctrl / Shift 点多选几张再试。", L"拼图", MB_ICONINFORMATION);
        return;
    }
    int cols = 1;
    while (cols * cols < (int)t.size()) cols++;
    int rows = ((int)t.size() + cols - 1) / cols;
    int maxW = 0, maxH = 0;
    int doneN = 0;
    wchar_t buf[256];

    // 第一遍：解码所有图，按「单张宽不超过 1200」等比缩放，记下最大格子
    struct Cell { Dib d; int w, h; };
    std::vector<Cell> cells(t.size());
    for (size_t k = 0; k < t.size(); k++) {
        int i = t[k];
        if (i < 0 || i >= (int)g.pages.size()) continue;
        if (k % 6 == 0) { swprintf(buf, 256, L"读图：%d / %d", (int)k, (int)t.size()); PumpUi(hwnd, buf); }
        Page& p = g.pages[i];
        Dib src;
        if (!DecodePage(p, 1200, g.autoExif ? p.orientation : 1, -1, src)) continue;
        int sw = src.w, sh = src.h;   // 转移前先记尺寸：operator= 会把源清零
        Cell& c = cells[k];
        c.d = src;
        c.w = sw;
        c.h = sh;
        if (!c.d.bits) continue;
        if (c.w > maxW) maxW = c.w;
        if (c.h > maxH) maxH = c.h;
        doneN++;
    }
    if (doneN < 2 || maxW <= 0 || maxH <= 0) {
        for (size_t i = 0; i < cells.size(); i++) cells[i].d.Free();
        MessageBoxW(hwnd, L"能读出来的图不到两张，拼不了。", L"拼图", MB_ICONWARNING);
        return;
    }
    int gap = MulDiv(8, g.dpi, 96);
    if (gap < 4) gap = 4;
    int outW = cols * maxW + (cols - 1) * gap;
    int outH = rows * maxH + (rows - 1) * gap;
    long long kMaxPix = 60LL * 1000 * 1000;
    if ((long long)outW * outH > kMaxPix) {
        double k2 = sqrt((double)kMaxPix / ((double)outW * (double)outH));
        int nw = (int)(outW * k2), nh = (int)(outH * k2);
        // 简单起见：整体不缩，靠减少单格尺寸 —— 重新按比例缩一遍
        int nCellW = (int)(maxW * k2), nCellH = (int)(maxH * k2);
        if (nCellW < 40) nCellW = 40;
        if (nCellH < 40) nCellH = 40;
        maxW = nCellW; maxH = nCellH;
        outW = cols * maxW + (cols - 1) * gap;
        outH = rows * maxH + (rows - 1) * gap;
        (void)nw; (void)nh;
    }

    Dib out = MakeDib(outW, outH);
    if (!out.bits) {
        for (size_t i = 0; i < cells.size(); i++) cells[i].d.Free();
        MessageBoxW(hwnd, L"拼图太大，内存不够。", L"拼图", MB_ICONWARNING);
        return;
    }
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP old = (HBITMAP)SelectObject(dc, out.hbm);
    HBRUSH bg = CreateSolidBrush(RGB(0xF2, 0xF2, 0xF2));
    RECT all = { 0, 0, outW, outH };
    FillRect(dc, &all, bg);
    DeleteObject(bg);
    SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    for (size_t k = 0; k < t.size(); k++) {
        Cell& c = cells[k];
        if (!c.d.hbm) continue;
        int col = (int)(k % cols), row = (int)(k / cols);
        // 每格居中，等比放进格子（不裁不拉伸）
        double kk = (double)c.w / (double)(c.h > 0 ? c.h : 1);
        int dw = maxW, dh = (int)(maxW / kk + 0.5);
        if (dh > maxH) { dh = maxH; dw = (int)(maxH * kk + 0.5); }
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        int px = col * (maxW + gap) + (maxW - dw) / 2;
        int py = row * (maxH + gap) + (maxH - dh) / 2;
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP ob = (HBITMAP)SelectObject(mem, c.d.hbm);
        StretchBlt(dc, px, py, dw, dh, mem, 0, 0, c.w, c.h, SRCCOPY);
        SelectObject(mem, ob);
        DeleteDC(mem);
    }
    SelectObject(dc, old);
    DeleteDC(dc);

    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t name[128];
    swprintf(name, 128, L"拼图_%04d%02d%02d_%02d%02d%02d", st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
    std::wstring outPath = UniqueOutPath(s.path, name, L"png");
    bool ok = !outPath.empty() && WicEncodeImage(outPath, out, false, 92);
    out.Free();
    for (size_t i = 0; i < cells.size(); i++) cells[i].d.Free();
    if (!ok) {
        MessageBoxW(hwnd, L"拼图存不下来（没写权限？）。", L"拼图", MB_ICONWARNING);
        return;
    }
    swprintf(buf, 256, L"拼好了 %d 张，%d×%d 网格：\n%ls", doneN, cols, rows, outPath.c_str());
    MessageBoxW(hwnd, buf, L"拼图", MB_ICONINFORMATION);
    RefreshCurrent();
}

static void RefreshCurrent() {
    if (g.sources.empty()) return;
    DWORD tRef = GetTickCount();
    int top = TopPageIndex();
    std::wstring topName;
    if (top >= 0 && top < (int)g.pages.size()) topName = g.pages[top].name;
    Source s = g.sources[g.curSrc];
    g.pendingRestore = false;
    if (s.kind == 1) {
        LoadZipFile(s.origin);
    } else if (s.kind == 2 || s.kind == 3) {
        LoadExtArchive(s.origin);
    } else {
        LoadDir(s.path, topName.empty() ? nullptr : &topName);
    }
    PerfMark("RefreshCurrent(重扫目录)", tRef);
}

static bool NextSiblingBook(const std::wstring& origin, std::wstring* out, int* kind) {
    if (origin.empty()) return false;
    std::wstring parent = DirNameOf(origin);
    if (parent.empty()) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Join(parent, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::vector<std::wstring> items;
    do {
        if (SkipHiddenEntry(fd)) continue;
        std::wstring n = fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (DirHasFiles(Join(parent, n.c_str()))) items.push_back(n);
        } else {
            std::wstring e = LowerExt(n);
            if (e == L"zip" || e == L"cbz" || e == L"7z" || e == L"rar" || e == L"cbr")
                items.push_back(n);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(items.begin(), items.end(), [](const std::wstring& a, const std::wstring& b) {
        bool fa = IsFinalName(a), fb = IsFinalName(b);
        if (fa != fb) return !fa;
        return NaturalCmp(a, b) < 0;
    });
    std::wstring self = FileNameOf(origin);
    int at = -1;
    for (size_t i = 0; i < items.size(); i++)
        if (_wcsicmp(items[i].c_str(), self.c_str()) == 0) { at = (int)i; break; }
    LogL(L"sibling: parent=" + parent + L" self=" + self + L" items=" + std::to_wstring(items.size()) +
         L" at=" + std::to_wstring(at));
    if (at < 0 || at + 1 >= (int)items.size()) return false;
    std::wstring nxt = Join(parent, items[at + 1].c_str());
    DWORD attr = GetFileAttributesW(nxt.c_str());
    *kind = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) ? 0 : 1;
    *out = nxt;
    return true;
}

static void MaybeAppendNext() {
    if (!g.continueNext || g.appending) return;
    if (g.sources.empty() || g.pages.empty()) return;
    if (g.chainIdx < 0 || g.chainIdx >= (int)g.sources.size()) g.chainIdx = (int)g.sources.size() - 1;
    if (g.chainIdx + 1 < (int)g.sources.size()) return;
    if (g.totalH - (g.scroll + PageAreaH()) > PageAreaH() / 3) return;

    // 这本还有没建出来的页（几百张的大目录只先建 100 页）：先把剩下的读出来，
    // 否则每次滚到底都会被「续读本目录」抢走，totalH 又被撑大，永远走不到接下一本。
    if (!g.feedDone) { FeedIfNearEnd(); return; }
    g.appending = true;

    std::wstring next;
    int kind = 0;
    if (!NextSiblingBook(g.sources[g.chainIdx].origin, &next, &kind)) {
        LogL(L"append: 找不到下一本 origin=" + g.sources[g.chainIdx].origin);
        g.appending = false; return;
    }
    LogL(L"append: 下一本=" + next + L" kind=" + std::to_wstring(kind));

    std::vector<Page> more;
    int arc = -1;
    if (kind == 1) {
        std::wstring ext = LowerExt(next);
        if (ext == L"7z" || ext == L"rar" || ext == L"cbr") {
            // 连读碰到 7z/rar/cbr：和直接打开走同一条 libarchive 直读路
            arc = AddLibArc(next);
            if (arc < 0) { g.appending = false; return; }
            ListLibImages(arc, more);
            kind = 3;
        } else {
            arc = AddZip(next);
            if (arc < 0) { g.appending = false; return; }
            ListZipImages(arc, more);
        }
    } else {
        ListImages(next, more);
        if (more.empty()) ListImagesRecursive(next, L"", more);
    }
    if (more.empty()) { g.appending = false; return; }
    ProbeRange(more);

    int si = (int)g.sources.size();
    PushSource(kind, next, FileNameOf(next), next, arc);
    g.chainIdx = si;                 // 连读往前挪一本，下次接的是这一本的下一本
    for (size_t i = 0; i < more.size(); i++) {
        more[i].srcIdx = si;
        g.pages.push_back(more[i]);
    }
    int keep = g.scroll;
    LayoutPages();
    g.scroll = keep;
    UpdateScrollBar();
    UpdateStatusText();
    InvalidateRect(g.hwnd, nullptr, FALSE);
    SyncVisible();
    SyncThumbs();
    KickThumbs();
    if (kind == 0) {                 // 接到下一本文件夹：当前书换成它，左树跟着定位并滚到那一行
        g.dir = next;
        ExpandAncestors(next);
        BuildTree();
        RevealTreePath(next);
        InvalidateRect(g.hwnd, nullptr, FALSE);
    }
    g.appending = false;
}

// 手动跳到下一本：不等读完，直接按兄弟目录/压缩包的顺序打开下一项
static void OpenNextBook() {
    std::wstring origin;
    if (g.curSrc >= 0 && g.curSrc < (int)g.sources.size()) origin = g.sources[g.curSrc].origin;
    if (origin.empty()) origin = g.dir;
    std::wstring next;
    int kind = 0;
    if (!NextSiblingBook(origin, &next, &kind)) {
        MessageBoxW(g.hwnd, L"这个目录里已经是最后一本了（按名称/时间排序后的下一个不存在）。",
                    L"下一本", MB_OK | MB_ICONINFORMATION);
        return;
    }
    OpenPath(next);
    DiagCrumb(L"打开下一本 " + next);
}

// ---------------------------------------------------------------- 对话框
// 通用「选一个文件夹」：Vista/Win7 都有的 IFileOpenDialog + FOS_PICKFOLDERS，
// 左侧挂上桌面/下载/文档/图片，起始位置用 startAt（空则用「此电脑」）
static bool PickFolder(const wchar_t* title, const std::wstring& startAt, std::wstring* out) {
    Com<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IFileOpenDialog, (void**)&dlg)))
        return false;
    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    dlg->SetTitle(title);
    {
        const KNOWNFOLDERID* list[4] = { &FOLDERID_Desktop, &FOLDERID_Downloads,
                                         &FOLDERID_Documents, &FOLDERID_Pictures };
        for (int i = 0; i < 4; i++) {
            wchar_t* kp = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(*list[i], 0, nullptr, &kp)) && kp) {
                Com<IShellItem> it;
                if (SUCCEEDED(SHCreateItemFromParsingName(kp, nullptr, IID_IShellItem, (void**)&it)))
                    dlg->AddPlace(it, FDAP_BOTTOM);
                CoTaskMemFree(kp);
            }
        }
    }
    if (!startAt.empty()) {
        Com<IShellItem> folder;
        if (SUCCEEDED(SHCreateItemFromParsingName(startAt.c_str(), nullptr,
                                                  IID_IShellItem, (void**)&folder)))
            dlg->SetFolder(folder);
    }
    if (FAILED(dlg->Show(g.hwnd))) return false;
    Com<IShellItem> item;
    if (FAILED(dlg->GetResult(&item))) return false;
    wchar_t* p = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) || !p) return false;
    std::wstring path = p;
    CoTaskMemFree(p);
    if (path.empty()) return false;
    if (out) *out = path;
    return true;
}

static void OpenFolderDlg() {
    std::wstring path;
    if (!PickFolder(L"选择一个放图片（或压缩包）的文件夹", g.rootDir, &path)) return;
    g.rootDir = path;
    ExpandAncestors(path);
    LoadDir(path, nullptr);
}

static void OpenFileDlg() {
    Com<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IFileOpenDialog, (void**)&dlg)))
        return;
    COMDLG_FILTERSPEC spec[2];
    spec[0].pszName = L"图片与压缩包";
    spec[0].pszSpec = L"*.jpg;*.jpeg;*.png;*.bmp;*.gif;*.webp;*.tif;*.tiff;*.zip;*.cbz;*.7z;*.rar;*.cbr";
    spec[1].pszName = L"所有文件";
    spec[1].pszSpec = L"*.*";
    dlg->SetFileTypes(2, spec);
    if (FAILED(dlg->Show(g.hwnd))) return;
    Com<IShellItem> item;
    if (FAILED(dlg->GetResult(&item))) return;
    wchar_t* p = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) || !p) return;
    std::wstring path = p;
    CoTaskMemFree(p);
    OpenPath(path);
}

// ---------------------------------------------------------------- 窗口过程
// ---------------- 单开 / 多开 ----------------
// 多开是默认行为（每启动一次多一个窗口，按 36px 纵向错开）。单开时第二个实例不建窗口，
// 把要看的路径用 WM_COPYDATA 递给已有窗口，再把它提到前面来。
static HWND FindOtherInstance() {
    DWORD me = GetCurrentProcessId();
    HWND w = nullptr;
    while ((w = FindWindowExW(nullptr, w, L"ComicViewerCpp", nullptr)) != nullptr) {
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid && pid != me) return w;
    }
    return nullptr;
}

static void SendPathToOther(HWND other, const std::wstring& path) {
    COPYDATASTRUCT cd;
    cd.dwData = 1;                                  // 1 = 「请打开这个路径」
    cd.cbData = (DWORD)((path.size() + 1) * sizeof(wchar_t));
    cd.lpData = (void*)path.c_str();
    AllowSetForegroundWindow(ASFW_ANY);             // 不然 SetForegroundWindow 会被系统静默拒绝
    SendMessageW(other, WM_COPYDATA, 0, (LPARAM)&cd);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        DragAcceptFiles(hwnd, TRUE);
        return 0;

    case WM_SIZE: {
        g.clientW = LOWORD(lp);
        g.clientH = HIWORD(lp);
        if (wp != SIZE_MINIMIZED && !g_inToggle) {
            ClampPanes();
            LayoutPages();
            int m = MaxScroll();
            if (g.scroll > m) g.scroll = m;
            UpdateScrollBar();
            BuildTree();
            UpdateStatusText();
            Evict();
            SyncVisible();
            SyncThumbs();
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_ACTIVATE:
        // 窗口重新获得焦点时，重新枚举"快速访问"（用户在资源管理器里固定/取消固定后能跟上）
        if (LOWORD(wp) != WA_INACTIVE) {
            BuildTree();
            UpdateScrollBar();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_PAINT:
        FeedIfNearEnd();
        PaintAll(hwnd);
        return 0;

    case WM_TIMER:
        if (wp == 10) {         // 批量改图的进度：只刷标题栏，不阻塞任何消息
            wchar_t buf[256];
            swprintf(buf, 256, L"批量处理中 %d / %d …", g_bpDone.load(), g_bpTotal);
            SetWindowTextW(hwnd, buf);
            return 0;
        }
        if (wp == 8) {          // 动画 webp / gif 播放（视野内的动图）
            AnimTick();
            GifTick();
            // 每 ~320ms 查一次：顶部这一页是不是卡在「读取中」且没人去读了
            static int healTick = 0;
            if (++healTick >= 8) { healTick = 0; HealCurrentPage(); }
            return 0;
        }
        if (wp == 9) {          // 幻灯片翻页
            SlideTick();
            return 0;
        }
        if (wp == 7) {
            SyncThumbs();
            SyncVisible();
            InvalidateRect(hwnd, nullptr, FALSE);
            if (!ThumbGap()) KillTimer(hwnd, 7);
            return 0;
        }
        if (wp == 6) {          // 缩略图后台铺满：每秒 20 张
            ThumbFeedTick();
            return 0;
        }
        if (wp == 16) {         // 后台慢扫描：闲着的时候一次 1 张，慢慢把整本缩完
            SlowScanTick();
            return 0;
        }
        if (wp == 14) {         // TabExplorerC 的标记表改了：立刻跟着刷新
            ULONGLONG before = g_tabStamp;
            TabMarksLoad(true);
            if (g_tabStamp != before) {
                SortExtrasByMark();     // 标记改了：文件夹格子跟着重排
                UpdateStatusText();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (wp == 13) {         // 尺寸探测分批推进（慢盘上不让界面卡死）
            ProbeTick();
            return 0;
        }
        if (wp == 11) {         // 屏幕外的页陆续探回尺寸：合并到这里重排一次，别让下面的页一直按占位比例扁着
            KillTimer(hwnd, 11);
            if (g.layoutDirty) {
                g.layoutDirty = false;
                int keep = g.scroll;
                LayoutPages();
                int mx = MaxScroll();
                g.scroll = keep > mx ? mx : keep;
                if (g.scroll < 0) g.scroll = 0;
                UpdateScrollBar();
                SyncVisible();
                SyncThumbs();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        break;

    case WM_ERASEBKGND:
        return 1;

    case WM_VSCROLL: {
        SCROLLINFO si;
        ZeroMemory(&si, sizeof(si));
        si.cbSize = sizeof(si);
        si.fMask = SIF_ALL;
        GetScrollInfo(hwnd, SB_VERT, &si);
        int pos = g.scroll;
        int line = g.uiPx * 4;
        switch (LOWORD(wp)) {
        case SB_LINEUP: pos -= line; break;
        case SB_LINEDOWN: pos += line; break;
        case SB_PAGEUP: pos -= PageAreaH() - line; break;
        case SB_PAGEDOWN: pos += PageAreaH() - line; break;
        case SB_TOP: pos = 0; break;
        case SB_BOTTOM: pos = MaxScroll(); break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION: pos = si.nTrackPos; break;
        default: break;
        }
        ScrollTo(pos);
        UpdateStatusText();
        Evict();
        SyncVisible();
        MaybeAppendNext();
        return 0;
    }

    case WM_MOUSEWHEEL: {
        LogL(L"wheel delta=" + std::to_wstring(GET_WHEEL_DELTA_WPARAM(wp)) + L" scroll=" + std::to_wstring(g.scroll));
        POINT pt;
        pt.x = GET_X_LPARAM(lp);
        pt.y = GET_Y_LPARAM(lp);
        ScreenToClient(hwnd, &pt);
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        if (GetKeyState(VK_CONTROL) & 0x8000) {
            int pct = g.zoomPct + (delta > 0 ? 10 : -10);
            if (pct < 10) pct = 10;
            if (pct > 100) pct = 100;
            if (pct != g.zoomPct) {
                g.zoomPct = pct;
                g.mode = 2;
                DropDecoded();
                RelayoutAndRedraw();
            }
            return 0;
        }
        int step = g.uiPx * 6;
        int dy = -(delta / WHEEL_DELTA) * step * 2;
        if (g.viewMode && pt.y < PageAreaH()) {
            if (pt.x < g.treeW) {
                if ((GetKeyState(VK_SHIFT) & 0x8000) && TreeHSbVisible()) {
                    // Shift + 滚轮：横向推左树（文件名长的时候不用去够下面那条）
                    int mx = MaxTreeScrollX();
                    g.treeScrollX += (delta > 0 ? -1 : 1) * (g.uiPx * 4);
                    if (g.treeScrollX < 0) g.treeScrollX = 0;
                    if (g.treeScrollX > mx) g.treeScrollX = mx;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                int m = MaxTreeScroll();
                g.treeScroll += dy;
                if (g.treeScroll < 0) g.treeScroll = 0;
                if (g.treeScroll > m) g.treeScroll = m;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (pt.x < g.treeW + g.thumbW) {
                int m = MaxThumbScroll();
                g.thumbScroll += dy;
                if (g.thumbScroll < 0) g.thumbScroll = 0;
                if (g.thumbScroll > m) g.thumbScroll = m;
                SyncThumbs();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }
        ScrollTo(g.scroll + dy);
        UpdateStatusText();
        Evict();
        SyncVisible();
        MaybeAppendNext();
        return 0;
    }

    case WM_LBUTTONDOWN: {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        // 先看是不是按在分隔条上（三栏时才有）
        int sp = SplitHitTest(x, y);
        if (sp) {
            g.dragSplit = sp;
            g.dragX0 = x;
            g.dragTree0 = g.treeW;
            g.dragThumb0 = g.thumbW;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (g.viewMode && y < PageAreaH()) {
            if (x < g.treeW) {
                if (g_findOn) {
                    int hit = FindPanelRowAt(x, y);
                    if (hit >= 0) { TreeFindOpen(hit); return 0; }
                    if (hit == -2) return 0;      // 面板空白处不误点树
                    g_findOn = false;             // 点面板外面就收起来
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                // 左树的两条滚动条：按住任意位置先跳到那儿，再拖着走
                if (TreeVSbHit(x, y)) {
                    int trackH, thumbY, thumbH;
                    TreeVSbMetrics(trackH, thumbY, thumbH);
                    g.dragTreeSb = 1;
                    g.dragTreeSbDy = (y >= thumbY && y < thumbY + thumbH) ? (y - thumbY) : (thumbH / 2);
                    int span = trackH - thumbH;
                    int want = span > 0 ? (int)((long long)(y - g.dragTreeSbDy) * MaxTreeScroll() / span) : 0;
                    if (want < 0) want = 0;
                    if (want > MaxTreeScroll()) want = MaxTreeScroll();
                    g.treeScroll = want;
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (TreeHSbHit(x, y)) {
                    int trackW, thumbX, thumbW;
                    TreeHSbMetrics(trackW, thumbX, thumbW);
                    g.dragTreeHSb = 1;
                    g.dragTreeHSbDx = (x >= thumbX && x < thumbX + thumbW) ? (x - thumbX) : (thumbW / 2);
                    int span = trackW - thumbW;
                    int want = span > 0 ? (int)((long long)(x - g.dragTreeHSbDx) * MaxTreeScrollX() / span) : 0;
                    if (want < 0) want = 0;
                    if (want > MaxTreeScrollX()) want = MaxTreeScrollX();
                    g.treeScrollX = want;
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                int row = (y + g.treeScroll) / g.rowH;
                if (row >= 0 && row < (int)g.nodes.size()) {
                    TreeNode n = g.nodes[row];
                    if (n.isFile) { OpenPath(n.path); return 0; }
                    // 分组节点只做展开收起；目录节点按当前树状态切换：
                    // 已展开 → 收起（右侧内容不动）；未展开 → 展开并把该目录装进右边
                    if (n.isGroup) { ToggleNode(row); return 0; }
                    bool wasExpanded = g.expanded.count(n.path) > 0;
                    if (n.hasSub && wasExpanded) { ToggleNode(row); return 0; }
                    if (n.hasSub && !wasExpanded) ToggleNode(row);
                    if (_wcsicmp(n.path.c_str(), g.dir.c_str()) != 0 ||
                        (g.pages.empty() && g.extras.empty())) {
                        g.dir = n.path;
                        LoadDir(n.path, nullptr);
                    }
                    // 跟随文件夹：点开哪个文件夹，就对这个文件夹做递归慢扫描（含子目录）。
                    // 换文件夹不算「从头」——每个目录各有一份进度记录，回来还能接着扫。
                    if (g.offScanFollow) StartOffScan(n.path);
                    return 0;
                }
                return 0;
            }
            if (x < g.treeW + g.thumbW) {
                // 右侧滚动条：按住条上任何位置先跳过去，再拖着走
                if (ThumbSbHit(x, y)) {
                    int top, trackH, thumbY, thumbH;
                    ThumbSbMetrics(top, trackH, thumbY, thumbH);
                    g.dragThumbSb = 1;
                    g.dragThumbSbDy = (y >= thumbY && y < thumbY + thumbH) ? (y - thumbY) : (thumbH / 2);
                    int span = trackH - thumbH;
                    int want = span > 0 ? (int)((long long)(y - top - g.dragThumbSbDy) * MaxThumbScroll() / span) : 0;
                    if (want < 0) want = 0;
                    if (want > MaxThumbScroll()) want = MaxThumbScroll();
                    g.thumbScroll = want;
                    SyncThumbs();
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (ThumbBackHit(x, y)) {
                    // 点顶部「↑ 返回上级」条：回到上一级文件夹
                    std::wstring up = ParentOfDir(g.dir);
                    DiagCrumb(L"点返回上级 " + g.dir + L" -> " + up);
                    if (!up.empty()) {
                        g.dir = up;
                        LoadDir(up, nullptr);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                }
                int idx = ThumbHitTest(x, y);
                if (idx >= 0) {
                    int e = ExtraCount();
                    if (idx < e) { OpenGridExtra(idx); return 0; }   // 文件夹 / 压缩包格子：单击就进去
                    idx -= e;
                    bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                    bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                    if (ctrl) {
                        // Ctrl + 点击：加选 / 取消选中这一格，当前页不变
                        MultiSet(idx, !MultiGet(idx));
                        if (g.multiAnchor < 0) g.multiAnchor = idx;
                        g.selIndex = idx;
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                    if (shift && g.multiAnchor >= 0) {
                        // Shift + 点击：从上一次落点连选到这一格
                        int a = g.multiAnchor, b = idx;
                        if (a > b) { int t = a; a = b; b = t; }
                        MultiEnsure();
                        for (int k = a; k <= b; k++) MultiSet(k, true);
                        g.selIndex = idx;
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                    MultiClear();
                    g.multiAnchor = idx;
                    g.selIndex = idx;
                    GotoPage(idx);
                    return 0;          // 点中格子就到此为止，别顺带开始拖动滚动
                }
                // 没点中格子 = 在缩略图栏空白处按住，可以上下拖动滚动
                if (MaxThumbScroll() > 0) {
                    g.dragThumbPane = 1;
                    g.dragThumbY0 = y;
                    g.dragThumbScroll0 = g.thumbScroll;
                    g.dragThumbRow = g.thumbScroll / (ThumbCellH() > 0 ? ThumbCellH() : 1);
                    SetCapture(hwnd);
                }
                return 0;
            }
        }
        // 在正图区按住左键拖动 = 拖动滚动（手型光标），松开结束
        if (y >= 0 && y < PageAreaH() && MaxScroll() > 0) {
            g.dragPage = 1;
            g.dragY0 = y;
            g.dragScroll0 = g.scroll;
            g.dragMoved = false;
            SetCapture(hwnd);
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        g.magX = GET_X_LPARAM(lp);
        g.magY = GET_Y_LPARAM(lp);
        if (g.dragSplit) { ApplySplitDrag(GET_X_LPARAM(lp)); return 0; }
        if (g.dragTreeSb) {
            int trackH, thumbY, thumbH;
            TreeVSbMetrics(trackH, thumbY, thumbH);
            int span = trackH - thumbH;
            int want = span > 0 ? (int)((long long)(GET_Y_LPARAM(lp) - g.dragTreeSbDy) * MaxTreeScroll() / span) : 0;
            if (want < 0) want = 0;
            if (want > MaxTreeScroll()) want = MaxTreeScroll();
            if (want != g.treeScroll) {
                g.treeScroll = want;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (g.dragTreeHSb) {
            int trackW, thumbX, thumbW;
            TreeHSbMetrics(trackW, thumbX, thumbW);
            int span = trackW - thumbW;
            int want = span > 0 ? (int)((long long)(GET_X_LPARAM(lp) - g.dragTreeHSbDx) * MaxTreeScrollX() / span) : 0;
            if (want < 0) want = 0;
            if (want > MaxTreeScrollX()) want = MaxTreeScrollX();
            if (want != g.treeScrollX) {
                g.treeScrollX = want;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (g.dragThumbSb) {
            int top, trackH, thumbY, thumbH;
            ThumbSbMetrics(top, trackH, thumbY, thumbH);
            int span = trackH - thumbH;
            int want = span > 0 ? (int)((long long)(GET_Y_LPARAM(lp) - top - g.dragThumbSbDy) * MaxThumbScroll() / span) : 0;
            if (want < 0) want = 0;
            if (want > MaxThumbScroll()) want = MaxThumbScroll();
            int cellH = ThumbCellH() > 0 ? ThumbCellH() : 1;
            int rowNow = want / cellH;
            g.thumbScroll = want;
            if (rowNow != g.dragThumbRow) { g.dragThumbRow = rowNow; SyncThumbs(); }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (g.dragThumbPane) {
            int dy = GET_Y_LPARAM(lp) - g.dragThumbY0;
            int m = MaxThumbScroll();
            g.thumbScroll = g.dragThumbScroll0 - dy;
            if (g.thumbScroll < 0) g.thumbScroll = 0;
            if (g.thumbScroll > m) g.thumbScroll = m;
            // 只在滚动跨过一行时才补缩略图任务：每次鼠标移动都投任务会把队列刷爆，界面像卡死
            int cellH = ThumbCellH() > 0 ? ThumbCellH() : 1;
            int row = g.thumbScroll / cellH;
            if (row != g.dragThumbRow) { g.dragThumbRow = row; SyncThumbs(); }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (g.dragPage) {
            int dy = GET_Y_LPARAM(lp) - g.dragY0;
            if (dy > 3 || dy < -3) g.dragMoved = true;
            if (g.dragMoved) {
                ScrollTo(g.dragScroll0 - dy);
                UpdateStatusText();
                Evict();
                SyncVisible();
                MaybeAppendNext();
            }
            return 0;
        }
        if (g.magnifyOn) RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        return 0;
    }

    case WM_LBUTTONUP: {
        if (g.dragSplit) { EndSplitDrag(); return 0; }
        if (g.dragTreeSb) {
            g.dragTreeSb = 0;
            ReleaseCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (g.dragTreeHSb) {
            g.dragTreeHSb = 0;
            ReleaseCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (g.dragThumbSb) {
            g.dragThumbSb = 0;
            ReleaseCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (g.dragThumbPane) {
            g.dragThumbPane = 0;
            ReleaseCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (g.dragPage) {
            g.dragPage = 0;
            ReleaseCapture();
            bool moved = g.dragMoved;
            g.dragMoved = false;
            if (moved) InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        return 0;
    }

    case WM_SETCURSOR: {
        if (LOWORD(lp) == HTCLIENT) {
            POINT cpt;
            GetCursorPos(&cpt);
            ScreenToClient(hwnd, &cpt);
            if (g.dragPage || g.dragThumbPane) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            if (SplitHitTest(cpt.x, cpt.y)) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                return TRUE;
            }
        }
        break;
    }

    case WM_LBUTTONDBLCLK: {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        // 全屏里再双击 = 关掉看图，回缩略图（ACDSee 里就是双击 Viewer 关闭）
        if (g.fullscreen) { ToggleFullscreen(); return 0; }
        if (y >= PageAreaH()) return 0;
        // 双击缩略图 = 打开这一张看图：切全屏，并把这张定位到缩略图当前位置
        if (g.viewMode && x < g.treeW + g.thumbW) {
            int idx = ThumbHitTest(x, y);
            if (idx >= 0) {
                int e = ExtraCount();
                if (idx < e) { OpenGridExtra(idx); return 0; }
                idx -= e;
                g.selIndex = idx;
                GotoPage(idx);
                ToggleFullscreen();
            }
            return 0;
        }
        ToggleViewMode();
        return 0;
    }

    case WM_CHAR: {
        if (g_findOn && wp >= 32 && wp != 127) {
            g_findText += (wchar_t)wp;
            TreeFindRefresh();
            return 0;
        }
        break;
    }
    case WM_IME_CHAR: {
        if (g_findOn && wp >= 32) {
            g_findText += (wchar_t)wp;
            TreeFindRefresh();
            return 0;
        }
        break;
    }
    case WM_KEYDOWN: {
        if (g_findOn) {
            // 面板开着的时候键盘归它用，别让方向键跑去翻图
            if (wp == VK_ESCAPE) { g_findOn = false; InvalidateRect(hwnd, nullptr, FALSE); return 0; }
            if (wp == 'F' && (GetKeyState(VK_CONTROL) & 0x8000)) {
                g_findOn = false; InvalidateRect(hwnd, nullptr, FALSE); return 0;
            }
            if (wp == VK_RETURN) { TreeFindOpen(g_findCur); return 0; }
            if (wp == VK_UP && !g_findHits.empty()) {
                int n = (int)g_findHits.size();
                if (n > 8) n = 8;
                g_findCur = (g_findCur <= 0) ? n - 1 : g_findCur - 1;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_DOWN && !g_findHits.empty()) {
                int n = (int)g_findHits.size();
                if (n > 8) n = 8;
                g_findCur = (g_findCur < 0 || g_findCur >= n - 1) ? 0 : g_findCur + 1;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_BACK) {
                if (!g_findText.empty()) g_findText.resize(g_findText.size() - 1);
                TreeFindRefresh();
                return 0;
            }
            return 0;
        }
        if (wp == 'F' && (GetKeyState(VK_CONTROL) & 0x8000) && g.viewMode) { TreeFindPanel(); return 0; }
        int pos = g.scroll;
        int line = g.uiPx * 4;
        switch (wp) {
        // 三栏模式下方向键在缩略图里走格子（←/→ 左右一格，↑/↓ 上下跳一行）
        case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
            if (g.viewMode && !g.pages.empty()) {
                int cols = ThumbCols();
                if (cols < 1) cols = 1;
                int n = (int)g.pages.size();
                int idx = g.selIndex;
                if (idx < 0 || idx >= n) idx = TopPageIndex();
                if (idx < 0) idx = 0;
                if (wp == VK_LEFT) idx -= 1;
                else if (wp == VK_RIGHT) idx += 1;
                else if (wp == VK_UP) idx -= cols;
                else idx += cols;
                if (idx < 0) idx = 0;
                if (idx >= n) idx = n - 1;
                MultiClear();
                g.selIndex = idx;
                g.multiAnchor = idx;
                ScrollThumbToIndex(idx);
                GotoPage(idx);
                return 0;
            }
            if (wp == VK_UP) pos -= line;
            else if (wp == VK_DOWN) pos += line;
            else return DefWindowProcW(hwnd, msg, wp, lp);
            break;
        case VK_NEXT: pos += PageAreaH() - line; break;
        case VK_PRIOR: pos -= PageAreaH() - line; break;
        case VK_HOME: pos = 0; break;
        case VK_END: pos = MaxScroll(); break;
        case VK_ESCAPE:
            if (g.fullscreen) { ToggleFullscreen(); return 0; }
            DestroyWindow(hwnd);
            return 0;
        case VK_F11: ToggleFullscreen(); return 0;
        case 'M': g.magnifyOn = !g.magnifyOn; SaveConfig(); RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW); return 0;
        case 'J': case VK_SPACE: { int t = TopPageIndex(); GotoPage(t + 1); return 0; }
        case 'K': { int t = TopPageIndex(); GotoPage(t > 0 ? t - 1 : 0); return 0; }
        case VK_TAB: ToggleViewMode(); return 0;
        case '[': RotateCurrent(-1); return 0;
        case ']': RotateCurrent(1); return 0;
        case VK_F5: RefreshCurrent(); return 0;
        case VK_F12: DumpBack(); return 0;
        // 缩略图多选快捷键：Ctrl+A 全选、Ctrl+D 取消选择、Shift+Delete 反选不方便，改用 Alt+I
        case 'A':
            if (GetKeyState(VK_CONTROL) & 0x8000) {
                MultiEnsure();
                for (int i = 0; i < (int)g.pages.size(); i++) MultiSet(i, true);
                if (g.selIndex < 0) g.selIndex = 0;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        case 'D':
            if (GetKeyState(VK_CONTROL) & 0x8000) { MultiClear(); InvalidateRect(hwnd, nullptr, FALSE); return 0; }
            return DefWindowProcW(hwnd, msg, wp, lp);
        default: return DefWindowProcW(hwnd, msg, wp, lp);
        }
        ScrollTo(pos);
        UpdateStatusText();
        Evict();
        SyncVisible();
        MaybeAppendNext();      // 键盘翻到这本最后（End / PgDn / ↓）也要能接下一本
        return 0;
    }

    case WM_CONTEXTMENU: {
        if (lp == (LPARAM)-1) { ShowMenu(hwnd); return 0; }   // 键盘触发
        POINT sp = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        POINT cp = sp;
        ScreenToClient(hwnd, &cp);
        bool overPageArea = (cp.y >= 0 && cp.y < PageAreaH());
        if (g.viewMode && overPageArea && cp.x >= g.treeW && cp.x < g.treeW + g.thumbW) {
            // 缩略图上右键：先把它设为选中页，再出这一页的旋转菜单
            int idx = ThumbHitTest(cp.x, cp.y);
            if (idx >= 0) {
                int e = ExtraCount();
                if (idx < e) { ShowExtraMenu(hwnd, sp.x, sp.y, idx); return 0; }   // 文件夹/压缩包格子：出这个格子的标记菜单
                g.selIndex = idx - e;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            ShowPageMenu(hwnd, sp.x, sp.y);
            return 0;
        }
        if (g.viewMode && overPageArea && cp.x >= g.treeW + g.thumbW) {
            // 正图区右键：旋转正图顶部那页
            int top = TopPageIndex();
            if (top >= 0) g.selIndex = top;
            InvalidateRect(hwnd, nullptr, FALSE);
            ShowPageMenu(hwnd, sp.x, sp.y);
            return 0;
        }
        ShowMenu(hwnd);
        return 0;
    }

    case WM_DROPFILES: {
        HDROP hd = (HDROP)wp;
        int n = DragQueryFileW(hd, 0xFFFFFFFF, nullptr, 0);
        if (n >= 1) {
            wchar_t buf[MAX_PATH * 2];
            if (DragQueryFileW(hd, 0, buf, MAX_PATH * 2)) OpenPath(buf);
        }
        DragFinish(hd);
        return 0;
    }

    case WM_COPYDATA: {
        COPYDATASTRUCT* cd = (COPYDATASTRUCT*)lp;
        if (cd && cd->dwData == 1 && cd->lpData && cd->cbData >= sizeof(wchar_t)) {
            std::wstring path((const wchar_t*)cd->lpData);
            LogL(L"[ipc] 已有窗口接手：" + path);
            if (!path.empty()) OpenPath(path);
            SetForegroundWindow(hwnd);
            return TRUE;
        }
        return FALSE;
    }
    case WM_APP + 1:
        InvalidateRect(hwnd, nullptr, FALSE);
        SyncVisible();
        SyncThumbs();
        return 0;

    case WM_APP + 7: {       // 递归慢扫描：0 = 进度（标题栏 + 底部状态条），1 = 收尾
        if ((int)wp == 1) {
            if (!g_off.titleSave.empty()) SetWindowTextW(hwnd, g_off.titleSave.c_str());
            g_off.titleSave.clear();
            g.stHint = L"递归慢扫描结束：本次缩了 " + std::to_wstring(g_off.done.load()) +
                       L" 张，失败 " + std::to_wstring(g_off.bad.load()) + L" 张（跳过 " +
                       std::to_wstring(g_off.resumeSkipped) + L" 张上次做完的）";
            InvalidateRect(hwnd, nullptr, FALSE);
            if (!g_off.dir.empty() && !g_off.stop.load() && !g_off.notified) {
                g_off.notified = true;
                wchar_t m[1200];
                if (g_off.total.load() == 0 && g_off.resumeSkipped == 0)
                    swprintf(m, 1200, L"这个目录（含子目录）里没有找到可缩的图片。\n\n目录：%ls",
                             g_off.dir.c_str());
                else
                    swprintf(m, 1200, L"递归慢扫描完成（含子目录）。\n\n目录：%ls\n本次缩：%d 张\n失败：%d 张\n"
                                      L"跳过（上次已做完）：%d 张",
                             g_off.dir.c_str(), g_off.done.load(), g_off.bad.load(), g_off.resumeSkipped);
                MessageBoxW(hwnd, m, L"递归慢扫描", MB_OK | MB_ICONINFORMATION);
            }
            return 0;
        }
        wchar_t b[512];
        int tot = g_off.total.load();
        swprintf(b, 512, L"递归缩略图 已完成 %d · 已发现 %d 张 · %ls", g_off.done.load(), tot,
                 g_off.dir.c_str());
        SetWindowTextW(hwnd, b);
        // 贴在 TabExplorer 里当子窗口用时，外层窗口标题是它自己的，看不到我们的标题栏，
        // 所以进度同时写底部状态条——那是本窗口自己画的，一定看得见。
        g.stHint = std::wstring(L"递归慢扫描 已完成 ") + std::to_wstring(g_off.done.load()) +
                   L" · 已发现 " + std::to_wstring(tot) + L" 张（含子目录" +
                   (g_off.resumeSkipped ? L"，续扫跳过 " + std::to_wstring(g_off.resumeSkipped) : std::wstring()) +
                   L"）";
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_APP + 2:
        InvalidateRect(hwnd, nullptr, FALSE);
        SyncThumbs();
        return 0;

    case WM_APP + 4: {      // 某页解码完成，实际像素宽高比可能和文件头不一致：重新排一次版
        int keep = g.scroll;
        LayoutPages();
        int mx = MaxScroll();
        g.scroll = keep > mx ? mx : keep;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_APP + 6: {      // 后台探回来一页尺寸：只有落在眼皮底下的才需要立刻重排版
        int idx = (int)wp;
        static int szcSaveN = 0;
        if (idx >= g.visPageFirst - 4 && idx <= g.visPageLast + 12) {
            int keep = g.scroll;
            LayoutPages();
            int mx = MaxScroll();
            g.scroll = keep > mx ? mx : keep;
            SyncVisible();
            SyncThumbs();
            InvalidateRect(hwnd, nullptr, FALSE);
        } else {
            // 屏幕外的页探回尺寸：不能不管，否则它到用户滚到那儿之前一直是占位比例（看着被压扁）。
            // 但每探回一张就全量重排太费，攒起来 120ms 排一次。
            g.layoutDirty = true;
            SetTimer(hwnd, 11, 120, nullptr);
        }
        if (++szcSaveN >= 32 || g.probeNext < 0) { szcSaveN = 0; SizeCacheSave(); }
        return 0;
    }

    case WM_APP + 3: {      // 批量改图的后台线程跑完了：在这里（主线程）收尾
        KillTimer(hwnd, 10);
        g_bpBusy.store(false);
        if (!g_bpTitle.empty()) SetWindowTextW(hwnd, g_bpTitle.c_str());
        int okN = g_bpOkN.load(), skipN = g_bpSkip, failN = g_bpFailN.load();
        if (okN > 0) {
            ClearThumbDb();                 // 原图内容变了，旧缩略图缓存必须作废
            if (g.dir == g_bpDir) RefreshCurrent();   // 处理期间用户要是切了目录，就别硬拉回来
            InvalidateRect(hwnd, nullptr, FALSE);
            UpdateWindow(hwnd);
        }
        wchar_t buf[256];
        swprintf(buf, 256,
                 L"改完 %d 张（已写回原文件）。\n跳过 %d 张（gif / bmp / tif 不能原地写同格式，压缩包条目也算在内）。\n失败 %d 张。",
                 okN, skipN, failN);
        MessageBoxW(hwnd, buf, L"批量改图", MB_ICONINFORMATION);
        return 0;
    }

    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id >= IDM_ZP_BASE && id < IDM_ZP_BASE + 12) { SetZoomPct(kZPresets[id - IDM_ZP_BASE]); return 0; }
        // 标记：套上 [status] 段里第 i 个状态的 id，写回 [marks]
        if (id >= IDM_MK_BASE && id < IDM_MK_BASE + IDM_MK_MAX) {
            TabMarksLoad(true);
            int i = id - IDM_MK_BASE;
            if (i >= 0 && i < (int)g_tabSt.size()) {
                std::wstring tgt = MarkTargetPath();
                if (!tgt.empty()) {
                    TabMarkWrite(tgt, -1, g_tabSt[(size_t)i].id);
                    DiagCrumb(L"标记 " + tgt + L" = " + g_tabSt[(size_t)i].name);
                }
            }
            RefreshCurrent();
            return 0;
        }
        // 标签筛选
        if (id >= IDM_MKF_BASE && id < IDM_MKF_BASE + IDM_MK_MAX) {
            TabMarksLoad(true);
            int i = id - IDM_MKF_BASE;
            if (i >= 0 && i < (int)g_tabSt.size()) {
                g.markFilter = g_tabSt[(size_t)i].id;
                RefreshCurrent();
                SaveConfig();
            }
            return 0;
        }
        switch (id) {
        case IDM_OPEN_DIR: OpenFolderDlg(); return 0;
        case IDM_OPEN_FILE: OpenFileDlg(); return 0;
        case IDM_SORT_NAME_ASC:
        case IDM_SORT_NAME_DESC:
        case IDM_SORT_TIME_ASC:
        case IDM_SORT_TIME_DESC:
        case IDM_SORT_MARK: {
            int sm = (id == IDM_SORT_NAME_ASC) ? 0 : (id == IDM_SORT_NAME_DESC) ? 1
                     : (id == IDM_SORT_TIME_ASC) ? 2 : (id == IDM_SORT_TIME_DESC) ? 3 : 4;
            if (sm != g.sortMode) {
                g.sortMode = sm;
                RefreshCurrent();     // 重扫当前目录 / 压缩包，按新规则排（文件夹格子再按标记归一次组）
                SaveConfig();
            }
            return 0;
        }
        case IDM_3PANE: ToggleViewMode(); return 0;
        case IDM_EXTRA_OPEN: {     // 缩略图里右键的那个文件夹 / 压缩包格子
            for (size_t i = 0; i < g.extras.size(); i++)
                if (g.extras[i].path == g_markOverride) { OpenGridExtra((int)i); break; }
            return 0;
        }
        case IDM_MK_CLEAR: {
            std::wstring tgt = MarkTargetPath();
            if (!tgt.empty()) {
                TabMarkErase(tgt);
                DiagCrumb(L"清除标记 " + tgt);
            }
            RefreshCurrent();
            return 0;
        }
        case IDM_MK_NEW: {
            std::wstring name;
            if (!PromptBox(hwnd, L"新建标签", L"标签名（写进 TabExplorerC.ini 的 [status] 段）：",
                           L"新标签", name)) return 0;
            if (name.empty()) return 0;
            int nid = TabStatusAdd(name);
            if (nid < 0) {
                MessageBoxW(hwnd, L"写不进 TabExplorerC.ini：文件被占用或没有写权限。",
                            L"新建标签", MB_OK | MB_ICONWARNING);
                return 0;
            }
            DiagCrumb(L"新建标签 id=" + std::to_wstring(nid) + L" " + name);
            RefreshCurrent();
            return 0;
        }
        case IDM_MKF_ALL:
        case IDM_MKF_NOMARK: {
            g.markFilter = (id == IDM_MKF_ALL) ? -2 : -1;
            RefreshCurrent();
            SaveConfig();
            return 0;
        }
        case IDM_NEXT: { int t = TopPageIndex(); GotoPage(t + 1); return 0; }
        case IDM_PREV: { int t = TopPageIndex(); GotoPage(t > 0 ? t - 1 : 0); return 0; }
        case IDM_FULL: ToggleFullscreen(); return 0;
        case IDM_SLIDE: SetSlideshow(!g.slideshow); return 0;
        case IDM_SLIDE2:
        case IDM_SLIDE3:
        case IDM_SLIDE5:
        case IDM_SLIDE8: {
            g.slideMs = (id == IDM_SLIDE2) ? 2000 : (id == IDM_SLIDE3) ? 3000
                     : (id == IDM_SLIDE5) ? 5000 : 8000;
            if (g.slideshow) SetSlideshow(true);   // 正在放就按新间隔重开
            else SaveConfig();
            return 0;
        }
        case IDM_ACTUAL: {
            g.mode = 2;
            g.zoomPct = 100;
            DropDecoded();
            RelayoutAndRedraw();
            return 0;
        }
        case IDM_MAGNI: {
            g.magnifyOn = !g.magnifyOn;
            SaveConfig();
            RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            return 0;
        }
        case IDM_MAGZ15:
        case IDM_MAGZ20:
        case IDM_MAGZ30:
        case IDM_MAGZ40:
        case IDM_MAGZ60: {
            g.magZoom = (id == IDM_MAGZ15) ? 15 : (id == IDM_MAGZ20) ? 20 :
                        (id == IDM_MAGZ30) ? 30 : (id == IDM_MAGZ40) ? 40 : 60;
            if (!g.magnifyOn) g.magnifyOn = true;
            SaveConfig();
            RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            return 0;
        }
        case IDM_RENAME0: BatchRename(hwnd, 0); return 0;
        case IDM_RENAME1: BatchRename(hwnd, 1); return 0;
        case IDM_MULTI_ALL: {
            MultiEnsure();
            for (size_t i = 0; i < g.multi.size(); i++) g.multi[i] = 1;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case IDM_MULTI_NONE: {
            MultiClear();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case IDM_MULTI_INV: {
            MultiEnsure();
            for (size_t i = 0; i < g.multi.size(); i++) g.multi[i] = g.multi[i] ? 0 : 1;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case IDM_BATCH_L90: BatchPixels(hwnd, 0); return 0;
        case IDM_BATCH_R90: BatchPixels(hwnd, 1); return 0;
        case IDM_BATCH_FLIPV: BatchPixels(hwnd, 2); return 0;
        case IDM_BATCH_FLIPH: BatchPixels(hwnd, 3); return 0;
        case IDM_BATCH_JOIN: BatchJoin(hwnd); return 0;
        case IDM_BATCH_EXT: BatchChangeExt(hwnd); return 0;
        case IDM_BATCH_PREFIX: BatchAffix(hwnd, true); return 0;
        case IDM_BATCH_SUFFIX: BatchAffix(hwnd, false); return 0;
        case IDM_CONV_JPG: BatchConvert(hwnd, true); return 0;
        case IDM_CONV_PNG: BatchConvert(hwnd, false); return 0;
        case IDM_FIT:
        case IDM_FITW:
        case IDM_FITH:
        case IDM_FIXW:
        case IDM_UNIW: {
            g.mode = (id == IDM_FIT) ? 0 : (id == IDM_FITW) ? 4 : (id == IDM_FITH) ? 5
                     : (id == IDM_FIXW) ? 1 : 3;
            if (g.mode == 1 && g.fixedW < 200) g.fixedW = 1400;
            std::unique_lock<std::mutex> lk(g.m);
            for (size_t i = 0; i < g.pages.size(); i++) { g.pages[i].dib.Free(); g.pages[i].decodedW = 0; }
            lk.unlock();
            RelayoutAndRedraw();
            SaveConfig();
            return 0;
        }
        case IDM_ZOOM_IN:
        case IDM_ZOOM_OUT: {
            int top = TopPageIndex();
            if (top < 0) return 0;
            if (g.mode != 1) { g.mode = 1; g.fixedW = g.pages[top].dispW; }
            g.fixedW += (id == IDM_ZOOM_IN) ? 200 : -200;
            if (g.fixedW < 200) g.fixedW = 200;
            if (g.fixedW > 4096) g.fixedW = 4096;
            std::unique_lock<std::mutex> lk(g.m);
            for (size_t i = 0; i < g.pages.size(); i++) { g.pages[i].dib.Free(); g.pages[i].decodedW = 0; }
            lk.unlock();
            RelayoutAndRedraw();
            return 0;
        }
        case IDM_ROT_L: RotateCurrent(-1); return 0;
        case IDM_ROT_R: RotateCurrent(1); return 0;
        case IDM_ROT_RESET: RotateCurrent(0); return 0;
        case IDM_ROT_ALL0: RotateAllReset(); return 0;
        case IDM_FULLMENU: ShowMenu(hwnd); return 0;
        case IDM_REFRESH: RefreshCurrent(); return 0;
        case IDM_ORGANIZE: OrganizeByAuthor(hwnd); return 0;
        case IDM_ORGSET: OrgCfgBox(hwnd); return 0;
        case IDM_CONT: g.continueNext = !g.continueNext; return 0;
    case IDM_NEXTBOOK: OpenNextBook(); return 0;
    case IDM_STARTMEM: g.rememberLast = !g.rememberLast; SaveConfig(); return 0;
    case IDM_SINGLE: g.singleInst = !g.singleInst; SaveConfig(); return 0;

    case IDM_ABOUT: {
        std::wstring exe = Join(ExeDir(), L"连续看图C++.exe");
        wchar_t b[1200];
        swprintf(b, 1200,
            L"连续看图工具 · C++ 版  v%ls\n"
            L"版本日期：%ls\n"
            L"本版改动：%ls\n"
            L"编译时间：%hs %hs\n\n"
            L"程序位置：\n%ls\n\n"
            L"版本号只写在 version.h 一个文件里，\n"
            L"每次发版改那里 + 重新编译，标题栏、本框、README、exe 属性一起变。",
            APP_VER_WSTR, APP_VER_DATE_WSTR, APP_VER_NOTE_WSTR, __DATE__, __TIME__, exe.c_str());
        MessageBoxW(hwnd, b, L"关于 连续看图工具", MB_ICONINFORMATION);
        return 0;
    }
    case IDM_SETSTART: {
        std::wstring def = g.startDir.empty() ? KnownDir(FOLDERID_Documents) : g.startDir;
        std::wstring picked;
        if (PickFolder(L"选择每次启动时打开的目录", def, &picked)) {
            g.startDir = picked;
            SaveConfig();
            if (!g.rememberLast) OpenPath(picked);   // 没开「沿用上次」时立刻切过去，看得见效果
        }
        return 0;
    }
        case IDM_FIND: TreeFindPanel(); return 0;
        case IDM_HIDDEN: {
            g.showHidden = !g.showHidden;
            BuildTree();            // 目录树跟着变
            RefreshCurrent();       // 图片列表重扫一遍
            g.thumbScroll = 0;      // 刷新会沿用"原来顶部那张"，这里强制回到第一张，
            g.scroll = 0;           // 否则新出现的隐藏文件排在前面被顶出视野，看着像没生效
            GotoPage(0);
            return 0;
        }
        case IDM_THFIT0:
        case IDM_THFIT1:
        case IDM_THFIT2:
        case IDM_THFIT3: {
            g.thumbFit = id - IDM_THFIT0;
            SaveConfig();
            RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            return 0;
        }
        case IDM_GAP0:
        case IDM_GAP4:
        case IDM_GAP8:
        case IDM_GAP16:
        case IDM_GAP24: {
            int np = (id == IDM_GAP0) ? 0 : (id == IDM_GAP4) ? 4 : (id == IDM_GAP8) ? 8
                     : (id == IDM_GAP16) ? 16 : 24;
            if (np != g.pageGap) {
                g.pageGap = np;
                DropDecoded();          // 带宽变了要重排重解码
                RelayoutAndRedraw();
                SaveConfig();
            }
            return 0;
        }
        case IDM_OFFSCAN_PICK: {
            if (g.dir.empty()) {
                MessageBoxW(hwnd, L"先在左树里点开一个文件夹，再对这个文件夹做递归慢扫描。",
                            L"递归慢扫描", MB_OK | MB_ICONINFORMATION);
                return 0;
            }
            // 不打断了：StartOffScan 会先让上一轮停下再接着扫新的，点了就是切到新文件夹
            StartOffScan(g.dir);
            g.stHint = L"递归慢扫描开始（含子目录）：" + g.dir +
                (g_off.skipping ? L"（从断点接着扫）" : L"");
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case IDM_OFFSCAN_FOLLOW: {
            g.offScanFollow = !g.offScanFollow;
            SaveConfig();
            g.stHint = g.offScanFollow ? L"跟随文件夹已开：在左树点哪个文件夹就递归扫哪个"
                                       : L"跟随文件夹已关：只手动点菜单才扫";
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case IDM_DIRREC_INFO: {
            if (g.dir.empty()) {
                MessageBoxW(hwnd, L"先打开一个文件夹再查。", L"缩略图缓存状态", MB_OK | MB_ICONINFORMATION);
                return 0;
            }
            int cnt = (int)g.pages.size();
            int recTotal = 0;
            wchar_t b[1400];
            if (DirRecIsCached(g.dir, cnt, &recTotal)) {
                swprintf(b, 1400,
                         L"读过了：这个文件夹的缩略图全在库里。\n\n目录：%ls\n张数：%d 张\n\n"
                         L"目录没改动过（修改时间对得上），打开时不会再重算，全部从 thumbdb2 直接取。",
                         g.dir.c_str(), recTotal);
            } else {
                DirCacheRec r;
                if (DirRecGet(g.dir, r)) {
                    swprintf(b, 1400,
                             L"读过，但不完整或被改过。\n\n目录：%ls\n记录：%d / %d 张\n当前文件数：%d 张\n"
                             L"目录修改时间：%ls\n\n缺的会由「递归慢扫描」补上。",
                             g.dir.c_str(), r.done, r.total, cnt,
                             r.mtime == DirMTime(g.dir) ? L"没变（是文件数或完成数对不上）"
                                                        : L"变过（目录里增删/改过文件，旧记录作废）");
                } else {
                    swprintf(b, 1400,
                             L"没读过：目录表里没有这个文件夹。\n\n目录：%ls\n当前 %d 张\n\n"
                             L"右键「递归慢扫描当前文件夹（含子目录）」就会把它（连同子目录）缩完并记账。",
                             g.dir.c_str(), cnt);
                }
            }
            MessageBoxW(hwnd, b, L"缩略图缓存状态", MB_OK | MB_ICONINFORMATION);
            return 0;
        }
        case IDM_CACHE_DIR: {
            std::wstring d = CacheDir();
            std::wstring picked;
            if (PickFolder(L"选一个文件夹放缩略图缓存（可以放别的盘）", d, &picked)) {
                WritePrivateProfileStringW(L"app", L"cachedir", picked.c_str(), IniPath().c_str());
                wchar_t b[1100];
                swprintf(b, 1100,
                         L"缓存目录改为：\n%ls\n\n重启后生效。下次启动会把 thumbdb2.dat/.idx、"
                         L"thumbdir_*.idx、sizecache.dat、offscanprog.ini 一起搬过去；"
                         L"旧文件占着搬不动的话会留在原地，不影响使用。",
                         picked.c_str());
                MessageBoxW(hwnd, b, L"缓存目录", MB_OK | MB_ICONINFORMATION);
            }
            return 0;
        }
        case IDM_CACHE_OPEN: {
            std::wstring d = CacheDir();
            ShellExecuteW(hwnd, L"open", d.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        case IDM_OFFSCAN_STOP: {
            StopOffScan();
            return 0;
        }
        case IDM_OFFSCAN_RATE_BASE + 0:
        case IDM_OFFSCAN_RATE_BASE + 1:
        case IDM_OFFSCAN_RATE_BASE + 2:
        case IDM_OFFSCAN_RATE_BASE + 3: {
            int msTab[4] = { 800, 300, 120, 0 };
            int k = id - IDM_OFFSCAN_RATE_BASE;
            if (k < 0 || k > 3) k = 1;
            g.offScanMs = msTab[k];
            SaveConfig();
            wchar_t b[200];
            if (g.offScanMs == 0) swprintf(b, 200, L"递归扫描速度：全速");
            else swprintf(b, 200, L"递归扫描速度：每张歇 %d ms", g.offScanMs);
            g.stHint = b;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case IDM_OFFSCAN_INFO: {
            wchar_t b[1200];            if (g_off.dir.empty()) {
                swprintf(b, 1200, L"还没开始过递归扫描。\n\n右键 →「递归慢扫描当前文件夹（含子目录）」，"
                                  L"或者在左树里点一个文件夹并打开「跟随文件夹」开关。");
            } else {
                swprintf(b, 1200,
                         L"目录：%ls\n\n本轮已处理：%d / %d 张\n失败：%d 张\n续扫跳过：%d 张\n状态：%ls\n\n"
                         L"进度记在 exe 旁边的 offscanprog.ini，关掉再开会从断点接着扫。",
                         g_off.dir.c_str(), g_off.done.load(), g_off.total.load(), g_off.bad.load(),
                         g_off.resumeSkipped,
                         g_off.running ? L"正在扫（可点「停止」打断）" : L"已完成/已停止");
            }
            MessageBoxW(hwnd, b, L"递归慢扫描", MB_OK | MB_ICONINFORMATION);
            return 0;
        }
        case IDM_SLOWSCAN: {
            if (g.slowScan) SaveScanProgress();       // 关之前把扫到哪儿记下来
            g.slowScan = !g.slowScan;
            if (g.slowScan) StartSlowScan(true); else { KillTimer(hwnd, 16); g.stInfo = L"慢扫描已关"; }
            SaveConfig();
            UpdateStatusText();
            return 0;
        }
        case IDM_TGAP_BASE + 0:
        case IDM_TGAP_BASE + 1:
        case IDM_TGAP_BASE + 2:
        case IDM_TGAP_BASE + 3: {
            int np = (id == IDM_TGAP_BASE + 0) ? 0 : (id == IDM_TGAP_BASE + 1) ? 2
                     : (id == IDM_TGAP_BASE + 2) ? 6 : 12;
            if (np != g.thumbGap) {
                g.thumbGap = np;
                SyncThumbs();
                InvalidateRect(hwnd, nullptr, FALSE);
                SaveConfig();
            }
            return 0;
        }
        case IDM_TGAP_MANUAL: {
            std::wstring v;
            if (!PromptBox(hwnd, L"缩略图间距", L"输入 0 ~ 64（像素；0 = 格子紧贴，最好点）",
                           std::to_wstring(g.thumbGap), v)) return 0;
            int np = _wtoi(v.c_str());
            if (np < 0) np = 0;
            if (np > 64) np = 64;
            if (np != g.thumbGap) {
                g.thumbGap = np;
                SyncThumbs();
                InvalidateRect(hwnd, nullptr, FALSE);
                SaveConfig();
            }
            return 0;
        }
        case IDM_ZOOM_RESET: {
            SetZoomPct(100);
            return 0;
        }
        case IDM_ZPT_MANUAL: {
            std::wstring v;
            if (!PromptBox(hwnd, L"缩放百分比",
                           L"输入 10 ~ 1600（150 就是 1.5 倍；100 等于实际尺寸）",
                           std::to_wstring(g.mode == 2 ? g.zoomPct : 100), v))
                return 0;
            int pct = _wtoi(v.c_str());
            if (pct > 0) SetZoomPct(pct);
            return 0;
        }
        case IDM_B5: g.batch = 5; SyncVisible(); return 0;
        case IDM_B10: g.batch = 10; SyncVisible(); return 0;
        case IDM_B20: g.batch = 20; SyncVisible(); return 0;
        case IDM_EXIF: {
            g.autoExif = !g.autoExif;
            {
                std::unique_lock<std::mutex> lk(g.m);
                for (size_t i = 0; i < g.pages.size(); i++) {
                    g.pages[i].dib.Free(); g.pages[i].decodedW = 0;
                    g.pages[i].thumb.Free(); g.pages[i].thumbFailed = false; g.pages[i].thumbOrient = 0;
                }
            }
            ProbeRange(g.pages);
            LayoutPages();
            UpdateStatusText();
            InvalidateRect(hwnd, nullptr, FALSE);
            SyncVisible();
            SyncThumbs();
            return 0;
        }
        case IDM_F1: case IDM_F2: case IDM_F3: case IDM_F4: {
            g.fontLevel = id - IDM_F1 + 1;
            MakeFonts();
            BuildTree();
            LayoutPages();
            UpdateStatusText();
            InvalidateRect(hwnd, nullptr, FALSE);
            SyncVisible();
            SyncThumbs();
            return 0;
        }
        case IDM_EXIT: DestroyWindow(hwnd); return 0;
        default: return 0;
        }
    }

    case WM_DESTROY: {
        SaveConfig();
        SaveScanProgress();          // 关程序前把预读扫到哪儿记下来，下次接着这个位置走
        g_off.stop = true;
        if (g_off.th.joinable()) g_off.th.join();
        {
            std::unique_lock<std::mutex> lk(g.m);
            g.quit = true;
            g.cv.notify_all();
        }
        for (size_t i = 0; i < g.workers.size(); i++)
        if (g.workers[i].joinable()) g.workers[i].join();
    if (g.worker.joinable()) g.worker.join();
        {
            std::unique_lock<std::mutex> lk(g.m);
            for (size_t i = 0; i < g.pages.size(); i++) {
                g.pages[i].dib.Free();
                g.pages[i].thumb.Free();
                for (size_t b = 0; b < g.pages[i].bands.size(); b++) g.pages[i].bands[b].Free();
                g.pages[i].bands.clear();
            }
        }
        CloseAllZips();
        if (g.backBM) DeleteObject(g.backBM);
        if (g.backDC) DeleteDC(g.backDC);
        if (g.fontUI) DeleteObject(g.fontUI);
        if (g.fontSmall) DeleteObject(g.fontSmall);
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------- 入口
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                     IID_IWICImagingFactory, (void**)&g_wic);

    SetProcessDPIAware();
    {
        HDC dc = GetDC(nullptr);
        g.dpi = GetDeviceCaps(dc, LOGPIXELSY);
        ReleaseDC(nullptr, dc);
        if (g.dpi <= 0) g.dpi = 96;
    }

    LoadConfig();
    MigrateCacheToDir();          // 第一次启用缓存目录：把散在 exe 旁边的旧缓存搬进 cache 目录
    MakeFonts();

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
    wc.lpszClassName = L"ComicViewerCpp";
    // 三色图标：exe 里 1 号图标资源，大窗口/小窗口各取合适尺寸
    wc.hIcon = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                 GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    RegisterClassExW(&wc);

    // 单开：已经有窗口就把路径递过去、自己退出，别再多开一个
    if (g.singleInst) {
        HWND other = FindOtherInstance();
        if (other) {
            int argc0 = 0;
            LPWSTR* argv0 = CommandLineToArgvW(GetCommandLineW(), &argc0);
            if (argv0) {
                if (argc0 > 1) SendPathToOther(other, std::wstring(argv0[1]));
                LocalFree(argv0);
            }
            if (IsIconic(other)) ShowWindow(other, SW_RESTORE);
            AllowSetForegroundWindow(ASFW_ANY);
            SetForegroundWindow(other);
            return 0;
        }
    }

    int cy = IniInt(L"win", L"cy", 0);
    // 默认停靠主屏工作区右侧：x 一律贴右沿，y 不再读配置，按「已经开了几个同类窗口」纵向错开，
    // 这样连开几个窗口都能看见，不会叠成一摞。
    RECT wa = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0))
        wa.right = GetSystemMetrics(SM_CXSCREEN), wa.bottom = GetSystemMetrics(SM_CYSCREEN), wa.left = wa.top = 0;
    int waW = wa.right - wa.left, waH = wa.bottom - wa.top;
    // 「启动沿用上次目录与窗口大小」没开时：宽度固定为工作区 1/5、高度占满工作区，就是右侧一条竖栏。
    // 开了才读 ini 里存的历史宽度/高度。
    int cx = g.rememberLast ? IniInt(L"win", L"cw", 0) : 0;
    if (cx <= 0) cx = waW / 5;
    if (cx < 360) cx = 360;
    if (cx > waW) cx = waW;
    if (!g.rememberLast) cy = waH;
    if (cy < 360) cy = 360;
    // 高度留出纵向错开的空间（原来满屏时每层错开都会越界被压回顶部，结果叠成一摞）
    const int STAGGER = 36;
    const int BOTTOM_MARGIN = 96;
    if (cy > waH - BOTTOM_MARGIN) cy = waH - BOTTOM_MARGIN;
    if (!g.rememberLast) cy = waH;      // 默认模式就是满高，不再留底部空档
    if (cy < 360) cy = 360;
    int opened = 0;
    {
        HWND w = nullptr;
        while ((w = FindWindowExW(nullptr, w, L"ComicViewerCpp", nullptr)) != nullptr) opened++;
        if (opened > 64) opened = 0;   // 数量异常就当没有，别算出离谱的位置
    }
    int slots = (waH - cy) / STAGGER + 1;   // 这个高度下能错开几档
    if (slots < 1) slots = 1;
    if (slots > 8) slots = 8;
    int k = opened % slots;
    // 宽度固定成一条竖栏，右沿永远对着工作区右沿；只在纵向按 36px 一档往下错开。
    int winW = cx;
    int x = wa.right - winW;
    if (x < wa.left) x = wa.left;
    int y = wa.top + k * STAGGER;
    if (y + cy > wa.bottom) y = wa.top;
    g.hwnd = CreateWindowExW(0, L"ComicViewerCpp", L"连续看图工具 · C++ 版 v" APP_VER_WSTR,
                             WS_OVERLAPPEDWINDOW | WS_VSCROLL,
                             x, y, winW, cy, nullptr, nullptr, hInst, nullptr);
    if (!g.hwnd) return 1;

    ShowWindow(g.hwnd, SW_SHOW);
    UpdateWindow(g.hwnd);
    SetTimer(g.hwnd, 8, 40, nullptr);   // 动画 webp 播放时钟（没动图时空转，开销很小）
    SetTimer(g.hwnd, 14, 2000, nullptr);   // 每 2 秒对一次 TabExplorerC 的标记表（只读、增量）
    TabMarksLoad(true);                      // 启动时先把标记表读进来

    {
        RECT rc;
        GetClientRect(g.hwnd, &rc);
        g.clientW = rc.right;
        g.clientH = rc.bottom;
    }

    g.dumpOnPaint = GetEnvironmentVariableW(L"READER_DUMP", nullptr, 0) > 0;
    {
        int n = g.decThreads;
        if (n < 1) n = 1;
        if (n > 8) n = 8;
        g.workers.clear();
        for (int i = 0; i < n; i++) g.workers.push_back(std::thread(WorkerLoop));
        LogL(L"解码线程数=" + std::to_wstring(n) + L" 缓存上限=" + std::to_wstring(g.cacheMB) + L"MB");
    }

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    g.expanded.insert(L"::quick");        // 默认展开"快速访问"和"此电脑"，像资源管理器
    g.expanded.insert(L"::computer");
    if (argc > 1) {
        OpenPath(argv[1]);                 // 命令行/拖进来的路径优先，和开关无关
    } else {
        std::wstring startAt = g.rememberLast ? g.dir : g.startDir;
        if (!g.rememberLast) g.posDir.clear();   // 不沿用上次，也就不要恢复上次的页
        if (startAt.empty()) startAt = KnownDir(FOLDERID_Documents);
        if (startAt.empty()) startAt = L"C:\\";
        DWORD attr = GetFileAttributesW(startAt.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            // 默认目录被删/改名时退回文档目录，再不行退回 C:\，别开成空白窗口
            std::wstring doc = KnownDir(FOLDERID_Documents);
            if (!doc.empty() && GetFileAttributesW(doc.c_str()) != INVALID_FILE_ATTRIBUTES) startAt = doc;
            else startAt = L"C:\\";
        }
        ExpandAncestors(startAt);
        LoadDir(startAt, nullptr);
        g.rootDir = startAt;
    }
    if (argv) LocalFree(argv);

    {
        // 自动化/批量预热入口：ini 里写 [app] offscan=<目录>，启动后先把那个目录的缩略图缩好，
        // 读完立刻删键，免得下次开又重扫一遍。菜单里的「指定文件夹慢扫描…」走的是同一套。
        wchar_t of[MAX_PATH * 2] = {0};
        GetPrivateProfileStringW(L"app", L"offscan", L"", of, MAX_PATH * 2, IniPath().c_str());
        if (of[0] && GetFileAttributesW(of) != INVALID_FILE_ATTRIBUTES) {
            WritePrivateProfileStringW(L"app", L"offscan", nullptr, IniPath().c_str());
            StartOffScan(of);
        }
    }

    // 崩溃/卡顿诊断：异常处理 + 界面心跳看门狗（日志都写在 exe 目录）
    AddVectoredExceptionHandler(1, DiagVeh);
    SetUnhandledExceptionFilter(DiagCrashFilter);
    CloseHandle(CreateThread(nullptr, 0, DiagWatchdog, nullptr, 0, nullptr));
    DiagCrumb(L"启动，目录=" + g.dir);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        InterlockedExchange(&g_uiTick, (LONG)GetTickCount());   // 心跳：万一哪条消息处理太久，看门狗能记下来
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    return 0;
}



