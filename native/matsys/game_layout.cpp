#include "game_layout.h"

#include <windows.h>

#include <algorithm>

namespace g64ms {

namespace {

// The mod's folder in the game folder; its bin\win64 (then bin) holds the game's own shader DLL, which stock finds on GAMEBIN.
constexpr wchar_t kModDirectory[] = L"garrysmod";

std::filesystem::path directoryOfModule(HMODULE module) {
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return {};
    return std::filesystem::path(std::wstring(path, length)).parent_path();
}

std::filesystem::path directoryOfThisModule() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&directoryOfThisModule), &self);
    return directoryOfModule(self);
}

// bin\win64, whatever the case and the separators.
bool isGameBinDirectory(const std::filesystem::path& directory) {
    auto lower = [](std::wstring text) {
        std::transform(text.begin(), text.end(), text.begin(), [](wchar_t c) { return static_cast<wchar_t>(::towlower(c)); });
        return text;
    };
    return lower(directory.filename().wstring()) == L"win64" && lower(directory.parent_path().filename().wstring()) == L"bin";
}

}   // namespace

GameLayoutInputs currentGameLayoutInputs() {
    GameLayoutInputs inputs;
    inputs.moduleDirectory = directoryOfThisModule();
    if (HMODULE engine = GetModuleHandleW(L"engine.dll")) inputs.engineDirectory = directoryOfModule(engine);
    inputs.processDirectory = directoryOfModule(nullptr);
    return inputs;
}

std::filesystem::path gameRoot(const GameLayoutInputs& inputs) {
    if (!inputs.engineDirectory.empty()) return inputs.engineDirectory.parent_path().parent_path();
    if (isGameBinDirectory(inputs.processDirectory)) return inputs.processDirectory.parent_path().parent_path();
    return inputs.moduleDirectory.parent_path().parent_path();
}

std::vector<std::filesystem::path> shaderDirectories(const GameLayoutInputs& inputs) {
    std::vector<std::filesystem::path> directories;
    const std::filesystem::path modBin = gameRoot(inputs) / kModDirectory / "bin";
    const std::filesystem::path modBinWin64 = modBin / "win64";
    for (const std::filesystem::path* candidate : {&inputs.moduleDirectory, &inputs.engineDirectory, &inputs.processDirectory, &modBinWin64, &modBin}) {
        if (candidate->empty()) continue;
        if (std::find(directories.begin(), directories.end(), *candidate) == directories.end()) directories.push_back(*candidate);
    }
    return directories;
}

std::filesystem::path findShaderDirectory(const GameLayoutInputs& inputs, const char* fileName,
                                          const std::function<bool(const std::filesystem::path&)>& exists) {
    for (const std::filesystem::path& directory : shaderDirectories(inputs)) {
        if (exists(directory / fileName)) return directory;
    }
    return inputs.moduleDirectory;
}

}   // namespace g64ms
