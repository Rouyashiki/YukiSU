cmake_minimum_required(VERSION 3.14)
project(ksuinit VERSION 1.0.0 LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Android" OR
   NOT CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a")
    message(FATAL_ERROR "YukiSU userspace supports Android arm64-v8a only")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Use ccache if available
find_program(CCACHE_PROGRAM ccache)
if(CCACHE_PROGRAM)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
    message(STATUS "Using ccache: ${CCACHE_PROGRAM}")
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/ClangTidy.cmake")

# Size optimization (Os + LTO).
# ksuinit is injected as /init into early ramdisk, so it must be fully static.
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -ffunction-sections -fdata-sections -fvisibility=hidden -fvisibility-inlines-hidden -fno-rtti -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables -fmerge-all-constants -fno-ident -fno-stack-protector -faddrsig -fno-semantic-interposition")
set(CMAKE_CXX_FLAGS_RELEASE "-Os -DNDEBUG -flto=full")
set(CMAKE_CXX_FLAGS_MINSIZEREL "-Os -DNDEBUG -flto=full")
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static -fuse-ld=lld -flto=full -Wl,--gc-sections -Wl,--icf=all -Wl,--strip-all -Wl,--exclude-libs,ALL -Wl,-O2 -Wl,--lto-O2 -Wl,--hash-style=gnu -Wl,--build-id=none -Wl,-z,norelro -Wl,-z,max-page-size=16384")

get_filename_component(REPO_ROOT "${CMAKE_SOURCE_DIR}/../.." ABSOLUTE)

add_executable(ksuinit
    src/main.cpp
    src/init.cpp
    src/loader.cpp
    src/log.cpp
    src/vermagic.cpp
    ${REPO_ROOT}/userspace/common/cxx_slim.cpp
)

target_include_directories(ksuinit PRIVATE src ${REPO_ROOT})
yukisu_enable_clang_tidy(ksuinit CXX)

get_filename_component(_LLVM_TOOLCHAIN_BIN "${CMAKE_CXX_COMPILER}" DIRECTORY)
find_program(LLVM_STRIP NAMES llvm-strip HINTS "${_LLVM_TOOLCHAIN_BIN}" NO_DEFAULT_PATH)
if(NOT LLVM_STRIP)
    find_program(LLVM_STRIP NAMES llvm-strip)
endif()
if(NOT LLVM_STRIP AND CMAKE_STRIP)
    set(LLVM_STRIP "${CMAKE_STRIP}")
endif()
if(LLVM_STRIP)
    add_custom_command(TARGET ksuinit POST_BUILD
        COMMAND ${LLVM_STRIP}
            --strip-all
            --remove-section=.comment
            $<TARGET_FILE:ksuinit>
    )
endif()

# Optional: UPX binary compression
option(KSUINIT_UPX "Use UPX to compress ksuinit binary" OFF)
if(KSUINIT_UPX)
    message(FATAL_ERROR "KSUINIT_UPX is incompatible with Android 16 KB page alignment")
endif()

# No external dependencies - pure C++ with POSIX/Linux APIs
