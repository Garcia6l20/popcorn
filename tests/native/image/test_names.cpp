#include "names.hpp"

#include <popcorn/image/image.hpp>

#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

using popcorn::image::demangle;
using popcorn::image::symbol;
using popcorn::image::detail::demangle_symbols;
using popcorn::image::detail::qualified_name;

namespace detail = popcorn::image::detail;

namespace
{
using maybe_name = std::optional<std::string_view>;

constexpr maybe_name none = std::nullopt;

void check_row(
    std::string_view          raw,
    std::string_view          text,
    maybe_name                plain,
    std::optional<maybe_name> kept = {})
{
  CAPTURE(raw);
  CAPTURE(text);
  CHECK(qualified_name(raw, text) == plain);
  CHECK(qualified_name(raw, text, true) == kept.value_or(plain));
}

auto symbol_named(std::string name) -> symbol
{
  return symbol{.name = std::move(name)};
}
}

TEST_CASE("qualified_name strips parameters, return type and qualifiers")
{
  check_row(
      "_ZN3app6widgetclEm", "app::widget::operator()(unsigned long)", "app::widget::operator()");
  check_row(
      "_ZNK3app6widgetcvmEv", "app::widget::operator unsigned long() const",
      "app::widget::operator unsigned long");
  check_row(
      "_ZN3app5clampImEET_S1_", "unsigned long app::clamp<unsigned long>(unsigned long)",
      "app::clamp<unsigned long>");
  check_row(
      "_ZN12_GLOBAL__N_1L4hideEm", "(anonymous namespace)::hide(unsigned long)",
      "(anonymous namespace)::hide");
  check_row("_ZN3app6taggedB2v2Em", "app::tagged[abi:v2](unsigned long)", "app::tagged[abi:v2]");
  check_row(
      "_ZL7checkedmm.constprop.0", "checked(unsigned long, unsigned long) [clone .constprop.0]",
      none, "checked");
  check_row("_ZN3app6widgetD1Ev", "app::widget::~widget()", "app::widget::~widget");
  check_row(
      "_ZZL17with_local_staticmE7latched", "with_local_static(unsigned long)::latched",
      "with_local_static(unsigned long)::latched");
  check_row(
      "_ZZ1fvENKUlvE_clEv", "f()::{lambda()#1}::operator()() const",
      "f()::{lambda()#1}::operator()");
  check_row("_ZltIiEbT_S0_", "bool operator< <int>(int, int)", "operator< <int>");
  check_row("_ZN3app3FoolsEi", "app::Foo::operator<<(int)", "app::Foo::operator<<");
  check_row(
      "_ZN3app3FooplIiEEvT_", "void app::Foo::operator+<int>(int)", "app::Foo::operator+<int>");
  check_row("_ZdaPv", "operator delete[](void*)", "operator delete[]");
  check_row(
      "_ZNSt8literals15chrono_literalsli2msEy",
      "std::literals::chrono_literals::operator\"\" ms(unsigned long long)",
      "std::literals::chrono_literals::operator\"\" ms");
  check_row("_ZN3appli2_xEPKc", "app::operator\"\" _x(char const*)", "app::operator\"\" _x");
  check_row("_ZN3app3mapIiEEPFivEi", "int (*app::map<int>(int))()", none);
  check_row("_ZNKO3app3Foo3barEv", "app::Foo::bar() const &&", "app::Foo::bar");
  check_row("_ZTVN3app6widgetE", "vtable for app::widget", none);
  check_row(
      "_ZGVZL17with_local_staticmE7latched",
      "guard variable for with_local_static(unsigned long)::latched", none);
  check_row("_ZN3app7counter5ticksE", "app::counter::ticks", "app::counter::ticks");
}

TEST_CASE("qualified_name returns a view into the demangled text")
{
  std::string const text{"app::widget::operator()(unsigned long)"};
  auto const        name = qualified_name("_ZN3app6widgetclEm", text);
  REQUIRE(name.has_value());
  CHECK(name->data() == text.data());
}

TEST_CASE("qualified_name refuses an empty text and a text with no name")
{
  CHECK_FALSE(qualified_name("_Z1fv", "").has_value());
  CHECK_FALSE(qualified_name("_Z1fv", "()").has_value());
}

TEST_CASE("demangle gives nothing for a name that is not mangled C++")
{
  CHECK(demangle("main").empty());
  CHECK(demangle("").empty());
  CHECK(demangle("edpt_disable.isra.0").empty());
  CHECK(demangle("_Zzzz").empty());
}

TEST_CASE("demangle refuses a name longer than its byte cap")
{
  constexpr std::string_view name = "_ZL3foov";
  REQUIRE(name.size() == 8);
  CHECK(detail::demangle(name, 8) == "foo()");
  CHECK(detail::demangle(name, 7).empty());
  CHECK(detail::demangle(name, 9) == "foo()");
  CHECK(detail::demangle(name, 0).empty());
  CHECK(detail::demangle(name) == "foo()");
}

TEST_CASE("demangle shows a clone suffix and drops the link suffixes")
{
  CHECK(demangle("_ZL3foov") == "foo()");
  CHECK(demangle("_ZL3foov.part.0") == "foo() [clone .part.0]");
  CHECK(demangle("_ZL3foov.lto_priv.0") == "foo()");
  CHECK(demangle("_ZL3foov.localalias") == "foo()");
  CHECK(demangle("_ZL3foov.constprop.0.lto_priv.1") == "foo() [clone .constprop.0]");
  CHECK(demangle("_ZL3foov.isra.0.lto_priv.2") == "foo() [clone .isra.0]");
}

TEST_CASE("demangle takes a data symbol with a clone suffix without the suffix")
{
  CHECK(demangle("_ZN12_GLOBAL__N_1L6hiddenE") == "(anonymous namespace)::hidden");
  CHECK(demangle("_ZN12_GLOBAL__N_1L6hiddenE.lto_priv.0") == "(anonymous namespace)::hidden");
  CHECK(
      demangle("_ZN12_GLOBAL__N_1L6hiddenE.isra.0")
      == "(anonymous namespace)::hidden [clone .isra.0]");
  CHECK(
      demangle("_ZN12_GLOBAL__N_1L6hiddenE.isra.0.lto_priv.1")
      == "(anonymous namespace)::hidden [clone .isra.0]");
  CHECK(
      demangle("_ZN12_GLOBAL__N_1L6hiddenE.isra.0x")
      == "(anonymous namespace)::hidden [clone .isra.0] [clone .x]");
  CHECK(demangle("_ZN12_GLOBAL__N_1L6hiddenE.") == "(anonymous namespace)::hidden [clone .]");
  CHECK(
      demangle("_ZN12_GLOBAL__N_1L6hiddenE.constprop.0.lto_priv.1")
      == "(anonymous namespace)::hidden [clone .constprop.0]");
}

TEST_CASE("demangle_symbols stops once the demangled text reaches the budget")
{
  auto const make = [] {
    return std::vector<symbol>{
        symbol_named("plain"),
        symbol_named("_ZNK3app6widgetcvmEv"),
        symbol_named("_ZL3foov"),
        symbol_named("_ZN3app7counter4bumpEm"),
    };
  };
  auto const first  = demangle("_ZNK3app6widgetcvmEv").size();
  auto const second = demangle("_ZL3foov").size();
  REQUIRE(first > 1);
  REQUIRE(second > 0);

  for(auto const budget : {first - 1, first})
  {
    CAPTURE(budget);
    auto symbols = make();
    demangle_symbols(symbols, budget);
    CHECK(symbols[0].demangled.empty());
    CHECK(symbols[1].demangled.size() == first);
    CHECK(symbols[2].demangled.empty());
    CHECK(symbols[3].demangled.empty());
    CHECK(symbols[2].display_name() == "_ZL3foov");
    CHECK(symbols[0].display_name() == "plain");
  }

  auto symbols = make();
  demangle_symbols(symbols, first + 1);
  CHECK(symbols[1].demangled.size() == first);
  CHECK(symbols[2].demangled.size() == second);
  CHECK(symbols[3].demangled.empty());

  symbols = make();
  demangle_symbols(symbols, 0);
  for(auto const& sym : symbols)
  {
    CHECK(sym.demangled.empty());
  }

  symbols = make();
  demangle_symbols(symbols);
  CHECK(symbols[3].demangled == "app::counter::bump(unsigned long)");
  CHECK(symbols[3].display_name() == "app::counter::bump(unsigned long)");
}
