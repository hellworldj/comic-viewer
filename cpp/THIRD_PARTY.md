# 第三方库与免责声明

本仓库 `cpp/` 目录下的源码依赖两个第三方库，版权归原作者，按各自许可证使用。

## miniz（源码随仓库提供）

- 位置：`cpp/third_party/`（`miniz.c` / `miniz.h` / `miniz_common.h` / `miniz_export.h` / `miniz_tdef.*` / `miniz_tinfl.*` / `miniz_zip.*`）
- 用途：读写 zip / cbz 压缩包，随机访问包内条目，不解整包到内存
- 版权：Copyright 2013-2014 RAD Game Tools and Valve Software；Copyright 2010-2014 Rich Geldreich and Tenacious Software LLC
- 许可证：MIT
- 上游：https://github.com/richgel999/miniz

## libwebp（二进制库不入库）

- 用途：解码 webp 图片
- 版权：Copyright 2010 Google Inc.
- 许可证：BSD 3-Clause
- 上游：https://chromium.googlesource.com/webm/libwebp
- 说明：`libwebp.a` / `libwebpdemux.a` / `libsharpyuv.a` 为构建产物，仓库不存放；编译前需自行准备，放到 `cpp/third_party/webp/`（`webp/*.h` 头文件 + 三个 `.a`），或改用系统已装的 libwebp 开发包。

## 项目自身免责声明

1. 本程序按「现状」提供，不附带任何明示或暗示的担保，包括但不限于适销性、特定用途适用性和不侵权担保。
2. 使用本程序产生的任何风险由使用者自行承担，包括文件被移动、重命名、转换格式、删除或损坏，以及由此带来的业务或数据损失。作者不对任何直接的、间接的、偶然的或后果性损失承担责任。
3. 本程序具备批量重命名、批量转格式、删除等会改动磁盘内容的操作。执行前请自行确认目标目录，重要文件先做备份；不要在没有备份的目录上试批量操作。
4. 程序会读写自身目录下的 `config_cpp.ini`、`sizecache.dat`、`thumbdb2.dat`、`stall.log`、`crash_*.log/.dmp` 等运行数据文件；这些文件只用于保存设置、缓存与排错信息。
5. 本程序不联网、不上传任何文件；解析压缩包、图片均由本机完成。
6. 转载、分发或再发布本程序或其衍生版本时，请保留本文件与上述第三方许可证信息。
