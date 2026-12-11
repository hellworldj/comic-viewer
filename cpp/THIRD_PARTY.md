# 构建依赖说明

本仓库 `cpp/` 的源码依赖两个第三方库。仓库只管源码，二进制不入库。

## miniz（源码已入库）

- 位置：`cpp/third_party/`，10 个文件：`miniz.c`、`miniz.h`、`miniz_common.h`、`miniz_export.h`、`miniz_tdef.c/.h`、`miniz_tinfl.c/.h`、`miniz_zip.c/.h`
- 作用：随机访问 zip / cbz 条目，按偏移读文件、不整包进内存
- 来源：https://github.com/richgel999/miniz （MIT，Copyright 2013-2014 RAD Game Tools and Valve Software）
- 编译：`build.bat` 第 [2/4] 步用 `gcc -std=c99 -O2` 单独编这 4 个 `.c`

## libwebp（二进制不入库，需自备）

- 作用：解码 webp
- 来源：https://chromium.googlesource.com/webm/libwebp （BSD 3-Clause，Copyright 2010 Google Inc.）
- 放到 `cpp/third_party/webp/`：
  - `webp/*.h`（`decode.h`、`demux.h`、`types.h` 等头文件，目录层级就是 `webp/webp/*.h`）
  - `libwebp.a`、`libwebpdemux.a`、`libsharpyuv.a`
- 链接参数见 `build.bat` 第 [3/4] 步：`-L third_party\webp -lwebpdemux -lwebp -lsharpyuv`
- 少了这三个 `.a` 会在链接阶段报 `cannot find -lwebp`；只缺头文件则先报 `webp/decode.h: No such file`

## 其它

- 构建环境：MinGW-w64（`build.bat` 里 `MINGW` 变量指到 `bin` 目录），静态链接 libgcc / libstdc++
- 目标系统：Windows 7 及以上（`-D_WIN32_WINNT=0x0601`）
- 仓库里的 `resources.rc` 引用 `version.h`，版本号只改 `version.h` 这一处
