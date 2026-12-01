// Byte-pattern scanner for the game's main executable.
#pragma once

#include <cstddef>
#include <cstdint>

namespace scan {

struct Range {
    uint8_t* begin = nullptr;
    size_t size = 0;

    bool Contains(const void* p) const {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        return b >= begin && b < begin + size;
    }
};

// Code section (.text) of the process' main module.
bool GetMainCodeSection(Range& out);

// Finds an IDA-style pattern ("48 8B ?? 05"). Returns the match only when it is unique;
// `matches` (optional) receives the number of matches found (capped at 2).
uint8_t* FindUnique(const Range& range, const char* pattern, int* matches = nullptr);

// Resolves a RIP-relative operand whose 32-bit displacement starts at `disp` and ends the instruction.
inline uint8_t* RipRelative(uint8_t* disp) {
    return disp + 4 + *reinterpret_cast<int32_t*>(disp);
}

}  // namespace scan
