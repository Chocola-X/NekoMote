add_library(nekomote_render_gl STATIC renderer.cpp ui_renderer.cpp)
add_library(nekomote::render_gl ALIAS nekomote_render_gl)
target_include_directories(nekomote_render_gl PRIVATE ${PROJECT_SOURCE_DIR}/src/render)
target_include_directories(nekomote_render_gl PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(nekomote_render_gl
    PUBLIC nekomote::render_surface
    PRIVATE nekomote::ui nekomote_gl_loader nekomote_warnings)
