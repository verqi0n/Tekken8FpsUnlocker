#include "scanner.h"

#include <windows.h>

#include <cstring>
#include <vector>

namespace scan {

namespace {

struct Pattern {
    std::vector<uint8_t> bytes;
    std::vector<uint8_t> mask;  // 1 = must match
};

int HexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

Pattern Parse(const char* text) {
    Pattern p;
    while (*text) {
        if (*text == ' ') {
            ++text;
            continue;
        }
        if (*text == '?') {
            p.bytes.push_back(0);
            p.mask.push_back(0);
            while (*text == '?') ++text;
            continue;
        }
        const int hi = HexValue(text[0]);
        const int lo = hi >= 0 ? HexValue(text[1]) : -1;
        if (hi < 0 || lo < 0) {
            p.bytes.clear();
            p.mask.clear();
            return p;
        }
        p.bytes.push_back(static_cast<uint8_t>((hi << 4) | lo));
        p.mask.push_back(1);
        text += 2;
    }
    return p;
}

// Bytes that show up all the time in x64 code make poor search anchors.
bool IsCommonByte(uint8_t b) {
    switch (b) {
        case 0x00: case 0x01: case 0x0F: case 0x24: case 0x41: case 0x44: case 0x48: case 0x49:
        case 0x4C: case 0x85: case 0x89: case 0x8B: case 0x8D: case 0xC0: case 0xE8: case 0xFF:
            return true;
        default:
            return false;
    }
}

size_t PickAnchor(const Pattern& p) {
    size_t firstFixed = p.bytes.size();
    for (size_t i = 0; i < p.bytes.size(); ++i) {
        if (!p.mask[i]) continue;
        if (firstFixed == p.bytes.size()) firstFixed = i;
        if (!IsCommonByte(p.bytes[i])) return i;
    }
    return firstFixed;
}

}  // namespace

bool GetMainCodeSection(Range& out) {
    uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    const IMAGE_SECTION_HEADER* fallback = nullptr;
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        if (std::memcmp(section->Name, ".text", 6) == 0) {
            fallback = section;
            break;
        }
        if (!fallback && (section->Characteristics & IMAGE_SCN_MEM_EXECUTE)) fallback = section;
    }
    if (!fallback) return false;
    out.begin = base + fallback->VirtualAddress;
    out.size = fallback->Misc.VirtualSize;
    return out.size != 0;
}

uint8_t* FindUnique(const Range& range, const char* pattern, int* matches) {
    if (matches) *matches = 0;
    const Pattern p = Parse(pattern);
    const size_t len = p.bytes.size();
    if (len == 0 || range.size < len) return nullptr;

    const size_t anchor = PickAnchor(p);
    if (anchor >= len) return nullptr;
    const uint8_t anchorByte = p.bytes[anchor];

    const uint8_t* cursor = range.begin + anchor;
    const uint8_t* const last = range.begin + range.size - len + anchor;  // last valid anchor position
    uint8_t* found = nullptr;
    int count = 0;

    while (cursor <= last) {
        cursor = static_cast<const uint8_t*>(std::memchr(cursor, anchorByte, static_cast<size_t>(last - cursor) + 1));
        if (!cursor) break;
        const uint8_t* candidate = cursor - anchor;
        bool ok = true;
        for (size_t i = 0; i < len; ++i) {
            if (p.mask[i] && candidate[i] != p.bytes[i]) {
                ok = false;
                break;
            }
        }
        if (ok) {
            if (count == 0) found = const_cast<uint8_t*>(candidate);
            if (++count >= 2) break;
        }
        ++cursor;
    }

    if (matches) *matches = count;
    return count == 1 ? found : nullptr;
}

}  // namespace scan
