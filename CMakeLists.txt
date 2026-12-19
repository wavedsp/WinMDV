cmake_minimum_required(VERSION 3.24)
# The version is set only in src/version.h.
file(STRINGS src/version.h WINMDV_VERSION_LINES REGEX "^#define WINMDV_VERSION_(MAJOR|MINOR|PATCH) +[0-9]+")
string(REGEX REPLACE ".*MAJOR +([0-9]+).*MINOR +([0-9]+).*PATCH +([0-9]+).*" "\\1.\\2.\\3" WINMDV_VERSION "${WINMDV_VERSION_LINES}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS src/version.h)
project(WinMDV VERSION ${WINMDV_VERSION} LANGUAGES C CXX RC)

if(NOT WIN32)
  message(FATAL_ERROR "WinMDV requires Windows.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

include(FetchContent)
# The pinned md4c is in native-dependencies.json. build.ps1 runs get-dependencies.ps1,
# which prepares native/md4c (falling back to the newest md4c if the pin disappears);
# a plain CMake configure downloads the pinned archive itself.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/native-dependencies.json" WINMDV_DEPENDENCIES)
string(JSON MD4C_URL GET "${WINMDV_DEPENDENCIES}" md4c url)
string(JSON MD4C_SHA256 GET "${WINMDV_DEPENDENCIES}" md4c sha256)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/native/md4c/src/md4c.c")
  set(FETCHCONTENT_SOURCE_DIR_MD4C "${CMAKE_CURRENT_SOURCE_DIR}/native/md4c")
endif()
FetchContent_Declare(md4c
  URL "${MD4C_URL}"
  URL_HASH SHA256=${MD4C_SHA256}
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  SOURCE_SUBDIR unused
)
FetchContent_MakeAvailable(md4c)
add_library(winmdv_parser STATIC
  "${md4c_SOURCE_DIR}/src/md4c.c"
  "${md4c_SOURCE_DIR}/src/entity.c"
)
target_include_directories(winmdv_parser PUBLIC "${md4c_SOURCE_DIR}/src")
target_compile_definitions(winmdv_parser PRIVATE _CRT_SECURE_NO_WARNINGS)

add_library(winmdv_document STATIC src/document.cpp src/highlight.cpp src/emoji.cpp)
target_include_directories(winmdv_document PUBLIC src)
target_compile_definitions(winmdv_document PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(winmdv_document PUBLIC winmdv_parser gdi32)

# The RichEdit reader and inline pictures, shared by WinMDV.exe and the
# Total Commander Lister plugin.
add_library(winmdv_reader STATIC src/reader.cpp src/pictures.cpp)
target_link_libraries(winmdv_reader PUBLIC winmdv_document ole32 windowscodecs)

# PDF pages through Windows.Data.Pdf (C++/WinRT from the Windows SDK); no extra DLL.
add_library(winmdv_pdf STATIC src/pdfengine.cpp)
target_include_directories(winmdv_pdf PUBLIC src)
target_compile_definitions(winmdv_pdf PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
target_link_libraries(winmdv_pdf PUBLIC windowsapp)

set(WINMDV_OUTPUT "${CMAKE_CURRENT_SOURCE_DIR}/bin" CACHE PATH "Executable and license output directory")
configure_file(src/app.manifest.in "${CMAKE_CURRENT_BINARY_DIR}/app.manifest" @ONLY)
add_executable(WinMDV WIN32 src/main.cpp src/helpwindow.cpp src/pdfview.cpp src/app.rc "${CMAKE_CURRENT_BINARY_DIR}/app.manifest")
target_link_libraries(WinMDV PRIVATE winmdv_reader winmdv_pdf comctl32 comdlg32 shell32 shlwapi dwmapi ole32 uxtheme windowscodecs)
set_target_properties(WinMDV PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${WINMDV_OUTPUT}"
  RUNTIME_OUTPUT_DIRECTORY_DEBUG "${WINMDV_OUTPUT}"
  RUNTIME_OUTPUT_DIRECTORY_RELEASE "${WINMDV_OUTPUT}"
)
target_compile_definitions(WinMDV PRIVATE _WIN32_WINNT=0x0A00)

# WinMDV.wlx64, the Lister plugin, built next to WinMDV.exe.
add_library(WinMDVLister SHARED src/lister.cpp src/lister.rc src/lister.def)
target_link_libraries(WinMDVLister PRIVATE winmdv_reader comctl32 shell32 uxtheme)
set_target_properties(WinMDVLister PROPERTIES
  OUTPUT_NAME WinMDV
  SUFFIX ".wlx64"
  PDB_NAME WinMDV.wlx64
  RUNTIME_OUTPUT_DIRECTORY "${WINMDV_OUTPUT}"
  RUNTIME_OUTPUT_DIRECTORY_DEBUG "${WINMDV_OUTPUT}"
  RUNTIME_OUTPUT_DIRECTORY_RELEASE "${WINMDV_OUTPUT}"
)
target_compile_definitions(WinMDVLister PRIVATE _WIN32_WINNT=0x0A00)

# WinMDV_wlx.zip: Total Commander offers to install a plugin from an archive
# with pluginst.inf at its root. `file=` names the 32-bit file; 64-bit Total
# Commander appends "64" itself.
set(WINMDV_PACKAGE "${CMAKE_CURRENT_BINARY_DIR}/lister-package")
# The build changes into WORKING_DIRECTORY before any command runs.
file(MAKE_DIRECTORY "${WINMDV_PACKAGE}")
add_custom_command(TARGET WinMDVLister POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:WinMDVLister>" "${CMAKE_CURRENT_SOURCE_DIR}/src/pluginst.inf"
    "${WINMDV_PACKAGE}"
  COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" "${WINMDV_PACKAGE}/LICENSE.txt"
  COMMAND ${CMAKE_COMMAND} -E tar cf "${WINMDV_OUTPUT}/WinMDV_wlx.zip" --format=zip
    WinMDV.wlx64 pluginst.inf LICENSE.txt
  WORKING_DIRECTORY "${WINMDV_PACKAGE}"
  VERBATIM
)

include(CTest)
if(BUILD_TESTING)
  add_executable(winmdv_tests test/document_test.cpp)
  target_link_libraries(winmdv_tests PRIVATE winmdv_document user32)
  add_test(NAME markdown_rendering COMMAND winmdv_tests)
  add_executable(winmdv_pdf_tests test/pdf_test.cpp)
  target_link_libraries(winmdv_pdf_tests PRIVATE winmdv_pdf)
  target_compile_definitions(winmdv_pdf_tests PRIVATE WINMDV_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/test/data")
  add_test(NAME pdf_rendering COMMAND winmdv_pdf_tests)
endif()

if(MSVC)
  foreach(target winmdv_document winmdv_reader winmdv_pdf WinMDV WinMDVLister)
    target_compile_options(${target} PRIVATE /W4 /WX /permissive- /utf-8 /EHsc)
  endforeach()
  if(BUILD_TESTING)
    target_compile_options(winmdv_tests PRIVATE /W4 /WX /permissive- /utf-8 /EHsc)
    target_compile_options(winmdv_pdf_tests PRIVATE /W4 /WX /permissive- /utf-8 /EHsc)
  endif()
endif()

file(MAKE_DIRECTORY "${WINMDV_OUTPUT}")
configure_file("LICENSE" "${WINMDV_OUTPUT}/LICENSE.txt" COPYONLY)
configure_file("THIRD_PARTY_NOTICES.md" "${WINMDV_OUTPUT}/THIRD_PARTY_NOTICES.md" COPYONLY)
