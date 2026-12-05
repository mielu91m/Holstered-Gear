#pragma once

#include <cstdint>
#include <string_view>

//============= Plugin Identity =============
namespace Version
{
    inline constexpr std::string_view PROJECT = "HolsteredGear"sv;
    inline constexpr std::string_view NAME = "Holstered Gear"sv;
    inline constexpr std::string_view AUTHOR = "based on Flip-777's VisibleFavorites"sv;
    inline constexpr std::uint32_t MAJOR = 1;
    inline constexpr std::uint32_t MINOR = 0;
    inline constexpr std::uint32_t PATCH = 0;
}
