@echo off
REM SPDX-License-Identifier: MIT
REM Native Windows build script using MSVC (x64 Native Tools Command Prompt).
setlocal

if not exist bin mkdir bin

set CFLAGS=/nologo /W4 /WX /O2 /D_CRT_SECURE_NO_WARNINGS /D_WIN32_WINNT=0x0600 /Iinclude
set LIBS=ws2_32.lib advapi32.lib iphlpapi.lib

cl %CFLAGS% /Fe:bin\group-plane.exe ^
  src\gp_log.c ^
  src\gp_proto.c ^
  src\gp_net_win32.c ^
  src\gp_config.c ^
  src\gp_igmp.c ^
  src\gp_gateway_win32.c ^
  src\gp_tun_win32.c ^
  src\main.c ^
  %LIBS% || exit /b 1

cl %CFLAGS% /Fe:bin\gpctl.exe ^
  src\gp_log.c ^
  src\gp_proto.c ^
  src\gp_net_win32.c ^
  src\gpctl.c ^
  %LIBS% || exit /b 1

cl %CFLAGS% /Fe:bin\mcast-dummy-driver.exe ^
  src\gp_log.c ^
  src\gp_net_win32.c ^
  tests\mcast_dummy_driver.c ^
  %LIBS% || exit /b 1

del /q *.obj 2>nul
echo Built bin\group-plane.exe, bin\gpctl.exe, and bin\mcast-dummy-driver.exe
