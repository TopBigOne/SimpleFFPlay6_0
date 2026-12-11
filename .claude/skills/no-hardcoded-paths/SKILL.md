---
name: no-hardcoded-paths
description: Use when adding or changing CMakeLists.txt, linking FFmpeg/SDL2 or any dylib, building third-party libs (FFmpeg configure --prefix), moving library install dirs, or debugging "dyld: Library not loaded" / CMake "没找到 FFmpeg 头文件". 原则：不写死目录。
---

# 不写死目录

本项目要能换电脑、挪目录后照样编译运行。**任何路径都不能写死在产物里**：源码、CMake 缓存、可执行文件、dylib 都算。

## 规则

1. **CMake 里库的位置只从一个变量来**：`FFMPEG_PREFIX`，取值顺序是 `-DFFMPEG_PREFIX=...`、环境变量 `FFMPEG_PREFIX`、CMakeLists.txt 里的默认值。其他地方一律用 `${FFMPEG_PREFIX}/include`、`${FFMPEG_PREFIX}/lib` 拼，不要再出现别的绝对路径。
   - SDL2 用 `find_package(SDL2 CONFIG)`，不写 Homebrew Cellar 里带版本号的路径。
2. **dylib 的 install name 必须是 `@rpath/libxxx.N.dylib`**，不能是绝对路径。
   - macOS 的 dylib 内部记着自己的完整路径（install name）。链接器会把这个路径原样抄进可执行文件，库与库之间的引用也用它。如果它是绝对路径，库目录一挪，运行时就会报 `dyld: Library not loaded ... (no such file)` 并 SIGABRT，CMake 怎么配都绕不过去。
   - 可执行文件由 CMake 设 rpath：`set_target_properties(SimpleFFPlay6_0 PROPERTIES BUILD_RPATH "${FFMPEG_PREFIX}/lib")`。
3. **自己编 FFmpeg 时直接用 @rpath**：
   ```bash
   ./configure --prefix=<任意目录> --enable-shared --install-name-dir='@rpath' ...
   ```
4. **新增其他第三方 dylib 时同样处理**：install name 改成 `@rpath`，并把它的 lib 目录加进 `BUILD_RPATH`。BUILD_RPATH 可以写成列表，例如 `"${FFMPEG_PREFIX}/lib;${XXX_PREFIX}/lib"`。

## 检查方法

```bash
otool -D  <lib>.dylib                          # 库自己的 install name，应为 @rpath/...
otool -L  <lib>.dylib                          # 它依赖的同组库，应为 @rpath/...
otool -L  cmake-build-debug/SimpleFFPlay6_0    # FFmpeg 依赖应为 @rpath/...
otool -l  cmake-build-debug/SimpleFFPlay6_0 | grep -A2 LC_RPATH   # rpath 应指向 ${FFMPEG_PREFIX}/lib
```

## 已有的绝对路径 dylib 怎么修（不用重编 FFmpeg）

```bash
LIB=<FFMPEG_PREFIX>/lib
OLD=<dylib 里记录的旧目录，用 otool -D 查>
cd "$LIB" && mkdir -p ../lib_backup_orig && cp -n *.*.*.dylib ../lib_backup_orig/
for f in *.*.*.dylib; do
  install_name_tool -id "@rpath/$(basename "$(otool -D "$f" | tail -1)")" "$f"
  for dep in $(otool -L "$f" | awk 'NR>1{print $1}' | grep "^$OLD/"); do
    install_name_tool -change "$dep" "@rpath/$(basename "$dep")" "$f"
  done
  codesign -f -s - "$f"   # Apple Silicon：改过的 dylib 必须重新 ad-hoc 签名，否则加载会被拒
done
```

## 改了路径后 CMake 还用旧路径

`FFMPEG_PREFIX` 是 `CACHE` 变量，缓存里一旦有值，再改默认值也不生效。处理方法：在 CLion 里点 **Tools → CMake → Reset Cache and Reload Project**，或者删掉 `cmake-build-*/CMakeCache.txt`，或者显式传 `-DFFMPEG_PREFIX=...`。

## 排查顺序

报 `CMake Error ... 没找到 FFmpeg 头文件`：先看 `grep FFMPEG_PREFIX cmake-build-*/CMakeCache.txt`，多半是缓存里还是旧值。
报 `dyld: Library not loaded: /绝对路径/...`：先用 `otool -D` 看 install name，多半是 dylib 里写死了旧目录。
