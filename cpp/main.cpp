// 连续看图工具 · C++ 原生版 v2（Win7 SP1 / 10 / 11 x64）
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
#include <string>
#include <map>
#include <vector>
#include <deque>
#include <set>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include "third_party/miniz.h"
#include <webp/decode.h>
#include <webp/demux.h>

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

// 「最终话 / 最后 / 完结 / 大结局 / 终章」这类收尾章节一律排到所有正常章节之后
static bool IsFinalName(const std::wstring& raw) {
    std::wstring n = raw;
    for (size_t i = 0; i < n.size(); i++) n[i] = towlower(n[i]);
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

static std::wstring ThumbCachePath(const std::wstring& key) {
    wchar_t b[64];
    swprintf(b, 64, L"%016llx.bmp", HashOf(key));
    std::wstring dir = Join(ExeDir(), L"thumbcache");
    CreateDirectoryW(dir.c_str(), nullptr);
    return Join(dir, b);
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

struct Page {
    std::wstring name;
    std::wstring fmt;
    std::wstring sizeText;
    std::wstring fsPath;    // 磁盘文件；zip 条目时为空
    int zipIdx;             // zip 条目序号，-1 表示不是 zip
    int zipArc;             // 所属 g.zips 下标
    int srcIdx;             // 所属 source 下标
    int frameIdx;           // 多页 gif/tiff 的帧号（0 起）
    int rot;                // 阅读视角旋转，0..3 = 0/90/180/270 度
    int natW, natH;         // 已按 EXIF 摆正后的原始像素
    int orientation;
    bool failed;
    int dispW, dispH, y;
    Dib dib;                // 不分片的整页位图
    int decodedW;
    std::deque<Dib> bands;  // 分片位图
    std::vector<char> bandReady, bandPend;
    int bandCount;          // 0 = 不分片
    int bandDispH;          // 每片显示高
    int bandsDone;
    Dib thumb;
    bool thumbFailed;
    Page() : zipIdx(-1), zipArc(-1), srcIdx(0), frameIdx(0), rot(0), natW(0), natH(0),
             orientation(1), failed(false), dispW(0), dispH(0), y(0), decodedW(0),
             bandCount(0), bandDispH(0), bandsDone(0), thumbFailed(false) {}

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

struct Job { int idx; int kind; int targetW; int gen; int band; };  // kind 0=正图 1=缩略图，band<0 整页

struct App {
    HWND hwnd;
    std::wstring dir;
    std::wstring rootDir;
    std::wstring arcLabel;

    std::vector<Page> pages;
    int totalH, scroll, clientW, clientH, statusH;

    int fontLevel, batch;
    bool autoExif;
    int mode;
    int fixedW;

    int orgSep;        // 归类分隔符位掩码：1=空格 2=下划线 4=竖线
    int orgKeep;       // 归组后子目录名：1=保留原名（作者 漫画名） 0=只留漫画名
    int pageGap;       // 页与页之间的间距（像素，0 = 紧贴）
    int viewMode;      // 0 单栏 1 三栏
    int treeW, thumbW;
    bool treeWUser, thumbWUser;    // 宽度是否由用户手拖过（拖过的就不再随字号重算）
    int dragSplit;                 // 正在拖的分隔条：0 无 1 树/缩略图之间 2 缩略图/正图之间
    int dragX0, dragTree0, dragThumb0;
    int selIndex;                  // 手动选中的页（右键/点击缩略图），旋转作用在它上面

    std::vector<TreeNode> nodes;
    std::set<std::wstring> expanded;
    int treeScroll, thumbScroll;

    HFONT fontUI, fontSmall;
    int uiPx, smallPx, dpi, rowH;

    std::thread worker;
    std::mutex m;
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
    std::wstring stHint;

    std::vector<ZipArc*> zips;     // 所有打开过的 zip/cbz（连读时要多个并存）
    std::vector<Source> sources;   // 当前播放列表：当前书 + 连读追加的下一本
    int curSrc;
    bool continueNext;             // 连读下一本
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

    App() : hwnd(nullptr), totalH(0), scroll(0), clientW(0), clientH(0), statusH(26),
            fontLevel(2), batch(10), autoExif(false), mode(0), fixedW(1400),
            orgSep(7), orgKeep(1), pageGap(8),
            viewMode(0), treeW(280), thumbW(220), treeWUser(false), thumbWUser(false),
            dragSplit(0), dragX0(0), dragTree0(0), dragThumb0(0), selIndex(-1),
            treeScroll(0), thumbScroll(0),
            fontUI(nullptr), fontSmall(nullptr), uiPx(14), smallPx(13), dpi(96), rowH(24),
            quit(false), gen(0), backDC(nullptr), backBM(nullptr), backW(0), backH(0),
            stHint(L"滚轮连续看图 · 双击切三栏 · 右键出菜单 · 拖图片/压缩包进来直接打开"),
            curSrc(0), continueNext(true), appending(false), zoomPct(100), posPage(0),
            pendingRestore(true) {}
};

static App g;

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

// 前置声明
static void BuildTree();
static void GotoPage(int idx);
static void UpdateStatusText();
static void LoadDir(const std::wstring& dir, const std::wstring* jumpTo);
static void SyncThumbs();
static void SaveConfig();
static void ExpandAncestors(const std::wstring& dir);
static void FeedIfNearEnd();

// ---------------------------------------------------------------- WIC
// 阅读视角旋转用的变换（rot: 1=左转90 2=180 3=右转90）
static WICBitmapTransformOptions RotToTransform(int rot) {
    if (rot == 1) return WICBitmapTransformRotate270;
    if (rot == 2) return WICBitmapTransformRotate180;
    if (rot == 3) return WICBitmapTransformRotate90;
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

    WICBitmapTransformOptions opt;
    if (OrientToTransform(orient, &opt)) ApplyRotate(&src, opt);
    ApplyRotate(&src, RotToTransform(rot));

    UINT sw = 0, sh = 0;
    if (FAILED(src->GetSize(&sw, &sh)) || sw == 0 || sh == 0) { src->Release(); return false; }
    int W = (int)sw, H = (int)sh;

    int tw = (targetW > 0 && targetW < W) ? targetW : W;
    if (tw < 1) tw = 1;
    if (tw > 8192) tw = 8192;

    int y0 = 0, hh = H;
    bool cropped = false;
    if (band >= 0 && fullShownH > 0 && bandShownH > 0) {
        int d0 = band * bandShownH;
        int d1 = d0 + bandShownH;
        if (d1 > fullShownH) d1 = fullShownH;
        if (d0 > fullShownH) d0 = fullShownH;
        y0 = (int)((long long)d0 * H / fullShownH);
        int y1 = (int)((long long)d1 * H / fullShownH);
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > H) y1 = H;
        hh = y1 - y0;
        cropped = true;
    }

    int th = (int)((long long)hh * tw / W);
    if (th < 1) th = 1;

    const long long kMaxPix = 48LL * 1000 * 1000;
    if ((long long)tw * th > kMaxPix) {
        double k = sqrt((double)kMaxPix / ((double)tw * (double)th));
        tw = (int)(tw * k); th = (int)(th * k);
        if (tw < 1) tw = 1;
        if (th < 1) th = 1;
    }

    if (cropped) {
        Com<IWICBitmapClipper> clip;
        WICRect rc = { 0, y0, W, hh };
        if (FAILED(g_wic->CreateBitmapClipper(&clip)) || FAILED(clip->Initialize(src, &rc))) {
            src->Release();
            return false;
        }
        IWICBitmapSource* ns = clip.p;
        ns->AddRef();
        src->Release();
        src = ns;
    }

    if (tw != W) {
        Com<IWICBitmapScaler> sc;
        if (SUCCEEDED(g_wic->CreateBitmapScaler(&sc)) &&
            SUCCEEDED(sc->Initialize(src, tw, th, (WICBitmapInterpolationMode)4))) {
            IWICBitmapSource* ns = sc.p;
            ns->AddRef();
            src->Release();
            src = ns;
        }
    }

    Com<IWICFormatConverter> conv;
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
    if (arc < 0 || arc >= (int)g.zips.size() || !g.zips[arc]->open) return false;
    size_t len = 0;
    void* p = mz_zip_reader_extract_to_heap(&g.zips[arc]->z, (mz_uint)idx, &len, 0);
    if (!p) return false;
    out.assign((unsigned char*)p, (unsigned char*)p + len);
    mz_free(p);
    return true;
}

static bool PageImageBytes(const Page& p, std::vector<unsigned char>& out) {
    out.clear();
    if (p.zipIdx >= 0) return ZipEntryData(p.zipArc, p.zipIdx, out);
    HANDLE h = CreateFileW(p.fsPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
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
    return got == out.size();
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

static bool DecodePage(const Page& p, int targetW, int orient, int band, Dib& out) {
    if (IsWebpPage(p)) {
        std::vector<unsigned char> data;
        if (PageImageBytes(p, data)) {
            Com<IWICBitmap> bmp;
            if (WebpDecodeBitmap(data.data(), data.size(), bmp))
                return DecodeFrameEx(bmp.p, targetW, orient, p.rot, band, p.bandDispH, p.dispH, out);
        }
    }
    bool ok = false;
    if (p.zipIdx >= 0) {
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
static void WorkerLoop() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(g.m);
            while (!g.quit && g.q.empty()) g.cv.wait(lk);
            if (g.quit) return;
            job = g.q.front(); g.q.pop_front();
            if (job.gen != g.gen || job.idx < 0 || job.idx >= (int)g.pages.size()) continue;
        }

        Page src;               // 只带来源信息，整页拷贝会连位图一起搬
        std::wstring cacheKey;
        {
            std::unique_lock<std::mutex> lk(g.m);
            if (job.gen != g.gen || job.idx >= (int)g.pages.size()) continue;
            Page& pg = g.pages[job.idx];
            if (job.kind == 0 && job.band >= 0) {
                if (job.band >= pg.bandCount) continue;
                if (!pg.bandReady.empty() && pg.bandReady[job.band]) continue;
            }
            src.fsPath = pg.fsPath;
            src.zipIdx = pg.zipIdx;
            src.zipArc = pg.zipArc;
            src.frameIdx = pg.frameIdx;
            src.rot = pg.rot;
            src.bandDispH = pg.bandDispH;
            src.dispH = pg.dispH;
            src.orientation = g.autoExif ? pg.orientation : 1;
            if (job.kind == 1) {
                wchar_t b[32];
                swprintf(b, 32, L"|%d|%d", pg.rot, job.targetW);
                cacheKey = (pg.zipIdx >= 0 && pg.zipArc >= 0 && pg.zipArc < (int)g.zips.size()
                            ? g.zips[pg.zipArc]->path + L"#" + pg.name
                            : pg.fsPath) + L"|" + pg.sizeText + b + (g.autoExif ? L"|e" : L"|n");
            }
        }

        Dib d;
        bool ok = false;
        if (job.kind == 1 && !cacheKey.empty()) {
            Dib c;
            if (LoadBmp32(ThumbCachePath(cacheKey), c)) { d = c; ok = true; }
        }
        if (!ok) ok = DecodePage(src, job.targetW, src.orientation, job.band, d);
        if (ok && job.kind == 1 && !cacheKey.empty()) SaveBmp32(ThumbCachePath(cacheKey), d);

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
                        int dw = d.w;                 // 必须在移动之前取宽，否则被搬空成 0
                        pg.dib.Free();
                        pg.dib = d;
                        pg.decodedW = ok ? dw : 0;
                        pg.failed = !ok;
                        if (job.idx < (int)g.pendPage.size()) g.pendPage[job.idx] = 0;
                    }
                } else {
                    pg.thumb.Free();
                    pg.thumb = d;
                    pg.thumbFailed = !ok;
                    if (job.idx < (int)g.pendThumb.size()) g.pendThumb[job.idx] = 0;
                    PostMessageW(g.hwnd, WM_APP + 2, (WPARAM)job.idx, 0);
                }
            } else {
                d.Free();
            }
        }
        PostMessageW(g.hwnd, WM_APP + 1, (WPARAM)job.idx, 0);
    }
}

// ---------------------------------------------------------------- 布局
static int PaneLeftWidth() { return g.viewMode ? (g.treeW + g.thumbW) : 0; }
static int AreaX() { return PaneLeftWidth(); }
static int AreaW() { return g.clientW - PaneLeftWidth(); }
static int PageAreaH() { return g.clientH - g.statusH; }
// 缩略图栏按网格排：单格有最小宽，栏拖得越宽列数越多
static int ThumbPad() { return MulDiv(8, g.dpi, 96); }
static int ThumbGapPx() { return MulDiv(6, g.dpi, 96); }
static int ThumbMinCellW() { return MulDiv(108, g.dpi, 96); }
static int ThumbCols() {
    int inner = g.thumbW - 2 * ThumbPad();
    int gap = ThumbGapPx();
    if (inner < 1) return 1;
    int c = (inner + gap) / (ThumbMinCellW() + gap);
    return c < 1 ? 1 : c;
}
static int ThumbCellW() {
    int inner = g.thumbW - 2 * ThumbPad();
    int gap = ThumbGapPx();
    int c = ThumbCols();
    int w = (inner - (c - 1) * gap) / c;
    return w < 40 ? 40 : w;
}
static int ThumbImgW() {          // 缩略图位图目标宽（缓存 key 也用它）
    int w = ThumbCellW() - ThumbPad() * 2;
    return w < 32 ? 32 : w;
}
static int ThumbRows() {
    int c = ThumbCols();
    return ((int)g.pages.size() + c - 1) / c;
}
static int ThumbImgH() {
    int cellW = ThumbCellW();
    int imgH = (int)(cellW * 0.78);
    return imgH < 40 ? 40 : imgH;
}
static int ThumbCellH() { return ThumbImgH() + g.smallPx + MulDiv(20, g.dpi, 96); }

static const int kBandDispH = 1200;     // 每片显示高（逻辑像素）
static const int kBandTrigger = 2400;   // 显示高超过这个才分片

static void FreePageBands(Page& p) {
    for (size_t i = 0; i < p.bands.size(); i++) p.bands[i].Free();
    p.bands.clear();
    p.bandReady.clear();
    p.bandPend.clear();
    p.bandsDone = 0;
}

static void LayoutPages() {
    int areaW = AreaW();
    if (areaW < 40) areaW = 40;
    int gp = g.pageGap;
    if (gp < 0) gp = 0;
    if (gp > 60) gp = 60;
    int y = gp;                       // 顶部同样留 gp，0 时第一张紧贴窗口上沿
    for (size_t i = 0; i < g.pages.size(); i++) {
        Page& p = g.pages[i];
        int ew = p.effW();
        int eh = p.effH();
        if (ew <= 0) ew = 1;
        if (eh <= 0) eh = 1;
        int dw;
        if (g.mode == 2) dw = (int)((long long)ew * g.zoomPct / 100);
        else if (g.mode == 1) dw = g.fixedW;
        else {
            dw = areaW - 2 * gp;      // 左右各留 gp，0 时图片满宽
            if (dw > ew) dw = ew;
        }
        if (dw < 16) dw = 16;
        double k = (double)dw / ew;
        int dh = (int)(eh * k);
        if (dh < 16) dh = 16;
        p.dispW = dw; p.dispH = dh; p.y = y;

        int nb = dh > kBandTrigger ? (dh + kBandDispH - 1) / kBandDispH : 0;
        if (nb != p.bandCount) {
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
}

static int MaxScroll() {
    int m = g.totalH - PageAreaH();
    return m > 0 ? m : 0;
}

static int MaxTreeScroll() {
    int m = (int)g.nodes.size() * g.rowH - PageAreaH();
    return m > 0 ? m : 0;
}

static int MaxThumbScroll() {
    int m = ThumbRows() * ThumbCellH() - PageAreaH();
    return m > 0 ? m : 0;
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
    FeedIfNearEnd();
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
    int top = g.scroll, bottom = g.scroll + PageAreaH();
    int ahead = g.batch > 0 ? g.batch : 6;
    long long budget = 700LL * 1000 * 1000;
    long long used = 0;
    std::unique_lock<std::mutex> lk(g.m);
    if ((int)g.pendPage.size() != (int)g.pages.size())
        g.pendPage.assign(g.pages.size(), 0);
    for (size_t i = 0; i < g.pages.size(); i++) {
        used += g.pages[i].dib.Bytes();
        for (size_t b = 0; b < g.pages[i].bands.size(); b++) used += g.pages[i].bands[b].Bytes();
    }
    int counted = 0;
    for (size_t i = 0; i < g.pages.size(); i++) {
        Page& p = g.pages[i];
        if (p.y > bottom || p.y + p.dispH < top) continue;
        if (counted++ > ahead) break;
        int want = p.dispW < 16 ? 16 : p.dispW;
        if (PageReady(p, want)) continue;
        if (p.failed) continue;
        if (g.pendPage[i]) continue;
        if (p.bandCount > 0) {
            for (int b = 0; b < p.bandCount; b++) {
                if (b >= (int)p.bandReady.size()) continue;
                if (p.bandReady[b]) continue;
                if (b < (int)p.bandPend.size() && p.bandPend[b]) continue;
                long long need = (long long)want * kBandDispH * 4;
                if (used + need > budget) break;
                used += need;
                p.bandPend[b] = 1;
                Job jb = { (int)i, 0, want, g.gen, b };
                g.q.push_back(jb);
            }
        } else {
            long long need = (long long)want * want * 4;
            if (used + need > budget) break;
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
    int lastRow = (g.thumbScroll + PageAreaH()) / cellH + 1;
    if (firstRow < 0) firstRow = 0;
    int first = firstRow * cols;
    int last = (lastRow + 1) * cols;
    if (last > (int)g.pages.size()) last = (int)g.pages.size();
    int tw = ThumbImgW();
    std::unique_lock<std::mutex> lk(g.m);
    if ((int)g.pendThumb.size() != (int)g.pages.size())
        g.pendThumb.assign(g.pages.size(), 0);
    for (int i = first; i < last; i++) {
        Page& p = g.pages[i];
        if (p.thumb.hbm || p.thumbFailed) continue;
        if (g.pendThumb[i]) continue;
        g.pendThumb[i] = 2;
        Job jb = { i, 1, tw, g.gen, -1 };
        g.q.push_back(jb);
    }
    g.cv.notify_all();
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

static void Evict() {
    long long budget = 700LL * 1000 * 1000;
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

// 只列图片文件名（排序好），不取大小，纯字符串活儿，几千个文件也很快
static bool ListImageNames(const std::wstring& dir, std::vector<std::wstring>& names) {
    names.clear();
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (fd.cFileName[0] == L'.') continue;
        if (!IsImage(fd.cFileName)) continue;
        names.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(names.begin(), names.end(), PageLess);
    return true;
}

static void MakePage(const std::wstring& dir, const std::wstring& file, const std::wstring& rel, Page& p) {
    p.name = rel.empty() ? file : (rel + L"/" + file);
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
    std::vector<std::wstring> files;
    do {
        if (fd.cFileName[0] == L'.') continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) subs.push_back(fd.cFileName);
        else files.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(subs.begin(), subs.end(), [](const std::wstring& a, const std::wstring& b) {
        bool fa = IsFinalName(a), fb = IsFinalName(b);
        if (fa != fb) return !fa;
        return NaturalCmp(a, b) < 0;
    });
    std::sort(files.begin(), files.end(), [](const std::wstring& a, const std::wstring& b) {
        bool fa = IsFinalName(a), fb = IsFinalName(b);
        if (fa != fb) return !fa;
        return NaturalCmp(a, b) < 0;
    });
    for (size_t i = 0; i < files.size(); i++) {
        if (!IsImage(files[i])) continue;
        Page p;
        p.name = rel.empty() ? files[i] : (rel + L"/" + files[i]);
        p.fsPath = Join(dir, files[i].c_str());
        std::wstring e = LowerExt(files[i]);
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
    return added;
}

static void CloseAllZips() {
    for (size_t i = 0; i < g.zips.size(); i++) {
        if (g.zips[i]->open) { mz_zip_reader_end(&g.zips[i]->z); g.zips[i]->open = false; }
        if (g.zips[i]->h != INVALID_HANDLE_VALUE) { CloseHandle(g.zips[i]->h); g.zips[i]->h = INVALID_HANDLE_VALUE; }
        g.zips[i]->buf.clear();
        delete g.zips[i];
    }
    g.zips.clear();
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
    g.zips.push_back(a);
    return (int)g.zips.size() - 1;
}

static bool ListZipImages(int arc, std::vector<Page>& out) {
    out.clear();
    if (arc < 0 || arc >= (int)g.zips.size() || !g.zips[arc]->open) return false;
    struct Ent { std::wstring name; int idx; unsigned long long usize; };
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
        ents.push_back(e);
    }
    std::sort(ents.begin(), ents.end(), [](const Ent& a, const Ent& b) {
        bool fa = IsFinalName(a.name), fb = IsFinalName(b.name);
        if (fa != fb) return !fa;
        return NaturalCmp(a.name, b.name) < 0;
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

// 探测单页真实尺寸/朝向；frames 回传帧数，多帧展开交给调用方
static bool ProbeOne(Page& p, int& frames) {
    int w = 0, h = 0, o = 1;
    frames = 1;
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
    if (!ok) {
        p.natW = 400; p.natH = 600; p.failed = true;
        return false;
    }
    if (o >= 5 && o <= 8) { int t = w; w = h; h = t; }
    p.natW = w; p.natH = h; p.orientation = o;
    return true;
}

static void ProbeRange(std::vector<Page>& pages) {
    std::vector<Page> out;
    out.reserve(pages.size());
    for (size_t i = 0; i < pages.size(); i++) {
        Page p = pages[i];
        int frames = 1;
        if (!ProbeOne(p, frames)) {
            out.push_back(p);
            continue;
        }
        bool multi = frames > 1 && (p.fmt == L"GIF" || p.fmt == L"TIF" || p.fmt == L"TIFF" || p.fmt == L"WEBP");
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
        int frames = 1;
        ProbeOne(p, frames);
    }
}

static void ClearPages() {
    AnimClose();
    g_anim.failIdx = -99;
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

static void KickThumbs() {
    if (!g.hwnd) return;
    if (g.viewMode && ThumbGap()) {
        SyncThumbs();
        SetTimer(g.hwnd, 7, 400, nullptr);
    } else {
        KillTimer(g.hwnd, 7);
    }
}

// ---------------------------------------------------------------- 三栏分隔条拖动
// 缩略图命中：从坐标算出第几页，落在格子外返回 -1
static int ThumbHitTest(int x, int y) {
    if (!g.viewMode || g.pages.empty()) return -1;
    int cellW = ThumbCellW(), cellH = ThumbCellH(), cols = ThumbCols();
    int gap = ThumbGapPx(), pad = ThumbPad();
    int relX = x - g.treeW - pad;
    if (relX < 0) return -1;
    int col = relX / (cellW + gap);
    if (col >= cols) return -1;
    if (relX - col * (cellW + gap) >= cellW) return -1;   // 落在格间缝里
    int row = (y + g.thumbScroll) / cellH;
    if (row < 0) return -1;
    int idx = row * cols + col;
    if (idx < 0 || idx >= (int)g.pages.size()) return -1;
    return idx;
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
    int minThumb = MulDiv(100, g.dpi, 96);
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
    int added = FeedMore(kFirstBatch);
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
        int want = (TopPageIndex() / cols) * ThumbCellH();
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

static void AfterLoad(const std::wstring* jumpToName) {
    ProbeRange(g.pages);
    g.selIndex = -1;
    LayoutPages();
    g.scroll = 0;
    UpdateScrollBar();
    UpdateStatusText();
    BuildTree();
    InvalidateRect(g.hwnd, nullptr, FALSE);
    SyncVisible();
    SyncThumbs();
    KickThumbs();
    if (jumpToName) {
        for (size_t i = 0; i < g.pages.size(); i++) {
            if (_wcsicmp(g.pages[i].name.c_str(), jumpToName->c_str()) == 0 ||
                _wcsicmp(g.pages[i].fsPath.c_str(), jumpToName->c_str()) == 0) {
                ScrollTo(g.pages[i].y);
                if (g.viewMode) {
                    g.thumbScroll = ((int)i / ThumbCols()) * ThumbCellH();
                    int tm = MaxThumbScroll();
                    if (g.thumbScroll > tm) g.thumbScroll = tm;
                }
                UpdateStatusText();
                break;
            }
        }
    }
    if (!jumpToName && g.pendingRestore) {
        g.pendingRestore = false;
        if (!g.posDir.empty() && _wcsicmp(g.posDir.c_str(), g.dir.c_str()) == 0 &&
            g.posPage > 0 && g.posPage < (int)g.pages.size())
            GotoPage(g.posPage);
    }
}

static void ResetSources() {
    CloseAllZips();
    g.sources.clear();
    g.curSrc = 0;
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
    ClearPages();
    ResetSources();
    g.dir = dir;
    g.rootDir = dir;
    ExpandAncestors(dir);
    g.arcLabel.clear();
    PushSource(0, dir, FileNameOf(dir), dir, -1);
    FeedReset();
    g.feedCurDir = dir;
    ListImages(dir, g.pages, kFirstBatch, &g.feedNames);    // 先只读前 5 张
    g.feedDone = g.feedNames.empty();
    if (g.pages.empty()) {
        // 点了盘符/大目录时不要深扫（会卡界面），只往下找少量层；
        // 子目录也是一批一批喂，不是一次全扫完
        bool isRootDrive = !dir.empty() && dir[dir.size() - 1] == L'\\' && dir.size() <= 3;
        CollectSubDirs(dir, L"", g.feedSubs, isRootDrive ? 1 : 3);
        g.feedRecursive = true;
        g.feedDone = g.feedSubs.empty();
        FeedMore(kFirstBatch);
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
}

static bool LoadZipFile(const std::wstring& path) {
    ClearPages();
    ResetSources();
    g.dir = DirNameOf(path);
    g.arcLabel = FileNameOf(path);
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
        if (fd.cFileName[0] == L'.') continue;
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

static bool LoadExtArchive(const std::wstring& path) {
    ClearPages();
    ResetSources();
    std::wstring err;
    std::wstring out = ExtractArchive(path, &err);
    if (out.empty()) {
        g.dir = DirNameOf(path);
        g.arcLabel = FileNameOf(path);
        g.stFile = L"需要解压工具";
        g.stInfo = err;
        BuildTree();
        UpdateScrollBar();
        InvalidateRect(g.hwnd, nullptr, FALSE);
        return false;
    }
    g.dir = DirNameOf(path);
    g.arcLabel = FileNameOf(path);
    ExpandAncestors(g.dir);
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
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (fd.cFileName[0] == L'.') continue;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) continue;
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
        if (fd.cFileName[0] == L'.') continue;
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
        if (fd.cFileName[0] == L'.') continue;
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
    LogL(L"BuildTree nodes=" + std::to_wstring(g.nodes.size()) + L" ms=" + std::to_wstring(GetTickCount() - tBuild));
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

static void UpdateStatusText() {
    int idx = TopPageIndex();
    if (idx >= 0 && idx < (int)g.pages.size()) {
        Page& p = g.pages[idx];
        g.stFile = p.name;
        wchar_t b[220];
        swprintf(b, 220, L"%dx%d   %ls   %ls", p.effW(), p.effH(), p.sizeText.c_str(), p.fmt.c_str());
        g.stInfo = b;
        swprintf(b, 220, L"第 %d/%d%s 页", idx + 1, (int)g.pages.size(), g.feedDone ? L"" : L"+");
        g.stPage = b;
        if (p.rot == 1 || p.rot == 3) g.stPage += L"  ·  已旋转";
        else if (p.rot == 2) g.stPage += L"  ·  已倒转";
        std::wstring lab;
        if (p.srcIdx >= 0 && p.srcIdx < (int)g.sources.size()) lab = g.sources[p.srcIdx].label;
        if (lab.empty()) lab = g.arcLabel;
        if (!lab.empty()) g.stPage += L"  ·  " + lab;
        if (g.mode == 1) swprintf(b, 220, L"宽 %dpx", p.dispW);
        else {
            int ew = p.effW() > 0 ? p.effW() : 1;
            int zoom = (int)(p.dispW * 100.0 / ew + 0.5);
            swprintf(b, 220, L"%d%%", zoom);
        }
        g.stZoom = b;
    } else {
        g.stFile = g.dir.empty() ? L"未打开图片" : L"这个位置没有图片";
        g.stInfo = g.dir;
        g.stPage.clear();
        g.stZoom.clear();
    }
}

static void PaintTree(HDC dc, int x0, int y0, int w, int h) {
    RECT bg = { x0, y0, x0 + w, y0 + h };
    HBRUSH hb = CreateSolidBrush(RGB(0xFA, 0xFA, 0xFA));
    FillRect(dc, &bg, hb);
    DeleteObject(hb);

    int rowH = g.rowH;
    int firstRow = g.treeScroll / rowH;
    int lastRow = (g.treeScroll + h) / rowH + 1;
    if (lastRow > (int)g.nodes.size()) lastRow = (int)g.nodes.size();

    for (int i = firstRow; i < lastRow; i++) {
        TreeNode& n = g.nodes[i];
        int y = y0 + i * rowH - g.treeScroll;
        bool sel = n.isFile
            ? (!g.arcLabel.empty() && _wcsicmp(n.name.c_str(), g.arcLabel.c_str()) == 0 &&
               _wcsicmp(DirNameOf(n.path).c_str(), g.dir.c_str()) == 0)
            : (!g.dir.empty() && _wcsicmp(n.path.c_str(), g.dir.c_str()) == 0);
        if (sel) {
            RECT r = { x0, y, x0 + w, y + rowH };
            HBRUSH hb2 = CreateSolidBrush(RGB(0xE3, 0xEF, 0xFA));
            FillRect(dc, &r, hb2);
            DeleteObject(hb2);
        }
        int pad = 8 + n.depth * (g.uiPx / 2 + 6);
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
        bool useShell = n.isGroup || (n.iconKey.size() == 3 && n.iconKey[1] == L':');   // 组节点/盘符数量少，按真实 shell 图标
        if (!useShell) stock = n.isFile ? ArcHIcon() : FolderHIcon();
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
        int tx = ix + ipx + 4;
        int tw = w - (tx - x0) - 10;
        std::wstring t = Ellipsize(dc, g.fontSmall, n.name, tw);
        COLORREF tc = sel ? RGB(0x0B, 0x47, 0x8C)
                     : n.isFile ? RGB(0x0F, 0x62, 0xB6)
                     : n.isGroup ? RGB(0x00, 0x00, 0x00) : RGB(0x33, 0x33, 0x33);
        DrawTxt(dc, g.fontSmall, tc, tx, y + (rowH - g.smallPx) / 2, t);
    }

    HPEN pen = CreatePen(PS_SOLID, 1, RGB(0xDD, 0xDD, 0xDD));
    HGDIOBJ op = SelectObject(dc, pen);
    MoveToEx(dc, x0 + w - 1, y0, nullptr);
    LineTo(dc, x0 + w - 1, y0 + h);
    SelectObject(dc, op);
    DeleteObject(pen);
}

static void PaintThumbs(HDC dc, int x0, int y0, int w, int h) {
    RECT bg = { x0, y0, x0 + w, y0 + h };
    HBRUSH hb = CreateSolidBrush(RGB(0xF3, 0xF3, 0xF3));
    FillRect(dc, &bg, hb);
    DeleteObject(hb);
    if (g.pages.empty()) return;

    int cellW = ThumbCellW(), cellH = ThumbCellH(), cols = ThumbCols();
    int gap = ThumbGapPx(), pad = ThumbPad();
    int imgW = ThumbImgW(), imgH = ThumbImgH();
    int cur = TopPageIndex();

    int firstRow = g.thumbScroll / cellH;
    int lastRow = (g.thumbScroll + h) / cellH + 1;
    if (lastRow > ThumbRows()) lastRow = ThumbRows();
    int first = firstRow * cols;
    int last = lastRow * cols;

    for (int i = first; i < last && i < (int)g.pages.size(); i++) {
        Page& p = g.pages[i];
        int row = i / cols, col = i % cols;
        int cx = x0 + pad + col * (cellW + gap);
        int cy = y0 + row * cellH - g.thumbScroll;
        RECT cell = { cx, cy + 3, cx + cellW, cy + cellH - 3 };
        bool sel = (i == cur);
        bool marked = (i == g.selIndex);      // 手动选中（右键/单击缩略图）的那页
        HBRUSH cb = CreateSolidBrush(sel ? RGB(0xDC, 0xEA, 0xFB)
                                   : marked ? RGB(0xFF, 0xF5, 0xDC) : RGB(0xFF, 0xFF, 0xFF));
        FillRect(dc, &cell, cb);
        DeleteObject(cb);
        if (sel) {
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
        if (p.thumb.bits) {
            int dw = imgW, dh = imgH;
            double k = (double)p.thumb.w / (p.thumb.h > 0 ? p.thumb.h : 1);
            if (k > (double)imgW / imgH) dh = (int)(imgW / k);
            else dw = (int)(imgH * k);
            if (dw < 1) dw = 1;
            if (dh < 1) dh = 1;
            int dx = ix + (imgW - dw) / 2, dy = iy + (imgH - dh) / 2;
            DrawDib(dc, dx, dy, dw, dh, p.thumb);
            drew = true;
        }
        lk.unlock();
        if (!drew) {
            RECT ir = { ix, iy, ix + imgW, iy + imgH };
            HBRUSH gb = CreateSolidBrush(p.thumbFailed ? RGB(0xE8, 0xD5, 0xD5) : RGB(0xDF, 0xDF, 0xDF));
            FillRect(dc, &ir, gb);
            DeleteObject(gb);
        }
        std::wstring cap = Ellipsize(dc, g.fontSmall, FileNameOf(p.name), cellW - 8);
        DrawTxt(dc, g.fontSmall, RGB(0x55, 0x55, 0x55), cx + 4, cy + cellH - g.smallPx - 6, cap);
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
        bool animPage = (g_anim.pageIdx == (int)i && g_anim.frame.bits && p.bandCount == 0);
        if (animPage) {
            DrawDib(dc, ax, y, p.dispW, p.dispH, g_anim.frame);
            drawn = 1;
        } else {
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
    x += TxtW(g.backDC, g.fontSmall, f) + 16;
    if (!g.stInfo.empty() && x < rightLimit) {
        std::wstring s = Ellipsize(g.backDC, g.fontSmall, g.stInfo, rightLimit - x - 16);
        DrawTxt(g.backDC, g.fontSmall, RGB(0x66, 0x66, 0x66), x, ty, s);
        x += TxtW(g.backDC, g.fontSmall, s) + 16;
    }
    if (x < rightLimit) DrawTxt(g.backDC, g.fontSmall, RGB(0x66, 0x66, 0x66), x, ty, g.stPage);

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

static void SaveConfig() {
    std::wstring f = IniPath();
    RECT r;
    GetWindowRect(g.hwnd, &r);
    wchar_t b[64];
    swprintf(b, 64, L"%d", r.left); WritePrivateProfileStringW(L"win", L"x", b, f.c_str());
    swprintf(b, 64, L"%d", r.top); WritePrivateProfileStringW(L"win", L"y", b, f.c_str());
    swprintf(b, 64, L"%d", r.right - r.left); WritePrivateProfileStringW(L"win", L"cx", b, f.c_str());
    swprintf(b, 64, L"%d", r.bottom - r.top); WritePrivateProfileStringW(L"win", L"cy", b, f.c_str());
    WritePrivateProfileStringW(L"app", L"dir", g.dir.c_str(), f.c_str());
    WritePrivateProfileStringW(L"app", L"root", g.rootDir.c_str(), f.c_str());
    swprintf(b, 64, L"%d", g.fontLevel); WritePrivateProfileStringW(L"app", L"font", b, f.c_str());
    swprintf(b, 64, L"%d", g.batch); WritePrivateProfileStringW(L"app", L"batch", b, f.c_str());
    swprintf(b, 64, L"%d", g.autoExif ? 1 : 0); WritePrivateProfileStringW(L"app", L"exif", b, f.c_str());
    swprintf(b, 64, L"%d", g.mode); WritePrivateProfileStringW(L"app", L"mode", b, f.c_str());
    swprintf(b, 64, L"%d", g.fixedW); WritePrivateProfileStringW(L"app", L"width", b, f.c_str());
    swprintf(b, 64, L"%d", g.viewMode); WritePrivateProfileStringW(L"app", L"view", b, f.c_str());
    int top = TopPageIndex();
    if (top < 0) top = 0;
    swprintf(b, 64, L"%d", top); WritePrivateProfileStringW(L"app", L"pos", b, f.c_str());
    swprintf(b, 64, L"%d", g.continueNext ? 1 : 0); WritePrivateProfileStringW(L"app", L"cont", b, f.c_str());
    swprintf(b, 64, L"%d", g.zoomPct); WritePrivateProfileStringW(L"app", L"zoom", b, f.c_str());
    swprintf(b, 64, L"%d", g.treeW); WritePrivateProfileStringW(L"app", L"treew", b, f.c_str());
    swprintf(b, 64, L"%d", g.thumbW); WritePrivateProfileStringW(L"app", L"thumbw", b, f.c_str());
    swprintf(b, 64, L"%d", g.orgSep); WritePrivateProfileStringW(L"app", L"orgsep", b, f.c_str());
    swprintf(b, 64, L"%d", g.orgKeep); WritePrivateProfileStringW(L"app", L"orgkeep", b, f.c_str());
    swprintf(b, 64, L"%d", g.pageGap); WritePrivateProfileStringW(L"app", L"gap", b, f.c_str());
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
    g.autoExif = IniInt(L"app", L"exif", 0) != 0;
    g.mode = IniInt(L"app", L"mode", 0);
    g.fixedW = IniInt(L"app", L"width", 1400);
    g.viewMode = 0;   // 启动一律「浏览图」单栏，需要三栏双击/右键切换
    g.posPage = IniInt(L"app", L"pos", 0);
    g.continueNext = IniInt(L"app", L"cont", 1) != 0;
    g.zoomPct = IniInt(L"app", L"zoom", 100);
    g.orgSep = IniInt(L"app", L"orgsep", 7);      // 默认：空格 / 下划线 / 竖线 都识别
    g.orgKeep = IniInt(L"app", L"orgkeep", 1);    // 默认：组内保留原名「作者 漫画名」
    g.pageGap = IniInt(L"app", L"gap", 8);        // 页间距，0 = 图与图紧贴
    if (g.orgSep < 1 || g.orgSep > 7) g.orgSep = 7;
    if (g.orgKeep != 0 && g.orgKeep != 1) g.orgKeep = 1;
    if (g.pageGap < 0) g.pageGap = 0;
    if (g.pageGap > 60) g.pageGap = 60;
    if (g.mode != 0 && g.mode != 1) g.mode = 0;
    if (g.viewMode != 0 && g.viewMode != 1) g.viewMode = 0;
    if (g.batch != 5 && g.batch != 10 && g.batch != 20) g.batch = 10;
    if (g.fontLevel < 1 || g.fontLevel > 4) g.fontLevel = 2;
    if (g.fixedW < 200) g.fixedW = 200;
    if (g.zoomPct < 40) g.zoomPct = 40;
    if (g.zoomPct > 400) g.zoomPct = 400;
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
    IDM_GAP0, IDM_GAP4, IDM_GAP8, IDM_GAP16, IDM_GAP24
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

static void ShowMenu(HWND hwnd) {
    POINT pt;
    GetCursorPos(&pt);
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_OPEN_DIR, L"打开文件夹…");
    AppendMenuW(m, MF_STRING, IDM_OPEN_FILE, L"打开文件…（图片 / zip / cbz / 7z / rar）");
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
    AppendMenuW(m, MF_STRING, IDM_ORGANIZE, L"按作者整理…（「作者 漫画名」→ 作者\\原名）");
    AppendMenuW(m, MF_STRING, IDM_ORGSET, L"归类模式设置…（分隔符 / 组内命名）");
    AppendMenuW(m, MF_STRING | (g.continueNext ? MF_CHECKED : 0), IDM_CONT, L"读完自动接下本");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_ZOOM_IN, L"放大");
    AppendMenuW(m, MF_STRING, IDM_ZOOM_OUT, L"缩小");
    AppendMenuW(m, MF_STRING | (g.mode == 0 ? MF_CHECKED : 0), IDM_FIT, L"适应窗口");
    AppendMenuW(m, MF_STRING | (g.mode == 1 ? MF_CHECKED : 0), IDM_FIXW, L"固定图片宽度");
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
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subG, L"图间距");

    AppendMenuW(m, MF_STRING | (g.autoExif ? MF_CHECKED : 0), IDM_EXIF, L"自动纠正方向（EXIF）");

    HMENU subF = CreatePopupMenu();
    AppendMenuW(subF, MF_STRING | (g.fontLevel == 1 ? MF_CHECKED : 0), IDM_F1, L"小");
    AppendMenuW(subF, MF_STRING | (g.fontLevel == 2 ? MF_CHECKED : 0), IDM_F2, L"标准");
    AppendMenuW(subF, MF_STRING | (g.fontLevel == 3 ? MF_CHECKED : 0), IDM_F3, L"大");
    AppendMenuW(subF, MF_STRING | (g.fontLevel == 4 ? MF_CHECKED : 0), IDM_F4, L"超大");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)subF, L"字号");

    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"退出");
    TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(m);
}

// 缩略图上右键：只针对这一页的小菜单
static void ShowPageMenu(HWND hwnd, int sx, int sy) {
    int idx = (g.selIndex >= 0) ? g.selIndex : TopPageIndex();
    wchar_t title[80];
    if (idx >= 0 && idx < (int)g.pages.size())
        swprintf(title, 80, L"第 %d 页", idx + 1);
    else
        wcscpy(title, L"本页");

    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | MF_DISABLED, 0, title);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    std::wstring s;
    s = L"本页左转 90°（逆时针）"; AppendMenuW(m, MF_STRING, IDM_ROT_L, s.c_str());
    s = L"本页右转 90°（顺时针）"; AppendMenuW(m, MF_STRING, IDM_ROT_R, s.c_str());
    s = L"本页转回 0°";               AppendMenuW(m, MF_STRING, IDM_ROT_RESET, s.c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    s = L"刷新（重扫当前目录 / 压缩包）"; AppendMenuW(m, MF_STRING, IDM_REFRESH, s.c_str());
    s = L"更多菜单…";                 AppendMenuW(m, MF_STRING, IDM_FULLMENU, s.c_str());
    TrackPopupMenu(m, TPM_RIGHTBUTTON, sx, sy, 0, hwnd, nullptr);
    DestroyMenu(m);
}

static void ToggleViewMode() {
    g.viewMode = g.viewMode ? 0 : 1;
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
        g.thumbScroll = (idx / ThumbCols()) * cellH;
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

static void RefreshCurrent() {
    if (g.sources.empty()) return;
    int top = TopPageIndex();
    std::wstring topName;
    if (top >= 0 && top < (int)g.pages.size()) topName = g.pages[top].name;
    Source s = g.sources[g.curSrc];
    g.pendingRestore = false;
    if (s.kind == 1) {
        LoadZipFile(s.origin);
    } else if (s.kind == 2) {
        LoadExtArchive(s.origin);
    } else {
        LoadDir(s.path, topName.empty() ? nullptr : &topName);
    }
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
        if (fd.cFileName[0] == L'.') continue;
        std::wstring n = fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (DirHasFiles(Join(parent, n.c_str()))) items.push_back(n);
        } else {
            std::wstring e = LowerExt(n);
            if (e == L"zip" || e == L"cbz") items.push_back(n);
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
    if (g.curSrc + 1 < (int)g.sources.size()) return;
    if (g.totalH - (g.scroll + PageAreaH()) > PageAreaH() / 3) return;
    g.appending = true;

    std::wstring next;
    int kind = 0;
    if (!NextSiblingBook(g.sources[g.curSrc].origin, &next, &kind)) { g.appending = false; return; }

    std::vector<Page> more;
    int arc = -1;
    if (kind == 1) {
        arc = AddZip(next);
        if (arc < 0) { g.appending = false; return; }
        ListZipImages(arc, more);
    } else {
        ListImages(next, more);
        if (more.empty()) ListImagesRecursive(next, L"", more);
    }
    if (more.empty()) { g.appending = false; return; }
    ProbeRange(more);

    int si = (int)g.sources.size();
    PushSource(kind, next, FileNameOf(next), next, arc);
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
    g.appending = false;
}

// ---------------------------------------------------------------- 对话框
static void OpenFolderDlg() {
    // 用 Vista/Win7 都有的 IFileOpenDialog + FOS_PICKFOLDERS：
    // 和资源管理器一个样，左侧「快速访问 / 此电脑 / 网络」都能用（SHBrowseForFolder 没有这些）
    Com<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IFileOpenDialog, (void**)&dlg)))
        return;
    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    dlg->SetTitle(L"选择一个放图片（或压缩包）的文件夹");
    // 把最常用的几个位置挂到对话框左侧（桌面 / 下载 / 文档 / 图片 / 上次目录），
    // 免得每次都要从「此电脑」一层层点进去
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
    if (!g.rootDir.empty()) {
        Com<IShellItem> folder;
        if (SUCCEEDED(SHCreateItemFromParsingName(g.rootDir.c_str(), nullptr,
                                                  IID_IShellItem, (void**)&folder)))
            dlg->SetFolder(folder);
    }
    if (FAILED(dlg->Show(g.hwnd))) return;
    Com<IShellItem> item;
    if (FAILED(dlg->GetResult(&item))) return;
    wchar_t* p = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) || !p) return;
    std::wstring path = p;
    CoTaskMemFree(p);
    if (!path.empty()) {
        g.rootDir = path;
        ExpandAncestors(path);
        LoadDir(path, nullptr);
    }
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
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        DragAcceptFiles(hwnd, TRUE);
        return 0;

    case WM_SIZE: {
        g.clientW = LOWORD(lp);
        g.clientH = HIWORD(lp);
        if (wp != SIZE_MINIMIZED) {
            if (g.viewMode) {
                // 正图区至少占客户区一半（且不小于 300 逻辑像素），两栏超出就压右栏
                int minTree = MulDiv(110, g.dpi, 96);
                int minThumb = MulDiv(100, g.dpi, 96);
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
                    g.treeWUser = g.thumbWUser = true;
                }
            }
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
        if (wp == 8) {          // 动画 webp 播放（当前页）
            AnimTick();
            return 0;
        }
        if (wp == 7) {
            SyncThumbs();
            SyncVisible();
            InvalidateRect(hwnd, nullptr, FALSE);
            if (!ThumbGap()) KillTimer(hwnd, 7);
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
        POINT pt;
        pt.x = GET_X_LPARAM(lp);
        pt.y = GET_Y_LPARAM(lp);
        ScreenToClient(hwnd, &pt);
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        if (GetKeyState(VK_CONTROL) & 0x8000) {
            int pct = g.zoomPct + (delta > 0 ? 10 : -10);
            if (pct < 40) pct = 40;
            if (pct > 400) pct = 400;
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
                int row = (y + g.treeScroll) / g.rowH;
                if (row >= 0 && row < (int)g.nodes.size()) {
                    TreeNode n = g.nodes[row];
                    if (n.isFile) { OpenPath(n.path); return 0; }
                    // 整行任意位置都能切换：点一下展开（并加载），再点一下收起，收起后不会换图
                    bool wasExpanded = g.expanded.count(n.path) > 0;
                    ToggleNode(row);
                    if (n.isGroup) return 0;    // 分组节点（作者 / 快速访问 / 此电脑）只做展开收起
                    if (!wasExpanded) {
                        if (DirHasImages(n.path) || !ListArchiveFiles(n.path).empty()) {
                            g.dir = n.path;
                            LoadDir(n.path, nullptr);
                        } else {
                            NoImagesText(L"这个文件夹没有图片，点左边的箭头继续往下展开");
                        }
                    }
                    return 0;
                }
                return 0;
            }
            if (x < g.treeW + g.thumbW) {
                int idx = ThumbHitTest(x, y);
                if (idx >= 0) {
                    g.selIndex = idx;
                    GotoPage(idx);
                }
                return 0;
            }
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (g.dragSplit) ApplySplitDrag(GET_X_LPARAM(lp));
        return 0;
    }

    case WM_LBUTTONUP: {
        if (g.dragSplit) EndSplitDrag();
        return 0;
    }

    case WM_SETCURSOR: {
        if (LOWORD(lp) == HTCLIENT) {
            POINT cpt;
            GetCursorPos(&cpt);
            ScreenToClient(hwnd, &cpt);
            if (SplitHitTest(cpt.x, cpt.y)) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                return TRUE;
            }
        }
        break;
    }

    case WM_LBUTTONDBLCLK: {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        if (y >= PageAreaH()) return 0;
        if (g.viewMode && x < g.treeW + g.thumbW) return 0;
        ToggleViewMode();
        return 0;
    }

    case WM_KEYDOWN: {
        int pos = g.scroll;
        int line = g.uiPx * 4;
        switch (wp) {
        case VK_NEXT: pos += PageAreaH() - line; break;
        case VK_PRIOR: pos -= PageAreaH() - line; break;
        case VK_HOME: pos = 0; break;
        case VK_END: pos = MaxScroll(); break;
        case VK_DOWN: pos += line; break;
        case VK_UP: pos -= line; break;
        case VK_ESCAPE: DestroyWindow(hwnd); return 0;
        case 'J': case VK_SPACE: { int t = TopPageIndex(); GotoPage(t + 1); return 0; }
        case 'K': { int t = TopPageIndex(); GotoPage(t > 0 ? t - 1 : 0); return 0; }
        case VK_TAB: ToggleViewMode(); return 0;
        case '[': RotateCurrent(-1); return 0;
        case ']': RotateCurrent(1); return 0;
        case VK_F5: RefreshCurrent(); return 0;
        case VK_F12: DumpBack(); return 0;
        default: return DefWindowProcW(hwnd, msg, wp, lp);
        }
        ScrollTo(pos);
        UpdateStatusText();
        Evict();
        SyncVisible();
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
                g.selIndex = idx;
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

    case WM_APP + 1:
        InvalidateRect(hwnd, nullptr, FALSE);
        SyncVisible();
        SyncThumbs();
        return 0;

    case WM_APP + 2:
        InvalidateRect(hwnd, nullptr, FALSE);
        SyncThumbs();
        return 0;

    case WM_COMMAND: {
        int id = LOWORD(wp);
        switch (id) {
        case IDM_OPEN_DIR: OpenFolderDlg(); return 0;
        case IDM_OPEN_FILE: OpenFileDlg(); return 0;
        case IDM_3PANE: ToggleViewMode(); return 0;
        case IDM_NEXT: { int t = TopPageIndex(); GotoPage(t + 1); return 0; }
        case IDM_PREV: { int t = TopPageIndex(); GotoPage(t > 0 ? t - 1 : 0); return 0; }
        case IDM_FIT:
        case IDM_FIXW: {
            g.mode = (id == IDM_FIT) ? 0 : 1;
            if (g.mode == 1 && g.fixedW < 200) g.fixedW = 1400;
            std::unique_lock<std::mutex> lk(g.m);
            for (size_t i = 0; i < g.pages.size(); i++) { g.pages[i].dib.Free(); g.pages[i].decodedW = 0; }
            lk.unlock();
            RelayoutAndRedraw();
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
        case IDM_ZOOM_RESET: {
            g.zoomPct = 100;
            g.mode = 0;
            DropDecoded();
            RelayoutAndRedraw();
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
                    g.pages[i].thumb.Free(); g.pages[i].thumbFailed = false;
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
        {
            std::unique_lock<std::mutex> lk(g.m);
            g.quit = true;
            g.cv.notify_all();
        }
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
    RegisterClassExW(&wc);

    int cx = IniInt(L"win", L"cx", 1400);
    int cy = IniInt(L"win", L"cy", 900);
    // 窗口固定贴屏幕右侧边界（工作区右沿对齐），宽度/高度沿用配置并钳到屏幕内
    RECT wa = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0))
        wa.right = GetSystemMetrics(SM_CXSCREEN), wa.bottom = GetSystemMetrics(SM_CYSCREEN), wa.left = wa.top = 0;
    int waW = wa.right - wa.left, waH = wa.bottom - wa.top;
    if (cx < 480) cx = 480;
    if (cx > waW) cx = waW;
    if (cy < 360) cy = 360;
    if (cy > waH) cy = waH;
    int x = wa.right - cx;
    if (x < wa.left) x = wa.left;
    int y = IniInt(L"win", L"y", wa.top);
    if (y == (int)CW_USEDEFAULT || y < wa.top) y = wa.top;
    if (y + cy > wa.bottom) y = wa.top;
    g.hwnd = CreateWindowExW(0, L"ComicViewerCpp", L"连续看图工具 · C++ 版 v3",
                             WS_OVERLAPPEDWINDOW | WS_VSCROLL,
                             x, y, cx, cy, nullptr, nullptr, hInst, nullptr);
    if (!g.hwnd) return 1;

    ShowWindow(g.hwnd, SW_SHOW);
    UpdateWindow(g.hwnd);
    SetTimer(g.hwnd, 8, 40, nullptr);   // 动画 webp 播放时钟（没动图时空转，开销很小）

    {
        RECT rc;
        GetClientRect(g.hwnd, &rc);
        g.clientW = rc.right;
        g.clientH = rc.bottom;
    }

    g.dumpOnPaint = GetEnvironmentVariableW(L"READER_DUMP", nullptr, 0) > 0;
    g.worker = std::thread(WorkerLoop);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    g.expanded.insert(L"::quick");        // 默认展开"快速访问"和"此电脑"，像资源管理器
    g.expanded.insert(L"::computer");
    if (argc > 1) {
        OpenPath(argv[1]);
    } else if (!g.dir.empty()) {
        DWORD attr = GetFileAttributesW(g.dir.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            ExpandAncestors(g.dir);
            LoadDir(g.dir, nullptr);
        }
    }
    if (argv) LocalFree(argv);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    return 0;
}
