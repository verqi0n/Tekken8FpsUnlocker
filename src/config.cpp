#include "config.h"

#include <windows.h>

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>

#include "log.h"

namespace {

const char kDefaultIni[] =
    "; Tekken 8 FPS Unlocker\r\n"
    "; Maximum frames per second. Use 0 for no limit.\r\n"
    "fps_limit=400\r\n";

bool ReadWholeFile(const wchar_t* path, std::string& out) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    char buffer[4096];
    DWORD read = 0;
    while (ReadFile(file, buffer, sizeof(buffer), &read, nullptr) && read > 0) {
        out.append(buffer, read);
        if (out.size() > 64 * 1024) break;
    }
    CloseHandle(file);
    return true;
}

void WriteDefaultFile(const wchar_t* path) {
    HANDLE file =
        CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(file, kDefaultIni, static_cast<DWORD>(sizeof(kDefaultIni) - 1), &written, nullptr);
    CloseHandle(file);
}

std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

}  // namespace

Config LoadConfig(const wchar_t* path) {
    Config cfg;
    std::string text;
    if (!ReadWholeFile(path, text)) {
        WriteDefaultFile(path);
        logx::Write("Config file not found, created one with default values");
        return cfg;
    }

    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = Trim(text.substr(pos, end - pos));
        pos = end + 1;

        if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;

        std::string key = Trim(line.substr(0, eq));
        const std::string value = Trim(line.substr(eq + 1));
        for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

        if (key == "fps_limit") {
            char* parseEnd = nullptr;
            const double parsed = std::strtod(value.c_str(), &parseEnd);
            if (parseEnd != value.c_str()) {
                cfg.fpsLimit = static_cast<float>(parsed);
            } else {
                logx::Write("Config: could not parse fps_limit value '%s', using default", value.c_str());
            }
        }
    }
    return cfg;
}
