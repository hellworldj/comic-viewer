# 连续看图工具 · C++ 原生版 v3

用 C++ 重写的单文件漫画/图集阅读器，一套 exe 直接跑在 **Win7 SP1 / Win10 / Win11 64 位**，
不依赖 Python、不依赖 UCRT（不需要 KB2999226）、不需要 .NET / WebView2 / 管理员权限。

> 仓库里同时有 Python 版（上级目录，tkinter 实现，功能更全的起点）；这个 `cpp/` 目录是原生重写版，
> 体积小、启动快、不装 Python 也能跑。两个版本的配置文件、缓存目录互不干扰。

- 源码：[`main.cpp`](main.cpp)（Win32 + WIC 解码 + GDI 双缓冲 + miniz + libwebp，约 2900 行）
- 内置解压：[`third_party/`](third_party/)（miniz 2.2.0，只管 zip/cbz）
- 成品：[`../../releases`](../../releases)（Release 附件里的 exe，2.22 MB，静态 CRT，含内置 WebP 解码器）

## v3 相比 v2 新增

| 功能 | 说明 |
| --- | --- |
| **单页旋转** | **只转一页，绝不整本转**。三栏里在缩略图上右键 → 弹「第 N 页」小菜单：本页左转 90° / 右转 90° / 本页转回 0°；点缩略图选中某页后按 `[` `]` 同样只影响那一页。右键的那页会被橙色框标出来（当前正在看的是蓝框），所以能在不跳转的情况下选页再转。误操作用「全部页转回 0°」一键复原。旋转与 EXIF 纠正叠加不冲突 |
| **「最终话」排最后** | 自然序之上加一条规则：名字里含 最终 / 最后 / 完结 / 大结局 / 终章 / 最终回 / end / final 的条目一律沉底。目录树、图片列表、zip 条目、连读排序全部生效 |
| **读完自动接下本** | 滚到当前书末尾（距底部不足 1/3 屏）时自动把同目录的下一本（下一个文件夹或下一个 zip/cbz）追加进来，位置不跳；右键可关。7z/rar 不参与连读（要先解压） |
| **Ctrl + 滚轮缩放** | 缩放进入「百分比模式」，40%–400%，每档 10%；状态栏显示实际比例，右键「恢复 100%」一键回到适应窗口 |
| **缩略图磁盘缓存** | `exe目录\thumbcache\<hash>.bmp`，hash 覆盖路径 / 大小 / 原始像素 / EXIF / 旋转角 / 目标宽，旋转或换 EXIF 开关会自然换 key；第二次打开同一本书缩略图直接从磁盘来 |
| **超长竖图分片** | 显示高超过 2400 像素的页按 1200 像素切片解码（`IWICBitmapClipper` 按旋转后坐标裁剪再缩放），800×12000 的网漫不再一次性吃一百多 MB，翻页不卡 |
| **多页 GIF / TIFF** | `GetFrameCount` 探测多帧，按帧展开成多页（名字标 `[n/N]`），动图和多页 TIFF 能一页页看完，不再只看第一帧 |
| **右键刷新** | 重扫当前目录 / 压缩包（F5），记住当前页名，刷完跳回原来那页 |
| **记住读到哪里** | 退出时把当前页序号写进 config，下次打开**同一个目录**直接跳到上次那页（换目录不会乱跳） |
| **栏宽可拖** | 三栏的两条分隔条都能用鼠标拖：树 / 缩略图之间、缩略图 / 正图之间。移到边界时光标变 ↔，拖动实时重排正图，松手写进 config（`treew` / `thumbw`），下次打开保持；窗口缩小时自动把两栏往里收，保证正图区还有空间 |
| **超大压缩包** | zip/cbz 改成按文件随机访问（miniz 自定义 IO），不再整包读内存；实测 1.15GB / 965 页的包正常打开翻页，没有大小上限 |
| **WebP（Win7 也能看）** | 自带 libwebp 静态解码，覆盖 Win7（系统 WIC 没有 webp 解码器）/ 10 / 11；WIC 解不了的 webp（含改名的）自动回退 libwebp |

## 功能（v2 既有）

| 功能 | 说明 |
| --- | --- |
| 连续长图 | 一个文件夹里的图片按自然序（1、2、10 而不是 1、10、2）竖向连续排列 |
| 两种视图 | **默认单栏浏览图**；双击图片区切到**三栏**（目录树 + 缩略图 + 浏览图），再双击切回 |
| 目录树 | 以打开目录为根，递归列出子目录，点目录即载入该目录的图片 |
| 缩略图 | 竖列缩略图，点选即跳到对应页（同时成为"选中页"，旋转只作用于它）；滚动自动补图；右键弹这一页的旋转小菜单 |
| 压缩包直读 | zip / cbz 用内置 miniz 直接读，不落盘；7z / rar / cbr 调外部 7z.exe / WinRAR.exe / UnRAR.exe 解压到 `extract_cache\` 后读 |
| 总目录下钻 | 打开一个「只有各话子目录、自己没有图」的目录时，自动向下找图（最多 6 层），多话按自然序接上 |
| 右键菜单 | 打开文件夹/文件、三栏切换、上下张、旋转、刷新、连读开关、放大缩小、恢复 100%、适应窗口、固定宽度、预读 5/10/20、自动纠正方向、字号四档、退出 |
| 选目录框 | 用系统 `IFileOpenDialog`（资源管理器同一套），左侧有「此电脑 / 各磁盘 / 桌面 / 下载 / 文档 / 图片」，打开时停在上次那个目录；老版 `SHBrowseForFolder` 没有这些位置，只有一棵树 |
| EXIF 方向 | 可选开关，勾选后按 Orientation（1–8）自动旋转/镜像；默认不勾，按原始像素读 |
| 状态栏 | 文件名、当前像素、文件大小、格式、第 n/N 页 · 来源名 · 旋转状态、缩放比例 |
| 字号四档 | 小 / 标准 / 大 / 超大，按系统 DPI 乘算，菜单与状态栏同步（右键菜单字体同样跟随） |
| 拖放 | 把图片、文件夹或压缩包拖进窗口即打开 |
| 记忆 | 窗口位置/大小、上次目录、字号、预读张数、EXIF 开关、显示模式、读到的页码、连读开关、缩放百分比 → `config_cpp.ini` |

## 界面

三栏（目录树 + 缩略图 + 浏览图），两条分隔条都能拖：

![三栏](docs/v3-final.png)

缩略图上右键就出现这一页的旋转菜单，橙色框是你选中的那页、蓝框是正在看的那页：

![选中页旋转](docs/v6-rot-q4.png)

1.15GB / 965 页的 zip 直接读，不占内存：

![大包](docs/v5-bigzip.png)

## 操作一览

- 滚轮：上下滚；**按住 Ctrl** 滚：缩放
- 双击图片区：单栏 ⇄ 三栏
- 右键：三栏时在缩略图上右键 = 这一页的旋转小菜单（本页左/右转、转回 0°、刷新、更多菜单）；在目录树或单栏里右键 = 全部功能菜单
- 拖分隔条：三栏时把鼠标移到两条竖分隔线上，光标变 ↔，按住左右拖即可调整栏宽
- `[` / `]`：选中页左转 / 右转 90°（只转这一页）；`F5`：刷新；`J` / 空格：下一张；`K`：上一张；`Tab`：切视图
- 拖动图片/文件夹/压缩包到窗口：直接打开

## 压缩包支持说明

- `zip` / `cbz`：内置 miniz **按文件随机访问**（不再整包读进内存），包多大都能开，实测 1.15GB / 965 页正常；跳过 `__MACOSX`，条目名自然序 + 最终话沉底。
- 随机访问用自定义 IO 回调（`CreateFileW` + `SetFilePointerEx` + `ReadFile`），加水印锁串行化，解压线程和 UI 探页可以共用同一个包句柄。
- **WebP**：自带 libwebp 1.4.0（静态编进 exe，不再依赖系统解码器），Win7 / 10 / 11 都能看；系统 WIC 解不了时自动回退到 libwebp，所以被改名的 webp 也能出图。
- 条目名双解码：带 UTF-8 标志位按 UTF-8，老包（中文系统压的 GBK、无标志位）回退系统 ANSI，不会乱码。
- `7z`：需要 7-Zip（`7z.exe`）或 WinRAR（`WinRAR.exe`）。
- `rar` / `cbr`：需要 WinRAR 或 UnRAR。RAR 解压算法属 UnRAR 许可证，不能自带，只能调外部程序。
- 查找顺序：`ProgramFiles` / `ProgramFiles(x86)` / `ProgramW6432` 下的 `7-Zip`、`WinRAR`，然后 exe 同目录、`tools\`、PATH。
- 解压结果缓存在 `exe目录\extract_cache\<包名>_<时间戳>`，同包再开直接复用。

## 技术要点

- WIC 解码（`IWICImagingFactory` → 方向纠正 `IWICBitmapFlipRotator` → 阅读旋转 → 可选分片 `IWICBitmapClipper` → HighQualityCubic 缩放 → `32bppBGR` → `CreateDIBSection`）。
- WebP 走 libwebp `WebPDecodeBGRA` → `IWICBitmap_CreateBitmapFromMemory`，再复用同一套旋转/分片/缩放管线，所以 WebP 也支持分片与单页旋转。
- zip/cbz 用 miniz 自定义读回调（`m_pRead` + 文件句柄）从磁盘随机取数据，不再整包 memcpy；解压线程与 UI 探页共用一个句柄，用互斥量串行化 seek+read。
- 后台单解码线程 + 正图/缩略图两套队列 + 700MB 显存预算淘汰；分片页按片入队、按片绘制，翻页不会卡在整页解码上。
- 静态链接，产物只依赖 `GDI32 / KERNEL32 / msvcrt / ole32 / SHELL32 / USER32`，无 UCRT DLL。
- 子系统版本 5.2、`SetProcessDPIAware()`（Win7 就有），不调 Win8+ 的 PerMonitorV2。

## 自己重新编译

需要 x86_64 mingw-w64，且必须是 posix 线程模型（win32 线程模型没有 `std::thread`）。先编 miniz 四个 .c：

```bash
x86_64-w64-mingw32-gcc -std=c99 -O2 -c third_party/miniz.c -o miniz.o
x86_64-w64-mingw32-gcc -std=c99 -O2 -c third_party/miniz_tdef.c -o miniz_tdef.o
x86_64-w64-mingw32-gcc -std=c99 -O2 -c third_party/miniz_tinfl.c -o miniz_tinfl.o
x86_64-w64-mingw32-gcc -std=c99 -O2 -c third_party/miniz_zip.c -o miniz_zip.o

x86_64-w64-mingw32-g++-posix -std=c++17 -O2 -municode -mwindows \
  -static -static-libgcc -static-libstdc++ -D_WIN32_WINNT=0x0601 \
  -I <libwebp>/src -I <libwebp> \
  main.cpp miniz.o miniz_tdef.o miniz_tinfl.o miniz_zip.o <build>/libwebp.a -o 连续看图C++.exe \
  -lwindowscodecs -lole32 -luuid -loleaut32 -lshlwapi -lshell32 -lcomdlg32 -lcomctl32 -lgdi32 -luser32 -lpthread
```

libwebp 1.4.0 交叉编译（只要解码器，nine encoder 工具全关）：

```bash
cmake ../libwebp-1.4.0 -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc \
  -DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres -DCMAKE_BUILD_TYPE=Release \
  -DWEBP_BUILD_CWEBP=OFF -DWEBP_BUILD_DWEBP=OFF -DWEBP_BUILD_GIF2WEBP=OFF \
  -DWEBP_BUILD_IMG2WEBP=OFF -DWEBP_BUILD_VWEBP=OFF -DWEBP_BUILD_WEBPINFO=OFF \
  -DWEBP_BUILD_WEBPMUX=OFF -DWEBP_BUILD_EXTRAS=OFF -DWEBP_BUILD_LIBWEBPMUX=OFF
make -j8 webp

Windows 本机可用 MSYS2 / winlibs 的 mingw-w64（**一定选 msvcrt 运行时**，UCRT 版在裸 Win7 上要 KB2999226）。

## Win7 兼容性（目标：Win7 SP1 **64 位**，不做 32 位）

- PE 头：`PE32+`（x64），`SubsystemVersion 5.2`（GUI），Win7 可直接加载。
- 依赖 DLL 6 个，全部 Win7 自带；libstdc++ 与 pthread 都静态链入，没有 UCRT / MSVCP140 / winpthreads。
- 导入符号扫过，无 Win8+ API（无 `GetDpiForWindow` / `SetThreadDpiAwarenessContext` / `GetSystemMetricsForDpi` / `PathCch*` / `TaskDialogIndirect`）。DPI 只用 `SetProcessDPIAware`；选目录/选文件都走 `IFileOpenDialog`（Vista 起就有，Win7 可用）。
- 唯一没做的是 Win7 实机验证（手头没有机器），结论来自 PE 头 + 导入表静态核对 + Win11 实跑。

## 已验证 / 未验证（v3）

已实测（Win11 x64，3440×1440 @150%）：

- 目录连续浏览、三栏、缩略图、双击切换、拖放、字号/DPI；
- `双话.zip`、`vol2.zip` 内置直读，`漫画01.7z` / `vol10.rar` 走 WinRAR 解压直读，`tests/winrar-gbk.zip`（GBK 名无 UTF-8 标志位）名称画面正常；
- 单页左/右转：`排话` 目录里只转第 3 话，第 1/2/最终话保持竖版（`600×900` → `900×600`、状态栏「已旋转」），缩略图同步变横；「全部页转回 0°」恢复；
- 右键缩略图选页：右键「最终话」出现橙色选中框、正图不跳转，再发力左转命令，只有最终话横过来；
- 分隔条拖动：树栏 375 → 270、缩略图栏 293 → 400 都能拖，正图区跟着重排，宽度写入 config 下次打开保持；
- 「最终话」排序：`第1话 / 第2话 / 第13话 / 最终话` 顺序正确（自然序 + 最终话沉底）；
- 连读：`vol1`（3 页）滚到底自动接 `vol2`，页数变 6，状态栏来源切到 `vol2`，追加页尺寸正常；
- Ctrl+滚轮：100% → 140%，重解码清晰；
- 800×12000 长图：按 1200 像素分片，滚到 band3 接缝无白条、无跳错；
- 多帧 GIF（4 帧）、多页 TIFF（3 页）逐帧展开成页；
- 缩略图磁盘缓存：首次打开生成 `thumbcache\*.bmp`；
- 记住页码：关到第 2 页后重开同目录直接回到第 2 页；
- **1.15GB / 965 页的 zip**（`示例图库/大包/big1150.zip`）：直接打开，状态栏 `第 1/965 页 · big1150.zip`，8000×10000 页与缩略图正常，翻页无卡顿；
- **WebP**：900×600 与 800×2400 两张 webp 正常显示，红/绿/蓝三色块顺序正确（BGRA 通道没颠倒），zip 内 webp 同样走 libwebp。

未实测：Win7 SP1 x64 实机；多页 TIFF 中个别压缩类型（如 LZW 之外的厂商私有 tiff）可能解码失败，会显示「读取失败」占位。

## 已知取舍

- 旋转后需要重新解码，2 秒内大图会短暂显示「读取中…」。
- 拖分隔条过程中正图按旧比例拉伸显示（松手才重解码），所以拖的时候可能看着有点糊，松手即恢复清晰。
- 缩略图缓存是 32bpp BMP（每张约 400KB），一本书几千页会占若干 GB，可随时删 `thumbcache\` 目录。
- 内置 libwebp 让 exe 从 1.82MB 长到 2.16MB；解 webp 时整图解码后再裁剪分片（WebP 少见超长竖图，没做流式）。
- 动图 WebP（多帧）只显示第一帧，展帧只对 GIF/TIFF 生效。
- 连读只接 zip/cbz 与文件夹；7z/rar 因为要外部解压不参与自动接续。
