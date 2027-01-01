cmake_minimum_required(VERSION 3.22)
cmake_policy(SET CMP0091 NEW)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
project(DeskGrid VERSION 1.0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/utf-8 /W4 /EHsc /permissive-)
    add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        add_compile_options(/O2 /GL)
        add_link_options(/LTCG /OPT:REF /OPT:ICF)
    endif()
endif()

add_library(deskgrid_core STATIC
    src/app/logger.cpp
    src/app/single_instance.cpp
    src/app/config_store.cpp
    src/gfx/d2d_context.cpp
    src/gfx/layered_surface.cpp
    src/sys/icon_loader.cpp
    src/sys/app_launcher.cpp
    src/sys/taskbar_shield.cpp
    src/sys/update_checker.cpp
    src/sys/system_status.cpp
    src/sys/calendar_weather.cpp
    src/sys/desktop_organizer.cpp
    src/sys/file_index.cpp
    src/sys/notification_app_catalog.cpp
    src/sys/notification_center.cpp
    src/sys/media_controller.cpp
    src/ui/dock_magnify.cpp
    src/ui/dock_window.cpp
    src/ui/drag_ghost.cpp
    src/ui/folder_stack_popup.cpp
    src/ui/glass_confirm_dialog.cpp
    src/ui/group_drawer_popup.cpp
    src/ui/notification_banner.cpp
    src/ui/organizer_popup.cpp
    src/ui/menubar_window.cpp
    src/ui/settings_window.cpp
    src/ui/desktop_widgets.cpp
    src/ui/spotlight_window.cpp
)

target_include_directories(deskgrid_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
)

target_link_libraries(deskgrid_core PUBLIC
    d2d1
    dwrite
    windowscodecs
    dwmapi
    user32
    gdi32
    shell32
    ole32
    oleaut32
    psapi
    shlwapi
    shcore
    imm32
    iphlpapi
    ws2_32
    version
    advapi32
    powrprof
    wlanapi
    winhttp
    windowsapp
)

add_executable(deskgrid_native WIN32
    src/main.cpp
    src/app/deskgrid.rc
)
target_link_libraries(deskgrid_native PRIVATE deskgrid_core)

enable_testing()
add_executable(deskgrid_tests
    tests/test_phase0.cpp
)
target_link_libraries(deskgrid_tests PRIVATE deskgrid_core)
add_test(NAME phase0_core_tests COMMAND deskgrid_tests)
