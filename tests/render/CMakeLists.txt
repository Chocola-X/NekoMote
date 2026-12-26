find_program(NEKOMOTE_RENDER_FLOCK flock REQUIRED)
add_executable(nekomote_render_tests test_renderer.cpp)
target_link_libraries(nekomote_render_tests PRIVATE nekomote::render_gl nekomote::runtime nekomote::importer glfw nekomote_gl_loader Catch2::Catch2WithMain)
add_test(NAME renderer_gpu COMMAND ${NEKOMOTE_RENDER_FLOCK}
    ${PROJECT_SOURCE_DIR}/build/gpu-validation.lock $<TARGET_FILE:nekomote_render_tests>)
set_tests_properties(renderer_gpu PROPERTIES LABELS gpu WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
add_test(NAME renderer_gles_gpu COMMAND ${NEKOMOTE_RENDER_FLOCK}
    ${PROJECT_SOURCE_DIR}/build/gpu-validation.lock $<TARGET_FILE:nekomote_render_tests>)
set_tests_properties(renderer_gles_gpu PROPERTIES
    LABELS "gpu;gles" WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    ENVIRONMENT "NEKOMOTE_TEST_GLES=1")
# EGL may upgrade an ES 2 request to ES 3. Mesa can cap the actual API for this run.
add_test(NAME renderer_gles2_gpu COMMAND ${NEKOMOTE_RENDER_FLOCK}
    ${PROJECT_SOURCE_DIR}/build/gpu-validation.lock $<TARGET_FILE:nekomote_render_tests>)
set_tests_properties(renderer_gles2_gpu PROPERTIES
    LABELS "gpu;gles;gles2" SKIP_RETURN_CODE 4 WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    ENVIRONMENT "NEKOMOTE_TEST_GLES=1;NEKOMOTE_TEST_GL2=1;MESA_GLES_VERSION_OVERRIDE=2.0")

foreach(version IN ITEMS 2.0 2.1)
    add_test(NAME renderer_gl${version}_gpu COMMAND ${NEKOMOTE_RENDER_FLOCK}
        ${PROJECT_SOURCE_DIR}/build/gpu-validation.lock $<TARGET_FILE:nekomote_render_tests>)
    set_tests_properties(renderer_gl${version}_gpu PROPERTIES
        LABELS "gpu;gl2" SKIP_RETURN_CODE 4 WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
        ENVIRONMENT "NEKOMOTE_TEST_GL2=1;MESA_GL_VERSION_OVERRIDE=${version}")
endforeach()

if(NEKOMOTE_BUILD_ABI)
    target_link_libraries(nekomote_render_tests PRIVATE nekomote::abi)
    target_compile_definitions(nekomote_render_tests PRIVATE NEKOMOTE_HAS_ABI=1)
endif()

if(NEKOMOTE_BUILD_VULKAN)
    add_executable(nekomote_vk_tests test_vk.cpp)
    target_include_directories(nekomote_vk_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/apps/player ${PROJECT_SOURCE_DIR}/src/render_vk)
    target_link_libraries(nekomote_vk_tests PRIVATE
        nekomote::render_vk nekomote::host_vulkan nekomote::render_gl nekomote::runtime nekomote::ui nekomote::importer glfw
        nekomote_gl_loader Vulkan::Vulkan Catch2::Catch2WithMain nekomote_warnings)
    if(NEKOMOTE_BUILD_ABI)
        target_link_libraries(nekomote_vk_tests PRIVATE nekomote::abi)
        target_compile_definitions(nekomote_vk_tests PRIVATE NEKOMOTE_HAS_ABI=1)
    endif()
    add_test(NAME renderer_vulkan_gpu COMMAND ${NEKOMOTE_RENDER_FLOCK}
        ${PROJECT_SOURCE_DIR}/build/gpu-validation.lock $<TARGET_FILE:nekomote_vk_tests>)
    set_tests_properties(renderer_vulkan_gpu PROPERTIES
        LABELS "gpu;vulkan" WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
endif()
