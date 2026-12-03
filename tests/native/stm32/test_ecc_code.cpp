#include "ecc_code.hpp"

#include <doctest/doctest.h>

#include <array>
#include <bit>
#include <cstdint>
#include <random>
#include <set>

namespace ecc = popcorn::periph::stm32::ecc;

TEST_CASE(
    "measured: the SRAM ECC code gives each single data bit its column and the reference words "
    "their check bytes")
{
  for(std::uint32_t bit = 0; bit < 32; ++bit)
  {
    CAPTURE(bit);
    CHECK(ecc::code(std::uint32_t{1} << bit) == ecc::columns[bit]);
  }
  CHECK(ecc::code(0) == 0);
  CHECK(ecc::code(0xFFFF'FFFF) == 0x0C);
  CHECK(ecc::code(0x1234'5678) == 0x1A);
  CHECK(ecc::code(0x8765'4321) == 0x2F);
  CHECK(ecc::code(0x1234'5678 ^ 0x8765'4321) == 0x35);
}

TEST_CASE("measured: the columns are distinct, of odd weight and use 7 bits, as a Hsiao code's")
{
  std::set<std::uint8_t> seen;
  for(auto const column : ecc::columns)
  {
    CAPTURE(column);
    CHECK(std::popcount(column) % 2 == 1);
    CHECK(column < 0x80);
    CHECK(std::popcount(column) >= 3);
    CHECK(seen.insert(column).second);
  }
}

TEST_CASE("the code is linear over XOR")
{
  std::mt19937 random{2026'12'02};
  for(int pair = 0; pair < 1000; ++pair)
  {
    auto const a = static_cast<std::uint32_t>(random());
    auto const b = static_cast<std::uint32_t>(random());
    CAPTURE(a);
    CAPTURE(b);
    CHECK(ecc::code(a ^ b) == (ecc::code(a) ^ ecc::code(b)));
  }
}

namespace
{
struct board_row
{
  int           weight;
  int           isr;
  std::uint32_t mask;
  std::uint32_t written;
  std::uint32_t read;
};

constexpr std::array board_rows{
    board_row{3, 1, 0x0004'0201, 0x9d37'79b9, 0x9d33'7bb8},
    board_row{3, 1, 0x0201'0080, 0x3f6e'f372, 0x3d6f'b3f2},
    board_row{3, 1, 0x0080'4001, 0xd9a6'6d2b, 0x5926'2d2a},
    board_row{3, 1, 0x4020'0080, 0x7bdd'e6e4, 0x3bfd'e664},
    board_row{3, 1, 0x1000'4020, 0x1415'609d, 0x0495'20bd},
    board_row{3, 1, 0x0020'1008, 0xb64c'da56, 0xb26c'ca5e},
    board_row{3, 1, 0x1008'0400, 0x5084'540f, 0x408c'502f},
    board_row{3, 1, 0x0402'0008, 0xf2bb'cdc8, 0xf6b9'ccc0},
    board_row{3, 1, 0x0100'0402, 0x8cf3'4781, 0x8df3'4383},
    board_row{3, 1, 0x8002'0100, 0x2d2a'c13a, 0xad28'c03b},
    board_row{3, 1, 0x0100'8040, 0xcf62'3af3, 0xce60'bab3},
    board_row{3, 1, 0x8040'2000, 0x6999'b4ac, 0xe9d9'94ac},
    board_row{4, 2, 0x0804'0201, 0x9a37'79b9, 0x9233'7bb8},
    board_row{4, 2, 0x0201'0084, 0x386e'f372, 0x3a6f'f3f6},
    board_row{4, 2, 0x0080'4201, 0xdea6'6d2b, 0xde26'2f2a},
    board_row{4, 2, 0x4021'0080, 0x7cdd'e6e4, 0x3cfc'e664},
    board_row{4, 0, 0x1080'4020, 0x1315'609d, 0x0395'20bd},
    board_row{4, 2, 0x4020'1008, 0xb14c'da56, 0xf16c'ca5e},
    board_row{4, 0, 0x1008'0420, 0x5784'540f, 0x478c'502f},
    board_row{4, 2, 0x0402'1008, 0xf5bb'cdc8, 0xf1b9'ddc0},
    board_row{4, 2, 0x0108'0402, 0x8bf3'4781, 0x8afb'4383},
    board_row{4, 2, 0x8402'0100, 0x2a2a'c13a, 0xae28'c03a},
    board_row{4, 2, 0x0100'8042, 0xc862'3af3, 0xc962'bab1},
    board_row{4, 2, 0x8040'2100, 0x6e99'b4ac, 0xeed9'95ac},
};

auto read_back(std::uint32_t raw, ecc::syndrome_meaning meaning) -> std::uint32_t
{
  return meaning.kind == ecc::syndrome_kind::data_bit ? raw ^ (std::uint32_t{1} << meaning.bit)
                                                      : raw;
}
}

TEST_CASE(
    "measured: a data error of weight 3 flags a single error, corrected by a data column in "
    "8 of 12 words and left raw in 4, and one of weight 4 is a double error in 10 of 12 words "
    "and undetected in 2, always raw")
{
  int corrected    = 0;
  int check_column = 0;
  int unmatched    = 0;
  int doubled      = 0;
  int undetected   = 0;
  for(auto const& row : board_rows)
  {
    CAPTURE(row.written);
    CAPTURE(row.mask);
    auto const raw     = row.written ^ row.mask;
    auto const meaning = ecc::decode(raw, ecc::code(row.written));
    CHECK(read_back(raw, meaning) == row.read);
    auto const flag = meaning.kind == ecc::syndrome_kind::none         ? 0
                    : meaning.kind == ecc::syndrome_kind::double_error ? 2
                                                                       : 1;
    CHECK(flag == row.isr);
    auto const syndrome = ecc::code(row.mask);
    corrected += meaning.kind == ecc::syndrome_kind::data_bit ? 1 : 0;
    check_column +=
        meaning.kind == ecc::syndrome_kind::single_raw and std::popcount(syndrome) == 1 ? 1 : 0;
    unmatched +=
        meaning.kind == ecc::syndrome_kind::single_raw and std::popcount(syndrome) > 1 ? 1 : 0;
    doubled += meaning.kind == ecc::syndrome_kind::double_error ? 1 : 0;
    undetected += meaning.kind == ecc::syndrome_kind::none ? 1 : 0;
  }
  CHECK(corrected == 8);
  CHECK(check_column == 1);
  CHECK(unmatched == 3);
  CHECK(doubled == 10);
  CHECK(undetected == 2);
  for(std::uint8_t const syndrome : {0x5b, 0x19, 0x46})
  {
    CHECK(ecc::syndromes[syndrome].kind == ecc::syndrome_kind::single_raw);
  }
}
