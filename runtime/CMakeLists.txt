cmake_minimum_required(VERSION 3.24)
project(babble_runtime CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

option(BABBLE_ASAN "Build the runtime with AddressSanitizer (soak tests)" OFF)
option(BABBLE_TESTS "Build the runtime unit tests" ON)

set(THIRD_PARTY ${CMAKE_CURRENT_SOURCE_DIR}/../third_party)

# Compile the defaults into the binary so that the runtime does not need its resource folder.
set(BABBLE_DEFAULTS_FILE ${BABBLE_GENERATED_DIR}/defaults.json)
file(READ ${BABBLE_DEFAULTS_FILE} BABBLE_DEFAULTS_JSON)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/resources/defaults.json)
configure_file(src/core/defaults_json.h.in ${CMAKE_CURRENT_BINARY_DIR}/generated/defaults_json.h @ONLY)

# tools/build_executorch.sh builds and installs the ExecuTorch runtime one time.
set(BABBLE_EXECUTORCH_PREFIX "${CMAKE_CURRENT_SOURCE_DIR}/../../et-install" CACHE PATH
    "Install prefix of the ExecuTorch build (tools/build_executorch.sh)")
find_package(executorch CONFIG REQUIRED
    PATHS "${BABBLE_EXECUTORCH_PREFIX}/lib/cmake/ExecuTorch" NO_DEFAULT_PATH)

add_library(babble_core STATIC
    src/core/config.cpp
    src/core/crash.cpp
    src/core/lifecycle.cpp
    src/core/log.cpp
    src/core/metrics.cpp
    src/core/paths.cpp
    src/core/plugin_library.cpp
    src/core/plugin_package.cpp
    src/core/threading.cpp
    src/frame/frame_pool.cpp
    src/camera/eye/dsp_client.cpp
    src/camera/eye/scan/dma_arena.cpp
    src/camera/eye/scan/eye_ring.cpp
    src/camera/eye/scan/scan_eye_source.cpp
    src/camera/device_finder.cpp
    src/camera/plugin_source.cpp
    src/camera/tracking_source.cpp
    src/camera/usb/babble_usb_source.cpp
    src/camera/usb/jpeg.cpp
    src/camera/usb/usb_device.cpp
    src/camera/usb/uvc.cpp
    src/camera/usb/uvc_camera.cpp
    src/platform/app_launcher.cpp
    src/platform/diagnostics.cpp
    src/platform/eye_server_client.cpp
    src/platform/steamvr_client.cpp
    src/platform/steamvr_settings.cpp
    src/model/null_model_runner.cpp
    src/model/preprocess.cpp
    src/model/image_ops.cpp
    src/model/executorch_runner.cpp
    src/model/pipeline.cpp
    src/model/null_pipeline.cpp
    src/model/plugin_pipeline.cpp
    src/model/babble_eye.cpp
    src/model/eye_kit.cpp
    src/model/babble_mono_face.cpp
    src/model/postprocess/face_post.cpp
    src/model/postprocess/one_euro.cpp
    src/model/steamvr_gaze.cpp
    src/model/postprocess/eye_post.cpp
    src/state/expression_state.cpp
    src/sink/debug_sink.cpp
    src/sink/sink.cpp
    src/sink/osc.cpp
    src/sink/osc_sink.cpp
    src/sink/link_sink.cpp
    src/sink/plugin_sink.cpp
    src/sink/vrc_native_sink.cpp
    src/sink/babble_osc_sink.cpp
    src/sink/steam_link.cpp
    src/sink/camera_stream_sink.cpp
    src/sink/record_sink.cpp
    src/core/sha256.cpp
    src/platform/process.cpp
    src/platform/curl.cpp
    src/capture/capture_protocol.cpp
    src/capture/capture_server.cpp
    src/capture/github_release.cpp
    src/capture/app_installer.cpp
    src/update/version.cpp
    src/update/runtime_updater.cpp
    src/capture/uploader.cpp
    src/capture/hevc_encoder.cpp
    src/capture/packager.cpp
    src/ui/canvas.cpp
    src/ui/font.cpp
    src/ui/image.cpp
    src/ui/dashboard_view.cpp
    src/ui/dashboard.cpp
    src/ui/vk_uploader.cpp
)
if(BABBLE_FRUNK_MOUTH)
    # Add the code for the stereo mouth cameras of the Frame, which only dev builds use.
    target_sources(babble_core PRIVATE
        src/frame/stereo_pairer.cpp
        src/camera/v4l2/v4l2_capture.cpp
        src/camera/v4l2/v4l2_controls.cpp
        src/camera/v4l2/v4l2_subdev.cpp
        src/camera/mouth/exposure_controller.cpp
        src/camera/mouth/frame_mouth_source.cpp
        src/platform/camera_arbiter_client.cpp
        src/platform/media_graph.cpp
        src/model/fusionnet_mouth.cpp
        src/model/postprocess/mouth_post.cpp)
endif()
# Make the profile flags PUBLIC so that all targets see the same values.
target_compile_definitions(babble_core PUBLIC
    BABBLE_FRUNK_MOUTH=$<BOOL:${BABBLE_FRUNK_MOUTH}> BABBLE_DEV_FEATURES=$<BOOL:${BABBLE_DEV_FEATURES}>)
target_include_directories(babble_core
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_BINARY_DIR}/generated ${BABBLE_GENERATED_DIR}
           ${CMAKE_CURRENT_SOURCE_DIR}/../sdk/include
    SYSTEM PUBLIC ${THIRD_PARTY}/nlohmann_json/single_include ${THIRD_PARTY}/openvr ${THIRD_PARTY}/stb)
target_compile_options(babble_core PUBLIC -Wall -Wextra -Wno-unused-parameter)
add_dependencies(babble_core babble_version)   # This target makes generated/babble_version.h.
target_link_libraries(babble_core PUBLIC pthread ${CMAKE_DL_LIBS}
    executorch extension_module_static extension_tensor extension_threadpool
    xnnpack_backend executorch_selected_kernels portable_kernels
    ${THIRD_PARTY}/openvr/lib/linuxarm64/libopenvr_api.so
    vulkan)

if(BABBLE_ASAN)
    target_compile_options(babble_core PUBLIC -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(babble_core PUBLIC -fsanitize=address)
endif()

add_executable(babble_runtime src/main.cpp)
target_link_libraries(babble_runtime PRIVATE babble_core)
# libopenvr_api.so is in the same folder as the binary.
set_target_properties(babble_runtime PROPERTIES OUTPUT_NAME babble-runtime
    BUILD_RPATH "${THIRD_PARTY}/openvr/lib/linuxarm64" INSTALL_RPATH "$ORIGIN")
target_link_options(babble_runtime PRIVATE "-Wl,-rpath,$ORIGIN"
    $<$<CONFIG:Release>:-Wl,--strip-all>
    -rdynamic)   # This option puts function names in crash backtraces.
if(NOT BABBLE_ASAN)
    # Link libstdc++ statically because the binary must not use the libstdc++ of the OS.
    target_link_options(babble_runtime PRIVATE -static-libstdc++ -static-libgcc)
endif()

# This development tool renders the dashboard pages to PNG without SteamVR.
add_executable(dashboard_preview tools/dashboard_preview.cpp)
target_link_libraries(dashboard_preview PRIVATE babble_core)
set_target_properties(dashboard_preview PROPERTIES BUILD_RPATH "${THIRD_PARTY}/openvr/lib/linuxarm64")
target_compile_definitions(dashboard_preview PRIVATE BABBLE_RESOURCES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/resources")

# This tool measures the time of a .pte model in the same way that the runtime runs it.
add_executable(model_bench tools/model_bench.cpp)
target_link_libraries(model_bench PRIVATE babble_core)
set_target_properties(model_bench PROPERTIES BUILD_RPATH "${THIRD_PARTY}/openvr/lib/linuxarm64")

# This tool packages a recorded dataset session by hand.
add_executable(dataset_package tools/dataset_package.cpp)
target_link_libraries(dataset_package PRIVATE babble_core)
set_target_properties(dataset_package PROPERTIES BUILD_RPATH "${THIRD_PARTY}/openvr/lib/linuxarm64")

# This debug tool reads frames from a Babble face tracker over usbfs.
add_executable(babble_usb_probe tools/babble_usb_probe.cpp)
target_link_libraries(babble_usb_probe PRIVATE babble_core)
set_target_properties(babble_usb_probe PROPERTIES BUILD_RPATH "${THIRD_PARTY}/openvr/lib/linuxarm64")

if(BABBLE_TESTS)
    enable_testing()
    add_executable(babble_tests
        tests/main.cpp
        tests/test_mailbox.cpp
        tests/test_rate_limiter.cpp
        tests/test_dsp_layout.cpp
        tests/test_config.cpp
        tests/test_tracking_source.cpp
        tests/test_sinks.cpp
        tests/test_image_ops.cpp
        tests/test_executorch_runner.cpp
        tests/test_eye_kit.cpp
        tests/test_postprocess.cpp
        tests/test_gaze.cpp
        tests/test_app_launcher.cpp
        tests/test_dashboard.cpp
        tests/test_eye_server.cpp
        tests/test_packager.cpp
        tests/test_plugin_package.cpp
        tests/test_plugin_sink.cpp
        tests/test_plugin_tracking.cpp
        tests/test_link_sink.cpp
        tests/test_babble_tracker.cpp
        tests/test_pipeline_base.cpp
        tests/test_log.cpp
        tests/test_vrc_native.cpp
        tests/test_steam_link.cpp
        tests/test_camera_stream.cpp
        tests/test_eye_scan.cpp
        tests/test_record_sink.cpp
        tests/test_process.cpp
        tests/test_capture_protocol.cpp
        tests/test_sha256.cpp
        tests/test_capture_apps.cpp
        tests/test_runtime_updater.cpp
    )
    if(BABBLE_FRUNK_MOUTH)
        target_sources(babble_tests PRIVATE tests/test_stereo_pairer.cpp)
    endif()
    target_link_libraries(babble_tests PRIVATE babble_core)
    set_target_properties(babble_tests PROPERTIES BUILD_RPATH "${THIRD_PARTY}/openvr/lib/linuxarm64")
    target_include_directories(babble_tests SYSTEM PRIVATE ${THIRD_PARTY}/doctest)
    target_compile_definitions(babble_tests PRIVATE BABBLE_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data"
        BABBLE_MODELS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/resources/models"
        BABBLE_RESOURCES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/resources")
    add_test(NAME babble_tests COMMAND babble_tests)

    # The tests load the SDK template plugin, a plugin for each tracking ABI, and a plugin with wrong ABI versions.
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../sdk/templates/output_plugin ${CMAKE_CURRENT_BINARY_DIR}/template_plugin)
    foreach(plugin bad_abi test_source test_model)
        add_library(babble_${plugin}_plugin SHARED tests/plugins/${plugin}.cpp)
        target_include_directories(babble_${plugin}_plugin PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../sdk/include)
        add_dependencies(babble_tests babble_${plugin}_plugin)
    endforeach()
    add_dependencies(babble_tests babble_udp_json)
    target_compile_definitions(babble_tests PRIVATE BABBLE_TEMPLATE_PLUGIN="$<TARGET_FILE:babble_udp_json>"
        BABBLE_BAD_ABI_PLUGIN="$<TARGET_FILE:babble_bad_abi_plugin>"
        BABBLE_TEST_SOURCE_PLUGIN="$<TARGET_FILE:babble_test_source_plugin>"
        BABBLE_TEST_MODEL_PLUGIN="$<TARGET_FILE:babble_test_model_plugin>")
    # The plugins in plugins/ are separate from the runtime, and the folder can be empty or missing. Building them here
    # makes sure that they still fit the SDK.
    file(GLOB plugin_projects CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/../plugins/*/CMakeLists.txt)
    foreach(project ${plugin_projects})
        get_filename_component(plugin_dir ${project} DIRECTORY)
        get_filename_component(plugin ${plugin_dir} NAME)
        add_subdirectory(${plugin_dir} ${CMAKE_CURRENT_BINARY_DIR}/plugins/${plugin})
    endforeach()
endif()
