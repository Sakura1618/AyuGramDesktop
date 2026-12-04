cmake_minimum_required(VERSION 3.16)
project(ayu_media_archive_checks LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(QT NAMES Qt6 Qt5 REQUIRED COMPONENTS Core)
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Core)

set(sources "${CMAKE_CURRENT_SOURCE_DIR}/../..")
add_library(ayu_media_archive_core STATIC
    "${sources}/ayu/archive/archive_store.cpp"
    "${sources}/ayu/archive/archive_import.cpp"
    "${sources}/ayu/archive/archive_file.cpp"
    "${sources}/ayu/libs/sqlite/sqlite3.c")
target_include_directories(ayu_media_archive_core PUBLIC "${sources}")
target_link_libraries(ayu_media_archive_core PUBLIC Qt${QT_VERSION_MAJOR}::Core ${CMAKE_DL_LIBS})
if(MSVC)
    target_compile_options(ayu_media_archive_core PUBLIC /utf-8)
endif()

add_executable(ayu_media_archive_checks archive_checks.cpp)
target_link_libraries(ayu_media_archive_checks PRIVATE ayu_media_archive_core)
add_executable(ayu_media_archive_writer_checks
    archive_writer_checks.cpp
    "${sources}/ayu/archive/archive_writer.cpp")
target_link_libraries(ayu_media_archive_writer_checks PRIVATE ayu_media_archive_core)

enable_testing()
add_test(NAME media_archive COMMAND ayu_media_archive_checks)
add_test(NAME media_archive_writer COMMAND ayu_media_archive_writer_checks)
add_executable(ayu_media_archive_history_checks archive_history_checks.cpp)
target_link_libraries(ayu_media_archive_history_checks PRIVATE ayu_media_archive_core)
add_test(NAME media_archive_history COMMAND ayu_media_archive_history_checks)
