@echo off
REM ============================================================
REM  PaladinsIME 编译脚本  （依赖 D:\w64devkit 的 MinGW GCC）
REM  用法：双击运行，或在命令行于本目录下执行 build.bat
REM ============================================================
setlocal
set "GCC=D:\w64devkit\bin\gcc.exe"
set "OUTDIR=dlls"
set "OUT=%OUTDIR%\PaladinsIME.dll"

if not exist "%GCC%" (
  echo [错误] 未找到编译器：%GCC%
  echo 请确认已把 w64devkit 解压到 D:\w64devkit
  exit /b 1
)

if not exist "%OUTDIR%" mkdir "%OUTDIR%"

echo [编译] src\ime.c src\chat.c -^> %OUT%
"%GCC%" -shared -O2 -m64 -Wall -Wextra ^
  -static -static-libgcc ^
  -o "%OUT%" src\ime.c src\chat.c ^
  -luser32 -lgdi32 -limm32 -lkernel32 -lshell32 -lwinhttp -lmsimg32

if errorlevel 1 (
  echo [失败] 编译出错，请查看上方信息
  exit /b 1
)

REM 每次都覆盖：根目录 ime.ini 是源配置，dlls\ 里的是打包用副本
copy /y ime.ini "%OUTDIR%\ime.ini" >nul

echo.
echo [成功] 已生成 %OUT%
echo   接下来：用 Tempest 制作mod工具把 dlls\
echo   里的 PaladinsIME.dll 与 ime.ini 拖进去打包
echo   （64 子目录由打包工具自动生成）
endlocal