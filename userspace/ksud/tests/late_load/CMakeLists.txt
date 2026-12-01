cmake_minimum_required(VERSION 3.20)
project(ksud_late_load_tests LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_options(-UNDEBUG -include linux/types.h -ffunction-sections -fdata-sections)
add_link_options(-Wl,--gc-sections)
enable_testing()
set(KSUD_ROOT "${CMAKE_CURRENT_LIST_DIR}/../..")

add_executable(late_load_cli_test
    ../late_load_cli_test.cpp
    ${KSUD_ROOT}/src/cli_args.cpp
    ${KSUD_ROOT}/src/terminal.cpp)
add_test(NAME late_load_cli COMMAND late_load_cli_test)

add_executable(kernelsu_loader_test
    ../kernelsu_loader_test.cpp
    ${KSUD_ROOT}/src/kernelsu_loader.cpp)
target_include_directories(kernelsu_loader_test PRIVATE "${KSUD_ROOT}/../..")
target_link_options(kernelsu_loader_test PRIVATE "-Wl,--wrap=open" "-Wl,--wrap=syscall")
add_test(NAME kernelsu_loader COMMAND kernelsu_loader_test)

add_executable(ksucalls_sigsys_test
    ../ksucalls_sigsys_test.cpp
    ${KSUD_ROOT}/src/core/ksucalls.cpp)
target_include_directories(ksucalls_sigsys_test PRIVATE "${KSUD_ROOT}/../..")
add_test(NAME ksucalls_sigsys COMMAND ksucalls_sigsys_test)
# LeakSanitizer's helper inherits the test's seccomp trap for getppid.
set_tests_properties(ksucalls_sigsys PROPERTIES ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0")

add_executable(ksucalls_probe_test
    ../ksucalls_probe_test.cpp
    ${KSUD_ROOT}/src/core/ksucalls.cpp
    ${KSUD_ROOT}/src/core/feature.cpp
    ${KSUD_ROOT}/src/utils.cpp)
target_include_directories(ksucalls_probe_test PRIVATE "${KSUD_ROOT}/../..")
target_link_options(ksucalls_probe_test PRIVATE
    "-Wl,--wrap=prctl" "-Wl,--wrap=syscall" "-Wl,--wrap=ioctl" "-Wl,--wrap=readlink")
add_test(NAME ksucalls_probe COMMAND ksucalls_probe_test)
function(check_magisk_status name magisk_flags classic_flags status exit_code)
    add_test(NAME feature_check_${name} COMMAND ksucalls_probe_test ${magisk_flags} ${classic_flags} ${ARGN})
    set_tests_properties(feature_check_${name} PROPERTIES TIMEOUT 20
        PASS_REGULAR_EXPRESSION "^${status}\nexit=${exit_code}\n$")
endfunction()
check_magisk_status(query_error -1 1 unknown 1)
check_magisk_status(classic_query_error 1 -1 unknown 1)
check_magisk_status(unsupported 0 1 unsupported 1)
check_magisk_status(supported 1 1 supported 0)
check_magisk_status(forced 3 -1 forced 0)
check_magisk_status(classic_forced 1 3 forced 0)
check_magisk_status(classic_forced_with_query_error -1 3 forced 0)
check_magisk_status(managed_with_query_error -1 1 managed 0 managed)
set_tests_properties(late_load_cli kernelsu_loader ksucalls_sigsys ksucalls_probe
    PROPERTIES TIMEOUT 20)

add_executable(kmi_detection_test ../kmi_detection_test.cpp
    ${KSUD_ROOT}/src/boot/boot_patch.cpp ${KSUD_ROOT}/src/utils.cpp)
target_include_directories(kmi_detection_test PRIVATE "${KSUD_ROOT}/../.."
    "${KSUD_ROOT}/third_party/mbedtls/include")
target_link_options(kmi_detection_test PRIVATE -Wl,--wrap=open -Wl,--wrap=opendir
    -Wl,--wrap=uname)
add_test(NAME kmi_detection COMMAND kmi_detection_test)
set_tests_properties(kmi_detection PROPERTIES TIMEOUT 20)

add_executable(late_load_flow_test ../late_load_flow_test.cpp ${KSUD_ROOT}/src/late_load.cpp)
target_include_directories(late_load_flow_test PRIVATE "${KSUD_ROOT}/../..")
add_test(NAME late_load_flow COMMAND late_load_flow_test)
set_tests_properties(late_load_flow PROPERTIES TIMEOUT 20)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME kagami_mount_gate COMMAND ${Python3_EXECUTABLE}
    "${KSUD_ROOT}/tests/kagami_mount_gate_test.py" --cxx "${CMAKE_CXX_COMPILER}")
set_tests_properties(kagami_mount_gate PROPERTIES TIMEOUT 20)

find_package(LibLZMA REQUIRED)
find_package(ZLIB REQUIRED)
set(ASSET_FIXTURE "${CMAKE_CURRENT_BINARY_DIR}/assets")
file(MAKE_DIRECTORY "${ASSET_FIXTURE}")
string(REPEAT "first-kernel-payload" 9000 first)
string(REPEAT "second-kernel-payload" 9000 second)
file(WRITE "${ASSET_FIXTURE}/android14-6.1_kernelsu.ko" "${first}")
file(WRITE "${ASSET_FIXTURE}/android16-6.12_kernelsu.ko" "${second}")
file(WRITE "${ASSET_FIXTURE}/payload.bin" "ordinary payload")
file(WRITE "${ASSET_FIXTURE}/empty.bin" "")
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/assets_data.cpp"
    COMMAND ${Python3_EXECUTABLE} "${KSUD_ROOT}/scripts/embed_assets.py"
        "${ASSET_FIXTURE}" "${CMAKE_CURRENT_BINARY_DIR}/assets_data.cpp"
    DEPENDS "${KSUD_ROOT}/scripts/embed_assets.py"
    VERBATIM)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/asset_mbedtls_config.h" "#define MBEDTLS_SHA256_C\n")
add_executable(asset_data_test ../asset_data_test.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/assets_data.cpp" ${KSUD_ROOT}/src/xz_range.c
    ${KSUD_ROOT}/third_party/mbedtls/library/sha256.c
    ${KSUD_ROOT}/third_party/mbedtls/library/platform_util.c)
target_include_directories(asset_data_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"
    "${KSUD_ROOT}/src" "${KSUD_ROOT}/../.." "${KSUD_ROOT}/third_party/mbedtls/include")
target_compile_definitions(asset_data_test PRIVATE MBEDTLS_CONFIG_FILE="asset_mbedtls_config.h")
target_link_libraries(asset_data_test PRIVATE LibLZMA::LibLZMA ZLIB::ZLIB)
target_link_options(asset_data_test PRIVATE -Wl,--wrap=mbedtls_sha256)
add_test(NAME asset_data COMMAND asset_data_test "${ASSET_FIXTURE}")
set_tests_properties(asset_data PROPERTIES TIMEOUT 20)

add_executable(active_module_policy_test ../active_module_policy_test.cpp
    ${KSUD_ROOT}/src/module/module.cpp ${KSUD_ROOT}/src/utils.cpp)
target_include_directories(active_module_policy_test PRIVATE "${KSUD_ROOT}/../..")
target_compile_definitions(active_module_policy_test PRIVATE RESETPROP_ALONE_AVAILABLE=1)
target_link_options(active_module_policy_test PRIVATE -Wl,--wrap=open -Wl,--wrap=stat
    -Wl,--wrap=opendir -Wl,--wrap=readdir)
add_test(NAME active_module_policy COMMAND active_module_policy_test)
set_tests_properties(active_module_policy PROPERTIES TIMEOUT 20)

add_executable(restorecon_test ../restorecon_test.cpp ${KSUD_ROOT}/src/core/restorecon.cpp)
target_include_directories(restorecon_test PRIVATE "${KSUD_ROOT}/../..")
target_link_options(restorecon_test PRIVATE -Wl,--wrap=lgetxattr -Wl,--wrap=lsetxattr)
add_test(NAME restorecon COMMAND restorecon_test)
set_tests_properties(restorecon PROPERTIES TIMEOUT 20)

add_executable(module_lifecycle_test ../module_lifecycle_test.cpp
    ${KSUD_ROOT}/src/cli_args.cpp
    ${KSUD_ROOT}/src/module/metamodule.cpp
    ${KSUD_ROOT}/src/module/module_config.cpp
    ${KSUD_ROOT}/src/terminal.cpp
    ${KSUD_ROOT}/src/utils.cpp)
target_include_directories(module_lifecycle_test PRIVATE "${KSUD_ROOT}/../..")
target_compile_definitions(module_lifecycle_test PRIVATE RESETPROP_ALONE_AVAILABLE=1)
target_link_options(module_lifecycle_test PRIVATE -Wl,--wrap=fork -Wl,--wrap=execl
    -Wl,--wrap=rename -Wl,--wrap=readdir)
add_test(NAME module_lifecycle COMMAND module_lifecycle_test)
set_tests_properties(module_lifecycle PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77)

add_test(NAME module_install_hook COMMAND ${Python3_EXECUTABLE}
    "${KSUD_ROOT}/tests/module_install_hook_test.py" "${KSUD_ROOT}/assets/installer.sh")
set_tests_properties(module_install_hook PROPERTIES TIMEOUT 20)

add_executable(overlay_partition_test ../overlay_partition_test.cpp)
target_include_directories(overlay_partition_test PRIVATE "${KSUD_ROOT}/kagami/src"
    "${KSUD_ROOT}/kagami/include" "${KSUD_ROOT}/../..")
add_test(NAME overlay_partition COMMAND overlay_partition_test)
set_tests_properties(overlay_partition PROPERTIES TIMEOUT 20 SKIP_RETURN_CODE 77)

add_executable(storage_cleanup_test ../storage_cleanup_test.cpp
    "${KSUD_ROOT}/kagami/src/mount/storage.cpp")
target_include_directories(storage_cleanup_test PRIVATE "${KSUD_ROOT}/kagami/src"
    "${KSUD_ROOT}/kagami/include" "${KSUD_ROOT}/src" "${KSUD_ROOT}/../..")
add_test(NAME storage_cleanup COMMAND storage_cleanup_test)
set_tests_properties(storage_cleanup PROPERTIES TIMEOUT 20)

add_test(NAME sucompat_mount COMMAND ${Python3_EXECUTABLE}
    "${KSUD_ROOT}/../../kernel/tests/sucompat_mount_test.py" --cc "${CMAKE_C_COMPILER}")
set_tests_properties(sucompat_mount PROPERTIES TIMEOUT 20)
