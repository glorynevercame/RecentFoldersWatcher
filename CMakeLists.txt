cmake_minimum_required(VERSION 3.12)
if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()
project(RecentFoldersWatcher LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(POLICY CMP0091)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
elseif(MSVC)
    foreach(flag_var
        CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_DEBUG CMAKE_CXX_FLAGS_RELEASE
        CMAKE_CXX_FLAGS_MINSIZEREL CMAKE_CXX_FLAGS_RELWITHDEBINFO)
        if(${flag_var} MATCHES "/MD")
            string(REGEX REPLACE "/MD" "/MT" ${flag_var} "${${flag_var}}")
        endif()
    endforeach()
endif()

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
