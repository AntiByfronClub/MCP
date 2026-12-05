#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace xorstr_detail
{
consteval uint64_t MakeKey(uint64_t Seed)
{
    Seed ^= Seed << 13;
    Seed ^= Seed >> 7;
    Seed ^= Seed << 17;
    Seed *= 0x9E3779B97F4A7C15ULL;
    return Seed ? Seed : 0xDEADBEEFCAFEBABEULL;
}

template <uint64_t Key, size_t N>
struct XorString
{
    mutable char Data[N];
    mutable bool Decrypted = false;

    consteval XorString(const char (&Str)[N]) : Data{}, Decrypted(false)
    {
        for (size_t I = 0; I < N; ++I)
            Data[I] = Str[I] ^ static_cast<char>((Key >> ((I % 8) * 8)) & 0xFF);
    }

    const char* Decrypt() const
    {
        if (!Decrypted)
        {
            for (size_t I = 0; I < N; ++I)
                Data[I] ^= static_cast<char>((Key >> ((I % 8) * 8)) & 0xFF);
            Decrypted = true;
        }
        return Data;
    }
};
}

#define xorstr_(Str) (xorstr_detail::XorString<xorstr_detail::MakeKey((__COUNTER__ + 1ULL) * 2654435761ULL ^ (__LINE__ * 0x9E3779B97F4A7C15ULL)), sizeof(Str)>(Str).Decrypt())
#define xorstr(Str)  xorstr_(Str)
