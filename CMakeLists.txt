cmake_minimum_required(VERSION 3.18)
project(epass-remote-disp C)

# 旧系统组件按编译时的安装路径启动，独立应用从入口所在目录加载。
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
  set(CMAKE_INSTALL_PREFIX "/usr" CACHE PATH "Install prefix" FORCE)
endif()
include(GNUInstallDirs)
find_package(PkgConfig REQUIRED)
pkg_check_modules(NETWORK REQUIRED IMPORTED_TARGET "epnetwork>=3" epass-ime epass-app-common)
find_package(srgnvdec REQUIRED CONFIG)
get_target_property(cast_features srgnvdec::srgnvdec INTERFACE_COMPILE_DEFINITIONS)
if(NOT "SRGNVDEC_HAVE_H265=1" IN_LIST cast_features)
  message(FATAL_ERROR "epass-remote-disp requires HEVC support in srgnvdec")
endif()

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS usb.sh)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/usb.sh" usb_script)
string(REPLACE "\\" "\\\\" usb_script "${usb_script}")
string(REPLACE "\"" "\\\"" usb_script "${usb_script}")
string(REPLACE "\n" "\\n\"\n  \"" usb_script "${usb_script}")
configure_file(transport_scripts.h.in transport_scripts.h @ONLY)

function(add_cast_receiver target)
  add_executable(${target} receiver.c waiting.c controls.c hid.c)
  target_compile_features(${target} PRIVATE c_std_11)
  target_compile_options(${target} PRIVATE -Wall -Wextra)
  target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
  target_link_libraries(${target} PRIVATE PkgConfig::NETWORK srgnvdec::srgnvdec)
endfunction()

add_cast_receiver(epass-remote-disp)
target_compile_definitions(epass-remote-disp PRIVATE
  CAST_BINARY="${CMAKE_INSTALL_FULL_BINDIR}/epass-remote-disp"
  CAST_DRIVER_IMAGE="${CMAKE_INSTALL_FULL_DATADIR}/epass-remote-disp/drivers.iso")
install(TARGETS epass-remote-disp RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

set(CAST_DRIVER_ISO "" CACHE FILEPATH "Reuse an existing desktop client ISO instead of building both clients")
if(CAST_DRIVER_ISO)
  if(NOT EXISTS "${CAST_DRIVER_ISO}" OR IS_DIRECTORY "${CAST_DRIVER_ISO}")
    message(FATAL_ERROR "Missing CAST_DRIVER_ISO: ${CAST_DRIVER_ISO}")
  endif()
  file(SIZE "${CAST_DRIVER_ISO}" disk_size)
  if(disk_size LESS 614400)
    message(FATAL_ERROR "CAST_DRIVER_ISO must contain at least 300 CD-ROM sectors")
  endif()
  set(cast_iso "${CAST_DRIVER_ISO}")
else()
  set(cast_iso "${CMAKE_CURRENT_BINARY_DIR}/drivers.iso")
  find_program(CAST_XORRISO xorriso REQUIRED NO_CMAKE_FIND_ROOT_PATH)
  find_program(CAST_UPX NAMES upx upx-ucl REQUIRED NO_CMAKE_FIND_ROOT_PATH)
  set(cast_host ${CMAKE_CURRENT_BINARY_DIR}/epass-cast)
  add_custom_command(OUTPUT ${cast_host}
    COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/linux/build.sh ${cast_host}
    DEPENDS linux/build.sh linux/main.c linux/portal.c linux/cast.h linux/kde-mode.sh
    VERBATIM)
  set(cast_windows ${CMAKE_CURRENT_BINARY_DIR}/windows-disk)
  set(windows_inputs windows/build.sh windows/main.cpp windows/install.cpp windows/stream.cpp
      windows/usb.cpp windows/virtual.cpp windows/capture.cpp windows/capture.h windows/graphics_capture.cpp
      windows/graphics_capture.h windows/cast.h windows/tray.cpp windows/driver-files.txt)
  add_custom_command(OUTPUT ${cast_windows}/epass-cast.exe ${cast_windows}/windows-source.tar.gz
    COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/windows/build.sh ${cast_windows} ${CAST_UPX}
    DEPENDS ${windows_inputs}
    VERBATIM)
  add_custom_command(OUTPUT "${cast_iso}"
    COMMAND ${CAST_XORRISO} -as mkisofs -quiet -no-pad -R -J -V EPASS_DISPLAY -graft-points
      -o "${cast_iso}" epass-cast=${cast_host}
      epass-cast.exe=${cast_windows}/epass-cast.exe README.md
    # CD-ROM LUN 至少需要 300 个 2048 字节扇区。
    COMMAND truncate -s ">1M" "${cast_iso}"
    DEPENDS ${cast_host} ${cast_windows}/epass-cast.exe README.md CMakeLists.txt
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} VERBATIM)
endif()
add_custom_target(epass-remote-disp-disk ALL DEPENDS "${cast_iso}")
install(FILES "${cast_iso}" DESTINATION ${CMAKE_INSTALL_DATADIR}/epass-remote-disp RENAME drivers.iso)

# Stage the complete independent package without depending on the installed system component.
set(usb_app "${CMAKE_CURRENT_BINARY_DIR}/apps/usb_display")
add_cast_receiver(usb_display)
target_compile_definitions(usb_display PRIVATE CAST_USB_PLUGIN=1 CAST_DRIVER_IMAGE="drivers.iso")
set_target_properties(usb_display PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${usb_app}")
add_custom_target(usb_display_assets
  COMMAND ${CMAKE_COMMAND} -E make_directory "${usb_app}"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/usb_display/appconfig.json" "${usb_app}/appconfig.json"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${cast_iso}" "${usb_app}/drivers.iso"
  VERBATIM)
add_dependencies(usb_display_assets epass-remote-disp-disk)
add_dependencies(usb_display usb_display_assets)
install(TARGETS usb_display RUNTIME DESTINATION /app/usb_display)
install(FILES "${usb_app}/appconfig.json" "${usb_app}/drivers.iso" DESTINATION /app/usb_display)
