// The stock studiorender.dll loaded into a test process, so the tests can call its functions that read nothing but their
// arguments (the per vertex decal tests, the clipping, the lighting sequences, the eye basis) and compare the result bit for
// bit with the replacements. Test code only: the DLL is the game's own file, found through the game folder the tests are given.
//
// Functions are named by their address in the DLL's preferred image (base 0x180000000). The file is checked by its SHA-256 so a
// game update that moves a function fails the test instead of calling into the wrong code.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace sr {

class StockStudioRender {
public:
    static constexpr uint64_t kPreferredBase = 0x180000000ull;
    static constexpr const char* kSha256 = "f9fd6eb4792ca28a48bfca97ce3a30b01e1a2df07fc81d4507bd14f61b0d58da";

    StockStudioRender() = default;
    StockStudioRender(const StockStudioRender&) = delete;
    StockStudioRender& operator=(const StockStudioRender&) = delete;
    ~StockStudioRender() {
        if (module_) FreeLibrary(module_);
    }

    // Loads `<gameDirectory>\bin\win64\studiorender.dll`; false (with the reason in `error`) when it is missing, is another build or does not load.
    bool load(const std::string& gameDirectory, std::string* error) {
        const std::string directory = gameDirectory + "\\bin\\win64";
        const std::string path = directory + "\\studiorender.dll";
        std::ifstream file(path, std::ios::binary);
        if (!file) return fail(error, "not found: " + path);
        const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
        if (sha256Hex(bytes) != kSha256) return fail(error, "not the build the addresses were read from: " + path);
        SetDllDirectoryA(directory.c_str());
        module_ = LoadLibraryExA(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!module_) return fail(error, "does not load, error " + std::to_string(GetLastError()));
        return true;
    }

    // The function at preferred-image address `address`.
    template <class Function>
    Function function(uint64_t address) const {
        return reinterpret_cast<Function>(reinterpret_cast<uint8_t*>(module_) + (address - kPreferredBase));
    }

private:
    static bool fail(std::string* error, const std::string& text) {
        if (error) *error = text;
        return false;
    }

    static std::string sha256Hex(const std::vector<uint8_t>& bytes) {
        BCRYPT_ALG_HANDLE algorithm = nullptr;
        BCRYPT_HASH_HANDLE hash = nullptr;
        uint8_t digest[32] = {};
        std::string hex;
        if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return hex;
        if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0) {
            if (BCryptHashData(hash, const_cast<PUCHAR>(bytes.data()), static_cast<ULONG>(bytes.size()), 0) >= 0 && BCryptFinishHash(hash, digest, sizeof digest, 0) >= 0) {
                char text[3];
                for (const uint8_t byte : digest) {
                    snprintf(text, sizeof text, "%02x", byte);
                    hex += text;
                }
            }
            BCryptDestroyHash(hash);
        }
        BCryptCloseAlgorithmProvider(algorithm, 0);
        return hex;
    }

    HMODULE module_ = nullptr;
};

}   // namespace sr
