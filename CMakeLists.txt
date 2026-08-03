cmake_minimum_required(VERSION 3.16)
project(x_usb_sim CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(ASIOSDK ${CMAKE_SOURCE_DIR}/third_party/ASIOSDK/common)
set(DRLIBS  ${CMAKE_SOURCE_DIR}/third_party/dr_libs)

add_library(x_usb_sim_asio SHARED
    driver/com_glue.cpp
    driver/asio_driver.cpp
    driver/session.cpp
    driver/monitor_wasapi.cpp
    driver/dr_impl.cpp
    driver/x_usb_sim.def
)
target_include_directories(x_usb_sim_asio PRIVATE ${ASIOSDK} ${DRLIBS} driver)
target_link_libraries(x_usb_sim_asio PRIVATE ole32 uuid winmm avrt advapi32 user32)
set_target_properties(x_usb_sim_asio PROPERTIES PREFIX "")
# REAPER must not depend on MinGW runtime DLLs being on PATH
target_link_options(x_usb_sim_asio PRIVATE -static)

add_executable(asio_host_test tools/asio_host_test.cpp)
target_include_directories(asio_host_test PRIVATE ${ASIOSDK} ${DRLIBS} driver)
target_link_libraries(asio_host_test PRIVATE ole32 winmm)
target_link_options(asio_host_test PRIVATE -static)
