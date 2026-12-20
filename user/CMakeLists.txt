cmake_minimum_required(VERSION 3.20)
project(hyperfs C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
add_compile_options(-Wall -Wextra -Wno-unused-parameter)

add_library(hyperfs STATIC lib/hyperfs.cpp)
target_include_directories(hyperfs PUBLIC lib ${CMAKE_CURRENT_SOURCE_DIR}/../include)

add_executable(hyperfs-cli tools/hyperfs.cpp)
set_target_properties(hyperfs-cli PROPERTIES OUTPUT_NAME hyperfs)
target_link_libraries(hyperfs-cli hyperfs)

add_executable(hyperfs-ctl tools/ctl.cpp)
target_link_libraries(hyperfs-ctl hyperfs -static)

add_executable(hyperfs-ctltest ../tools/test/ctltest.cpp)
target_link_libraries(hyperfs-ctltest hyperfs -static)

foreach(n mkfs.hyperfs fsck.hyperfs hyperfs-import hyperfs-export hyperfs-dump)
  add_custom_command(TARGET hyperfs-cli POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E create_symlink hyperfs $<TARGET_FILE_DIR:hyperfs-cli>/${n})
endforeach()

# ---- F5: orchestratore hyperfsd ----
include(FetchContent)
set(BLAKE3_BUILD_TESTING OFF CACHE BOOL "" FORCE)
FetchContent_Declare(blake3 GIT_REPOSITORY https://github.com/BLAKE3-team/BLAKE3.git GIT_TAG 1.5.5 SOURCE_SUBDIR c)
FetchContent_MakeAvailable(blake3)
find_library(ZSTD_LIB NAMES libzstd.a zstd REQUIRED)

add_library(hyperfd STATIC daemon/chunkstore.cpp daemon/groups.cpp daemon/launch.cpp)
target_include_directories(hyperfd PUBLIC daemon lib ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(hyperfd PUBLIC BLAKE3::blake3 ${ZSTD_LIB})
add_executable(hyperfsd daemon/hyperfsd.cpp)
target_link_libraries(hyperfsd hyperfd)
add_executable(hyperfd-unittest ../tools/test/daemon_unittest.cpp)
target_link_libraries(hyperfd-unittest hyperfd)
