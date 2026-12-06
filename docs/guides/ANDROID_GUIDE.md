# Running SUB on Android

SUB runs on Android through **three distinct paths** depending on whether you are building a standalone CLI/tool binary, an Android UI app (APK/AAB), or running SUB directly on-device inside Termux.

---

## 1. Zero-NDK Standalone Native Binaries (Recommended for CLI, Daemons & APK Native Helpers)

`subc` emits standalone, statically linked Android ELF binaries directly from machine code — **no Android NDK, no Clang/GCC, no Bionic dynamic linker, and no libc required**.

### Supported Android Native Targets

| Target Flag | Aliases | ABI | Format & Compliance |
|---|---|---|---|
| `--target aarch64-android` | `arm64-android`, `arm64-v8a`, `android` | 64-bit ARM (modern Android phones/tablets) | Static ELF64, 16 KB `PT_LOAD` alignment (Android 15+), non-executable `PT_GNU_STACK` |
| `--target arm32-android` | `armv7-android`, `armeabi-v7a` | 32-bit ARM EABI5 | Static ELF32, 16 KB `PT_LOAD` alignment, non-executable `PT_GNU_STACK` |
| `--target x86_64-android` | `amd64-android` | 64-bit x86 (Android Studio emulators, Chromebooks) | Static ELF64, 16 KB `PT_LOAD` alignment, non-executable `PT_GNU_STACK` |
| `--target x86-android` | `i386-android` | 32-bit x86 (legacy emulators) | Static ELF32, 16 KB `PT_LOAD` alignment, non-executable `PT_GNU_STACK` |

### Why These Binaries Run Cleanly on Modern Android (Android 5–16+)

1. **No `PT_INTERP` / no Bionic dynamic loader**: Static binaries talk directly to the Linux kernel via raw syscalls (`svc #0` on ARM64/ARM32, `syscall` on x86-64, `int 0x80` on x86), avoiding Android's dynamic-linker PIE restrictions and API-level libc mismatches.
2. **Android 15+ 16 KB page-size alignment**: All `PT_LOAD` segments are aligned to `0x4000` (16 KB) so binaries load on both 4 KB and 16 KB Android kernels (Pixel 8/9+, Android 15/16 Google Play requirement).
3. **SELinux / W^X compliance**: Every Android target emits a non-executable `PT_GNU_STACK` (`PF_R | PF_W`) header and never requests `RWX` memory.

### Cross-Compile & Run via ADB

```bash
# On Linux, macOS, or Windows (no Android NDK needed!)
./subc hello.sb --target aarch64-android -o hello_android

# Push to an Android device or emulator and run
adb push hello_android /data/local/tmp/hello_android
adb shell chmod 755 /data/local/tmp/hello_android
adb shell /data/local/tmp/hello_android
```

### Bundling Inside an Android APK (Android 10+ W^X Safe)

Android 10+ blocks executing binaries from `/data/data/<pkg>/files` (W^X SELinux policy), **but explicitly allows executing ELF binaries packaged as `lib<name>.so` inside `jniLibs/<abi>/`** (unpacked into `applicationInfo.nativeLibraryDir` with `apk_data_file` / `system_file` exec labels):

```bash
mkdir -p app/src/main/jniLibs/arm64-v8a app/src/main/jniLibs/x86_64
./subc worker.sb --target aarch64-android -o app/src/main/jniLibs/arm64-v8a/libsubworker.so
./subc worker.sb --target x86_64-android  -o app/src/main/jniLibs/x86_64/libsubworker.so
```

Then invoke it from Kotlin in your Android app:

```kotlin
val bin = File(context.applicationInfo.nativeLibraryDir, "libsubworker.so")
val proc = ProcessBuilder(bin.absolutePath, "arg1").redirectErrorStream(true).start()
val output = proc.inputStream.bufferedReader().readText()
val exitCode = proc.waitFor()
```

*(Ensure `android.packagingOptions.jniLibs.useLegacyPackaging = true` in `build.gradle.kts` so Android extracts the executable to `nativeLibraryDir`.)*

---

## 2. Transpiling SUB to Kotlin or Java (Android UI / Jetpack Compose Apps)

For full Android UI apps using Jetpack Compose, Activities, Sensors, Camera, or Room/SQLite, transpile SUB directly to **Kotlin** or **Java** and drop the generated source into your Android Studio / Gradle module:

```bash
# Transpile to Kotlin (recommended for modern Android / Jetpack Compose)
./sub app_logic.sb kotlin app/src/main/java/com/example/app/SubLogic.kt

# Or transpile to Java
./sub app_logic.sb java app/src/main/java/com/example/app/SubProgram.java
```

Because Kotlin and Java execute directly on ART (Android Runtime), your SUB business logic integrates natively with Views, Compose `@Composable` UI, Coroutines, and Android Jetpack libraries with zero JNI overhead.

---

## 3. Running SUB Directly On-Device in Termux (Interactive REPL & On-Phone Compiler)

You can build and run the entire SUB toolchain (`sub`, `subc`, `subi`) directly on an Android phone inside **Termux**:

```bash
pkg update && pkg install clang make git
git clone https://github.com/subhobhai943/SUB.git
cd SUB
make CC=clang all

# Run interpreter / bytecode VM directly on your phone
./subi examples/fibonacci.sb

# Compile native aarch64-android binaries directly on your phone (zero clang needed after build!)
./subc examples/fibonacci.sb -o fib
./fib
```

`native_host_target()` automatically detects `__ANDROID__` + `__aarch64__` / `__arm__` / `__x86_64__` / `__i386__`, so `./subc program.sb` produces an Android-compliant static ELF binary by default right on the phone.

---

## 4. Embedding the SUB Interpreter/VM in an Android App via JNI

If you want your Android app to **run user-written `.sb` scripts dynamically at runtime** (e.g., an on-device SUB IDE, scripting engine, or educational coding app):

1. Add `src/core/lexer.c`, `src/core/parser_enhanced.c`, `src/core/semantic.c`, `src/core/type_system.c`, `src/core/module.c`, `src/core/interpreter.c`, `src/core/vm.c`, `src/core/utils.c` to an Android Studio CMake (`CMakeLists.txt`) library (`libsub_vm.so`).
2. Expose a thin JNI bridge (`evalSub(code: String): String`) that redirects stdout to a buffer and calls the SUB bytecode VM.
3. Because the SUB core is pure portable C11 with zero external library dependencies beyond `libm`, it compiles cleanly across all Android NDK ABIs (`arm64-v8a`, `armeabi-v7a`, `x86_64`, `x86`).
