cmake_minimum_required(VERSION 3.24)
project(WinMDV VERSION 1.0.0 LANGUAGES C CXX RC)

if(NOT WIN32)
  message(FATAL_ERROR "WinMDV requires Windows.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

include(FetchContent)
FetchContent_Declare(md4c
  URL https://codeload.github.com/mity/md4c/tar.gz/7fc1815a5eeba2af7d6120a76202bf59f3b6e6e4
  URL_HASH SHA256=924d9a5443b7fa44a341feb027ae7bfd5db7696278920b17474799dce06ed959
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
target_link_libraries(winmdv_document PUBLIC winmdv_parser)

set(WINMDV_OUTPUT "${CMAKE_CURRENT_SOURCE_DIR}/bin" CACHE PATH "Executable and license output directory")
add_executable(WinMDV WIN32 src/main.cpp src/pictures.cpp src/app.rc src/app.manifest)
target_link_libraries(WinMDV PRIVATE winmdv_document comctl32 comdlg32 shell32 shlwapi dwmapi ole32 uxtheme windowscodecs)
set_target_properties(WinMDV PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${WINMDV_OUTPUT}"
  RUNTIME_OUTPUT_DIRECTORY_DEBUG "${WINMDV_OUTPUT}"
  RUNTIME_OUTPUT_DIRECTORY_RELEASE "${WINMDV_OUTPUT}"
)
target_compile_definitions(WinMDV PRIVATE _WIN32_WINNT=0x0A00)

include(CTest)
if(BUILD_TESTING)
  add_executable(winmdv_tests test/document_test.cpp)
  target_link_libraries(winmdv_tests PRIVATE winmdv_document user32)
  add_test(NAME markdown_rendering COMMAND winmdv_tests)
endif()

if(MSVC)
  foreach(target winmdv_document WinMDV)
    target_compile_options(${target} PRIVATE /W4 /WX /permissive- /utf-8 /EHsc)
  endforeach()
  if(BUILD_TESTING)
    target_compile_options(winmdv_tests PRIVATE /W4 /WX /permissive- /utf-8 /EHsc)
  endif()
endif()

file(MAKE_DIRECTORY "${WINMDV_OUTPUT}")
configure_file("LICENSE" "${WINMDV_OUTPUT}/LICENSE.txt" COPYONLY)
configure_file("THIRD_PARTY_NOTICES.md" "${WINMDV_OUTPUT}/THIRD_PARTY_NOTICES.md" COPYONLY)
