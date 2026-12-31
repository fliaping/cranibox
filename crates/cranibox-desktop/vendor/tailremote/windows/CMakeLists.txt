cmake_minimum_required(VERSION 3.24)
project(TailRemoteWindowsEmbedded LANGUAGES C CXX)

# clang-cl toolchains can explicitly leave this cache entry empty, falling
# back to /MT while Cargo and the packaged mbedTLS libraries use /MD.
if(MSVC AND NOT CMAKE_MSVC_RUNTIME_LIBRARY)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(media STATIC
  host/media/SehGuard.c
  host/focus/TextFocusProbe.cpp
  host/media/WgcTrayBridge.cpp
  host/media/Desktop.cpp
  host/media/DesktopCapture.cpp
  host/media/DesktopColor.cpp
  host/media/DesktopGdi.cpp
  host/media/Encoder.cpp
  host/media/EncoderFrame.cpp
  host/media/EncoderSelection.cpp
)
target_include_directories(media PUBLIC host host/json ../shared ../tailvision/include)
target_compile_definitions(media PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_link_libraries(media PUBLIC advapi32 uuid uiautomationcore d3d11 d3dcompiler dxgi shcore windowsapp mfplat mfuuid ole32 oleaut32 winmm)

set(TAILRTC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(TAILRTC_DTLS_SERVER_ONLY ON CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../tailrtc" "${CMAKE_CURRENT_BINARY_DIR}/tailrtc")

add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../tailvision" "${CMAKE_CURRENT_BINARY_DIR}/tailvision")

add_library(rtc STATIC
  host/json/Json.cpp
  host/input/Stylus.cpp
  host/rtc/Input.cpp
  host/rtc/RtcMedia.cpp
  host/rtc/Session.cpp
  host/rtc/Loopback.cpp
  ../shared/TailOpus.c
)
target_include_directories(rtc PRIVATE ../shared)
set_target_properties(rtc PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_definitions(rtc PUBLIC _WIN32_WINNT=0x0A00)
if(MSVC)
  target_compile_options(rtc PUBLIC /utf-8)
endif()
target_link_libraries(rtc PUBLIC media tailrtc tailvision ws2_32 iphlpapi avrt
  ole32 oleaut32 crypt32 bcrypt advapi32 shell32 user32 gdi32 shlwapi uuid mf mfplat mfuuid d3dcompiler dwmapi winmm wtsapi32)

add_library(tailremote_host STATIC
  host/EmbeddedBridge.cpp
  host/DisplayModes.cpp
  host/transfer/DropTargetProbe.cpp
  host/Host.cpp
  host/HostAuth.cpp
  host/direct/DirectTls.cpp
  host/direct/DirectAuth.cpp
  host/HostRoutes.cpp
  host/HostSessionRoutes.cpp
  host/TailHTTP.cpp
  host/Tailnet.cpp
  host/SettingsStore.cpp
  host/HttpClient.cpp
  host/Preferences.cpp
  host/Peer.cpp
  host/Service.cpp
  host/transfer/Transfer.cpp
  host/transfer/TransferClipboard.cpp
  host/transfer/TransferClipboardBridge.cpp
  host/DirectNetwork.cpp
  host/mdns/DirectMdns.cpp
  host/Firewall.cpp
  host/PrivacyScreen.cpp
  host/WindowManager.cpp
  host/WakeOnLAN.cpp
  host/I18n.cpp
  host/VirtualDisplay.cpp
  host/VirtualDisplayPackage.cpp
)
target_compile_definitions(tailremote_host PRIVATE CRANIBOX_EMBEDDED=1 TAILRTC_DTLS_SERVER_ONLY=1)
target_include_directories(tailremote_host PRIVATE host host/json ../tailrtc/include ../tailvision/include ../shared ${MBEDTLS_INCLUDE_DIR})
target_link_libraries(tailremote_host PUBLIC rtc winhttp wtsapi32 userenv wintrust version setupapi cfgmgr32 newdev windowscodecs powrprof)
