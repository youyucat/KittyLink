# 电脑上运行的单元测试：只编译不依赖 ESP-IDF 的纯逻辑（命令行、0x86、TCP 帧、状态灯
# 输入、串口复用）。
#   cmake -S firmware/tests -B build-tests && cmake --build build-tests && ctest --test-dir build-tests
#
# Unit tests that run on a PC: only the pure logic without ESP-IDF is compiled (console,
# 0x86, TCP framing, status light inputs, serial multiplexing).
cmake_minimum_required(VERSION 3.16)
project(kittylink_firmware_tests CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(COMMON ${CMAKE_CURRENT_LIST_DIR}/../common)
set(CORE ${CMAKE_CURRENT_LIST_DIR}/../../third_party/xrdap-core)
set(LIBXR_DIR ${CMAKE_CURRENT_LIST_DIR}/../../third_party/libxr)
include("${CORE}/xrdap_core.cmake")

# Core 的命令号取自 libxr 的 CMSIS-DAP 定义，所以测试也要 libxr 的头文件。Linux 主机还会
# 编译 libxr 的 Linux 层来覆盖需要线程的测试；Windows 主机只跑纯逻辑，不需要 libudev 等
# Linux 驱动依赖。 / Core takes its command ids from libxr's CMSIS-DAP definitions, so the
# tests need libxr's headers. Linux hosts also build libxr's Linux layer for threaded tests;
# Windows hosts run the pure logic and do not require libudev or other Linux drivers.
if(WIN32)
  add_library(xr INTERFACE)
  file(GLOB_RECURSE LIBXR_TREE LIST_DIRECTORIES true "${LIBXR_DIR}/src/*")
  foreach(entry ${LIBXR_TREE})
    if(IS_DIRECTORY "${entry}")
      list(APPEND LIBXR_INCLUDE_DIRS "${entry}")
    endif()
  endforeach()
  target_include_directories(xr INTERFACE
      "${LIBXR_DIR}/src"
      "${LIBXR_DIR}/system/none"
      ${LIBXR_INCLUDE_DIRS})
else()
  set(LIBXR_SYSTEM linux)
  set(LIBXR_DRIVER linux)
  add_subdirectory("${LIBXR_DIR}" libxr EXCLUDE_FROM_ALL)
  file(GLOB_RECURSE LIBXR_DAP_HEADERS "${LIBXR_DIR}/src/driver/usb/device/dap/*.hpp")
  foreach(header ${LIBXR_DAP_HEADERS})
    get_filename_component(dir "${header}" DIRECTORY)
    list(APPEND LIBXR_DAP_DIRS "${dir}")
  endforeach()
  list(REMOVE_DUPLICATES LIBXR_DAP_DIRS)
endif()

set(XRDAP_ESP_TEST_SOURCES
    main.cpp
    test_console.cpp
    test_wifi_command.cpp
    test_dap_tcp.cpp
    test_link_state.cpp
    test_hold_button_fsm.cpp
    test_swd_io_contract.cpp
    test_rmlink_led.cpp
    test_timer_deadline.cpp
    test_uart_router.cpp
    test_target_uart_protocol.cpp
    test_kitty_flash_protocol.cpp
    ${COMMON}/console/console_core.cpp
    ${COMMON}/net/wifi_command.cpp
    ${COMMON}/probe/control_handler.cpp
    ${COMMON}/probe/rmlink_led.cpp)
if(NOT WIN32)
  list(APPEND XRDAP_ESP_TEST_SOURCES test_wifi_posted.cpp test_serial_mux.cpp)
endif()
add_executable(kittylink_firmware_tests ${XRDAP_ESP_TEST_SOURCES})
target_include_directories(kittylink_firmware_tests PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
    ${COMMON}/console
    ${COMMON}/flash
    ${COMMON}/net
    ${COMMON}/probe
    ${COMMON}/serial
    ${COMMON}/swd
    ${CMAKE_CURRENT_LIST_DIR}/freertos
    ${CMAKE_CURRENT_LIST_DIR}/freertos/freertos
    ${CORE}
    ${LIBXR_DAP_DIRS})
target_link_libraries(kittylink_firmware_tests PRIVATE xr)
if(MSVC)
  target_compile_options(kittylink_firmware_tests PRIVATE /utf-8 /W4 /WX /wd4127 /wd4244 /wd4324)
else()
  target_compile_options(kittylink_firmware_tests PRIVATE -Wall -Wextra -Werror)
endif()

enable_testing()
add_test(NAME kittylink_firmware_tests COMMAND kittylink_firmware_tests)

add_executable(kittylink_horco_board_tests
    main.cpp
    test_horco_board.cpp
    test_horco_radio_store.cpp
)
target_compile_definitions(kittylink_horco_board_tests PRIVATE
    CONFIG_IDF_TARGET_ESP32S3=1
    CONFIG_XRDAP_BOARD_HORCO_S3=1
    CONFIG_XRDAP_MODE_RADIO=1
    CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ=240
)
target_include_directories(kittylink_horco_board_tests PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/../esp32sx/main
    ${COMMON}/probe
    ${CMAKE_CURRENT_LIST_DIR}/freertos
    ${CMAKE_CURRENT_LIST_DIR}/freertos/freertos
    ${CORE}
)
target_compile_options(kittylink_horco_board_tests PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/utf-8 /W4 /WX /wd4127 /wd4244 /wd4324>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Werror>
)
add_test(NAME kittylink_horco_board_tests COMMAND kittylink_horco_board_tests)

if(UNIX)
  add_executable(kittylink_socket_tests test_socket_io.cpp)
  target_include_directories(kittylink_socket_tests PRIVATE
      "${CMAKE_CURRENT_LIST_DIR}/posix" "${COMMON}/net")
  target_compile_options(kittylink_socket_tests PRIVATE -Wall -Wextra -Werror)
  add_test(NAME kittylink_socket_tests COMMAND kittylink_socket_tests)
  set_tests_properties(kittylink_socket_tests PROPERTIES TIMEOUT 15)

  add_executable(kittylink_uart_tcp_tests test_uart_tcp.cpp)
  target_include_directories(kittylink_uart_tcp_tests PRIVATE
      "${CMAKE_CURRENT_LIST_DIR}/posix"
      "${COMMON}/net"
      "${COMMON}/serial"
      "${CORE}")
  target_link_libraries(kittylink_uart_tcp_tests PRIVATE xr pthread)
  target_compile_options(kittylink_uart_tcp_tests PRIVATE -Wall -Wextra -Werror)
  add_test(NAME kittylink_uart_tcp_tests COMMAND kittylink_uart_tcp_tests)
  set_tests_properties(kittylink_uart_tcp_tests PROPERTIES TIMEOUT 15)
endif()

if(WIN32)
  add_executable(kittylink_hub_pipeline_tests
      xrdap_test_main_win.cpp
      xrdap_test_clock_win.cpp
      test_hub_pipeline.cpp
      ${XRDAP_CORE_PURE_SOURCES}
  )
  target_include_directories(kittylink_hub_pipeline_tests PRIVATE
      ${CORE}
      ${CORE}/tests/unit
      ${CORE}/tests/stub
      ${LIBXR_DIR}/src
      ${LIBXR_DIR}/system/none
      ${LIBXR_INCLUDE_DIRS}
  )
  target_compile_options(kittylink_hub_pipeline_tests PRIVATE
      /utf-8 /W4 /WX /wd4127 /wd4244 /wd4324
  )
  add_test(NAME kittylink_hub_pipeline_tests COMMAND kittylink_hub_pipeline_tests)
endif()
