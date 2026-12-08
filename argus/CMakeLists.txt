find_package(Qt6 6.8 REQUIRED COMPONENTS Gui Widgets DBus OpenGLWidgets)
find_package(LayerShellQt 6 REQUIRED)
find_package(Tde 0.4 REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
# Live pictures of windows in the graphics card's memory, drawn from where they are.
pkg_check_modules(GRAPHICS REQUIRED IMPORTED_TARGET egl gbm libdrm)
pkg_get_variable(WAYLAND_PROTOCOLS wayland-protocols pkgdatadir)
pkg_get_variable(WAYLAND_SCANNER wayland-scanner wayland_scanner)

set(CMAKE_AUTOMOC ON)

# C bindings for the protocols the overview speaks, generated from their descriptions; the
# shell's library has those of the window list and TDE's own.
set(protocols
    ${WAYLAND_PROTOCOLS}/staging/ext-data-control/ext-data-control-v1.xml
    ${WAYLAND_PROTOCOLS}/staging/ext-image-capture-source/ext-image-capture-source-v1.xml
    ${WAYLAND_PROTOCOLS}/staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml
    ${WAYLAND_PROTOCOLS}/stable/linux-dmabuf/linux-dmabuf-v1.xml
)
set(protocol_sources)
foreach(xml ${protocols})
    get_filename_component(name ${xml} NAME_WE)
    set(header ${CMAKE_CURRENT_BINARY_DIR}/${name}-client-protocol.h)
    set(code ${CMAKE_CURRENT_BINARY_DIR}/${name}-protocol.c)
    add_custom_command(OUTPUT ${header} COMMAND ${WAYLAND_SCANNER} client-header ${xml} ${header} DEPENDS ${xml})
    add_custom_command(OUTPUT ${code} COMMAND ${WAYLAND_SCANNER} private-code ${xml} ${code} DEPENDS ${xml})
    list(APPEND protocol_sources ${header} ${code})
endforeach()

add_executable(tde-argus
    src/main.cpp
    src/AppGrid.cpp
    src/Background.cpp
    src/Canvas.cpp
    src/Clipboard.cpp
    src/Desktop.cpp
    src/Dmabuf.cpp
    src/Flip.cpp
    src/ImageCopy.cpp
    src/Overview.cpp
    src/Picker.cpp
    src/Screenshot.cpp
    src/ScreenshotPortal.cpp
    src/ShareChooser.cpp
    src/Switcher.cpp
    src/Toplevels.cpp
    ${protocol_sources}
)
target_include_directories(tde-argus PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_compile_definitions(tde-argus PRIVATE TDE_SESSION_VERSION="${PROJECT_VERSION}")
target_link_libraries(tde-argus PRIVATE
    Qt6::Gui Qt6::Widgets Qt6::DBus Qt6::OpenGLWidgets LayerShellQt::Interface Tde::Tde PkgConfig::WAYLAND_CLIENT PkgConfig::GRAPHICS tde-shell)
install(TARGETS tde-argus)
