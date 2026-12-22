include_guard(GLOBAL)

function(ksud_archive_libraries)
    set(archive_source_dir "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../third_party")
    if(NOT EXISTS "${archive_source_dir}/xz/CMakeLists.txt")
        message(FATAL_ERROR
            "Missing xz submodule source: ${archive_source_dir}/xz/CMakeLists.txt. "
            "Run git submodule update --init -- userspace/ksud/third_party/xz.")
    endif()
    set(ksud_xz_SOURCE_DIR "${archive_source_dir}/xz")

    set(BUILD_SHARED_LIBS OFF)
    set(BUILD_TESTING OFF)
    set(XZ_THREADS "no" CACHE STRING "" FORCE)
    set(XZ_SMALL OFF CACHE BOOL "" FORCE)
    set(XZ_CHECKS "crc32;crc64;sha256" CACHE STRING "" FORCE)
    set(XZ_ENCODERS "lzma1;lzma2;x86;arm;armthumb;arm64;riscv" CACHE STRING "" FORCE)
    set(XZ_DECODERS "lzma1;lzma2;x86;arm;armthumb;arm64;riscv" CACHE STRING "" FORCE)
    set(XZ_MICROLZMA_ENCODER OFF CACHE BOOL "" FORCE)
    set(XZ_MICROLZMA_DECODER OFF CACHE BOOL "" FORCE)
    set(XZ_LZIP_DECODER OFF CACHE BOOL "" FORCE)
    set(XZ_TOOL_XZ OFF CACHE BOOL "" FORCE)
    set(XZ_TOOL_XZDEC OFF CACHE BOOL "" FORCE)
    set(XZ_TOOL_LZMADEC OFF CACHE BOOL "" FORCE)
    set(XZ_TOOL_LZMAINFO OFF CACHE BOOL "" FORCE)
    set(XZ_TOOL_SCRIPTS OFF CACHE BOOL "" FORCE)
    set(XZ_NLS OFF CACHE BOOL "" FORCE)
    set(XZ_DOC OFF CACHE BOOL "" FORCE)
    add_subdirectory("${ksud_xz_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/third_party/xz" EXCLUDE_FROM_ALL)
    target_include_directories(liblzma PUBLIC
        $<BUILD_INTERFACE:${ksud_xz_SOURCE_DIR}/src/liblzma/api>)
    target_compile_options(liblzma PRIVATE
        -O2
        -fno-unwind-tables
        -fno-asynchronous-unwind-tables
    )
    if(NOT KSUD_DISABLE_LTO AND CMAKE_C_COMPILER_ID MATCHES "Clang")
        target_compile_options(liblzma PRIVATE -flto=full)
    endif()
endfunction()

ksud_archive_libraries()
