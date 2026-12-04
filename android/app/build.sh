#!/bin/bash
# 连续看图（Android）构建脚本
# 依赖：Android SDK（build-tools 34.0.0、platforms/android-34）、JDK 17、
#       以及 commons-compress / commons-io / xz / commons-lang3 四个 jar。
# 用法：SDK 路径用 ANDROID_SDK 指定，jar 放 app/libs 或用 LIBS_DIR 指定。
set -e

HERE="$(cd "$(dirname "$0")" && pwd)"
APP="$HERE"
SDK="${ANDROID_SDK:-${ANDROID_HOME:-$HOME/android/sdk}}"
BT="$SDK/build-tools/${BUILD_TOOLS:-34.0.0}"
AJ="$SDK/platforms/android-${PLATFORM:-34}/android.jar"
JDK="${JAVA_HOME:-$HOME/android/jdk}"
LIBS="${LIBS_DIR:-$APP/libs}"

for f in "$BT/aapt2" "$AJ" "$JDK/bin/javac"; do
  [ -e "$f" ] || { echo "缺少 $f（用 ANDROID_SDK / JAVA_HOME 指定路径）"; exit 1; }
done

CP="$LIBS/commons-compress-1.27.1.jar:$LIBS/commons-io-2.16.1.jar:$LIBS/xz-1.9.jar:$LIBS/commons-lang3-3.12.0.jar"
for f in $(echo "$CP" | tr ':' ' '); do
  [ -e "$f" ] || { echo "缺少依赖 $f（放 app/libs 或设 LIBS_DIR）"; exit 1; }
done

export JAVA_HOME="$JDK"
export PATH="$JDK/bin:$PATH"
cd "$APP"
rm -rf build
mkdir -p build/classes build/dex build/gen

echo "== aapt2 compile res =="
"$BT/aapt2" compile --dir res -o build/res.zip

echo "== aapt2 link =="
"$BT/aapt2" link -o build/base.apk -I "$AJ" \
  --manifest AndroidManifest.xml --java build/gen \
  --min-sdk-version 24 --target-sdk-version 34 \
  --version-code "${VERSION_CODE:-17}" --version-name "${VERSION_NAME:-1.7}" \
  build/res.zip

echo "== javac =="
find src build/gen -name '*.java' > build/sources.txt
if ! "$JDK/bin/javac" -encoding UTF-8 -source 8 -target 8 -bootclasspath "$AJ" -cp "$CP" \
  -d build/classes @build/sources.txt > build/javac.log 2>&1; then
  echo "!! javac FAILED"; grep -v "^Note:" build/javac.log | head -40; exit 1
fi
grep -v "^Note:" build/javac.log | head -5 || true

echo "== d8 =="
find build/classes -name '*.class' > build/classes.txt
"$BT/d8" --release --min-api 24 --lib "$AJ" --output build/dex @build/classes.txt \
  "$LIBS/commons-compress-1.27.1.jar" "$LIBS/commons-io-2.16.1.jar" \
  "$LIBS/xz-1.9.jar" "$LIBS/commons-lang3-3.12.0.jar"

echo "== package =="
cp build/base.apk build/unsigned.apk
(cd build/dex && zip -q -X ../unsigned.apk classes.dex)
if ! unzip -p build/unsigned.apk classes.dex > build/selfcheck.dex 2>/dev/null; then
  echo "!! 自检失败：取不到 classes.dex"; exit 1
fi
if ! "$BT/dexdump" build/selfcheck.dex 2>/dev/null | grep -q "Lcom/doubao/comic/MainActivity;"; then
  echo "!! 自检失败：dex 里没有 MainActivity"; exit 1
fi
echo "== 自检 OK：dex 含 App 类 =="

# 可选：unrar 的 JNI 原生库（不放仓库，自己编译或从发行包里取）
if [ -d "$APP/jniLibs" ]; then
  rm -rf build/lib && mkdir -p build/lib && cp -r jniLibs/* build/lib/
  (cd build && zip -q -X -r unsigned.apk lib)
else
  echo "!! 没找到 jniLibs，rar 相关功能会不可用（其余格式不受影响）"
fi

"$BT/zipalign" -f 4 build/unsigned.apk build/aligned.apk

echo "== sign =="
if [ ! -f debug.jks ]; then
  "$JDK/bin/keytool" -genkeypair -keystore debug.jks -storepass android -keypass android \
    -alias doubao -keyalg RSA -keysize 2048 -validity 10000 \
    -dname "CN=Doubao Comic, OU=Doubao, O=Doubao, L=SH, S=SH, C=CN" >/dev/null 2>&1
fi
"$BT/apksigner" sign --ks debug.jks --ks-pass pass:android --key-pass pass:android \
  --out build/comic-viewer.apk build/aligned.apk

echo "== done =="
ls -l build/comic-viewer.apk
