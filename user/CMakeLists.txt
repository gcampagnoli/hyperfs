cmake_minimum_required(VERSION 3.20)
project(hyperfs C CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
add_compile_options(-Wall -Wextra -Wno-unused-parameter)

include(FetchContent)
set(BLAKE3_BUILD_TESTING OFF CACHE BOOL "" FORCE)
FetchContent_Declare(blake3 GIT_REPOSITORY https://github.com/BLAKE3-team/BLAKE3.git GIT_TAG 1.5.5 SOURCE_SUBDIR c)
FetchContent_MakeAvailable(blake3)
find_library(ZSTD_LIB NAMES zstd REQUIRED)


add_library(hyperfs STATIC lib/hyperfs.cpp)
target_link_libraries(hyperfs PUBLIC BLAKE3::blake3 ${ZSTD_LIB})
target_include_directories(hyperfs PUBLIC lib ${CMAKE_CURRENT_SOURCE_DIR}/../include ${CMAKE_CURRENT_SOURCE_DIR}/formats)

add_executable(hyperfs-cli tools/hyperfs.cpp)
set_target_properties(hyperfs-cli PROPERTIES OUTPUT_NAME hyperfs)
target_link_libraries(hyperfs-cli hyperfs)

add_executable(hyperfs-ctl tools/ctl.cpp)
target_include_directories(hyperfs-ctl PRIVATE daemon)
target_link_libraries(hyperfs-ctl hyperfs)

add_executable(hyperfs-dictstat tools/dictstat.cpp)
target_include_directories(hyperfs-dictstat PRIVATE daemon lib)
target_link_libraries(hyperfs-dictstat hyperfs)

add_executable(hyperfs-ctltest ../tools/test/ctltest.cpp)
target_include_directories(hyperfs-ctltest PRIVATE lib ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(hyperfs-ctltest -static)

add_executable(hfs-torture ../tools/test/torture.cpp)    # stress con modello esterno (R-F31)
add_executable(hfs-mmaprace ../tools/test/mmaprace.cpp)    # gara mmap / conversioni di foglia

foreach(n mkfs.hyperfs fsck.hyperfs hyperfs-import hyperfs-export hyperfs-dump hyperfs-rollback)
  add_custom_command(TARGET hyperfs-cli POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E create_symlink hyperfs $<TARGET_FILE_DIR:hyperfs-cli>/${n})
endforeach()

# ---- F5: orchestratore hyperfsd ----
add_library(hyperfd STATIC daemon/chunkstore.cpp daemon/groups.cpp daemon/launch.cpp)
target_include_directories(hyperfd PUBLIC daemon lib ${CMAKE_CURRENT_SOURCE_DIR}/../include)
target_link_libraries(hyperfd PUBLIC BLAKE3::blake3 ${ZSTD_LIB})
find_package(MtKaHyPar QUIET)
if(MtKaHyPar_FOUND OR EXISTS /usr/include/mtkahypar.h)
  find_library(MTKAHYPAR_LIB mtkahypar REQUIRED)
  target_compile_definitions(hyperfd PUBLIC HFS_HAVE_MTKAHYPAR=1)
  target_link_libraries(hyperfd PUBLIC ${MTKAHYPAR_LIB})
  message(STATUS "Mt-KaHyPar: ${MTKAHYPAR_LIB}")
else()
  message(WARNING "Mt-KaHyPar non trovato: si usa il partizionatore interno")
endif()
add_executable(hyperfs-mp3 tools/mp3.cpp)
target_link_libraries(hyperfs-mp3 hyperfd)
add_executable(hyperfsd daemon/hyperfsd.cpp)
target_link_libraries(hyperfsd hyperfd)
# ---- classificatore del contenuto: plugin di formato caricabili (user/formats) ----
add_library(hfsfmt_headers MODULE formats/plugin_headers.cpp)
set_target_properties(hfsfmt_headers PROPERTIES PREFIX "" LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/formats)
add_library(hfsfmt_mp3 MODULE formats/plugin_mp3.cpp)
set_target_properties(hfsfmt_mp3 PROPERTIES PREFIX "" LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/formats)
add_executable(hyperfs-formats tools/formats.cpp)
target_include_directories(hyperfs-formats PRIVATE formats)
target_link_libraries(hyperfs-formats ${CMAKE_DL_LIBS})
target_include_directories(hyperfd PUBLIC formats)
target_link_libraries(hyperfd PUBLIC ${CMAKE_DL_LIBS})
add_executable(hyperfd-unittest ../tools/test/daemon_unittest.cpp)
target_link_libraries(hyperfd-unittest hyperfd)
add_executable(hyperfd-classifier-test ../tools/test/classifier_test.cpp)
add_executable(hyperfs-f6 tools/f6.cpp)
target_link_libraries(hyperfs-f6 hyperfd)

add_executable(hyperfs-b64reject ../tools/test/b64_reject.cpp)
target_link_libraries(hyperfs-b64reject hyperfd)
