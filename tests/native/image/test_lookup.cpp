#include <popcorn/core/errors.hpp>
#include <popcorn/image/image.hpp>

#include <doctest/doctest.h>

#include <tuple>

using popcorn::image::image;
using popcorn::image::symbol;
using popcorn::image::symbol_kind;

namespace
{
auto make_symbol(
    std::string      name,
    popcorn::address value,
    std::uint32_t    size,
    symbol_kind      kind,
    bool             global) -> symbol
{
  return symbol{
      .name = std::move(name), .value = value, .size = size, .kind = kind, .global = global};
}
}

TEST_CASE("lookup finds an exact name")
{
  image img;
  img.symbols.push_back(make_symbol("alpha", 0x1000, 4, symbol_kind::function, true));
  img.symbols.push_back(make_symbol("beta", 0x2000, 4, symbol_kind::object, true));

  auto const& found = img.lookup("beta");
  CHECK(found.value == 0x2000);
}

TEST_CASE("lookup with no match throws symbol_error with close names")
{
  image img;
  img.symbols.push_back(make_symbol("alpha", 0x1000, 4, symbol_kind::function, true));
  img.symbols.push_back(make_symbol("alphb", 0x1004, 4, symbol_kind::function, true));
  img.symbols.push_back(make_symbol("zzzzzzzzzzz", 0x1008, 4, symbol_kind::function, true));

  try
  {
    std::ignore = img.lookup("alpha_");
    FAIL("expected symbol_error");
  }
  catch(popcorn::symbol_error const& err)
  {
    CHECK(err.name() == "alpha_");
    REQUIRE(err.close_matches().size() >= 1);
    CHECK(err.close_matches().front() == "alpha");
  }
}

TEST_CASE("lookup with an empty image throws symbol_error with no close matches")
{
  image const img;
  try
  {
    std::ignore = img.lookup("anything");
    FAIL("expected symbol_error");
  }
  catch(popcorn::symbol_error const& err)
  {
    CHECK(err.close_matches().empty());
  }
}

TEST_CASE("lookup on duplicate names returns the unique global one")
{
  image img;
  img.symbols.push_back(make_symbol("dup", 0x1000, 4, symbol_kind::function, false));
  img.symbols.push_back(make_symbol("dup", 0x2000, 4, symbol_kind::function, true));

  auto const& found = img.lookup("dup");
  CHECK(found.value == 0x2000);
  CHECK(found.global);
}

TEST_CASE("lookup on duplicate names with no global throws symbol_error listing them")
{
  image img;
  img.symbols.push_back(make_symbol("dup", 0x1000, 4, symbol_kind::function, false));
  img.symbols.push_back(make_symbol("dup", 0x2000, 4, symbol_kind::function, false));

  try
  {
    std::ignore = img.lookup("dup");
    FAIL("expected symbol_error");
  }
  catch(popcorn::symbol_error const& err)
  {
    CHECK(err.close_matches().size() == 2);
  }
}

TEST_CASE("lookup on duplicate names with several globals throws symbol_error listing them")
{
  image img;
  img.symbols.push_back(make_symbol("dup", 0x1000, 4, symbol_kind::function, true));
  img.symbols.push_back(make_symbol("dup", 0x2000, 4, symbol_kind::function, true));

  CHECK_THROWS_AS(std::ignore = img.lookup("dup"), popcorn::symbol_error);
}

TEST_CASE("locate resolves an address inside a function")
{
  image img;
  img.symbols.push_back(make_symbol("f", 0x1000, 0x10, symbol_kind::function, true));

  auto const loc = img.locate(0x1004);
  CHECK(loc.symbol == "f");
  CHECK(loc.offset == 4);
}

TEST_CASE("locate resolves the first byte of a symbol")
{
  image img;
  img.symbols.push_back(make_symbol("f", 0x1000, 0x10, symbol_kind::function, true));
  auto const loc = img.locate(0x1000);
  CHECK(loc.symbol == "f");
  CHECK(loc.offset == 0);
}

TEST_CASE("locate one past a symbol's end finds nothing at that symbol")
{
  image img;
  img.symbols.push_back(make_symbol("f", 0x1000, 0x10, symbol_kind::function, true));
  auto const loc = img.locate(0x1010);
  CHECK(loc.symbol.empty());
}

TEST_CASE("locate between two symbols with a gap finds nothing")
{
  image img;
  img.symbols.push_back(make_symbol("f", 0x1000, 0x4, symbol_kind::function, true));
  img.symbols.push_back(make_symbol("g", 0x2000, 0x4, symbol_kind::function, true));
  auto const loc = img.locate(0x1800);
  CHECK(loc.symbol.empty());
}

TEST_CASE("locate prefers function over object over other at the same address")
{
  image img;
  img.symbols.push_back(make_symbol("obj", 0x1000, 0x10, symbol_kind::object, true));
  img.symbols.push_back(make_symbol("fn", 0x1000, 0x10, symbol_kind::function, true));
  img.symbols.push_back(make_symbol("other", 0x1000, 0x10, symbol_kind::other, true));
  auto const loc = img.locate(0x1004);
  CHECK(loc.symbol == "fn");
}

TEST_CASE("locate finds a zero-size symbol only at its exact address")
{
  image img;
  img.symbols.push_back(make_symbol("z", 0x1000, 0, symbol_kind::other, true));
  CHECK(img.locate(0x1000).symbol == "z");
  CHECK(img.locate(0x1001).symbol.empty());
}

TEST_CASE("locate below the first symbol finds nothing")
{
  image img;
  img.symbols.push_back(make_symbol("f", 0x1000, 0x10, symbol_kind::function, true));
  CHECK(img.locate(0x0800).symbol.empty());
}

TEST_CASE("locate stops walking back once past the largest symbol size")
{
  image img;
  img.symbols.push_back(make_symbol("small", 0x1000, 0x4, symbol_kind::function, true));
  img.symbols.push_back(make_symbol("big", 0x2000, 0x1000, symbol_kind::function, true));
  auto const loc = img.locate(0x1800);
  CHECK(loc.symbol.empty());
}

TEST_CASE("locate on an empty image finds nothing")
{
  image const img;
  auto const  loc = img.locate(0x1000);
  CHECK(loc.symbol.empty());
  CHECK(loc.file.empty());
  CHECK(loc.line == 0);
}

TEST_CASE("locate finds the line covering an address from the line table")
{
  image img;
  img.files = {"a.c"};
  img.lines = {
      {.addr = 0x1000, .file = 0, .line = 10, .is_stmt = true},
      {.addr = 0x1010, .file = 0, .line = 20, .is_stmt = true},
  };
  auto const loc = img.locate(0x1004);
  CHECK(loc.file == "a.c");
  CHECK(loc.line == 10);
}

namespace
{
using popcorn::image::lookup_tier;

auto make_cxx(std::string name, std::string demangled, popcorn::address value, bool global = true)
    -> symbol
{
  return symbol{
      .name      = std::move(name),
      .value     = value,
      .size      = 4,
      .kind      = symbol_kind::function,
      .global    = global,
      .demangled = std::move(demangled)};
}

auto scale_overloads() -> image
{
  image img;
  img.symbols.push_back(make_cxx("_ZN3app5scaleEm", "app::scale(unsigned long)", 0x1000));
  img.symbols.push_back(
      make_cxx("_ZN3app5scaleEmm", "app::scale(unsigned long, unsigned long)", 0x1010));
  img.symbols.push_back(make_cxx("_ZN3app5scaleEh", "app::scale(unsigned char)", 0x1020));
  img.symbols.push_back(make_cxx("_ZN3app5clampEm", "app::clamp(unsigned long)", 0x1030));
  return img;
}

auto found_by(image const& img, std::string_view name, lookup_tier tier) -> symbol const&
{
  auto const* const found = img.find(name, tier);
  REQUIRE(found != nullptr);
  return *found;
}

auto ambiguity_of(image const& img, std::string_view name) -> std::vector<std::string>
{
  try
  {
    std::ignore = img.lookup(name);
  }
  catch(popcorn::symbol_error const& err)
  {
    CHECK(err.ambiguous());
    return err.close_matches();
  }
  FAIL("expected symbol_error");
  return {};
}
}

TEST_CASE("find matches one tier and returns null on a miss")
{
  auto const img = scale_overloads();
  CHECK(found_by(img, "_ZN3app5clampEm", lookup_tier::exact).value == 0x1030);
  CHECK(img.find("app::clamp(unsigned long)", lookup_tier::exact) == nullptr);
  CHECK(found_by(img, "app::clamp(unsigned long)", lookup_tier::demangled).value == 0x1030);
  CHECK(img.find("app::clamp", lookup_tier::demangled) == nullptr);
  CHECK(found_by(img, "app::clamp", lookup_tier::qualified).value == 0x1030);
  CHECK(img.find("app::missing", lookup_tier::qualified) == nullptr);
}

TEST_CASE("lookup takes the exact name before a demangled or qualified match")
{
  auto img = scale_overloads();
  img.symbols.push_back(make_symbol("app::clamp", 0x2000, 4, symbol_kind::function, true));
  CHECK(img.lookup("app::clamp").value == 0x2000);
  CHECK(img.lookup("app::clamp(unsigned long)").value == 0x1030);
}

TEST_CASE("lookup finds an overload by its text and refuses the shared qualified name")
{
  auto const img = scale_overloads();
  CHECK(img.lookup("app::scale(unsigned long, unsigned long)").value == 0x1010);
  CHECK(img.lookup("app::scale(unsigned char)").value == 0x1020);
  CHECK(
      ambiguity_of(img, "app::scale")
      == std::vector<std::string>{
          "app::scale(unsigned long)", "app::scale(unsigned long, unsigned long)",
          "app::scale(unsigned char)"});
}

TEST_CASE("an ambiguity names every match in its message")
{
  auto const img = scale_overloads();
  try
  {
    std::ignore = img.lookup("app::scale");
    FAIL("expected symbol_error");
  }
  catch(popcorn::symbol_error const& err)
  {
    CHECK(std::string_view{err.what()}.starts_with("several symbols match app::scale: "));
  }
}

TEST_CASE("constructors and destructors at one address are one match")
{
  image img;
  img.symbols.push_back(
      make_cxx("_ZN3app6widgetC2Em", "app::widget::widget(unsigned long)", 0x1000));
  img.symbols.push_back(
      make_cxx("_ZN3app6widgetC1Em", "app::widget::widget(unsigned long)", 0x1000));
  img.symbols.push_back(make_cxx("_ZN3app6widgetD0Ev", "app::widget::~widget()", 0x1010));
  img.symbols.push_back(make_cxx("_ZN3app6widgetD2Ev", "app::widget::~widget()", 0x1020, false));
  img.symbols.push_back(make_cxx("_ZN3app6widgetD1Ev", "app::widget::~widget()", 0x1020));

  CHECK(found_by(img, "app::widget::widget", lookup_tier::qualified).name == "_ZN3app6widgetC1Em");
  CHECK(
      found_by(img, "app::widget::widget(unsigned long)", lookup_tier::demangled).name
      == "_ZN3app6widgetC1Em");

  auto const entries = ambiguity_of(img, "app::widget::~widget");
  CHECK(entries == std::vector<std::string>{"_ZN3app6widgetD0Ev", "_ZN3app6widgetD1Ev"});
  for(auto const& entry : entries)
  {
    CHECK(img.lookup(entry).name == entry);
  }
}

TEST_CASE("symbols with one text at two addresses are ambiguous and name their raw names")
{
  image img;
  img.symbols.push_back(make_cxx(
      "_ZN12_GLOBAL__N_1L4hideEm.lto_priv.0", "(anonymous namespace)::hide(unsigned long)", 0x1000,
      false));
  img.symbols.push_back(make_cxx(
      "_ZN12_GLOBAL__N_1L4hideEm.lto_priv.1", "(anonymous namespace)::hide(unsigned long)", 0x1010,
      false));
  auto const raw = std::vector<std::string>{
      "_ZN12_GLOBAL__N_1L4hideEm.lto_priv.0", "_ZN12_GLOBAL__N_1L4hideEm.lto_priv.1"};
  CHECK(ambiguity_of(img, "(anonymous namespace)::hide") == raw);
  CHECK(ambiguity_of(img, "(anonymous namespace)::hide(unsigned long)") == raw);
  CHECK(img.lookup(raw[1]).value == 0x1010);
}

TEST_CASE("two statics of one raw name are named by raw name and address")
{
  image img;
  img.symbols.push_back(make_cxx("_ZL4hidem", "hide(unsigned long)", 0x1000, false));
  img.symbols.push_back(make_cxx("_ZL4hidem", "hide(unsigned long)", 0x1010, false));
  auto const expected = std::vector<std::string>{"_ZL4hidem@0x00001000", "_ZL4hidem@0x00001010"};
  CHECK(ambiguity_of(img, "_ZL4hidem") == expected);
  CHECK(ambiguity_of(img, "hide(unsigned long)") == expected);
  CHECK(ambiguity_of(img, "hide") == expected);
}

TEST_CASE("a clone is found by its text and raw name, never by the qualified name of its original")
{
  image img;
  img.symbols.push_back(
      make_cxx("_ZL7checkedmm", "checked(unsigned long, unsigned long)", 0x1000, false));
  img.symbols.push_back(make_cxx(
      "_ZL7checkedmm.constprop.0", "checked(unsigned long, unsigned long) [clone .constprop.0]",
      0x1010, false));
  CHECK(img.lookup("checked").value == 0x1000);
  CHECK(img.lookup("_ZL7checkedmm.constprop.0").value == 0x1010);
  CHECK(img.lookup("checked(unsigned long, unsigned long) [clone .constprop.0]").value == 0x1010);

  image alone;
  alone.symbols.push_back(make_cxx(
      "_ZL7checkedmm.constprop.0", "checked(unsigned long, unsigned long) [clone .constprop.0]",
      0x1010, false));
  try
  {
    std::ignore = alone.lookup("checked");
    FAIL("expected symbol_error");
  }
  catch(popcorn::symbol_error const& err)
  {
    CHECK_FALSE(err.ambiguous());
    REQUIRE_FALSE(err.close_matches().empty());
    CHECK(
        err.close_matches().front()
        == "checked(unsigned long, unsigned long) [clone .constprop.0]");
  }
}

TEST_CASE("a special name is found by its text only and an unnamed symbol by its raw name only")
{
  image img;
  img.symbols.push_back(make_cxx("_ZTVN3app6widgetE", "vtable for app::widget", 0x1000));
  img.symbols.push_back(make_cxx("_ZN3app6widgetC1Em", "", 0x1010));
  CHECK(img.find("app::widget", lookup_tier::qualified) == nullptr);
  CHECK(img.lookup("vtable for app::widget").value == 0x1000);
  CHECK(img.find("app::widget::widget", lookup_tier::qualified) == nullptr);
  CHECK(img.lookup("_ZN3app6widgetC1Em").value == 0x1010);
}

TEST_CASE("close matches show the demangled text and rank it by every form of the name")
{
  auto const img = scale_overloads();
  try
  {
    std::ignore = img.lookup("app::scalx");
    FAIL("expected symbol_error");
  }
  catch(popcorn::symbol_error const& err)
  {
    CHECK_FALSE(err.ambiguous());
    REQUIRE(err.close_matches().size() == 4);
    CHECK(err.close_matches().front() == "app::scale(unsigned char)");
  }
  try
  {
    std::ignore = img.lookup("_ZN3app5scaleEn");
    FAIL("expected symbol_error");
  }
  catch(popcorn::symbol_error const& err)
  {
    REQUIRE_FALSE(err.close_matches().empty());
    CHECK(err.close_matches().front().starts_with("app::scale("));
  }
}

TEST_CASE("the ambiguity of a tier is raised before a later tier is tried")
{
  image img;
  img.symbols.push_back(make_symbol("dup", 0x1000, 4, symbol_kind::function, false));
  img.symbols.push_back(make_symbol("dup", 0x2000, 4, symbol_kind::function, false));
  img.symbols.push_back(make_cxx("_Z3dupv", "dup()", 0x3000));
  auto const entries = ambiguity_of(img, "dup");
  CHECK(entries == std::vector<std::string>{"dup@0x00001000", "dup@0x00002000"});
  CHECK_FALSE(img.find("dup", lookup_tier::qualified) == nullptr);
}

TEST_CASE("a demangled text match comes before a qualified name match")
{
  image img;
  img.symbols.push_back(make_cxx("_ZN2ns3fooE", "ns::foo", 0x1000));
  img.symbols.push_back(make_cxx("_ZN2ns3fooEi", "ns::foo(int)", 0x1010));
  CHECK(img.lookup("ns::foo").value == 0x1000);
  CHECK_THROWS_AS(std::ignore = img.find("ns::foo", lookup_tier::qualified), popcorn::symbol_error);
}

TEST_CASE("close matches keep the five nearest names in order across a tie at the fifth place")
{
  image            img;
  popcorn::address at = 0x1000;
  for(auto const* name :
      {"ns::f", "ns::fa", "ns::fb", "ns::fc", "ns::fd", "ns::fe", "ns::fff", "ns::fg", "ns::fh",
       "ns::ha", "ns::hb", "ns::hc", "ns::hd", "zzzzzzzzzz"})
  {
    img.symbols.push_back(make_symbol(name, at, 4, symbol_kind::function, true));
    at += 8;
  }
  REQUIRE(img.symbols.size() == 14);
  try
  {
    std::ignore = img.lookup("ns::ff");
    FAIL("expected symbol_error");
  }
  catch(popcorn::symbol_error const& err)
  {
    CHECK_FALSE(err.ambiguous());
    CHECK(
        err.close_matches()
        == std::vector<std::string>{"ns::f", "ns::fa", "ns::fb", "ns::fc", "ns::fd"});
  }
}

TEST_CASE("locate names a C++ symbol by its demangled text and keeps the offset")
{
  image img;
  img.symbols.push_back(
      make_cxx("_ZN3app7counter4bumpEm", "app::counter::bump(unsigned long)", 0x1000));
  img.symbols.push_back(make_symbol("c_twice", 0x1010, 4, symbol_kind::function, true));
  auto const loc = img.locate(0x1002);
  CHECK(loc.symbol == "app::counter::bump(unsigned long)");
  CHECK(loc.offset == 2);
  CHECK(img.locate(0x1012).symbol == "c_twice");
}

TEST_CASE("locate names the two constructors at one address by one text")
{
  image img;
  img.symbols.push_back(
      make_cxx("_ZN3app6widgetC1Em", "app::widget::widget(unsigned long)", 0x1000));
  img.symbols.push_back(
      make_cxx("_ZN3app6widgetC2Em", "app::widget::widget(unsigned long)", 0x1000));
  CHECK(img.locate(0x1002).symbol == "app::widget::widget(unsigned long)");
}
