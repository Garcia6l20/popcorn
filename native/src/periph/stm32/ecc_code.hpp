#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace popcorn::periph::stm32::ecc
{
/**
 * @brief Check-bit column of each data bit of the SRAM ECC code: a single set data bit k gives the
 *        check byte columns[k]. Measured on the STM32U575 SRAM3 storage block, one check byte per
 *        32-bit data word, 7 bits used. The check bits' own columns are the unit vectors 0x01 to
 *        0x40.
 */
inline constexpr std::array<std::uint8_t, 32> columns{
    0x43, 0x3d, 0x45, 0x3b, 0x49, 0x37, 0x4c, 0x32, 0x51, 0x2f, 0x54, 0x2a, 0x58, 0x26, 0x5d, 0x23,
    0x61, 0x1f, 0x64, 0x1a, 0x68, 0x16, 0x6d, 0x13, 0x70, 0x0e, 0x75, 0x0b, 0x79, 0x07, 0x7f, 0x0d};

/** @brief Check byte of each value of each data byte, the XOR of the columns of its set bits. */
inline constexpr auto byte_tables = [] {
  std::array<std::array<std::uint8_t, 256>, 4> tables{};
  for(std::size_t lane = 0; lane < 4; ++lane)
  {
    for(std::size_t value = 0; value < 256; ++value)
    {
      std::uint8_t check = 0;
      for(std::size_t bit = 0; bit < 8; ++bit)
      {
        if(((value >> bit) & 1u) != 0)
        {
          check ^= columns[lane * 8 + bit];
        }
      }
      tables[lane][value] = check;
    }
  }
  return tables;
}();

/**
 * @brief The check byte of a 32-bit data word: the XOR of the columns of its set bits.
 * @param word Data word.
 */
[[nodiscard]] constexpr auto code(std::uint32_t word) noexcept -> std::uint8_t
{
  return static_cast<std::uint8_t>(
      byte_tables[0][word & 0xffu]
      ^ byte_tables[1][(word >> 8) & 0xffu]
      ^ byte_tables[2][(word >> 16) & 0xffu]
      ^ byte_tables[3][word >> 24]);
}

static_assert(code(0) == 0);
static_assert(code(0xFFFF'FFFF) == 0x0C);
static_assert(code(0x1234'5678) == 0x1A);
static_assert(code(0x8765'4321) == 0x2F);
static_assert(code(0x1234'5678 ^ 0x8765'4321) == 0x35);
}
