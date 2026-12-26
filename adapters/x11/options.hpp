#pragma once

#include <nekomote/graphics_backend.hpp>

#include <cstdint>
#include <filesystem>
#include <string>

namespace nekomote::x11
{
enum class InputMode
{
    interactive,
    passthrough,
};

struct Options
{
    std::string assets;
    std::string model;
    std::string session;
    std::string output;
    std::string gpu;
    std::filesystem::path config;
    std::filesystem::path state;
    std::filesystem::path capture;
    InputMode input = InputMode::interactive;
    GraphicsBackend backend = GraphicsBackend::OpenGL;
    uint64_t frames = 0;
    bool ui_open = false;
    bool muted = false;
    bool global_gaze = true;
    bool pause_on_session_events = true;
    bool no_save = false;
    bool save_config = false;
    bool list_outputs = false;
    bool list_gpus = false;
    bool help = false;
};

Options parse_options(int argc, char** argv);
void print_help();
} // namespace nekomote::x11
