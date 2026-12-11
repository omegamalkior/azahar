@echo off
rem Job 1 (2026-11-25): libretro core with harness debug exports, separate build dir. Log: build-libretro.log
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d C:\src\azahar-120
cmake -S . -B build-libretro -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_LIBRETRO=ON -DENABLE_TESTS=OFF -DENABLE_ROOM=OFF -DENABLE_WEB_SERVICE=OFF > build-libretro.log 2>&1
if errorlevel 1 (echo CONFIGURE FAILED>>build-libretro.log & exit /b 1)
cmake --build build-libretro --config Release -j 14 --target citra_libretro >> build-libretro.log 2>&1
if errorlevel 1 (echo BUILD FAILED>>build-libretro.log & exit /b 1)
echo BUILD OK>>build-libretro.log
