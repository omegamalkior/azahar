@echo off
rem Configure + build Azahar (Qt frontend) with MSVC + Ninja. Log: C:\src\azahar-120\build.log
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d C:\src\azahar-120
if not exist build mkdir build
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_TESTS=OFF -DENABLE_ROOM=OFF -DENABLE_WEB_SERVICE=OFF -DENABLE_QT_TRANSLATION=OFF -DENABLE_FFMPEG=OFF > build.log 2>&1
if errorlevel 1 (echo CONFIGURE FAILED>>build.log & exit /b 1)
cmake --build build --config Release -j 14 >> build.log 2>&1
if errorlevel 1 (echo BUILD FAILED>>build.log & exit /b 1)
echo BUILD OK>>build.log
