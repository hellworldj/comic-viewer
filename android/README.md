# 连续看图（Android）

桌面版「连续看图 C++」的安卓移植：书柜式封面首页 + 纵向连续看图，直接读目录 / zip(cbz) / rar(cbr) / 7z，不整包解压。

## 功能

- **书柜首页**：一格一本书（一个漫画文件夹或一个压缩包），封面=用户指定图，没指定就用书里前 4 张图拼 2×2 多图封面，按框裁切填满不拉伸。
- **长按格子**：打开 / 设为封皮 / 取消封皮 / 进入这个文件夹 / 刷新封面。
- **排序**：文件名 ↑↓、修改时间 ↑↓；文件夹与压缩包恒在最上方；每个目录单独记排序。
  - 进「只有图片」的目录 → 文件名升序；
  - 进「还有子文件夹」的目录 → 沿用当前排序；
  - 返回上一级 → 还原上一层原来的排序。
- **阅读页**：纵向连续滚动，按屏宽铺满，页与页紧贴，只解码可视区；页尺寸逐页按真实像素校正，不拉扁。
- **GIF**：识别 GIF 后逐帧播放，滑出视野即停。
- **EXIF**：JPEG 的 Orientation 会被解析并旋正（手机翻拍的竖页不会躺倒）。
- **缩放**：长按画面在 1×/2× 间切换；双指捏合 1×–4×；放大后可上下滚 + 左右拖，缩回 1× 自动回正。
- **隐藏文件**：菜单里可切换「隐藏文件：显示 / 不显示」，书柜与文件浏览器同步生效。
- **存储卷**：优先用 `StorageManager.getStorageVolumes()` 找 SD 卡 / OTG，反射兜底，再退回 `/storage` 扫描。
- 崩溃日志：Java 层未捕获异常落盘，下次启动弹「上次闪退了」的堆栈摘要。

## 构建

不使用 Gradle，`aapt2 + javac + d8 + zipalign + apksigner` 一路手搓。

需要：
- Android SDK：`build-tools;34.0.0`、`platforms;android-34`
- JDK 17
- 依赖 jar（放 `app/libs/`，或用 `LIBS_DIR` 指定）：
  `commons-compress-1.27.1`、`commons-io-2.16.1`、`xz-1.9`、`commons-lang3-3.12.0`
  （注意：xz 1.10、commons-lang3 3.14 会让 d8 8.2 崩，别换）

```bash
export ANDROID_SDK=/path/to/android-sdk
export JAVA_HOME=/path/to/jdk17
cd app
bash build.sh            # 产物 build/comic-viewer.apk
```

首次构建会自动生成 `debug.jks`（storepass/keypass 均为 `android`）。要上架或长期升级请换成自己的签名库。

`jniLibs/`（unrar 的 JNI 库 `libcomicrar.so`）不在仓库里：没有它时 rar/cbr 打不开，其余格式正常。

## 权限说明

- `MANAGE_EXTERNAL_STORAGE`（安卓 11+ 的「所有文件访问」）：用于按真实路径直读压缩包、不拷贝。首次启动会引导去系统设置授权。
- `Android/data`、`Android/obb` 属于系统对每个应用强隔离的目录，即使拿到「所有文件访问」也读不到，这不是权限漏申请；把书放到其它目录即可。

## 目录

```
app/src/com/doubao/comic/
  MainActivity.java   入口、权限、文件浏览器、书柜/阅读切换、菜单
  ShelfView.java      书柜网格（自绘、滚动、长按、封面懒加载）
  CoverStore.java     封面：用户指定优先，否则多图拼合；落盘缓存
  ReaderView.java     纵向连续看图、GIF、EXIF、缩放、按可视区解码
  Sources.java        目录 / zip / zip(CC) / rar / 7z 五种图源
  Source.java         图源接口
  RarNative.java      unrar JNI 桥
  SortRule.java       排序规则与按目录记忆
  ExifX.java          JPEG EXIF Orientation 解析
  Book.java           书柜格子数据
app/AndroidManifest.xml
app/res/drawable/ic_launcher.xml   矢量图标（不往仓库塞 png）
```
