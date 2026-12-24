# common compile definitions
# this file will also load platform specific definitions

list(APPEND SUNSHINE_COMPILE_OPTIONS -Wall -Wno-sign-compare)
# Wall - enable all warnings
# Werror - treat warnings as errors
# Wno-maybe-uninitialized/Wno-uninitialized - disable warnings for maybe uninitialized variables
# Wno-sign-compare - disable warnings for signed/unsigned comparisons
# Wno-restrict - disable warnings for memory overlap
# Wmissing-field-initializers - enable warnings for missing field initializers
# Wno-missing-designated-field-initializers - disable warning for missing designated initializers
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC specific compile options

    # GCC 12 and higher will complain about maybe-uninitialized
    if(CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 12)
        list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-maybe-uninitialized)

        # Disable the bogus warning that may prevent compilation (only for GCC 12).
        # See https://gcc.gnu.org/bugzilla/show_bug.cgi?id=105651.
        if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13)
            list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-restrict)
        endif()
    endif()

    # GCC 15 will complain about uninitialized variables in some cases (Simple-Web-Server)
    if(CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 15)
        list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-uninitialized)
    endif()
elseif(CMAKE_CXX_COMPILER_ID MATCHES "^(Apple)?Clang$")
    # Clang specific compile options

    # Clang doesn't actually complain about this this, so disabling for now
    # list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-uninitialized)

    # Warn for missing positional field initializers but not designated initializers
    if(CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 19)
        list(APPEND SUNSHINE_COMPILE_OPTIONS -Wmissing-field-initializers)
        list(APPEND SUNSHINE_COMPILE_OPTIONS -Wno-missing-designated-field-initializers)
    endif()

    # Some libc++ versions on Apple and FreeBSD guard std::jthread behind this flag.
    if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
        list(APPEND SUNSHINE_COMPILE_OPTIONS -fexperimental-library)
        list(APPEND SUNSHINE_LINK_OPTIONS -fexperimental-library)
    endif()
endif()
if(BUILD_WERROR)
    list(APPEND SUNSHINE_COMPILE_OPTIONS -Werror)
endif()

# setup assets directory
if(NOT SUNSHINE_ASSETS_DIR)
    set(SUNSHINE_ASSETS_DIR "assets")
endif()

# platform specific compile definitions
if(WIN32)
    include(${CMAKE_MODULE_PATH}/compile_definitions/windows.cmake)
elseif(UNIX)
    include(${CMAKE_MODULE_PATH}/compile_definitions/unix.cmake)

    if(APPLE)
        include(${CMAKE_MODULE_PATH}/compile_definitions/macos.cmake)
    else()
        include(${CMAKE_MODULE_PATH}/compile_definitions/linux.cmake)
    endif()
endif()

# libvirtualhid
CPMGetPackage(libvirtualhid)
list(APPEND SUNSHINE_EXTERNAL_LIBRARIES libvirtualhid::libvirtualhid)
list(APPEND PLATFORM_TARGET_FILES
        "${CMAKE_SOURCE_DIR}/src/platform/virtualhid_input.h"
        "${CMAKE_SOURCE_DIR}/src/platform/virtualhid_input.cpp")

# build libevdev before the libvirtualhid target when using the ExternalProject fallback
if(EXTERNAL_PROJECT_LIBEVDEV_USED AND TARGET libvirtualhid)
    add_dependencies(libvirtualhid libevdev)
endif()

set(NVENC_PUBLIC_SOURCES
        "${CMAKE_SOURCE_DIR}/src/nvenc/nvenc_config.h"
        "${CMAKE_SOURCE_DIR}/src/nvenc/nvenc_d3d11_interface.h"
        "${CMAKE_SOURCE_DIR}/src/nvenc/nvenc_dynamic_factory.cpp"
        "${CMAKE_SOURCE_DIR}/src/nvenc/nvenc_dynamic_factory.h"
        "${CMAKE_SOURCE_DIR}/src/nvenc/nvenc_dynamic_factory_versions.h"
        "${CMAKE_SOURCE_DIR}/src/nvenc/nvenc_encoded_frame.h"
        "${CMAKE_SOURCE_DIR}/src/nvenc/nvenc_encoder.h"
        "${CMAKE_SOURCE_DIR}/src/nvenc/nvenc_shared_dll.h"
        "${CMAKE_SOURCE_DIR}/src/nvenc/nvenc_version.h"
)
set(NVENC_SOURCES ${NVENC_PUBLIC_SOURCES})

if(WIN32)
    set(NVENC_IMPLEMENTATION_SOURCES
            "${CMAKE_SOURCE_DIR}/src/nvenc/nvenc_base.cpp"
            "${CMAKE_SOURCE_DIR}/src/nvenc/nvenc_d3d11.cpp"
            "${CMAKE_SOURCE_DIR}/src/nvenc/nvenc_d3d11_native.cpp"
            "${CMAKE_SOURCE_DIR}/src/nvenc/nvenc_d3d11_on_cuda.cpp"
            "${CMAKE_SOURCE_DIR}/src/nvenc/nvenc_dynamic_factory_impl.cpp"
            "${CMAKE_SOURCE_DIR}/src/nvenc/nvenc_utils.cpp"
    )

    # Add a version-isolated NVENC implementation object library.
    # add_nvenc_sdk_implementation: args = `target_name`, `sdk_version`, `sdk_include_dir`
    function(add_nvenc_sdk_implementation target_name sdk_version sdk_include_dir)
        add_library(${target_name} OBJECT ${NVENC_IMPLEMENTATION_SOURCES})
        target_include_directories(${target_name} BEFORE PRIVATE
                "${CMAKE_SOURCE_DIR}"
                "${sdk_include_dir}")
        target_compile_definitions(${target_name} PRIVATE
                NVENC_FACTORY_SUFFIX=${sdk_version}
                NVENC_NAMESPACE=nvenc_${sdk_version}
                NVENC_SDK_VERSION=${sdk_version}
        )
        target_compile_options(${target_name} PRIVATE ${SUNSHINE_COMPILE_OPTIONS})
    endfunction()

    add_nvenc_sdk_implementation(nvenc_sdk_1100 1100 "${NV_CODEC_HEADERS_11_INCLUDE_DIR}")
    add_nvenc_sdk_implementation(nvenc_sdk_1200 1200 "${NV_CODEC_HEADERS_12_INCLUDE_DIR}")
    add_nvenc_sdk_implementation(nvenc_sdk_1300 1300 "${NV_CODEC_HEADERS_13_INCLUDE_DIR}")
    add_nvenc_sdk_implementation(nvenc_sdk_1301 1301 "${NV_CODEC_HEADERS_13_1_INCLUDE_DIR}")

    list(APPEND NVENC_SOURCES
            $<TARGET_OBJECTS:nvenc_sdk_1100>
            $<TARGET_OBJECTS:nvenc_sdk_1200>
            $<TARGET_OBJECTS:nvenc_sdk_1300>
            $<TARGET_OBJECTS:nvenc_sdk_1301>
    )
endif()

list(APPEND PLATFORM_TARGET_FILES ${NVENC_SOURCES})

set(SUNSHINE_TARGET_FILES
        "${moonlight-common-c_SOURCE_DIR}/src/Input.h"
        "${moonlight-common-c_SOURCE_DIR}/src/Rtsp.h"
        "${moonlight-common-c_SOURCE_DIR}/src/RtspParser.c"
        "${moonlight-common-c_SOURCE_DIR}/src/Video.h"
        "${moonlight-common-c_SOURCE_DIR}/nanors/deps/obl/oblas_common.c"
        "${moonlight-common-c_SOURCE_DIR}/nanors/deps/obl/oblas_lite.c"
        "${moonlight-common-c_SOURCE_DIR}/nanors/rs.c"
        "${CMAKE_SOURCE_DIR}/src/upnp.cpp"
        "${CMAKE_SOURCE_DIR}/src/upnp.h"
        "${CMAKE_SOURCE_DIR}/src/cbs.cpp"
        "${CMAKE_SOURCE_DIR}/src/utility.h"
        "${CMAKE_SOURCE_DIR}/src/uuid.h"
        "${CMAKE_SOURCE_DIR}/src/config.h"
        "${CMAKE_SOURCE_DIR}/src/config.cpp"
        "${CMAKE_SOURCE_DIR}/src/display_device.h"
        "${CMAKE_SOURCE_DIR}/src/display_device.cpp"
        "${CMAKE_SOURCE_DIR}/src/entry_handler.cpp"
        "${CMAKE_SOURCE_DIR}/src/entry_handler.h"
        "${CMAKE_SOURCE_DIR}/src/file_handler.cpp"
        "${CMAKE_SOURCE_DIR}/src/file_handler.h"
        "${CMAKE_SOURCE_DIR}/src/globals.cpp"
        "${CMAKE_SOURCE_DIR}/src/globals.h"
        "${CMAKE_SOURCE_DIR}/src/logging.cpp"
        "${CMAKE_SOURCE_DIR}/src/logging.h"
        "${CMAKE_SOURCE_DIR}/src/main.cpp"
        "${CMAKE_SOURCE_DIR}/src/main.h"
        "${CMAKE_SOURCE_DIR}/src/crypto.cpp"
        "${CMAKE_SOURCE_DIR}/src/crypto.h"
        "${CMAKE_SOURCE_DIR}/src/nvhttp.cpp"
        "${CMAKE_SOURCE_DIR}/src/nvhttp.h"
        "${CMAKE_SOURCE_DIR}/src/httpcommon.cpp"
        "${CMAKE_SOURCE_DIR}/src/httpcommon.h"
        "${CMAKE_SOURCE_DIR}/src/confighttp.cpp"
        "${CMAKE_SOURCE_DIR}/src/confighttp.h"
        "${CMAKE_SOURCE_DIR}/src/compat/moonlight.h"
        "${CMAKE_SOURCE_DIR}/src/rtsp.cpp"
        "${CMAKE_SOURCE_DIR}/src/rtsp.h"
        "${CMAKE_SOURCE_DIR}/src/stream.cpp"
        "${CMAKE_SOURCE_DIR}/src/stream.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_app_closer.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_app_closer.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_apps.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_apps.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_apps_discover.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_apps_discover.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_apps_icons.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_apps_icons.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_apps_store.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_apps_store.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_async_http_stream.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_cursor_fx.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_cursor_fx.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_cursor_fx_kwin.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_cursor_fx_kwin.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_dbus_host.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_dbus_host.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_diagnostics.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_diagnostics.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_dual_cursor.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_dual_cursor.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_grace_timer.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_grace_timer.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_http.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_http.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_isolated_input.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_isolated_input.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_isolated_keymap.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_isolated_keymap.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_isolated_sandbox.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_isolated_sandbox.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_isolated_session.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_isolated_session.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_jpeg_encoder.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_jpeg_encoder.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_kscreen.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_kscreen.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_kwin_fake_input.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_kwin_fake_input.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_kwin_scripting.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_kwin_scripting.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_lifecycle.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_lifecycle.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_monitor_mover.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_monitor_mover.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_monitor_mover_win32.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_proc_tree.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_proc_tree.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_process_util.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_process_util.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_pulse_probe.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_pulse_probe.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_settings.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_settings.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_state_store.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_state_store.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_steam_manifest.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_steam_manifest.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_string_utils.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_talkback.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_talkback.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_text_input.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_text_input.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_text_input_atspi.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_text_input_internal.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_text_input_kwin.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_text_input_win32.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_text_input_x11.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_tray.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_tray.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_tray_extensions.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_tray_extensions.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_update.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_update.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_vdisplay_backend.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_vdisplay_kwin.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_vdisplay_win32.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_virtual_display.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_virtual_display.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_webcam.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_webcam.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_webcam_audio.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_webcam_audio.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_window_kwin_scripts.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_window_kwin_scripts.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_window_matcher.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_window_matcher.h"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_window_placement.cpp"
        "${CMAKE_SOURCE_DIR}/src/sunbeam_window_placement.h"
        "${CMAKE_SOURCE_DIR}/src/video.cpp"
        "${CMAKE_SOURCE_DIR}/src/video.h"
        "${CMAKE_SOURCE_DIR}/src/video_colorspace.cpp"
        "${CMAKE_SOURCE_DIR}/src/video_colorspace.h"
        "${CMAKE_SOURCE_DIR}/src/input.cpp"
        "${CMAKE_SOURCE_DIR}/src/input.h"
        "${CMAKE_SOURCE_DIR}/src/audio.cpp"
        "${CMAKE_SOURCE_DIR}/src/audio.h"
        "${CMAKE_SOURCE_DIR}/src/platform/common.h"
        "${CMAKE_SOURCE_DIR}/src/platform/permissions.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/permissions.h"
        "${CMAKE_SOURCE_DIR}/src/process.cpp"
        "${CMAKE_SOURCE_DIR}/src/process.h"
        "${CMAKE_SOURCE_DIR}/src/network.cpp"
        "${CMAKE_SOURCE_DIR}/src/network.h"
        "${CMAKE_SOURCE_DIR}/src/move_by_copy.h"
        "${CMAKE_SOURCE_DIR}/src/system_tray.cpp"
        "${CMAKE_SOURCE_DIR}/src/system_tray.h"
        "${CMAKE_SOURCE_DIR}/src/task_pool.h"
        "${CMAKE_SOURCE_DIR}/src/thread_pool.h"
        "${CMAKE_SOURCE_DIR}/src/thread_safe.h"
        "${CMAKE_SOURCE_DIR}/src/sync.h"
        "${CMAKE_SOURCE_DIR}/src/round_robin.h"
        "${CMAKE_SOURCE_DIR}/src/stat_trackers.h"
        "${CMAKE_SOURCE_DIR}/src/stat_trackers.cpp"
        ${PLATFORM_TARGET_FILES})

if(NOT SUNSHINE_ASSETS_DIR_DEF)
    set(SUNSHINE_ASSETS_DIR_DEF "${SUNSHINE_ASSETS_DIR}")
endif()
list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_ASSETS_DIR="${SUNSHINE_ASSETS_DIR_DEF}")

# Publisher metadata
list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_PUBLISHER_NAME="${SUNSHINE_PUBLISHER_NAME}")
list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_PUBLISHER_WEBSITE="${SUNSHINE_PUBLISHER_WEBSITE}")
list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_PUBLISHER_ISSUE_URL="${SUNSHINE_PUBLISHER_ISSUE_URL}")

include_directories(
        BEFORE
        SYSTEM
        "${CMAKE_SOURCE_DIR}/third-party"
        "${moonlight-common-c_SOURCE_DIR}/enet/include"
        "${moonlight-common-c_SOURCE_DIR}/nanors"
        "${moonlight-common-c_SOURCE_DIR}/nanors/deps/obl"
        "${SUNSHINE_DEPENDENCY_INCLUDE_DIR}"
        ${OPENSSL_INCLUDE_DIR}
        ${Opus_INCLUDE_DIR}
        ${FFMPEG_INCLUDE_DIRS}
        ${Boost_INCLUDE_DIRS}  # has to be the last, or we get runtime error on macOS ffmpeg encoder
)

if(NOT APPLE)
    include_directories(BEFORE SYSTEM "${NV_CODEC_HEADERS_13_1_INCLUDE_DIR}")
endif()

list(APPEND SUNSHINE_EXTERNAL_LIBRARIES
        ${MINIUPNP_LIBRARIES}
        ${CMAKE_THREAD_LIBS_INIT}
        enet
        libdisplaydevice::display_device
        lizardbyte::common
        nlohmann_json::nlohmann_json
        ${Opus_LIBRARY}
        ${FFMPEG_LIBRARIES}
        ${Boost_LIBRARIES}
        ${OPENSSL_LIBRARIES}
        ${PLATFORM_LIBRARIES})

# Sunbeam version header generated from sunbeam-version.properties
set(SUNBEAM_VERSION "dev")
if(EXISTS "${CMAKE_SOURCE_DIR}/sunbeam-version.properties")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/sunbeam-version.properties")
    file(STRINGS "${CMAKE_SOURCE_DIR}/sunbeam-version.properties" _sunbeam_ver_lines)
    set(_sb_major "0")
    set(_sb_minor "0")
    set(_sb_patch "0")
    set(_sb_beta "0")
    foreach(_line IN LISTS _sunbeam_ver_lines)
        if(_line MATCHES "^major=([0-9]+)$")
            set(_sb_major "${CMAKE_MATCH_1}")
        elseif(_line MATCHES "^minor=([0-9]+)$")
            set(_sb_minor "${CMAKE_MATCH_1}")
        elseif(_line MATCHES "^patch=([0-9]+)$")
            set(_sb_patch "${CMAKE_MATCH_1}")
        elseif(_line MATCHES "^beta=([0-9]+)$")
            set(_sb_beta "${CMAKE_MATCH_1}")
        endif()
    endforeach()
    if(_sb_beta GREATER 0)
        set(SUNBEAM_VERSION "${_sb_major}.${_sb_minor}.${_sb_patch}-beta.${_sb_beta}")
    else()
        set(SUNBEAM_VERSION "${_sb_major}.${_sb_minor}.${_sb_patch}")
    endif()
endif()
configure_file(
        "${CMAKE_SOURCE_DIR}/cmake/sunbeam_version.h.in"
        "${CMAKE_BINARY_DIR}/generated-src/sunbeam_version.h"
        @ONLY)
include_directories(SYSTEM "${CMAKE_BINARY_DIR}/generated-src")

# Embed Sunbeam QML overlay sources into a build-time generated header so staged single binaries
# remain self-contained while keeping real lintable .qml files in src_assets/linux/assets/sunbeam/.
set(SUNBEAM_QML_ASSETS_HEADER "${CMAKE_BINARY_DIR}/generated-src/sunbeam_qml_assets.h")
set(SUNBEAM_CURSOR_FX_OVERLAY_QML "${CMAKE_SOURCE_DIR}/src_assets/linux/assets/sunbeam/cursor_fx_overlay.qml")
add_custom_command(
        OUTPUT "${SUNBEAM_QML_ASSETS_HEADER}"
        COMMAND "${CMAKE_COMMAND}"
                "-DOUTPUT_FILE=${SUNBEAM_QML_ASSETS_HEADER}"
                "-DNAMESPACE=sunbeam::assets"
                "-DASSETS=k_cursor_fx_overlay_qml=${SUNBEAM_CURSOR_FX_OVERLAY_QML}"
                -P "${CMAKE_SOURCE_DIR}/cmake/embed_text_assets.cmake"
        DEPENDS
                "${CMAKE_SOURCE_DIR}/cmake/embed_text_assets.cmake"
                "${SUNBEAM_CURSOR_FX_OVERLAY_QML}"
        COMMENT "Generating embedded Sunbeam QML assets header"
        VERBATIM)
add_custom_target(generate_sunbeam_qml_assets DEPENDS "${SUNBEAM_QML_ASSETS_HEADER}")
list(APPEND SUNSHINE_TARGET_DEPENDENCIES generate_sunbeam_qml_assets)

# Copy Sunbeam tray icons to the build assets directory
set(SUNBEAM_TRAY_ICONS
        sunbeam-tray.png
        sunbeam-tray-playing.png
        sunbeam-tray-pausing.png
        sunbeam-tray-locked.png)
set(_sunbeam_tray_copy_commands)
foreach(_icon IN LISTS SUNBEAM_TRAY_ICONS)
    list(APPEND _sunbeam_tray_copy_commands
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_SOURCE_DIR}/src_assets/common/assets/${_icon}"
            "${CMAKE_BINARY_DIR}/assets/${_icon}")
endforeach()
add_custom_target(sync_sunbeam_tray_icons ALL
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/assets"
        ${_sunbeam_tray_copy_commands}
        COMMENT "Synchronizing Sunbeam tray icons"
        VERBATIM)
list(APPEND SUNSHINE_TARGET_DEPENDENCIES sync_sunbeam_tray_icons)

# tray icon
if(SUNSHINE_ENABLE_TRAY)
    list(APPEND SUNSHINE_EXTERNAL_LIBRARIES tray::tray)
else()
    set(SUNSHINE_TRAY 0)
    message(STATUS "Tray icon disabled")
endif()
list(APPEND SUNSHINE_DEFINITIONS SUNSHINE_TRAY=${SUNSHINE_TRAY})
