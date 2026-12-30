@echo off
REM Just 2.0 build script (MinGW-w64).
REM   build.bat          core only: just.exe
REM   build.bat sqlite   core + just_sqlite.dll
REM   build.bat http     core + just_http.dll (mbedTLS, see docs/libraries.md)
REM   build.bat all      everything
cd /d "%~dp0"
where gcc >nul 2>nul || (echo ERROR: gcc not found in PATH & exit /b 1)
set CFLAGS=-std=c11 -O2 -pthread -static
set PLUGIN=gcc %CFLAGS% -shared -DJUST_BUILD_PLUGIN -Isrc

echo Building core...
gcc %CFLAGS% -Wall -Wextra src/just.c src/main.c -o just.exe -Wl,--export-all-symbols -Wl,--out-implib,libjust.a -lm || exit /b 1

if /i "%1"=="sqlite" goto sqlite
if /i "%1"=="all" goto sqlite
if /i "%1"=="http" goto http
goto done

:sqlite
echo Building just_sqlite.dll...
%PLUGIN% -w -Ilibs/sqlite libs/sqlite/just_sqlite.c libs/sqlite/sqlite3.c libjust.a -o just_sqlite.dll || exit /b 1
if /i not "%1"=="all" goto done

:http
if "%MBEDTLS_DIR%"=="" (set MBED=libs/http/mbedtls) else (set MBED=%MBEDTLS_DIR%)
echo Building just_http.dll...
%PLUGIN% -I%MBED%/include libs/http/just_http.c libjust.a -o just_http.dll -L%MBED%/library -lmbedtls -lmbedx509 -lmbedcrypto -lws2_32 -lbcrypt -lcrypt32 || exit /b 1

:done
echo Build OK
