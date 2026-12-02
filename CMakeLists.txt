cmake_minimum_required(VERSION 3.4.1)

project(attention_demo)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_FLAGS "-pthread")

if(CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
# OrangePi or other for development
    find_package(Boost REQUIRED COMPONENTS filesystem system)
    find_package(OpenCV REQUIRED)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(GST REQUIRED gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0 gstreamer-pbutils-1.0)

    include_directories(${GST_INCLUDE_DIRS})
    link_directories(${GST_LIBRARY_DIRS})

    set(MY_LIBS ${Boost_LIBRARIES} ${OpenCV_LIBS} ${GST_LIBRARIES})
else()
# cross-compile from x86 for rk3588/XT5, rk3568/LS5
    # Only apply cross-compile flags if we're actually cross-compiling (not building tests)
    if(NOT BUILD_TESTS)
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-poison-system-directories")
        set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wpoison-system-directories")
    endif()

    set(BOOST_ROOT ${CMAKE_SOURCE_DIR}/sdk/sysroots/aarch64-oe-linux/usr)

    include_directories(${OECORE_TARGET_SYSROOT}/usr/include)
    include_directories(${OECORE_TARGET_SYSROOT}/usr/include/opencv4)
    include_directories(${OECORE_TARGET_SYSROOT}/usr/include/opencv4/opencv2)
    include_directories(${OECORE_TARGET_SYSROOT}/usr/include/rga)
    include_directories(${OECORE_TARGET_SYSROOT}/usr/include/gstreamer-1.0)
    include_directories(${OECORE_TARGET_SYSROOT}/usr/include/glib-2.0)
    include_directories(${OECORE_TARGET_SYSROOT}/usr/lib/glib-2.0/include)

    link_directories(${OECORE_TARGET_SYSROOT}/usr/lib)
    set(MY_LIBS 
        opencv_core opencv_aruco opencv_bgsegm opencv_calib3d
        opencv_ccalib opencv_datasets opencv_features2d opencv_gapi
        opencv_hfs opencv_imgcodecs opencv_img_hash opencv_imgproc
        opencv_line_descriptor opencv_optflow opencv_photo opencv_quality
        opencv_rapid opencv_rgbd opencv_saliency opencv_shape
        opencv_stereo opencv_stitching opencv_superres opencv_surface_matching
        opencv_tracking opencv_ts opencv_videoio opencv_video
        opencv_videostab opencv_xfeatures2d opencv_ximgproc opencv_xphoto
        gstreamer-1.0 gstapp-1.0 gstbase-1.0 gstvideo-1.0 gstpbutils-1.0 gobject-2.0 glib-2.0
    )
endif()

# ---- Find the SDK's ext-bundle tarball ----
# Primary (correct) location when the SDK is sourced:
set(EXT_BUNDLE_TGZ "${OECORE_TARGET_SYSROOT}/usr/share/ext-bundle/ext-bundle-payload.tar.gz")

# Fallback (in case you're pointing at a local SDK folder in-tree)
if(NOT EXISTS "${EXT_BUNDLE_TGZ}")
  set(EXT_BUNDLE_TGZ "${CMAKE_SOURCE_DIR}/sdk/sysroots/aarch64-oe-linux/usr/share/ext-bundle/ext-bundle-payload.tar.gz")
endif()

if(NOT EXISTS "${EXT_BUNDLE_TGZ}")
  message(WARNING "ext-bundle tarball not found: ${EXT_BUNDLE_TGZ}\n"
                  "GStreamer runtime/plugins will NOT be bundled with the extension.")
endif()

# Set the build type to Debug to include debug symbols
set(CMAKE_BUILD_TYPE Debug)

# Add the -g flag to the compiler options
set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} -g")

# skip 3rd-party lib dependencies
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--allow-shlib-undefined")

# Export the dynamic symbol table so backtrace()/backtrace_symbols_fd() in the
# crash handler can resolve addresses to function names (used to locate the
# exact call site of a fatal signal such as a glibc double-free abort).
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -rdynamic")

# ---- Heap-corruption diagnostics ------------------------------------------
# We are chasing a rare heap-corruption crash (a std::vector<Detection>/
# std::vector<TrackedBox> abort that only reproduces after many hours). These
# flags make libstdc++ turn precondition violations - most importantly an
# out-of-bounds std::vector/std::string operator[] - into an immediate abort AT
# the offending call site, instead of silently smashing the heap and aborting
# much later in an unrelated allocation. Combined with the -rdynamic crash
# handler above, the resulting backtrace points straight at the culprit.
# Cost is negligible (a size comparison on operator[]), so it is safe to keep on.
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -D_GLIBCXX_ASSERTIONS")

# Optional, heavier diagnostic build: -DENABLE_ASAN=ON would add AddressSanitizer.
# NOTE: this BrightSign aarch64 cross-SDK does NOT ship the libasan runtime
# (only the compiler plugin header is present), so an ASan build cannot be
# linked for the target. The option is kept for completeness but hard-errors so
# nobody wastes time on a link failure. For on-device heap-corruption diagnosis
# use -D_GLIBCXX_ASSERTIONS (above, always on) together with the glibc heap
# checker MALLOC_CHECK_=3 / GLIBC_TUNABLES=glibc.malloc.check=3, which the
# extension launcher (bsext_init) enables when /storage/sd/ARGUS_MALLOC_CHECK
# exists. Both abort on the first detected inconsistency and are captured by the
# -rdynamic crash-backtrace handler.
option(ENABLE_ASAN "Build with AddressSanitizer (NOT available in this SDK)" OFF)
if(ENABLE_ASAN)
  message(FATAL_ERROR
    "ENABLE_ASAN is not supported: the aarch64 cross-SDK has no libasan runtime. "
    "Use -D_GLIBCXX_ASSERTIONS (already enabled) and MALLOC_CHECK_=3 on-device instead.")
endif()

# install target and libraries
if(NOT DEFINED TARGET_SOC)
  set(TARGET_SOC rk3588)
endif()

if(NOT DEFINED LIB_ARCH)
  set(LIB_ARCH aarch64)
endif()

string(TOLOWER ${CMAKE_SYSTEM_NAME} cmake_system_name_lower)
string(TOLOWER ${LIB_ARCH} lib_arch_lower)
set(CMAKE_INSTALL_PREFIX ${CMAKE_SOURCE_DIR}/install/${TARGET_SOC}_${cmake_system_name_lower}_${lib_arch_lower})

set(CMAKE_SKIP_INSTALL_RPATH FALSE)
set(CMAKE_BUILD_WITH_INSTALL_RPATH TRUE)
set(CMAKE_INSTALL_RPATH "${CMAKE_INSTALL_PREFIX}/lib")

# rknn api
set(LIB_ARCH aarch64)
set(RKNN_RT_LIB ${CMAKE_SOURCE_DIR}/include/librknnrt.so)

#rga -- the 3588 rga lib is okay 3576
# set(RGA_PATH ${CMAKE_SOURCE_DIR}/include/3rdparty/rga/RK3588)
# set(RGA_LIB ${RGA_PATH}/lib/Linux//${LIB_ARCH}/librga.so)
if(CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
  # Native build - try to find RGA, make optional for non-Rockchip boards
  find_library(RGA_LIB NAMES rga rga2 PATHS /usr/lib /usr/local/lib /usr/lib/aarch64-linux-gnu)
  if(RGA_LIB)
    message(STATUS "Found RGA: ${RGA_LIB}")
    set(HAVE_RGA TRUE)
  else()
    message(WARNING "RGA library not found - RGA acceleration disabled for native build")
    set(HAVE_RGA FALSE)
    set(RGA_LIB "")
  endif()
else()
  # Cross-compile - use SDK sysroot
  set(RGA_LIB ${OECORE_TARGET_SYSROOT}/usr/lib/librga.so)
  set(HAVE_RGA TRUE)
endif()

# turbojpeg
# set(TURBOJPEG_PATH ${CMAKE_SOURCE_DIR}/include/3rdparty/turbojpeg/lib/Linux/aarch64)
# set(TURBOJPEG_LIB ${TURBOJPEG_PATH}/libturbojpeg.a)


# include_directories(${RKNN_API_PATH}/include)
include_directories(${CMAKE_SOURCE_DIR}/include/3rdparty)
include_directories(${RGA_PATH}/include)

# opencv
if(CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
  find_package(OpenCV REQUIRED)

  # TurboJPEG - Ubuntu doesn't provide CMake config, find manually
  find_path(TURBOJPEG_INCLUDE_DIR turbojpeg.h)
  find_library(TURBOJPEG_LIB turbojpeg)
  if(NOT TURBOJPEG_INCLUDE_DIR OR NOT TURBOJPEG_LIB)
    message(FATAL_ERROR "TurboJPEG not found. Install with: sudo apt install libturbojpeg0-dev")
  endif()
  include_directories(${TURBOJPEG_INCLUDE_DIR})
  message(STATUS "Found TurboJPEG: ${TURBOJPEG_LIB}")
else()
  message(STATUS "OECORE_TARGET_SYSROOT: ${OECORE_TARGET_SYSROOT}")
  include_directories(${OECORE_TARGET_SYSROOT}/usr/include)
  include_directories(${OECORE_TARGET_SYSROOT}/usr/include/opencv4)
  include_directories(${OECORE_TARGET_SYSROOT}/usr/include/rga)
  include_directories(${OECORE_TARGET_SYSROOT}/usr/include/turbojpeg)
endif()

set(CMAKE_INSTALL_RPATH "lib")

if(NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
  get_filename_component(OECORE_TARGET_SYSROOT_ABS "${OECORE_TARGET_SYSROOT}" ABSOLUTE)
  message(STATUS "OECORE_TARGET_SYSROOT_ABS: ${OECORE_TARGET_SYSROOT_ABS}")
  set(OpenCV_LIBS
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_core.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_aruco.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_bgsegm.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_calib3d.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_ccalib.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_datasets.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_features2d.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_gapi.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_hfs.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_highgui.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_imgcodecs.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_img_hash.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_imgproc.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_line_descriptor.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_optflow.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_photo.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_quality.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_rapid.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_rgbd.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_saliency.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_shape.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_stereo.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_stitching.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_superres.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_surface_matching.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_tracking.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_ts.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_videoio.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_video.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_videostab.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_xfeatures2d.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_ximgproc.so
    ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_xphoto.so
  )
  set(TURBOJPEG_LIB ${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libturbojpeg.so)
endif()

set(CMAKE_INSTALL_RPATH "lib")

# rknn_yolov5_demo
include_directories( ${CMAKE_SOURCE_DIR}/include)

# Enable MQTT publisher support
add_definitions(-DHAVE_MOSQUITTO=1)

# Demo mode: enforces expiration date from /storage/flash/.argus/expires.json.
# OFF by default; demo releases must explicitly pass -DENABLE_DEMO_MODE=ON.
option(ENABLE_DEMO_MODE "Enable demo expiration date enforcement" OFF)
if(ENABLE_DEMO_MODE)
    add_definitions(-DDEMO_MODE_ENABLED=1)
    message(STATUS "Demo mode ENABLED - expiration date enforcement active")
else()
    message(STATUS "Demo mode DISABLED - production build")
endif()

# ON by default; pass -DENABLE_YOLOX=OFF for a gaze-only binary (no yolox_s.rknn required).
option(ENABLE_YOLOX "Include YOLOX object detection" ON)
if(NOT ENABLE_YOLOX)
    message(STATUS "YOLOX DISABLED - gaze-only build")
else()
    add_definitions(-DYOLOX_ENABLED=1)
    message(STATUS "YOLOX ENABLED")
endif()

# ---- Optional Visual Memory frame storage (libvisualmemory) ----
# OFF by default for backward compatibility: the audience-measurement product
# deliberately avoids image retention. When ON, the reusable visualmemory static
# library is built and linked, and the Argus adapter is compiled in. Runtime
# storage is STILL gated by config (visual_memory.enabled, default false).
option(ENABLE_VISUAL_MEMORY "Build and link the Visual Memory frame-storage library" OFF)
# Stage 2: embeddings + vector search on top of Visual Memory (needs ENABLE_VISUAL_MEMORY=ON).
option(ENABLE_VISUAL_EMBEDDINGS "Visual Memory Stage 2: RKNN embeddings + vector search" OFF)
option(ENABLE_SQLITE_VEC "Compile the vendored sqlite-vec (vec0) backend (OFF => BLOB cosine fallback)" ON)
set(VM_LINK_LIB "")
if(ENABLE_VISUAL_EMBEDDINGS AND NOT ENABLE_VISUAL_MEMORY)
    message(FATAL_ERROR "ENABLE_VISUAL_EMBEDDINGS requires ENABLE_VISUAL_MEMORY=ON")
endif()
if(ENABLE_VISUAL_MEMORY)
    add_definitions(-DARGUS_VISUAL_MEMORY=1)
    set(VISUALMEMORY_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(VISUALMEMORY_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    if(ENABLE_VISUAL_EMBEDDINGS)
        # Build the Stage 2 CLI (vm_embed_demo) so it ships next to attention_demo for on-device demo/benchmarks.
        set(VISUALMEMORY_BUILD_EXAMPLES ON CACHE BOOL "" FORCE)
        set(ENABLE_RKNN_EMBEDDINGS ON CACHE BOOL "" FORCE)
        add_definitions(-DARGUS_VISUAL_EMBEDDINGS=1)
    endif()
    add_subdirectory(libs/visual-memory)
    set(VM_LINK_LIB visualmemory)
    if(ENABLE_VISUAL_EMBEDDINGS)
        list(APPEND VM_LINK_LIB visualmemory_rknn)
        message(STATUS "Visual Memory Stage 2 ENABLED (RKNN embeddings, sqlite-vec=${ENABLE_SQLITE_VEC})")
    endif()
    # Dashboard API: read-only HTTP/JSON adapter over libvisualmemory's VisualMemoryReader. A separate
    # process (never on the capture thread); the dashboard-server proxies /api/vm/* to it (loopback only).
    find_package(Threads REQUIRED)
    add_executable(vm_api_server src/tools/vm_api_server.cpp src/tools/pop_service.cpp src/display/display_frame_source.cpp src/display/bridge_client.cpp)
    target_include_directories(vm_api_server PRIVATE src)
    # TEST-ONLY: the "fake-real" face backend (synthetic models that identify as real) for the approval / hash-allow-list tests (tests/api/vm_faces_e2e.py). OFF; never in a player package.
    option(ENABLE_TEST_BACKENDS "vm_api_server: compile the test-only fake-real face backend (host tests only)" OFF)
    if(ENABLE_TEST_BACKENDS)
        target_compile_definitions(vm_api_server PRIVATE ARGUS_TEST_BACKENDS=1)
    endif()
    add_executable(vm_ingest_dir src/tools/vm_ingest_dir.cpp)   # dev/demo tool, not packaged
    target_link_libraries(vm_ingest_dir PRIVATE ${VM_LINK_LIB} Threads::Threads)
    if(ENABLE_VISUAL_EMBEDDINGS)
        target_compile_definitions(vm_ingest_dir PRIVATE ARGUS_VISUAL_EMBEDDINGS=1)
    endif()
    target_link_libraries(vm_api_server PRIVATE ${VM_LINK_LIB} Threads::Threads)
    if(ENABLE_VISUAL_EMBEDDINGS)
        target_compile_definitions(vm_api_server PRIVATE ARGUS_VISUAL_EMBEDDINGS=1)
    endif()
    # D4 automatic object indexing: the worker inside vm_api_server runs its OWN YOLOX-S RKNN context (the Argus detector is
    # untouched). Player builds only (needs the RKNN runtime); host/dev builds use --detector mock.
    option(ENABLE_OBJECT_DETECTOR "D4 automatic object indexing: YOLOX RKNN detector in vm_api_server / vm_object_probe" ${ENABLE_VISUAL_EMBEDDINGS})
    set(VM_OBJ_DETECTOR_SRCS "")
    if(ENABLE_OBJECT_DETECTOR AND ENABLE_YOLOX AND ENABLE_VISUAL_EMBEDDINGS)
        set(VM_OBJ_DETECTOR_SRCS src/tools/yolox_detector.cpp src/yolox.cc src/postprocess.cc src/image_utils.c src/file_utils.c src/image_drawing.c)
        target_sources(vm_api_server PRIVATE ${VM_OBJ_DETECTOR_SRCS})
        target_compile_definitions(vm_api_server PRIVATE ARGUS_OBJECT_DETECTOR=1)
        target_link_libraries(vm_api_server PRIVATE ${RKNN_RT_LIB} ${RGA_LIB})
        message(STATUS "D4 object detector ENABLED (YOLOX-S RKNN) in vm_api_server")
    endif()
    # Face Search real models (RetinaFace detector from the Argus package + an SFace FP16 embedder that is NOT packaged): vm_api_server creates its own RKNN contexts.
    # OFF by default: the feature stays disabled at run time anyway (visual_memory.faces.enabled) and real face embeddings are refused unless explicitly approved.
    option(ENABLE_FACE_MODELS "Face Search: RKNN runners for RetinaFace / SFace in vm_api_server (player build)" OFF)
    if(ENABLE_FACE_MODELS AND ENABLE_VISUAL_EMBEDDINGS)
        target_sources(vm_api_server PRIVATE src/tools/face_models_rknn.cpp src/tools/face_npu_smoke_rknn.cpp)
        target_include_directories(vm_api_server PRIVATE include)
        target_compile_definitions(vm_api_server PRIVATE ARGUS_FACE_MODELS=1)
        target_link_libraries(vm_api_server PRIVATE ${RKNN_RT_LIB})
        message(STATUS "Face Search RKNN runners ENABLED in vm_api_server")
    endif()
    # Isolated XT5 NPU smoke test (standalone program, NOT in vm_api_server and NOT in the extension package): hash-gated YuNet + SFace RKNN on core 2 against an ONNX reference.
    # Built only together with ENABLE_FACE_MODELS (player build); docs/FACE_XT5_NPU_SMOKE_PROCEDURE.md.
    if(ENABLE_FACE_MODELS AND ENABLE_VISUAL_EMBEDDINGS)
        add_executable(face_npu_smoke src/tools/face_npu_smoke.cpp src/tools/face_npu_smoke_core.cpp src/tools/face_npu_smoke_rknn.cpp src/tools/face_npu_smoke_guard.cpp src/tools/face_npu_smoke_synth.cpp src/tools/face_models_rknn.cpp)
        target_include_directories(face_npu_smoke PRIVATE include src/tools libs/visual-memory/src)
        target_link_libraries(face_npu_smoke PRIVATE ${VM_LINK_LIB} ${RKNN_RT_LIB} Threads::Threads)
        message(STATUS "face_npu_smoke (isolated NPU smoke test) ENABLED")
    endif()
    # Face Search HOST ONNX backend (YuNet + SFace ONNX graphs through OpenCV dnn), for Ubuntu development and evaluation only. OFF by default; refused in any cross build, so it can never reach a
    # player package. Weights are not shipped: the backend loads a file only when its SHA-256 is in visual_memory.faces.approved_*_sha256 and allow_real_biometrics is true.
    option(ENABLE_FACE_ONNX_HOST "Face Search: host-only ONNX backend 'onnx-host' (OpenCV dnn) in vm_api_server (Ubuntu builds, never packaged)" OFF)
    if(ENABLE_FACE_ONNX_HOST)
        if(CMAKE_CROSSCOMPILING)
            message(FATAL_ERROR "ENABLE_FACE_ONNX_HOST is for host builds only (it must never be part of a player package)")
        endif()
        find_package(OpenCV REQUIRED COMPONENTS core dnn)
        target_sources(vm_api_server PRIVATE src/tools/face_models_onnx_host.cpp)
        target_include_directories(vm_api_server PRIVATE src/tools ${OpenCV_INCLUDE_DIRS})
        target_compile_definitions(vm_api_server PRIVATE ARGUS_FACE_ONNX_HOST=1)
        target_link_libraries(vm_api_server PRIVATE opencv_core opencv_dnn)
        message(STATUS "Face Search HOST ONNX backend ENABLED in vm_api_server (host only)")
    endif()
    # Read-only feasibility/benchmark probe (dev tool, NOT packaged): copy it to the player next to the extension to run it.
    add_executable(vm_object_probe src/tools/vm_object_probe.cpp ${VM_OBJ_DETECTOR_SRCS})
    target_include_directories(vm_object_probe PRIVATE src src/tools libs/visual-memory/src)
    target_link_libraries(vm_object_probe PRIVATE ${VM_LINK_LIB} Threads::Threads)
    if(ENABLE_VISUAL_EMBEDDINGS)
        target_compile_definitions(vm_object_probe PRIVATE ARGUS_VISUAL_EMBEDDINGS=1)
    endif()
    if(VM_OBJ_DETECTOR_SRCS)
        target_compile_definitions(vm_object_probe PRIVATE ARGUS_OBJECT_DETECTOR=1)
        target_link_libraries(vm_object_probe PRIVATE ${RKNN_RT_LIB} ${RGA_LIB})
    endif()
    # Dev/test tool (not packaged): writes Proof-of-Play sessions and Weston-style display frames through the real PopStore API.
    add_executable(vm_pop_fixture src/tools/vm_pop_fixture.cpp)
    target_link_libraries(vm_pop_fixture PRIVATE ${VM_LINK_LIB} Threads::Threads)
    # Dev/test tool (not packaged): exposes the pure-C++ face-model adapters (priors, letterbox, RetinaFace decode, alignment, SFace input) to the Python numerical validation.
    add_executable(vm_face_lifecycle src/tools/vm_face_lifecycle.cpp)   # HOST dev / operator tool: synthetic faces.db fixtures, dry-run / journaled session purge, deferred vacuum (never on a player)
    target_link_libraries(vm_face_lifecycle PRIVATE ${VM_LINK_LIB} Threads::Threads)

    add_executable(vm_face_check src/tools/vm_face_check.cpp)
    target_include_directories(vm_face_check PRIVATE include/3rdparty include)
    target_link_libraries(vm_face_check PRIVATE ${VM_LINK_LIB} Threads::Threads)
    message(STATUS "Visual Memory ENABLED - linking libvisualmemory (+ vm_api_server)")
else()
    message(STATUS "Visual Memory DISABLED (default)")
endif()

# ---- Build/version stamp (git hash + UTC build time) ----
# Regenerated on every build so the binary always reports the exact source it
# was built from. Query at runtime with `attention_demo --version`; also logged
# at startup. Generated header lands in the build dir and is added to includes.
set(ARGUS_VERSION_HEADER "${CMAKE_BINARY_DIR}/generated/version.h")
add_custom_target(argus_version ALL
    BYPRODUCTS "${ARGUS_VERSION_HEADER}"
    COMMAND ${CMAKE_COMMAND}
        -DSRC_DIR=${CMAKE_SOURCE_DIR}
        -DIN=${CMAKE_SOURCE_DIR}/src/version.h.in
        -DOUT=${ARGUS_VERSION_HEADER}
        -P ${CMAKE_SOURCE_DIR}/cmake/GenerateVersion.cmake
    COMMENT "Generating build/version stamp (${ARGUS_VERSION_HEADER})"
    VERBATIM
)
include_directories(${CMAKE_BINARY_DIR}/generated)

add_executable(attention_demo
        src/main.cpp
        src/attention.cpp
        src/file_utils.c
        src/image_utils.c
        src/image_drawing.c
        src/inference.cpp
        src/publisher.cpp
        src/retinaface.cc
        src/utils.cc
        src/postprocess.cc
        src/queue.cpp
        # Config module
        src/config/configuration.cpp
        src/config/config_monitor.cpp
        src/config/model_spec.cpp
        src/config/processing_params.cpp
        src/config/publisher_config.cpp
        src/config/runtime_settings.cpp
        # Input module
        src/input/input_factory.cpp
        src/input/input_file.cpp
        src/input/input_from_registry.cpp
        src/input/input_rtsp.cpp
        src/input/input_usb.cpp
        src/input/v4l2_controls.cpp
        src/input/media_probe.cpp
        src/input/registry_helper.cpp
        # Common utilities
        src/common/device_info.cpp
        # Metrics module
        src/metrics/file_logger.cpp
        src/metrics/log_global.cpp
        # Models module
        src/models/model_factory.cpp
        src/models/model_runner_retinaface.cpp
        $<$<BOOL:${ENABLE_YOLOX}>:src/models/model_runner_yolox.cpp>
        # Orchestration module
        src/orchestration/inference_worker.cpp
        src/orchestration/orchestrator.cpp
        src/orchestration/orchestrator_fixed.cpp
        src/orchestration/visualization.cpp
        # Visual Memory Argus adapter (only compiled when ENABLE_VISUAL_MEMORY=ON)
        $<$<BOOL:${ENABLE_VISUAL_MEMORY}>:src/integrations/visual_memory_argus_adapter.cpp>
        # Output module
        src/output/annotator.cpp
        src/output/async_publisher.cpp
        src/output/brightsign_v3_publisher.cpp
        src/output/face_blur.cpp
        src/output/file_sinks.cpp
        src/output/frame_writer.cpp
        src/output/mqtt_broker.cpp
        src/output/mqtt_publisher.cpp
        src/output/udp_json_publisher.cpp
        # Pipeline module
        src/pipeline/capture_worker.cpp
        src/pipeline/inference_stage.cpp
        src/pipeline/postprocess_stage.cpp
        src/pipeline/preprocess_stage.cpp
        src/pipeline/processing_pipeline.cpp
        # Resources module
        src/resources/mem_pool.cpp
        src/resources/resource_manager.cpp
        src/resources/rga_context.cpp
        src/resources/tensor_manager.cpp
        # Tracking module
        src/tracking/tracker.cpp
        src/tracking/byte_tracker_lite.cpp
        # Utility module
        src/util/util.cpp
        $<$<BOOL:${ENABLE_YOLOX}>:src/yolox.cc>
        # Demo mode license checker (always compiled; only active when DEMO_MODE_ENABLED defined)
        src/demo/demo_license_checker.cpp
)

target_link_libraries(attention_demo
  ${RKNN_RT_LIB}
  ${OpenCV_LIBS}
  ${RGA_LIB}
  ${TURBOJPEG_LIB}
  ${MY_LIBS}
  mosquitto
  ${VM_LINK_LIB}
)

# Ensure the version stamp is regenerated before attention_demo is (re)built.
add_dependencies(attention_demo argus_version)

# Convert TARGET_SOC to uppercase for SOC_DIR
string(TOUPPER ${TARGET_SOC} SOC_DIR)

# Build mosquitto broker (aarch64) from source for embedded deployment
set(MOSQUITTO_VERSION "2.0.18")
set(MOSQUITTO_SOURCE_DIR ${CMAKE_BINARY_DIR}/mosquitto-build)
set(MOSQUITTO_BINARY ${MOSQUITTO_SOURCE_DIR}/bin/mosquitto)

# Allow environment variable override, otherwise search common locations
if(DEFINED ENV{MOSQUITTO_SOURCE_TARBALL})
    set(MOSQUITTO_SOURCE_TARBALL "$ENV{MOSQUITTO_SOURCE_TARBALL}")
else()
    # Try to find mosquitto tarball in common locations
    set(MOSQUITTO_SEARCH_PATHS
        "${CMAKE_SOURCE_DIR}/brightsign-oe/build/downloads/mosquitto-${MOSQUITTO_VERSION}.tar.gz"
        "${CMAKE_SOURCE_DIR}/../brightsign-oe/build/downloads/mosquitto-${MOSQUITTO_VERSION}.tar.gz"
        "${CMAKE_SOURCE_DIR}/downloads/mosquitto-${MOSQUITTO_VERSION}.tar.gz"
        "${CMAKE_BINARY_DIR}/mosquitto-${MOSQUITTO_VERSION}.tar.gz"
    )
    
    foreach(SEARCH_PATH ${MOSQUITTO_SEARCH_PATHS})
        if(EXISTS "${SEARCH_PATH}")
            set(MOSQUITTO_SOURCE_TARBALL "${SEARCH_PATH}")
            break()
        endif()
    endforeach()
    
    # If not found, we'll download it during build
    if(NOT MOSQUITTO_SOURCE_TARBALL)
        set(MOSQUITTO_SOURCE_TARBALL "${CMAKE_BINARY_DIR}/mosquitto-${MOSQUITTO_VERSION}.tar.gz")
        message(STATUS "Mosquitto tarball not found locally - will download during build")
    endif()
endif()

message(STATUS "Mosquitto source tarball: ${MOSQUITTO_SOURCE_TARBALL}")

add_custom_target(mosquitto_broker ALL
    COMMAND ${CMAKE_COMMAND} -E echo "Building mosquitto broker (aarch64)..."
    COMMAND bash -c "set -e && \
        TARBALL='${MOSQUITTO_SOURCE_TARBALL}' && \
        if [ ! -f \"\$TARBALL\" ]; then \
            echo 'Downloading mosquitto ${MOSQUITTO_VERSION}...' && \
            curl -L -o \"\$TARBALL\" 'https://mosquitto.org/files/source/mosquitto-${MOSQUITTO_VERSION}.tar.gz' || \
            wget -O \"\$TARBALL\" 'https://mosquitto.org/files/source/mosquitto-${MOSQUITTO_VERSION}.tar.gz' || \
            { echo 'ERROR: Failed to download mosquitto. Install curl or wget.'; exit 1; }; \
        fi && \
        mkdir -p '${MOSQUITTO_SOURCE_DIR}' && \
        cd '${MOSQUITTO_SOURCE_DIR}' && \
        if [ ! -f CMakeLists.txt ]; then \
            echo 'Extracting mosquitto source...' && \
            tar -xzf \"\$TARBALL\" --strip-components=1 && \
            echo 'Disabling man page generation...' && \
            sed -i 's/add_subdirectory(man)/#add_subdirectory(man)/' CMakeLists.txt || true; \
        fi && \
        if [ ! -f build/src/mosquitto ]; then \
            echo 'Configuring CMake for aarch64 cross-compilation...' && \
            mkdir -p build && \
            cd build && \
            cmake .. \
                -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER} \
                -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER} \
                -DCMAKE_SYSROOT=${OECORE_TARGET_SYSROOT} \
                -DCMAKE_BUILD_TYPE=Release \
                -DWITH_TLS=ON \
                -DWITH_PERSISTENCE=ON \
                -DWITH_DOCS=OFF \
                -DWITH_TESTING=OFF \
                -DWITH_WEBSOCKETS=ON \
                -DWITH_STRIP=ON && \
            echo 'Building mosquitto...' && \
            make -j\$(nproc) && \
            echo 'Mosquitto build completed successfully'; \
        else \
            echo 'Mosquitto already built at ${MOSQUITTO_SOURCE_DIR}/build/src/mosquitto'; \
        fi"
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Building aarch64 mosquitto broker from source"
    VERBATIM
)

# Clone and build the Go image stream server using external script
# --- Config (adjust if your paths differ) ---
set(IMAGE_STREAM_SERVER_DIR "${CMAKE_BINARY_DIR}/bs-image-stream-server")
# Match the repo's build output path/name (from Makefile: bin/image-stream-server-arm64)
set(IMAGE_STREAM_SERVER_BINARY "${IMAGE_STREAM_SERVER_DIR}/bin/image-stream-server-arm64")

add_custom_target(image_stream_server ALL
  COMMAND ${CMAKE_COMMAND} -E echo "Cloning and building bs-image-stream-server (auto toolchain if needed)..."
  COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/build_image_server.sh ${IMAGE_STREAM_SERVER_DIR} ${IMAGE_STREAM_SERVER_BINARY} ${CMAKE_BINARY_DIR}
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
  COMMENT "Cloning and building bs-image-stream-server"
  VERBATIM
)

# Clone and build the argus-exporter (Prometheus metrics exporter)
set(ARGUS_EXPORTER_DIR "${CMAKE_BINARY_DIR}/argus-exporter-repo")
set(ARGUS_EXPORTER_BINARY "${ARGUS_EXPORTER_DIR}/argus-exporter-arm64")

add_custom_target(argus_exporter ALL
  COMMAND ${CMAKE_COMMAND} -E echo "Cloning and building argus-exporter (auto toolchain if needed)..."
  COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/build_argus_exporter.sh ${ARGUS_EXPORTER_DIR} ${ARGUS_EXPORTER_BINARY} ${CMAKE_BINARY_DIR}
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
  COMMENT "Cloning and building argus-exporter"
  VERBATIM
)

# Build the in-repo dashboard-server (Go, stdlib only) for the player (arm64).
# It serves the ./dashboard analytics UI on its own port.
set(DASHBOARD_SERVER_SRC "${CMAKE_SOURCE_DIR}/dashboard-server")
set(DASHBOARD_SERVER_BINARY "${CMAKE_BINARY_DIR}/dashboard-server-arm64")

add_custom_target(dashboard_server ALL
  COMMAND ${CMAKE_COMMAND} -E echo "Building dashboard-server (Go)..."
  COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/build-dashboard-server.sh ${DASHBOARD_SERVER_SRC} ${DASHBOARD_SERVER_BINARY} ${CMAKE_BINARY_DIR} arm64
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
  COMMENT "Building dashboard-server"
  VERBATIM
)

# Copy shared libs and models. Copy the Go binary only if it exists.
if(HAVE_RGA)
  add_custom_command(TARGET attention_demo POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy ${RKNN_RT_LIB} $<TARGET_FILE_DIR:attention_demo>
    COMMAND ${CMAKE_COMMAND} -E copy ${RGA_LIB} $<TARGET_FILE_DIR:attention_demo>
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/install/${SOC_DIR}/model $<TARGET_FILE_DIR:attention_demo>/model
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_BINARY_DIR}/image-stream-server $<TARGET_FILE_DIR:attention_demo>/image-stream-server || ${CMAKE_COMMAND} -E true
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_BINARY_DIR}/argus-exporter $<TARGET_FILE_DIR:attention_demo>/argus-exporter || ${CMAKE_COMMAND} -E true
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_BINARY_DIR}/dashboard-server $<TARGET_FILE_DIR:attention_demo>/dashboard-server || ${CMAKE_COMMAND} -E true
  COMMENT "Copying libraries and binaries to build directory"
  )
else()
  add_custom_command(TARGET attention_demo POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy ${RKNN_RT_LIB} $<TARGET_FILE_DIR:attention_demo>
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/install/${SOC_DIR}/model $<TARGET_FILE_DIR:attention_demo>/model
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_BINARY_DIR}/image-stream-server $<TARGET_FILE_DIR:attention_demo>/image-stream-server || ${CMAKE_COMMAND} -E true
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_BINARY_DIR}/argus-exporter $<TARGET_FILE_DIR:attention_demo>/argus-exporter || ${CMAKE_COMMAND} -E true
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_BINARY_DIR}/dashboard-server $<TARGET_FILE_DIR:attention_demo>/dashboard-server || ${CMAKE_COMMAND} -E true
  COMMENT "Copying libraries and binaries to build directory (no RGA)"
  )
endif()

# Ensure order only if those targets exist
if(TARGET mosquitto_broker)
  add_dependencies(attention_demo mosquitto_broker)
endif()
add_dependencies(attention_demo image_stream_server)
add_dependencies(attention_demo argus_exporter)
add_dependencies(attention_demo dashboard_server)

# install target and libraries
set(CMAKE_INSTALL_PREFIX ${CMAKE_SOURCE_DIR}/install/${SOC_DIR})
install(TARGETS attention_demo DESTINATION ./)

# Install the image stream server binary from the copied location
install(FILES ${CMAKE_BINARY_DIR}/image-stream-server
        DESTINATION ./
        PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                   GROUP_READ GROUP_EXECUTE
                   WORLD_READ WORLD_EXECUTE
        OPTIONAL)

# Install the argus-exporter binary
install(FILES ${CMAKE_BINARY_DIR}/argus-exporter
        DESTINATION ./
        PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                   GROUP_READ GROUP_EXECUTE
                   WORLD_READ WORLD_EXECUTE
        OPTIONAL)

# Install the dashboard-server binary from the copied location
install(FILES ${CMAKE_BINARY_DIR}/dashboard-server
        DESTINATION ./
        PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                   GROUP_READ GROUP_EXECUTE
                   WORLD_READ WORLD_EXECUTE
        OPTIONAL)

# Install the dashboard static UI (served by dashboard-server)
install(DIRECTORY ${CMAKE_SOURCE_DIR}/dashboard
        DESTINATION ./
        PATTERN "dev" EXCLUDE)       # dev/ holds the UI mock API: never packaged

# Install config.json to the install directory
install(FILES ${CMAKE_SOURCE_DIR}/configs/config.json
        DESTINATION ./configs
        PERMISSIONS OWNER_READ OWNER_WRITE
                   GROUP_READ
                   WORLD_READ)

# Use FILE(COPY) which preserves the actual files rather than symlinks
install(CODE "
    # Create lib and bin directories if they don't exist
    file(MAKE_DIRECTORY \${CMAKE_INSTALL_PREFIX}/lib)
    file(MAKE_DIRECTORY \${CMAKE_INSTALL_PREFIX}/bin)
    
    # Copy MQTT broker and utilities (aarch64 binaries from SDK sysroot)
    set(MOSQUITTO_BINARIES
        \"${OECORE_TARGET_SYSROOT_ABS}/usr/bin/mosquitto_pub\"
        \"${OECORE_TARGET_SYSROOT_ABS}/usr/bin/mosquitto_sub\"
        \"${OECORE_TARGET_SYSROOT_ABS}/usr/bin/mosquitto_rr\"
        \"${OECORE_TARGET_SYSROOT_ABS}/usr/bin/mosquitto_passwd\"
    )
    foreach(bin \${MOSQUITTO_BINARIES})
        if(EXISTS \"\${bin}\")
            execute_process(COMMAND cp -L \"\${bin}\" \${CMAKE_INSTALL_PREFIX}/bin/)
        endif()
    endforeach()
    
    # Copy MQTT client library (aarch64) to both lib/ and bin/ directories
    # Binaries in bin/ need direct access to .so.1 files
    set(MOSQUITTO_LIBS
        \"${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libmosquitto.so\"
        \"${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libmosquitto.so.1\"
        \"${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libmosquittopp.so\"
        \"${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libmosquittopp.so.1\"
    )
    foreach(lib \${MOSQUITTO_LIBS})
        if(EXISTS \"\${lib}\")
            execute_process(COMMAND cp -L \"\${lib}\" \${CMAKE_INSTALL_PREFIX}/lib/)
            # Also copy to bin/ for easy access when running from bin directory
            execute_process(COMMAND cp -L \"\${lib}\" \${CMAKE_INSTALL_PREFIX}/bin/)
        endif()
    endforeach()
    
    # Copy built mosquitto broker binary (aarch64)
    if(EXISTS \"${CMAKE_BINARY_DIR}/mosquitto-build/build/src/mosquitto\")
        message(STATUS \"Copying built mosquitto broker to install...\")
        execute_process(COMMAND cp -L \"${CMAKE_BINARY_DIR}/mosquitto-build/build/src/mosquitto\" \${CMAKE_INSTALL_PREFIX}/bin/)
        message(STATUS \"\")
        message(STATUS \"MQTT Setup Complete!\")
        message(STATUS \"Libraries are co-located with binaries in: \${CMAKE_INSTALL_PREFIX}/bin/\")
        message(STATUS \"To use mosquitto utilities, set: export LD_LIBRARY_PATH=\${CMAKE_INSTALL_PREFIX}/bin:\\\$LD_LIBRARY_PATH\")
        message(STATUS \"\")
    else()
        message(WARNING \"Mosquitto broker binary not found - will rely on system mosquitto or manual deployment\")
    endif()
    
    # Copy RKNN runtime library
    execute_process(COMMAND cp -L ${RKNN_RT_LIB} \${CMAKE_INSTALL_PREFIX}/lib/)
    
    # Copy RGA library and its versioned counterparts (only if available)
    if(\"${RGA_LIB}\" STREQUAL \"\")
      message(STATUS \"Skipping RGA library copy - not available\")
    else()
      execute_process(
          COMMAND bash -c \"find $(dirname ${RGA_LIB}) -maxdepth 1 -name 'librga.so*' | xargs -I{} cp -L {} \${CMAKE_INSTALL_PREFIX}/lib/\"
      )
    endif()
    
    # Copy TurboJPEG library and its versioned counterparts
    execute_process(
        COMMAND bash -c \"find $(dirname ${TURBOJPEG_LIB}) -maxdepth 1 -name 'libturbojpeg.so*' | xargs -I{} cp -L {} \${CMAKE_INSTALL_PREFIX}/lib/\"
    )
    
    # Copy OpenCV libraries
    file(GLOB OPENCV_LIB_FILES \"${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libopencv_*.so*\")
    foreach(lib \${OPENCV_LIB_FILES})
        execute_process(COMMAND cp -L \${lib} \${CMAKE_INSTALL_PREFIX}/lib/)
    endforeach()

    # Copy tbb libraries
    file(GLOB TBB_LIB_FILES \"${OECORE_TARGET_SYSROOT_ABS}/usr/lib/libtbb*.so*\")
    foreach(lib \${TBB_LIB_FILES})
        execute_process(COMMAND cp -L \${lib} \${CMAKE_INSTALL_PREFIX}/lib/)
    endforeach()

    # Bundle attention_demo's remaining shared-library closure from the SDK sysroot
    # (OpenCV image codecs: libtiff/libwebp/libjpeg/libpng and their deps; openssl
    # for mosquitto; opencv_videoio backends). BrightSignOS does not ship these, so
    # without this attention_demo dies at startup with e.g. 'libtiff.so.5: cannot
    # open shared object file'. Core glibc/gcc and the glib/gstreamer stack (shipped
    # by the ext-bundle) are excluded -- see scripts/bundle-extra-deps.sh.
    message(STATUS \"Bundling extra shared-library closure (image codecs, openssl, ...)\")
    execute_process(COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/bundle-extra-deps.sh ${OECORE_TARGET_SYSROOT_ABS} \${CMAKE_INSTALL_PREFIX}/lib \${CMAKE_INSTALL_PREFIX}/attention_demo \${CMAKE_INSTALL_PREFIX}/bin/mosquitto)

    message(STATUS \"Bundling GStreamer runtime from: ${EXT_BUNDLE_TGZ}\")
  if(EXISTS \"${EXT_BUNDLE_TGZ}\")
    # Ensure destination dirs exist
    file(MAKE_DIRECTORY \${CMAKE_INSTALL_PREFIX}/lib)
    file(MAKE_DIRECTORY \${CMAKE_INSTALL_PREFIX}/lib/gstreamer-1.0)

    # Extract to a temp dir (so we can control final layout)
    set(_unpack_dir \${CMAKE_BINARY_DIR}/_extbundle_unpack)
    file(REMOVE_RECURSE \${_unpack_dir})
    file(MAKE_DIRECTORY \${_unpack_dir})

    # Unpack tarball; it contains 'lib/' and 'gstreamer-1.0/' at top level
    execute_process(
      COMMAND \"${CMAKE_COMMAND}\" -E tar xzf \"${EXT_BUNDLE_TGZ}\"
      WORKING_DIRECTORY \${_unpack_dir}
      RESULT_VARIABLE _tar_rv
    )
    if(NOT _tar_rv EQUAL 0)
      message(FATAL_ERROR \"Failed to extract ${EXT_BUNDLE_TGZ} (rv=\${_tar_rv})\")
    endif()

    # Copy versioned runtime libs into lib/
    if(EXISTS \${_unpack_dir}/lib)
      execute_process(COMMAND \"${CMAKE_COMMAND}\" -E copy_directory
        \${_unpack_dir}/lib \${CMAKE_INSTALL_PREFIX}/lib)
    endif()

    # Copy plugin modules into lib/gstreamer-1.0/
    if(EXISTS \${_unpack_dir}/gstreamer-1.0)
      execute_process(COMMAND \"${CMAKE_COMMAND}\" -E copy_directory
        \${_unpack_dir}/gstreamer-1.0 \${CMAKE_INSTALL_PREFIX}/lib/gstreamer-1.0)
    endif()

    # Clean temp
    file(REMOVE_RECURSE \${_unpack_dir})

    message(STATUS \"GStreamer runtime + plugins bundled under: \${CMAKE_INSTALL_PREFIX}/lib\")
  else()
    message(WARNING \"ext-bundle tarball missing; skipping GStreamer runtime bundling\")
  endif()

  # CRITICAL: Add essential plugins missing from ext-bundle-payload
  # 1. libgstcoreelements.so (contains queue plugin)
  # 2. libgstlibav.so (contains avdec_h264 decoder)
  # 3. libgstisomp4.so (contains qtdemux for MP4/MOV demuxing)
  # 4. libgstplayback.so (contains decodebin/uridecodebin)
  set(_coreelements_path \"${OECORE_TARGET_SYSROOT_ABS}/usr/lib/gstreamer-1.0/libgstcoreelements.so\")
  set(_libav_path \"${OECORE_TARGET_SYSROOT_ABS}/usr/lib/gstreamer-1.0/libgstlibav.so\")
  set(_isomp4_path \"${OECORE_TARGET_SYSROOT_ABS}/usr/lib/gstreamer-1.0/libgstisomp4.so\")
  set(_playback_path \"${OECORE_TARGET_SYSROOT_ABS}/usr/lib/gstreamer-1.0/libgstplayback.so\")

  if(EXISTS \${_coreelements_path})
    execute_process(COMMAND cp -L \${_coreelements_path} \${CMAKE_INSTALL_PREFIX}/lib/gstreamer-1.0/)
    message(STATUS \"Added libgstcoreelements.so (queue plugin) to GStreamer bundle\")
  else()
    message(WARNING \"libgstcoreelements.so not found in SDK - queue plugin will be missing!\")
  endif()

  if(EXISTS \${_libav_path})
    execute_process(COMMAND cp -L \${_libav_path} \${CMAKE_INSTALL_PREFIX}/lib/gstreamer-1.0/)
    message(STATUS \"Added libgstlibav.so (avdec_h264 decoder) to GStreamer bundle\")
  else()
    message(WARNING \"libgstlibav.so not found in SDK - H.264 software decoder will be missing!\")
  endif()

  if(EXISTS \${_isomp4_path})
    execute_process(COMMAND cp -L \${_isomp4_path} \${CMAKE_INSTALL_PREFIX}/lib/gstreamer-1.0/)
    message(STATUS \"Added libgstisomp4.so (qtdemux for MP4/MOV) to GStreamer bundle\")
  else()
    message(WARNING \"libgstisomp4.so not found in SDK - MP4/MOV demuxing will be missing!\")
  endif()

  if(EXISTS \${_playback_path})
    execute_process(COMMAND cp -L \${_playback_path} \${CMAKE_INSTALL_PREFIX}/lib/gstreamer-1.0/)
    message(STATUS \"Added libgstplayback.so (decodebin/uridecodebin) to GStreamer bundle\")
  else()
    message(WARNING \"libgstplayback.so not found in SDK - decodebin will be missing!\")
  endif()
")

# Unit tests
option(BUILD_TESTS "Build unit tests" ON)
if(BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
