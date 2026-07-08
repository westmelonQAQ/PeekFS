cmake_minimum_required(VERSION 3.14)
project(peekfs VERSION 0.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

option(STATIC_BUILD "Build fully-static binaries (portable)" OFF)

if(STATIC_BUILD)
    set(CMAKE_CXX_FLAGS_RELEASE "-O2")
    set(CMAKE_EXE_LINKER_FLAGS "-static")
else()
    set(CMAKE_CXX_FLAGS_RELEASE "-O2 -march=native")
endif()

# ---- 共享库（scanner + index）----------------------------------------------

set(LIB_SOURCES
    src/scanner.cpp
    src/index.cpp
)

set(LIB_HEADERS
    include/file_entry.hpp
    include/scanner.hpp
    include/index.hpp
    include/config.hpp
)

add_library(flashfind_core STATIC ${LIB_SOURCES} ${LIB_HEADERS})
target_include_directories(flashfind_core PUBLIC include)
target_link_libraries(flashfind_core PUBLIC stdc++fs)

# ---- fs —— 客户端 ---------------------------------------------------------

add_executable(fs
    src/main.cpp
    src/tui.cpp
    src/daemon.cpp
    src/watcher.cpp
    src/config.cpp
)

target_link_libraries(fs PRIVATE flashfind_core pthread)

# ---- fsd —— 守护进程 ------------------------------------------------------

add_executable(fsd
    src/daemon_main.cpp
    src/daemon.cpp
    src/watcher.cpp
    src/config.cpp
)

target_link_libraries(fsd PRIVATE flashfind_core pthread)

# ---- test_index —— 单元测试 -------------------------------------------------

add_executable(test_index tests/test_index.cpp)
target_link_libraries(test_index PRIVATE flashfind_core)

# ---- 安装 -------------------------------------------------------------------

install(TARGETS fs DESTINATION bin)
install(TARGETS fsd DESTINATION bin)

