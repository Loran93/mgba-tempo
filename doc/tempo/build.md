# Building the Windows x64 frontend

Use a UCRT64 toolchain with GCC, Ninja, CMake, pkg-config, Qt 5 (including Multimedia and Linguist tools), SDL2, libzip, libpng, zlib and SQLite. Use a single 64-bit prefix for the compiler and libraries. The [upstream README](../../README.upstream.md) covers the other mGBA build targets.

In PowerShell, set `$prefix` to your UCRT64 installation and run the following from the source directory. Use an empty build folder.

```powershell
$prefix = 'D:/msys64/ucrt64'
$env:PATH = "$prefix/bin;$env:PATH"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ "-DCMAKE_PREFIX_PATH=$prefix" `
  "-DCMAKE_POLICY_VERSION_MINIMUM=3.5" `
  "-DCMAKE_C_FLAGS=-Wno-error=incompatible-pointer-types -Wno-error=int-conversion" `
  -DCMAKE_DISABLE_FIND_PACKAGE_SDL2=ON -DBUILD_SDL=ON -DBUILD_QT=ON `
  -DBUILD_STATIC=ON -DBUILD_SHARED=OFF -DFFBGM_SOUND_LAB=ON `
  -DUSE_FFMPEG=OFF -DUSE_LUA=OFF -DBUILD_LIBRETRO=OFF -DUSE_DISCORD_RPC=OFF
cmake --build build --target mgba-qt tas-check
```

Run the Qt frontend from the same environment. The grouped audio driver and jingle priority are enabled by default on Windows.

```powershell
& '.\build\mGBA Tempo.exe'
```

The mGBA core is linked statically. Qt, SDL and their runtime dependencies still need to be on the search path. For a portable installation, keep the platform plugins, DLLs and license files next to the executable as shipped in the release ZIP. The empty `portable.ini` enables portable settings.

The optional [replay checker](../../src/platform/qt/TAS.md) is built as `build/qt/tas-check.exe`. A Git checkout at the release tag also supplies the version shown in the About dialog.
