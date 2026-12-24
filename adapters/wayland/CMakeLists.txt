cmake_minimum_required(VERSION 3.20)

project(mirage_display_wayland LANGUAGES C CXX)

# The generic adapter is built only when the top-level option requests it.  It
# owns its protocol XML copies so the generated bindings match the exact
# interfaces used by this source instead of depending on distro package paths.

if(NOT PkgConfig_FOUND)
    message(FATAL_ERROR "MIRAGE_DISPLAY_PLUGIN_WAYLAND requires pkg-config")
endif()
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(WAYLAND_EGL REQUIRED IMPORTED_TARGET wayland-egl)
find_program(WAYLAND_SCANNER_EXECUTABLE wayland-scanner REQUIRED)

set(_wayland_protocol_dir "${CMAKE_CURRENT_SOURCE_DIR}/protocols")
set(_wayland_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/protocol-generated")
file(MAKE_DIRECTORY "${_wayland_generated_dir}")

function(mirage_generate_wayland_protocol xml_name header_name code_name)
    add_custom_command(
        OUTPUT
            "${_wayland_generated_dir}/${header_name}"
            "${_wayland_generated_dir}/${code_name}"
        COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" client-header
            "${_wayland_protocol_dir}/${xml_name}"
            "${_wayland_generated_dir}/${header_name}"
        COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" private-code
            "${_wayland_protocol_dir}/${xml_name}"
            "${_wayland_generated_dir}/${code_name}"
        DEPENDS "${_wayland_protocol_dir}/${xml_name}"
        COMMENT "Generating Wayland client protocol ${xml_name}")
endfunction()

mirage_generate_wayland_protocol(
    wlr-layer-shell-unstable-v1.xml
    wlr-layer-shell-unstable-v1-client-protocol.h
    wlr-layer-shell-unstable-v1-protocol.c)
mirage_generate_wayland_protocol(
    ext-image-capture-source-v1.xml
    ext-image-capture-source-v1-client-protocol.h
    ext-image-capture-source-v1-protocol.c)
mirage_generate_wayland_protocol(
    ext-image-copy-capture-v1.xml
    ext-image-copy-capture-v1-client-protocol.h
    ext-image-copy-capture-v1-protocol.c)
# Generated layer-shell and capture-source interface tables reference the
# xdg_popup and foreign-toplevel handle interfaces.  Build those upstream
# protocol stubs too so the adapter links without editing generated tables.
mirage_generate_wayland_protocol(
    xdg-shell.xml
    xdg-shell-client-protocol.h
    xdg-shell-protocol.c)
mirage_generate_wayland_protocol(
    ext-foreign-toplevel-list-v1.xml
    ext-foreign-toplevel-list-v1-client-protocol.h
    ext-foreign-toplevel-list-v1-protocol.c)

add_executable(mirage-wayland-layer-shell
    main.cpp
    wayland_adapter.cpp
    "${_wayland_generated_dir}/wlr-layer-shell-unstable-v1-protocol.c"
    "${_wayland_generated_dir}/ext-image-capture-source-v1-protocol.c"
    "${_wayland_generated_dir}/ext-image-copy-capture-v1-protocol.c"
    "${_wayland_generated_dir}/xdg-shell-protocol.c"
    "${_wayland_generated_dir}/ext-foreign-toplevel-list-v1-protocol.c")

set_target_properties(mirage-wayland-layer-shell PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF)

target_include_directories(mirage-wayland-layer-shell PRIVATE
    "${_wayland_generated_dir}")

target_link_libraries(mirage-wayland-layer-shell PRIVATE
    mirage_display_egl_static
    PkgConfig::WAYLAND_CLIENT
    PkgConfig::WAYLAND_EGL
    PkgConfig::EGL
    PkgConfig::GLESV2)

# wayland-scanner emits C sources; keep them in C mode and silence only the
# scanner-generated unused-parameter warnings that predate this project's flags.
set_source_files_properties(
    "${_wayland_generated_dir}/wlr-layer-shell-unstable-v1-protocol.c"
    "${_wayland_generated_dir}/ext-image-capture-source-v1-protocol.c"
    "${_wayland_generated_dir}/ext-image-copy-capture-v1-protocol.c"
    "${_wayland_generated_dir}/xdg-shell-protocol.c"
    "${_wayland_generated_dir}/ext-foreign-toplevel-list-v1-protocol.c"
    PROPERTIES COMPILE_OPTIONS "-Wno-unused-parameter")

target_compile_options(mirage-wayland-layer-shell PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wsign-conversion;-Werror>
    $<$<COMPILE_LANGUAGE:C>:-Wall;-Wextra;-Wpedantic;-Werror>)

# Makes EGLNativeWindowType the wl_egl_window pointer declared by wayland-egl,
# so eglCreateWindowSurface() receives the native Wayland window directly.
set_source_files_properties(wayland_adapter.cpp PROPERTIES
    COMPILE_DEFINITIONS WL_EGL_PLATFORM=1)

