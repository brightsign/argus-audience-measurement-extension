# Host unit tests for libvisualmemory (GoogleTest).
find_package(GTest)

if(NOT GTest_FOUND)
    message(WARNING "visualmemory: GoogleTest not found — unit tests will be skipped. "
                    "Install with: sudo apt install libgtest-dev")
    return()
endif()

add_executable(visualmemory_tests
    test_frame_encoder.cpp
    test_sqlite_store.cpp
    test_retention.cpp
    test_visual_memory.cpp
    test_preprocess.cpp
    test_vector_store.cpp
    test_embedding_pipeline.cpp
    test_reader.cpp
    test_object_index.cpp
    test_object_auto.cpp
    test_object_display.cpp
    test_face.cpp
    test_face_models.cpp
    test_face_yunet.cpp
    test_pop.cpp
)

target_include_directories(visualmemory_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../include        # Argus' rknn_box_priors.h (pure data), compared with retina_priors()
    ${CMAKE_CURRENT_SOURCE_DIR}/..          # project root for test_util.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../src       # internal headers under test
    ${VM_SQLITE_INCLUDE_DIRS}
    ${VM_TURBOJPEG_INCLUDE_DIRS})

target_link_libraries(visualmemory_tests PRIVATE
    visualmemory
    ${VM_TURBOJPEG_LIBRARIES}
    ${VM_SQLITE_LIBRARIES}
    GTest::gtest_main)

include(GoogleTest)
gtest_discover_tests(visualmemory_tests)

# The REAL RKNN runner classes (src/tools/face_models_rknn.cpp) against a stub RKNN runtime: approval gate before rknn_init, shape checks, core pinning (no NPU, no weights).
add_executable(rknn_runner_tests
    test_rknn_runners.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src/tools/face_models_rknn.cpp)
target_include_directories(rknn_runner_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src)
target_link_libraries(rknn_runner_tests PRIVATE visualmemory GTest::gtest_main)
gtest_discover_tests(rknn_runner_tests)

# Isolated XT5 NPU smoke test: comparison core + YuNet RKNN runner against a stub RKNN runtime (no NPU, no weights, no faces).
add_executable(face_npu_smoke_tests
    test_face_npu_smoke.cpp
    test_face_npu_smoke_synth.cpp
    test_face_npu_smoke_realface.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src/tools/face_npu_smoke_guard.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src/tools/face_npu_smoke_synth.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src/tools/face_npu_smoke_core.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src/tools/face_npu_smoke_rknn.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src/tools/face_models_rknn.cpp)
target_include_directories(face_npu_smoke_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_link_libraries(face_npu_smoke_tests PRIVATE visualmemory GTest::gtest_main)
gtest_discover_tests(face_npu_smoke_tests)
