cmake_minimum_required(VERSION 3.20)
project(hyperfs CXX)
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
