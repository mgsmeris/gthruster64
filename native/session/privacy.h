// What a session file must not hold: names of players, SteamIDs, the server's name or address. Lua names and file paths are the
// server's own, so what looks like an id is taken out of them before they are written.
#pragma once
#include <windows.h>
#include <bcrypt.h>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#pragma comment(lib, "bcrypt.lib")

namespace session
{
// SteamIDs in either spelling and every run of five digits or more (a SteamID64, an account number, an address without dots) become '#'.
inline std::string WithoutIds(std::string_view text)
{
    constexpr size_t LongestNumber = 4;
    const auto digit = [&](size_t i) { return i < text.size() && std::isdigit(static_cast<unsigned char>(text[i])); };
    std::string out;
    for (size_t i = 0; i < text.size();)
    {
        if (text.size() - i > 6 && !_strnicmp(text.data() + i, "STEAM_", 6) && digit(i + 6))
        {
            i += 6;
            while (digit(i) || (i < text.size() && (text[i] == ':' || text[i] == '_'))) i++;
            out += '#';
            continue;
        }
        size_t digits = 0;
        while (digit(i + digits)) digits++;
        if (!digits) { out += text[i++]; continue; }
        if (digits > LongestNumber) out += '#';
        else out.append(text.substr(i, digits));
        i += digits;
    }
    return out;
}

// The number of an address for this installation: SHA-256 over the salt and the address, its first 8 bytes in hex. The salt stays in
// its own file beside the sessions, so a session file alone cannot be tried against a list of addresses.
class AddressHash
{
public:
    explicit AddressHash(const std::wstring& folder)
    {
        const std::wstring path = folder + L"salt.bin";
        const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;
        DWORD done = 0;
        known_ = ReadFile(f, salt_, sizeof salt_, &done, nullptr) && done == sizeof salt_;
        if (!known_ && BCryptGenRandom(nullptr, salt_, sizeof salt_, BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0)
        {
            SetFilePointer(f, 0, nullptr, FILE_BEGIN);
            known_ = WriteFile(f, salt_, sizeof salt_, &done, nullptr) && done == sizeof salt_;
        }
        CloseHandle(f);
    }

    // "" when there is no salt or nothing to hash.
    std::string Of(std::string_view address) const
    {
        if (!known_ || address.empty()) return {};
        std::string input(reinterpret_cast<const char*>(salt_), sizeof salt_);
        input += address;
        unsigned char digest[32];
        if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(input.data()), ULONG(input.size()), digest, sizeof digest) < 0) return {};
        SecureZeroMemory(input.data(), input.size());
        constexpr size_t Shown = 8;
        std::string hex;
        for (size_t i = 0; i < Shown; i++)
        {
            constexpr char Digits[] = "0123456789abcdef";
            hex += Digits[digest[i] >> 4];
            hex += Digits[digest[i] & 15];
        }
        return hex;
    }

private:
    unsigned char salt_[16] = {};
    bool known_ = false;
};
}
