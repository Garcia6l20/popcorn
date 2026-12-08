#include <popcorn/core/errors.hpp>
#include <popcorn/image/image.hpp>
#include <popcorn/obs/coverage.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cstdlib>
#include <string>
#include <vector>

namespace
{
namespace image = popcorn::image;
using popcorn::address_range;
using popcorn::obs::function_ranges;

auto branches_elf() -> image::image
{
  char const* const path = std::getenv("POPCORN_FW_BRANCHES");
  REQUIRE(path != nullptr);
  return image::load_elf(path);
}

auto function(std::string name, popcorn::address value, std::uint32_t size, bool global = true)
    -> image::symbol
{
  return {
      .name   = std::move(name),
      .value  = value,
      .size   = size,
      .kind   = image::symbol_kind::function,
      .global = global};
}
}

TEST_CASE("function_ranges gives a function's value and size")
{
  std::array const images{branches_elf()};
  std::array const names{std::string{"branches"}, std::string{"outside"}};
  CHECK(
      function_ranges(images, names)
      == std::vector<address_range>{
          {.name = "branches", .start = 0x0800'0048, .size = 30},
          {.name = "outside",  .start = 0x0800'0066, .size = 6 },
  });
}

TEST_CASE("a size-0 function reaches the next function symbol")
{
  std::array const images{branches_elf()};
  std::array const names{std::string{"branch_top"}, std::string{"branch_end"}};
  CHECK(
      function_ranges(images, names)
      == std::vector<address_range>{
          {.name = "branch_top", .start = 0x0800'004a, .size = 8},
          {.name = "branch_end", .start = 0x0800'0064, .size = 2},
  });
}

TEST_CASE("a size-0 last function reaches the end of its executable segment")
{
  image::image alone;
  alone.segments.push_back(
      {.name = "0", .start = 0x100, .bytes = {}, .memory_size = 0x40, .executable = true});
  alone.symbols.push_back(function("tail", 0x120, 0));
  std::array const images{alone};
  std::array const names{std::string{"tail"}};
  CHECK(
      function_ranges(images, names)
      == std::vector<address_range>{
          {.name = "tail", .start = 0x120, .size = 0x20}
  });
}

TEST_CASE("the first image holding a name wins")
{
  image::image first;
  first.symbols.push_back(function("shared", 0x100, 4));
  image::image second;
  second.symbols.push_back(function("shared", 0x200, 8));
  second.symbols.push_back(function("only_second", 0x300, 2));
  std::array const images{first, second};
  std::array const names{std::string{"shared"}, std::string{"only_second"}};
  CHECK(
      function_ranges(images, names)
      == std::vector<address_range>{
          {.name = "shared",      .start = 0x100, .size = 4},
          {.name = "only_second", .start = 0x300, .size = 2},
  });
}

TEST_CASE("an unknown name throws symbol_error")
{
  std::array const images{branches_elf()};
  std::array const names{std::string{"branchez"}};
  CHECK_THROWS_AS(static_cast<void>(function_ranges(images, names)), popcorn::symbol_error);
  std::array const missing{std::string{"branches"}};
  CHECK_THROWS_AS(
      static_cast<void>(function_ranges(std::span<image::image const>{}, missing)),
      popcorn::symbol_error);
}

TEST_CASE("a size-0 function stops at its segment's end before a function in the next segment")
{
  image::image split;
  split.segments.push_back(
      {.name = "0", .start = 0x100, .bytes = {}, .memory_size = 0x40, .executable = true});
  split.segments.push_back(
      {.name = "1", .start = 0x200, .bytes = {}, .memory_size = 0x40, .executable = true});
  split.symbols.push_back(function("first", 0x110, 0));
  split.symbols.push_back(function("second", 0x200, 0x10));
  std::array const images{split};
  std::array const names{std::string{"first"}};
  CHECK(
      function_ranges(images, names)
      == std::vector<address_range>{
          {.name = "first", .start = 0x110, .size = 0x30}
  });
}

TEST_CASE("a size-0 function outside every segment reaches the next function symbol")
{
  image::image loose;
  loose.symbols.push_back(function("first", 0x110, 0));
  loose.symbols.push_back(function("second", 0x200, 0x10));
  std::array const images{loose};
  std::array const names{std::string{"first"}};
  CHECK(
      function_ranges(images, names)
      == std::vector<address_range>{
          {.name = "first", .start = 0x110, .size = 0xf0}
  });
}

TEST_CASE("a size-0 function with no segment and no later function throws symbol_error")
{
  image::image loose;
  loose.symbols.push_back(function("alone", 0x110, 0));
  std::array const images{loose};
  std::array const names{std::string{"alone"}};
  CHECK_THROWS_AS(static_cast<void>(function_ranges(images, names)), popcorn::symbol_error);
}

TEST_CASE("an ambiguous name in the first image having it is reported, not skipped")
{
  image::image first;
  first.symbols.push_back(function("dup", 0x100, 4, false));
  first.symbols.push_back(function("dup", 0x200, 4, false));
  image::image second;
  second.symbols.push_back(function("dup", 0x300, 4));
  std::array const images{first, second};
  std::array const names{std::string{"dup"}};
  try
  {
    static_cast<void>(function_ranges(images, names));
    FAIL("no symbol_error");
  }
  catch(popcorn::symbol_error const& ambiguous)
  {
    CHECK(
        ambiguous.close_matches() == std::vector<std::string>{"dup@0x00000100", "dup@0x00000200"});
  }
}

namespace
{
auto cxx_function(
    std::string      name,
    std::string      demangled,
    popcorn::address value,
    std::uint32_t    size) -> image::symbol
{
  auto sym      = function(std::move(name), value, size);
  sym.demangled = std::move(demangled);
  return sym;
}
}

TEST_CASE(
    "function_ranges takes a demangled text and a qualified name and names the range as given")
{
  image::image cxx;
  cxx.symbols.push_back(
      cxx_function("_ZN3app7counter4bumpEm", "app::counter::bump(unsigned long)", 0x100, 8));
  std::array const images{cxx};
  std::array const names{
      std::string{"app::counter::bump"}, std::string{"app::counter::bump(unsigned long)"}};
  CHECK(
      function_ranges(images, names)
      == std::vector<address_range>{
          {.name = "app::counter::bump",                .start = 0x100, .size = 8},
          {.name = "app::counter::bump(unsigned long)", .start = 0x100, .size = 8},
  });
}

TEST_CASE("an exact name in a later image beats a qualified match in an earlier one")
{
  image::image first;
  first.symbols.push_back(cxx_function("_Z4initv", "init()", 0x100, 4));
  image::image second;
  second.symbols.push_back(function("init", 0x300, 6));
  std::array const images{first, second};
  std::array const names{std::string{"init"}};
  CHECK(
      function_ranges(images, names)
      == std::vector<address_range>{
          {.name = "init", .start = 0x300, .size = 6}
  });
}

TEST_CASE("an ambiguous qualified name in the first image having it does not move on")
{
  image::image first;
  first.symbols.push_back(cxx_function("_Z1fi", "f(int)", 0x100, 4));
  first.symbols.push_back(cxx_function("_Z1fl", "f(long)", 0x110, 4));
  image::image second;
  second.symbols.push_back(cxx_function("_Z1fc", "f(char)", 0x300, 4));
  std::array const images{first, second};
  std::array const names{std::string{"f"}};
  try
  {
    static_cast<void>(function_ranges(images, names));
    FAIL("no symbol_error");
  }
  catch(popcorn::symbol_error const& ambiguous)
  {
    CHECK(ambiguous.ambiguous());
    CHECK(ambiguous.close_matches() == std::vector<std::string>{"f(int)", "f(long)"});
  }
}

TEST_CASE("a qualified name found in the second image only is found")
{
  image::image first;
  first.symbols.push_back(function("other", 0x100, 4));
  image::image second;
  second.symbols.push_back(cxx_function("_ZN2ns1gEv", "ns::g()", 0x300, 4));
  std::array const images{first, second};
  std::array const names{std::string{"ns::g"}};
  CHECK(
      function_ranges(images, names)
      == std::vector<address_range>{
          {.name = "ns::g", .start = 0x300, .size = 4}
  });
}
