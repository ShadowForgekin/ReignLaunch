@echo off
setlocal
set MINGW=D:\winlibs-x86_64-posix-seh-gcc-16.2.0-mingw-w64ucrt-14.0.0-r2_2\mingw64\bin
set GCC=%MINGW%\g++.exe
set CC=%MINGW%\gcc.exe
set WINDRES=%MINGW%\windres.exe
set UPXTOOL=tools\upx.exe

set COMMON=-std=c++17 -Os -ffunction-sections -fdata-sections -finput-charset=UTF-8 -fexec-charset=UTF-8 -fwide-exec-charset=UTF-16LE -I. -IFL -Ithird_party/curl/include -DCURL_STATICLIB
set CURL_LIB=third_party/curl/lib
set LINKOPT=-mwindows -static -static-libgcc -static-libstdc++ -s -Wl,--gc-sections

set UPD_COMMON=-std=c++17 -Os -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections -finput-charset=UTF-8 -fexec-charset=UTF-8 -fwide-exec-charset=UTF-16LE -I. -IFL
set UPD_LINK=-mwindows -static -static-libgcc -static-libstdc++ -s -Wl,--gc-sections

echo [1/4] Updater.exe
"%WINDRES%" updater.rc -O coff -o updater_res.o || goto :err
"%GCC%" %UPD_COMMON% -c -o Updater.o Updater.cpp || goto :err
"%GCC%" %UPD_COMMON% %UPD_LINK% -o Updater.exe Updater.o updater_res.o -Wl,--start-group libfltk.a -Wl,--end-group -lwinhttp -lshell32 -lgdi32 -lcomctl32 -lwinspool -lole32 -luuid -ladvapi32 -lws2_32 -lgdiplus || goto :err
if exist "%UPXTOOL%" "%UPXTOOL%" --best --lzma Updater.exe || goto :err

echo [2/4] miniz + res
"%CC%" -Os -c miniz.c -o miniz.o || goto :err
"%WINDRES%" res.rc -O coff -o res.o || goto :err

echo [3/4] ReignLaunch.cpp
"%GCC%" %COMMON% -c -o ReignLaunch.o ReignLaunch.cpp || goto :err

echo [4/4] link
"%GCC%" %COMMON% %LINKOPT% -o ReignLaunch.exe ReignLaunch.o miniz.o res.o -Wl,--start-group libfltk.a %CURL_LIB%/libcurl.a %CURL_LIB%/libssl.a %CURL_LIB%/libcrypto.a %CURL_LIB%/libz.a %CURL_LIB%/libzstd.a %CURL_LIB%/libbrotlidec.a %CURL_LIB%/libbrotlicommon.a %CURL_LIB%/libnghttp2.a %CURL_LIB%/libnghttp3.a %CURL_LIB%/libngtcp2.a %CURL_LIB%/libngtcp2_crypto_libressl.a %CURL_LIB%/libpsl.a %CURL_LIB%/libssh2.a -Wl,--end-group -lwinhttp -lshell32 -ladvapi32 -lole32 -luuid -lgdi32 -lcomctl32 -loleaut32 -lshlwapi -lcomdlg32 -lgdiplus -lwindowscodecs -lwinspool -lws2_32 -lcrypt32 -lbcrypt -lsecur32 -liphlpapi -luserenv -lwldap32 -ldwmapi || goto :err

echo.
echo OK
goto :eof

:err
echo BUILD FAILED
exit /b 1
