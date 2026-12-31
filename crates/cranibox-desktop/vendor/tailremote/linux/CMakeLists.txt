cmake_minimum_required(VERSION 3.20)
project(TailRemoteLinuxEmbedded LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

# Reuse shared pure-C11 TailRTC with system OpenSSL 3
set(TAILRTC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(TAILRTC_CRYPTO_BACKEND "openssl" CACHE STRING "" FORCE)
set(TAILRTC_DTLS_SERVER_ONLY ON CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../tailrtc" "${CMAKE_CURRENT_BINARY_DIR}/tailrtc")

add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../tailvision" "${CMAKE_CURRENT_BINARY_DIR}/tailvision")

find_package(OpenSSL 3.0 REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(DRM REQUIRED libdrm)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols)
pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
pkg_check_modules(PIPEWIRE QUIET IMPORTED_TARGET libpipewire-0.3)
pkg_check_modules(SYSTEMD QUIET IMPORTED_TARGET libsystemd)
pkg_check_modules(LIBEI QUIET IMPORTED_TARGET libei-1.0>=1.1)

set(TR_WL_GENERATED_HDRS "")
set(TR_WL_GENERATED_SRCS "")

function(tr_add_wayland_protocol XML_PATH NAME)
  set(_hdr "${CMAKE_CURRENT_BINARY_DIR}/${NAME}-client-protocol.h")
  set(_src "${CMAKE_CURRENT_BINARY_DIR}/${NAME}-protocol.c")
  add_custom_command(
    OUTPUT "${_hdr}"
    COMMAND ${WAYLAND_SCANNER} client-header "${XML_PATH}" "${_hdr}"
    DEPENDS "${XML_PATH}"
    COMMENT "Generating ${NAME}-client-protocol.h"
  )
  add_custom_command(
    OUTPUT "${_src}"
    COMMAND ${WAYLAND_SCANNER} private-code "${XML_PATH}" "${_src}"
    DEPENDS "${XML_PATH}"
    COMMENT "Generating ${NAME}-protocol.c"
  )
  list(APPEND TR_WL_GENERATED_HDRS "${_hdr}")
  list(APPEND TR_WL_GENERATED_SRCS "${_src}")
  set(TR_WL_GENERATED_HDRS "${TR_WL_GENERATED_HDRS}" PARENT_SCOPE)
  set(TR_WL_GENERATED_SRCS "${TR_WL_GENERATED_SRCS}" PARENT_SCOPE)
endfunction()

tr_add_wayland_protocol("${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-screencopy-unstable-v1.xml" "wlr-screencopy-unstable-v1")
tr_add_wayland_protocol("${WAYLAND_PROTOCOLS_DIR}/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml" "linux-dmabuf-unstable-v1")
tr_add_wayland_protocol("${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-virtual-pointer-unstable-v1.xml" "wlr-virtual-pointer-unstable-v1")
tr_add_wayland_protocol("${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-layer-shell-unstable-v1.xml" "wlr-layer-shell-unstable-v1")
tr_add_wayland_protocol("${CMAKE_CURRENT_SOURCE_DIR}/protocols/virtual-keyboard-unstable-v1.xml" "virtual-keyboard-unstable-v1")
tr_add_wayland_protocol("${WAYLAND_PROTOCOLS_DIR}/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml" "idle-inhibit-unstable-v1")
tr_add_wayland_protocol("${WAYLAND_PROTOCOLS_DIR}/unstable/xdg-output/xdg-output-unstable-v1.xml" "xdg-output-unstable-v1")
tr_add_wayland_protocol("${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml" "xdg-shell")
tr_add_wayland_protocol("${WAYLAND_PROTOCOLS_DIR}/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml" "xdg-decoration-unstable-v1")

set(TR_SHARED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../shared")

add_library(tailhttp STATIC
  src/tailhttp/tailhttp_io.c
  src/tailhttp/tailhttp.c
  src/tailhttp/tailhttp_request.c
  src/tailhttp/tailhttp_response.c
)
target_include_directories(tailhttp PUBLIC src/tailhttp src PRIVATE "${TR_SHARED_DIR}")
target_compile_definitions(tailhttp PRIVATE _GNU_SOURCE)
target_link_libraries(tailhttp PUBLIC OpenSSL::SSL OpenSSL::Crypto PRIVATE pthread)

add_library(tailremote_host STATIC
  src/tr_embedded_bridge.c
  src/tr_tailscale_stub.c
  src/host/direct/tr_direct_tls.c
  src/host/direct/tr_direct_credentials.c
  src/host/direct/tr_direct_auth.c
  src/host/direct/tr_direct_prompt.c
  src/tr_json.c
  src/tr_proc.c
  src/util/tr_proc_spawn.c
  src/util/tr_curl.c
  src/util/tr_diag.c
  src/util/tr_hypr.c
  src/tr_settings.c
  src/tr_omarchy.c
  src/tr_audio_pipewire.c
  src/tr_clipboard_wayland.c
  src/tr_drop_target_geometry.c
  src/tr_drop_target_hypr.c
  src/tr_input_keyboard.c
  src/tr_input_wayland.c
  src/input/tr_stylus_uinput.c
  src/input/tr_input_outputs.c
  src/input/tr_input_portal.c
  src/input/tr_input_xkb.c
  src/input/tr_input_hypr.c
  src/tr_wayland_dnd.c
  src/tr_wayland_dnd_protocol.c
  src/mdns/tr_mdns.c
  src/capture/tr_capture_displays.c
  src/capture/drm/tr_capture_hdr_display.c
  src/capture/tr_capture_hypr.c
  src/capture/tr_capture_sway.c
  src/capture/tr_capture_wayland.c
  src/capture/tr_capture_wayland_dmabuf.c
  src/capture/tr_portal_session.c
  src/capture/portal/tr_portal_clipboard.c
  src/capture/portal/tr_portal_clipboard_io.c
  src/capture/portal/tr_portal_gnome.c
  src/capture/portal/tr_portal_stream_parse.c
  src/capture/portal/tr_portal_streams.c
  src/capture/tr_portal_virtual.c
  src/capture/tr_portal_monitor.c
  src/capture/tr_portal_eis.c
  src/capture/tr_portal_dbus_input.c
  src/capture/pipewire/tr_capture_refresh.c
  src/capture/pipewire/tr_capture_hdr.c
  src/capture/pipewire/tr_capture_hdr_cursor.c
  src/capture/tr_capture_pipewire.c
  src/capture/tr_capture_pipewire_shape.c
  src/capture/tr_capture_pipewire_cursor.c
  src/capture/tr_cursor_hash.c
  src/capture/cursor/tr_cursor_theme.c
  src/encoder/tr_encoder.c
  src/encoder/tr_encoder_nvenc.c
  src/encoder/tr_encoder_nvenc_probe.c
  src/encoder/tr_nvenc_scale.c
  src/encoder/tr_encoder_vaapi.c
  src/encoder/tr_vaapi_bitstream.c
  src/encoder/tr_vaapi_buffers.c
  src/encoder/tr_vaapi_device.c
  src/encoder/tr_vaapi_upload.c
  src/encoder/tr_sw_csc.c
  src/encoder/tr_encoder_sw.c
  src/host/tr_host.c
  src/host/tr_host_lock.c
  src/host/tr_host_tailscale.c
  src/host/tr_host_http.c
  src/host/tr_tailscale_proxy_peer.c
  src/host/tr_host_status.c
  src/host/tr_host_display.c
  src/host/tr_host_peers.c
  src/host/focus/tr_host_focus.c
  src/host/tr_host_media.c
  src/host/media/tr_host_startup.c
  src/host/tr_host_offer.c
  src/host/tr_host_sessions.c
  src/host/tr_host_transfer.c
  src/transfer/tr_transfer.c
  src/transfer/tr_transfer_clipboard.c
  src/transfer/tr_transfer_export.c
  src/wol/tr_wol.c
  src/wol/tr_wol_cache.c
  src/wol/tr_wol_relay.c
  "${TR_SHARED_DIR}/TailOpus.c"
  ${TR_WL_GENERATED_SRCS}
  ${TR_WL_GENERATED_HDRS}
)
target_include_directories(tailremote_host PRIVATE
  ${DRM_INCLUDE_DIRS}
  include
  src
  "${TR_SHARED_DIR}"
  "${CMAKE_CURRENT_BINARY_DIR}"
)
target_compile_definitions(tailremote_host PRIVATE
  TAILREMOTE_VERSION="2.6.0"
  TAILREMOTE_HAS_VAAPI=1
  _GNU_SOURCE
)
target_link_libraries(tailremote_host PUBLIC
  tailvision
  tailrtc
  tailhttp
  OpenSSL::SSL
  OpenSSL::Crypto
  PkgConfig::WAYLAND_CLIENT
  pthread
  dl
  m
)
if(PIPEWIRE_FOUND)
  target_compile_definitions(tailremote_host PRIVATE TAILREMOTE_HAS_PIPEWIRE=1 TR_HAVE_PIPEWIRE=1)
  target_link_libraries(tailremote_host PUBLIC PkgConfig::PIPEWIRE)
endif()
if(SYSTEMD_FOUND)
  target_compile_definitions(tailremote_host PRIVATE TAILREMOTE_HAS_SDBUS=1)
  target_link_libraries(tailremote_host PUBLIC PkgConfig::SYSTEMD)
endif()
if(LIBEI_FOUND)
  target_compile_definitions(tailremote_host PRIVATE TAILREMOTE_HAS_LIBEI=1)
  target_link_libraries(tailremote_host PUBLIC PkgConfig::LIBEI)
endif()
