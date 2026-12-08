#include <popcorn/image/image.hpp>

#include "names.hpp"

#include <popcorn/core/errors.hpp>

#include <algorithm>
#include <format>
#include <iterator>
#include <limits>
#include <ranges>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace popcorn::image
{
namespace
{
constexpr std::size_t unbounded = std::numeric_limits<std::size_t>::max() / 2;

/** Edit distance of @p a and @p b, or a value above @p cutoff when it exceeds it. */
auto levenshtein(std::string_view a, std::string_view b, std::size_t cutoff = unbounded)
    -> std::size_t
{
  if((a.size() > b.size() ? a.size() - b.size() : b.size() - a.size()) > cutoff)
  {
    return cutoff + 1;
  }
  std::vector<std::size_t> prev(b.size() + 1);
  std::vector<std::size_t> curr(b.size() + 1);
  for(std::size_t j = 0; j <= b.size(); ++j)
  {
    prev[j] = j;
  }
  for(std::size_t i = 1; i <= a.size(); ++i)
  {
    curr[0]         = i;
    auto row_lowest = curr[0];
    for(std::size_t j = 1; j <= b.size(); ++j)
    {
      auto const cost = a[i - 1] == b[j - 1] ? 0 : 1;
      curr[j]         = std::min({prev[j] + 1, curr[j - 1] + 1, prev[j - 1] + cost});
      row_lowest      = std::min(row_lowest, curr[j]);
    }
    if(row_lowest > cutoff)
    {
      return cutoff + 1;
    }
    std::swap(prev, curr);
  }
  return prev[b.size()];
}

constexpr std::size_t max_close_matches = 5;

auto close_matches(std::string_view name, std::vector<symbol> const& symbols)
    -> std::vector<std::string>
{
  std::unordered_map<std::string_view, std::vector<symbol const*>> by_shown;
  by_shown.reserve(symbols.size());
  for(auto const& sym : symbols)
  {
    by_shown[sym.display_name()].push_back(&sym);
  }

  bool const                                            mangled_query = name.starts_with("_Z");
  std::vector<std::pair<std::size_t, std::string_view>> ranked;
  ranked.reserve(by_shown.size());
  std::multiset<std::size_t> nearest;
  auto                       threshold = unbounded;
  for(auto const& [shown, holders] : by_shown)
  {
    auto distance = unbounded;
    for(auto const* sym : holders)
    {
      auto const bound = [&] { return std::min(threshold, distance); };
      if(sym->demangled.empty())
      {
        distance = std::min(distance, levenshtein(name, sym->name, bound()));
      }
      else if(mangled_query)
      {
        distance = std::min(distance, levenshtein(name, sym->name, bound()));
      }
      else
      {
        distance = std::min(distance, levenshtein(name, shown, bound()));
        if(auto const qualified = detail::qualified_name(sym->name, sym->demangled, true))
        {
          distance = std::min(distance, levenshtein(name, *qualified, bound()));
        }
      }
    }
    ranked.emplace_back(distance, shown);
    nearest.insert(distance);
    if(nearest.size() > max_close_matches)
    {
      nearest.erase(std::prev(nearest.end()));
    }
    if(nearest.size() == max_close_matches)
    {
      threshold = *nearest.rbegin();
    }
  }

  auto const kept = std::min(max_close_matches, ranked.size());
  std::ranges::partial_sort(
      ranked, ranked.begin() + static_cast<std::ptrdiff_t>(kept),
      [](auto const& lhs, auto const& rhs) {
        return lhs.first != rhs.first ? lhs.first < rhs.first : lhs.second < rhs.second;
      });
  std::vector<std::string> out;
  for(auto const& [dist, shown] : ranked | std::views::take(kept))
  {
    out.emplace_back(shown);
  }
  return out;
}

auto address_entry(symbol const& sym) -> std::string
{
  return std::format("{}@{:#010x}", sym.name, sym.value);
}

auto find_exact(std::vector<symbol> const& symbols, std::string_view name) -> symbol const*
{
  std::vector<symbol const*> matches;
  for(auto const& sym : symbols)
  {
    if(sym.name == name)
    {
      matches.push_back(&sym);
    }
  }
  if(matches.size() <= 1)
  {
    return matches.empty() ? nullptr : matches.front();
  }

  symbol const* global_match = nullptr;
  for(auto const* sym : matches)
  {
    if(sym->global)
    {
      if(global_match != nullptr)
      {
        global_match = nullptr;
        break;
      }
      global_match = sym;
    }
  }
  if(global_match != nullptr)
  {
    return global_match;
  }

  std::vector<std::string> all;
  all.reserve(matches.size());
  for(auto const* sym : matches)
  {
    all.push_back(address_entry(*sym));
  }
  throw symbol_error{std::string{name}, std::move(all), true};
}

auto represents(symbol const& candidate, symbol const& held) -> bool
{
  if(candidate.global != held.global)
  {
    return candidate.global;
  }
  return candidate.name < held.name;
}

auto entry_of(std::vector<symbol const*> const& groups, symbol const& sym) -> std::string
{
  auto const same_text = std::ranges::count_if(
      groups, [&](symbol const* other) { return other->demangled == sym.demangled; });
  if(same_text == 1)
  {
    return sym.demangled;
  }
  auto const same_name =
      std::ranges::count_if(groups, [&](symbol const* other) { return other->name == sym.name; });
  return same_name == 1 ? sym.name : address_entry(sym);
}

auto find_by_text(std::vector<symbol> const& symbols, std::string_view name, lookup_tier tier)
    -> symbol const*
{
  std::vector<symbol const*> groups;
  for(auto const& sym : symbols)
  {
    if(sym.demangled.empty())
    {
      continue;
    }
    bool matched = false;
    if(tier == lookup_tier::demangled)
    {
      matched = sym.demangled == name;
    }
    else if(sym.demangled.find(name) != std::string::npos)
    {
      matched = detail::qualified_name(sym.name, sym.demangled) == name;
    }
    if(not matched)
    {
      continue;
    }
    auto const held = std::ranges::find_if(groups, [&](symbol const* other) {
      return other->value == sym.value and other->demangled == sym.demangled;
    });
    if(held == groups.end())
    {
      groups.push_back(&sym);
    }
    else if(represents(sym, **held))
    {
      *held = &sym;
    }
  }
  if(groups.size() <= 1)
  {
    return groups.empty() ? nullptr : groups.front();
  }
  std::vector<std::string> entries;
  entries.reserve(groups.size());
  for(auto const* sym : groups)
  {
    entries.push_back(entry_of(groups, *sym));
  }
  throw symbol_error{std::string{name}, std::move(entries), true};
}
}

auto image::find(std::string_view name, lookup_tier tier) const -> symbol const*
{
  return tier == lookup_tier::exact ? find_exact(symbols, name) : find_by_text(symbols, name, tier);
}

auto image::lookup(std::string_view name) const -> symbol const&
{
  for(auto const tier : {lookup_tier::exact, lookup_tier::demangled, lookup_tier::qualified})
  {
    if(auto const* found = find(name, tier))
    {
      return *found;
    }
  }
  throw symbol_error{std::string{name}, close_matches(name, symbols)};
}

namespace
{
auto rank_kind(symbol_kind kind) -> int
{
  switch(kind)
  {
    case symbol_kind::function:
      return 0;
    case symbol_kind::object:
      return 1;
    case symbol_kind::other:
      return 2;
  }
  return 3;
}

auto max_symbol_size(std::vector<symbol> const& symbols) -> std::uint32_t
{
  std::uint32_t max_size = 0;
  for(auto const& sym : symbols)
  {
    max_size = std::max(max_size, sym.size);
  }
  return max_size;
}
}

auto image::locate(address addr) const -> location
{
  location result{.pc = addr};

  if(!symbols.empty())
  {
    auto const it    = std::ranges::upper_bound(symbols, addr, {}, &symbol::value);
    auto const bound = static_cast<std::size_t>(it - symbols.begin());
    auto const limit = max_symbol_size(symbols);

    symbol const* best = nullptr;
    for(std::size_t i = bound; i-- > 0;)
    {
      auto const& sym    = symbols[i];
      auto const  offset = addr - sym.value;
      if(offset > limit)
      {
        break;
      }
      auto const span = std::max<std::uint32_t>(sym.size, 1);
      if(offset >= span)
      {
        continue;
      }
      if(best == nullptr
         or rank_kind(sym.kind) < rank_kind(best->kind)
         or (rank_kind(sym.kind) == rank_kind(best->kind) and sym.size < best->size))
      {
        best = &sym;
      }
    }
    if(best != nullptr)
    {
      result.symbol = best->display_name();
      result.offset = addr - best->value;
    }
  }

  if(!lines.empty())
  {
    auto const it = std::ranges::upper_bound(lines, addr, {}, &line_row::addr);
    if(it != lines.begin())
    {
      auto const& row = *(it - 1);
      if(row.line != 0)
      {
        result.file =
            row.file < files.size() ? std::string_view{files[row.file]} : std::string_view{};
        result.line = row.line;
      }
    }
  }

  return result;
}
}
