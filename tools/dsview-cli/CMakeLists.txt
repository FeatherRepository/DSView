cmake_minimum_required(VERSION 3.16)
project(dsview-cli)

find_package(PkgConfig REQUIRED)
find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)

pkg_search_module(GLIB REQUIRED glib-2.0)
pkg_search_module(LIBUSB_1 REQUIRED libusb-1.0)

set(DSVIEW_ROOT "${CMAKE_CURRENT_LIST_DIR}/../..")
set(CMAKE_C_STANDARD 99)
set(CMAKE_CXX_STANDARD 11)
set(EXECUTABLE_OUTPUT_PATH "${DSVIEW_ROOT}/build.dir")

set(cli_sources
    dsview_cli.cpp
    ${DSVIEW_ROOT}/common/log/xlog.c
    ${DSVIEW_ROOT}/common/minizip/zip.c
    ${DSVIEW_ROOT}/common/minizip/unzip.c
    ${DSVIEW_ROOT}/common/minizip/ioapi.c
    ${DSVIEW_ROOT}/libsigrok4DSL/version.c
    ${DSVIEW_ROOT}/libsigrok4DSL/strutil.c
    ${DSVIEW_ROOT}/libsigrok4DSL/std.c
    ${DSVIEW_ROOT}/libsigrok4DSL/session_driver.c
    ${DSVIEW_ROOT}/libsigrok4DSL/session.c
    ${DSVIEW_ROOT}/libsigrok4DSL/log.c
    ${DSVIEW_ROOT}/libsigrok4DSL/hwdriver.c
    ${DSVIEW_ROOT}/libsigrok4DSL/error.c
    ${DSVIEW_ROOT}/libsigrok4DSL/backend.c
    ${DSVIEW_ROOT}/libsigrok4DSL/output/output.c
    ${DSVIEW_ROOT}/libsigrok4DSL/input/input.c
    ${DSVIEW_ROOT}/libsigrok4DSL/hardware/demo/demo.c
    ${DSVIEW_ROOT}/libsigrok4DSL/input/in_binary.c
    ${DSVIEW_ROOT}/libsigrok4DSL/input/in_vcd.c
    ${DSVIEW_ROOT}/libsigrok4DSL/input/in_wav.c
    ${DSVIEW_ROOT}/libsigrok4DSL/output/csv.c
    ${DSVIEW_ROOT}/libsigrok4DSL/output/gnuplot.c
    ${DSVIEW_ROOT}/libsigrok4DSL/output/srzip.c
    ${DSVIEW_ROOT}/libsigrok4DSL/output/vcd.c
    ${DSVIEW_ROOT}/libsigrok4DSL/hardware/DSL/dslogic.c
    ${DSVIEW_ROOT}/libsigrok4DSL/hardware/common/usb.c
    ${DSVIEW_ROOT}/libsigrok4DSL/hardware/common/ezusb.c
    ${DSVIEW_ROOT}/libsigrok4DSL/trigger.c
    ${DSVIEW_ROOT}/libsigrok4DSL/dsdevice.c
    ${DSVIEW_ROOT}/libsigrok4DSL/hardware/DSL/dscope.c
    ${DSVIEW_ROOT}/libsigrok4DSL/hardware/DSL/command.c
    ${DSVIEW_ROOT}/libsigrok4DSL/hardware/DSL/dsl.c
    ${DSVIEW_ROOT}/libsigrok4DSL/lib_main.c
)

add_executable(dsview-cli ${cli_sources})
target_include_directories(dsview-cli PRIVATE
    ${DSVIEW_ROOT}
    ${DSVIEW_ROOT}/DSView
    ${DSVIEW_ROOT}/libsigrok4DSL
    ${DSVIEW_ROOT}/libsigrokdecode4DSL
    ${DSVIEW_ROOT}/common
    ${GLIB_INCLUDE_DIRS}
    ${LIBUSB_1_INCLUDE_DIRS}
    ${ZLIB_INCLUDE_DIRS}
)
target_link_directories(dsview-cli PRIVATE
    ${GLIB_LIBRARY_DIRS}
    ${LIBUSB_1_LIBRARY_DIRS}
    ${ZLIB_LIBRARY_DIRS}
)
target_link_libraries(dsview-cli PRIVATE
    glib-2.0
    usb-1.0
    ${ZLIB_LIBRARIES}
    ${CMAKE_THREAD_LIBS_INIT}
)
