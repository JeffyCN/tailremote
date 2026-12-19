cmake_minimum_required(VERSION 3.24)
set(TAILREMOTE_VERSION "1.2.1" CACHE STRING "Release version (e.g. 1.0.2 or v1.0.2)")
string(REGEX REPLACE "^[vV]" "" _tv_ver "${TAILREMOTE_VERSION}")
if(_tv_ver MATCHES "^([0-9]+\\.[0-9]+\\.[0-9]+)")
  set(TV_NUMERIC_VERSION "${CMAKE_MATCH_1}")
else()
  set(TV_NUMERIC_VERSION "1.2.1")
endif()
project(TailRemoteWindows VERSION ${TV_NUMERIC_VERSION} LANGUAGES C CXX RC)
function(tv_add_version_rc target desc internal orig)
  set(TV_FILE_DESCRIPTION "${desc}")
  set(TV_INTERNAL_NAME "${internal}")
  set(TV_ORIGINAL_FILENAME "${orig}")
  set(rc_file "${CMAKE_CURRENT_BINARY_DIR}/${target}_version.rc")
  configure_file("${CMAKE_CURRENT_SOURCE_DIR}/Version.rc.in" "${rc_file}" @ONLY)
  target_sources(${target} PRIVATE "${rc_file}")
endfunction()
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(MSVC)
  foreach(_flag_var CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_DEBUG CMAKE_CXX_FLAGS_RELEASE CMAKE_CXX_FLAGS_RELWITHDEBINFO CMAKE_CXX_FLAGS_MINSIZEREL)
    string(REGEX REPLACE "(^| )[/-]EH[ascr-]+" "" ${_flag_var} "${${_flag_var}}")
  endforeach()
  foreach(_flag_var CMAKE_C_FLAGS_RELEASE CMAKE_CXX_FLAGS_RELEASE)
    string(REGEX REPLACE "(^| )[/-]Ob[0-9]" "" ${_flag_var} "${${_flag_var}}")
  endforeach()
  set(_tv_is_mixed_target "$<OR:$<STREQUAL:$<TARGET_PROPERTY:NAME>,media>,$<STREQUAL:$<TARGET_PROPERTY:NAME>,rtc>,$<STREQUAL:$<TARGET_PROPERTY:NAME>,tailrtc>>")
  set(_tv_is_setup_target "$<STREQUAL:$<TARGET_PROPERTY:NAME>,TailRemote.Setup>")
  add_compile_options(
    $<$<CONFIG:Release>:/O1>
    $<$<AND:$<CONFIG:Release>,$<NOT:${_tv_is_mixed_target}>>:/Ob0>
    $<$<CONFIG:Release>:/Gy>
    $<$<CONFIG:Release>:/Gw>
    $<$<AND:$<CONFIG:Release>,$<NOT:${_tv_is_setup_target}>>:/GL>
    $<$<CONFIG:Release>:/Zc:inline>
    $<$<COMPILE_LANGUAGE:CXX>:/GR->
    $<$<COMPILE_LANGUAGE:CXX>:/EHs-c->
  )
  add_compile_definitions(
    $<$<COMPILE_LANGUAGE:CXX>:_USE_STD_VECTOR_ALGORITHMS=0>
    $<$<COMPILE_LANGUAGE:CXX>:_HAS_STATIC_RTTI=0>
    $<$<COMPILE_LANGUAGE:CXX>:_HAS_EXCEPTIONS=0>
  )
  add_link_options(
    $<$<CONFIG:Release>:/OPT:REF>
    $<$<CONFIG:Release>:/OPT:ICF=10>
    $<$<AND:$<CONFIG:Release>,$<NOT:${_tv_is_setup_target}>>:/LTCG>
    $<$<CONFIG:Release>:/INCREMENTAL:NO>
    $<$<CONFIG:Release>:/DEBUG:NONE>
    $<$<CONFIG:Release>:/EMITTOOLVERSIONINFO:NO>
    $<$<CONFIG:Release>:/Brepro>
    $<$<CONFIG:Release>:/NOCOFFGRPINFO>
  )
  set(CMAKE_STATIC_LINKER_FLAGS_RELEASE "${CMAKE_STATIC_LINKER_FLAGS_RELEASE} /LTCG")
endif()

add_library(noeh_stubs OBJECT host/NoEhStubs.cpp)
add_library(media STATIC host/WgcTrayBridge.cpp host/Desktop.cpp host/Encoder.cpp host/EncoderSelection.cpp)
target_sources(media INTERFACE $<TARGET_OBJECTS:noeh_stubs>)
target_include_directories(media PUBLIC host)
target_compile_definitions(media PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
if(MSVC)
  target_link_options(media PUBLIC $<$<NOT:$<CONFIG:Debug>>:/NODEFAULTLIB:libucrt.lib>)
endif()
target_link_libraries(media PUBLIC $<$<NOT:$<CONFIG:Debug>>:ucrt.lib> advapi32 d3d11 d3dcompiler dxgi shcore windowsapp mfplat mfuuid ole32 oleaut32)
add_executable(tailremote-probe EXCLUDE_FROM_ALL host/probe.cpp)
target_link_libraries(tailremote-probe PRIVATE media)

set(TAILRTC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(TAILRTC_DTLS_SERVER_ONLY ON CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../tailrtc" "${CMAKE_CURRENT_BINARY_DIR}/tailrtc")

add_library(rtc STATIC host/Input.cpp host/RtcMedia.cpp host/Session.cpp host/Loopback.cpp host/TailOpus.c)
set_target_properties(rtc PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_definitions(rtc PUBLIC _WIN32_WINNT=0x0A00)
target_compile_options(rtc PUBLIC /utf-8)
target_link_libraries(rtc PUBLIC media tailrtc ws2_32 iphlpapi
  ole32 oleaut32 crypt32 bcrypt advapi32 shell32 user32 gdi32 shlwapi uuid mf mfplat mfuuid d3dcompiler dwmapi winmm)

if(MSVC)
  # Keep /Ob1 on hot per-frame / per-packet TUs; compile cold control-plane TUs with /Ob0 for size.
  set(_tv_hot_tus
    Desktop.cpp Encoder.cpp TailOpus.c
    srtp_wrap.c rtp_rtcp.c bwe.c tailrtc_media.c tailrtc_transport.c sctp_data.c
  )
  foreach(_tgt media rtc tailrtc)
    get_target_property(_src_dir ${_tgt} SOURCE_DIR)
    get_target_property(_srcs ${_tgt} SOURCES)
    foreach(_src IN LISTS _srcs)
      if(_src MATCHES "^\\$<")
        continue()
      endif()
      if(IS_ABSOLUTE "${_src}")
        set(_src_path "${_src}")
      else()
        set(_src_path "${_src_dir}/${_src}")
      endif()
      get_filename_component(_name "${_src_path}" NAME)
      if(_name IN_LIST _tv_hot_tus)
        set_source_files_properties("${_src_path}" TARGET_DIRECTORY ${_tgt} PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Release>:/Ob1>")
      else()
        set_source_files_properties("${_src_path}" TARGET_DIRECTORY ${_tgt} PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Release>:/Ob0>")
      endif()
    endforeach()
  endforeach()
endif()

add_library(host STATIC host/DisplayModes.cpp host/Host.cpp host/HostRoutes.cpp host/HostSessionRoutes.cpp host/HttpServer.cpp host/Tailnet.cpp host/SettingsStore.cpp host/HttpClient.cpp host/Preferences.cpp host/Peer.cpp host/Service.cpp host/Cli.cpp host/Transfer.cpp host/DirectNetwork.cpp host/WakeOnLAN.cpp host/I18n.cpp host/Updater.cpp host/UpdaterApply.cpp host/VirtualDisplay.cpp)
target_link_libraries(host PUBLIC rtc winhttp wtsapi32 wintrust version setupapi newdev windowscodecs powrprof)

add_executable(TailRemote WIN32 host/Main.cpp Packaging/Icon.rc panel/Panel.cpp panel/PanelLayout.cpp panel/PanelDraw.cpp panel/PanelActions.cpp panel/PanelRender.cpp panel/PanelDialogs.cpp panel/PanelPopupMenu.cpp panel/PanelUia.cpp panel/MiniQr.c panel/app.manifest installer/Installer.cpp installer/InstallerCore.cpp installer/LzmaBcj.c)
tv_add_version_rc(TailRemote "TailRemote" "TailRemote" "TailRemote.exe")
target_include_directories(TailRemote PRIVATE host panel installer)
target_link_libraries(TailRemote PRIVATE host comctl32 d2d1 dwrite uiautomationcore)

add_executable(tailremote-cli host/CliMain.c)
tv_add_version_rc(tailremote-cli "TailRemote CLI" "tailremote" "tailremote.com")
target_compile_definitions(tailremote-cli PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_compile_options(tailremote-cli PRIVATE /GS- /utf-8)
target_link_options(tailremote-cli PRIVATE /NODEFAULTLIB /ENTRY:mainCRTStartup /SUBSYSTEM:CONSOLE)
target_link_libraries(tailremote-cli PRIVATE kernel32)
set_target_properties(tailremote-cli PROPERTIES OUTPUT_NAME "tailremote" SUFFIX ".com")

add_custom_target(sync_web ALL
  COMMAND ${CMAKE_COMMAND} -E rm -rf "$<TARGET_FILE_DIR:TailRemote>/Web"
  COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${CMAKE_CURRENT_SOURCE_DIR}/../web" "$<TARGET_FILE_DIR:TailRemote>/Web")

option(TAILREMOTE_E2E "Build interactive browser test fixture" OFF)
if(TAILREMOTE_E2E)
  add_executable(tailremote-fixture ../tests/e2e/windows-fixture.cpp)
  target_link_libraries(tailremote-fixture PRIVATE host)
endif()

add_executable(TailRemote.Setup WIN32 Packaging/Icon.rc installer/SetupBootstrap.c installer/LzmaBcj.c installer/app.manifest)
tv_add_version_rc(TailRemote.Setup "TailRemote Setup" "TailRemote.Setup" "TailRemote-Setup.exe")
target_compile_options(TailRemote.Setup PRIVATE /O1 /GS- /utf-8)
target_compile_definitions(TailRemote.Setup PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_link_options(TailRemote.Setup PRIVATE /NODEFAULTLIB /ENTRY:wWinMainCRTStartup /SUBSYSTEM:WINDOWS /OPT:REF /OPT:ICF=10 /INCREMENTAL:NO)
target_link_libraries(TailRemote.Setup PRIVATE kernel32 user32)

if(TAILREMOTE_E2E)
  add_executable(tailremote-synthetic ../tests/e2e/windows-synthetic.cpp)
  target_link_libraries(tailremote-synthetic PRIVATE host)
  add_executable(tailremote-physical ../tests/e2e/windows-physical.cpp)
  target_link_libraries(tailremote-physical PRIVATE host)
endif()

option(TAILREMOTE_HTTP_TESTS "Build isolated raw TCP HTTP contract fixture" OFF)
if(TAILREMOTE_HTTP_TESTS)
  add_executable(tailremote-http-test ../tests/windows/http-test-host.cpp Packaging/Icon.rc)
  target_link_libraries(tailremote-http-test PRIVATE host)
endif()

option(TAILREMOTE_BUILD_TESTS "Build Windows unit tests" OFF)
if(TAILREMOTE_BUILD_TESTS)
  enable_testing()

  add_executable(test_json tests/test_json.cpp)
  target_include_directories(test_json PRIVATE host)
  add_test(NAME test_json COMMAND test_json)

  add_executable(test_encoder_selection tests/test_encoder_selection.cpp)
  target_include_directories(test_encoder_selection PRIVATE host)
  add_test(NAME test_encoder_selection COMMAND test_encoder_selection)

  add_executable(test_capture_policy tests/test_capture_policy.cpp)
  target_include_directories(test_capture_policy PRIVATE host)
  add_test(NAME test_capture_policy COMMAND test_capture_policy)

  add_executable(test_hdr_tonemap tests/test_hdr_tonemap.cpp)
  add_test(NAME test_hdr_tonemap COMMAND test_hdr_tonemap)

  add_executable(test_transfer_path tests/test_transfer_path.cpp)
  target_include_directories(test_transfer_path PRIVATE host)
  add_test(NAME test_transfer_path COMMAND test_transfer_path)

  add_executable(test_miniqr tests/test_miniqr.cpp panel/MiniQr.c)
  set_target_properties(test_miniqr PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
  target_include_directories(test_miniqr PRIVATE panel)
  add_test(NAME test_miniqr COMMAND test_miniqr)

  add_executable(test_tailopus tests/test_tailopus.cpp host/TailOpus.c)
  set_target_properties(test_tailopus PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
  target_include_directories(test_tailopus PRIVATE host)
  add_test(NAME test_tailopus COMMAND test_tailopus)

  add_executable(test_wake_on_lan tests/test_wake_on_lan.cpp)
  target_link_libraries(test_wake_on_lan PRIVATE host)
  add_test(NAME test_wake_on_lan COMMAND test_wake_on_lan)

  add_executable(test_input tests/test_input.cpp host/Input.cpp $<TARGET_OBJECTS:noeh_stubs>)
  target_include_directories(test_input PRIVATE host)
  target_compile_definitions(test_input PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE _WIN32_WINNT=0x0A00)
  if(MSVC)
    target_link_options(test_input PRIVATE $<$<NOT:$<CONFIG:Debug>>:/NODEFAULTLIB:libucrt.lib>)
  endif()
  target_link_libraries(test_input PRIVATE $<$<NOT:$<CONFIG:Debug>>:ucrt.lib> user32)
  add_test(NAME test_input COMMAND test_input)

  if(MSVC)
    foreach(_tv_test test_json test_encoder_selection test_capture_policy test_hdr_tonemap test_transfer_path test_miniqr test_tailopus test_wake_on_lan test_input)
      target_compile_options(${_tv_test} PRIVATE /utf-8)
    endforeach()
  endif()
endif()
