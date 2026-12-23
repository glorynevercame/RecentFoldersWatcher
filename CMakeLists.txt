cmake_minimum_required(VERSION 3.12)
project(RecentFoldersWatcher LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(RFW_COMMON_DEFS
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    WINVER=0x0A00
    _WIN32_WINNT=0x0A00
)

add_executable(RecentFoldersWatcher WIN32
    src/main.cpp
    src/common.cpp
    src/shell_watcher.cpp
)

target_include_directories(RecentFoldersWatcher PRIVATE src)
target_compile_definitions(RecentFoldersWatcher PRIVATE ${RFW_COMMON_DEFS})
if(MSVC)
    target_compile_options(RecentFoldersWatcher PRIVATE /W4 /permissive- /utf-8 /EHsc)
endif()
target_link_libraries(RecentFoldersWatcher PRIVATE
    ole32
    oleaut32
    shell32
    shlwapi
    user32
    advapi32
    uuid
)

add_library(RecentFoldersShellExt SHARED
    src/nse_dllmain.cpp
    src/nse_folder.cpp
    src/common.cpp
    src/nse_exports.def
)

target_include_directories(RecentFoldersShellExt PRIVATE src)
target_compile_definitions(RecentFoldersShellExt PRIVATE ${RFW_COMMON_DEFS})
if(MSVC)
    target_compile_options(RecentFoldersShellExt PRIVATE /W4 /permissive- /utf-8 /EHsc)
endif()
target_link_libraries(RecentFoldersShellExt PRIVATE
    ole32
    oleaut32
    shell32
    propsys
    user32
    advapi32
    uuid
)
