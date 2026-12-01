// Developer tool: checks every signature the plugin relies on against a game executable on disk,
// using the same scanner as the plugin. Run it after a game update to see whether the plugin still
// supports the new build:
//
//   sigcheck "C:\...\TEKKEN 8\Polaris\Binaries\Win64\Polaris-Win64-Shipping.exe"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "scanner.h"
#include "signatures.h"

namespace {

struct Image {
    uint8_t* file = nullptr;
    scan::Range code;       // .text as stored in the file
    uint32_t codeRva = 0;   // RVA the section is loaded at
};

bool MapImage(const wchar_t* path, Image& image) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    CloseHandle(file);
    if (!mapping) return false;
    image.file = static_cast<uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
    CloseHandle(mapping);
    if (!image.file) return false;

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image.file);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image.file + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        if (std::memcmp(section->Name, ".text", 6) == 0) {
            image.code.begin = image.file + section->PointerToRawData;
            image.code.size = section->SizeOfRawData < section->Misc.VirtualSize ? section->SizeOfRawData
                                                                                : section->Misc.VirtualSize;
            image.codeRva = section->VirtualAddress;
            return true;
        }
    }
    return false;
}

int g_missing = 0;

// Returns the match, printing its RVA. `ripOperand` >= 0 also prints the RIP-relative target at that offset.
const uint8_t* Check(const Image& image, const char* name, const char* signature, int ripOperand = -1) {
    int matches = 0;
    const uint8_t* hit = scan::FindUnique(image.code, signature, &matches);
    if (!hit) {
        ++g_missing;
        std::printf("  MISSING  %-28s (%d matches)\n", name, matches);
        return nullptr;
    }
    const uint32_t rva = static_cast<uint32_t>(hit - image.code.begin) + image.codeRva;
    if (ripOperand >= 0) {
        int32_t disp;
        std::memcpy(&disp, hit + ripOperand, sizeof(disp));
        const uint32_t target = rva + static_cast<uint32_t>(ripOperand) + 4 + static_cast<uint32_t>(disp);
        std::printf("  ok       %-28s rva 0x%08X -> target rva 0x%08X\n", name, rva, target);
    } else {
        std::printf("  ok       %-28s rva 0x%08X\n", name, rva);
    }
    return hit;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        std::printf("usage: sigcheck <path to Polaris-Win64-Shipping.exe>\n");
        return 2;
    }
    Image image;
    if (!MapImage(argv[1], image)) {
        std::printf("could not open or parse the executable\n");
        return 2;
    }
    std::printf("code section: rva 0x%X, %zu bytes\n", image.codeRva, image.code.size);

    Check(image, "simulation tick", sig::kLogicTick, 3);
    Check(image, "engine tick call (GEngine)", sig::kEngineTickCall, 3);
    Check(image, "engine assignment (GEngine)", sig::kEngineAssign, 3);
    Check(image, "t.MaxFPS", sig::kMaxFps, 3);
    if (const uint8_t* hit = Check(image, "fixed frame rate check", sig::kFixedFrameRate)) {
        uint32_t flags, fixed;
        std::memcpy(&flags, hit + 2, 4);
        std::memcpy(&fixed, hit + 16, 4);
        std::printf("           frame rate flags offset 0x%X, FixedFrameRate offset 0x%X\n", flags, fixed);
    }
    Check(image, "fixed frame rate setter", sig::kSetUseFixedFrameRate, 3);
    Check(image, "DoUpdateCamera", sig::kDoUpdateCamera);
    Check(image, "SetActorLocationAndRotation", sig::kSetActorLocationAndRotation);
    Check(image, "PerformAnimationProcessing", sig::kPerformAnimationProcessing);
    Check(image, "FName::ToString", sig::kFNameToString);

    if (g_missing == 0) {
        std::printf("all signatures found\n");
        return 0;
    }
    std::printf("%d signature(s) missing\n", g_missing);
    return 1;
}
