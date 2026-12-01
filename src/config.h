// Configuration file handling (a single "fps_limit=<number>" line).
#pragma once

struct Config {
    // Maximum frames per second. 0 (or less) means unlimited.
    float fpsLimit = 400.0f;
};

// Reads the ini file; creates it with default values when it does not exist.
Config LoadConfig(const wchar_t* path);
