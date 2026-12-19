#pragma once

// WinMDV Version Information
// The one place the version is set: change these three numbers. The About
// dialog, the file properties, CMake's project(VERSION), the manifest and the
// tests all read them from here.

#define WINMDV_VERSION_MAJOR 1
#define WINMDV_VERSION_MINOR 1
#define WINMDV_VERSION_PATCH 0

#define WINMDV_VERSION_TEXT_(major, minor, patch) #major "." #minor "." #patch
#define WINMDV_VERSION_TEXT(major, minor, patch) WINMDV_VERSION_TEXT_(major, minor, patch)
#define WINMDV_VERSION_STRING WINMDV_VERSION_TEXT(WINMDV_VERSION_MAJOR, WINMDV_VERSION_MINOR, WINMDV_VERSION_PATCH)
#define WINMDV_VERSION_WSTRING L"" WINMDV_VERSION_STRING
