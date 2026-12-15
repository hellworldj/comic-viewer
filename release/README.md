# 发布产物

这里是编译好的单文件程序，直接双击运行，不需要安装。

| 文件 | 版本 | 大小 | 说明 |
|---|---|---|---|
| `连续看图C++.exe` | v3.11.15（2026-12-15） | 5,387,823 B | Win32 + GDI/GDI+，静态链接，Win7 及以上可跑 |

- 哈希：`2B6D3EB3338578AB`（`Get-FileHash -Algorithm SHA256` 前 16 位）
- 首次运行会在 exe 同级生成 `config_cpp.ini`（设置）；`thumbdb2.dat`、`thumbdir_*.idx`、`sizecache.dat`、`offscanprog.ini` 全部收在 exe 同级 `cache\` 目录（可右键「缓存目录」改到别的盘），可随时删除，程序会重建
- 排错：exe 同级 `stall.log` 记卡顿、`crash_*.log` + `crash_*.dmp` 记崩溃现场；要更详细的日志，启动前设置环境变量 `READER_LOG=1`
- 源码在 `cpp/`，构建依赖见 `cpp/THIRD_PARTY.md`；发版流程见 `cpp/README.md` 顶部

每次发版覆盖本目录的 exe，并同步更新这张表。
