#include "names.hpp"

#include <popcorn/image/image.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cxxabi.h>
#include <memory>
#include <string>

namespace popcorn::image
{
namespace
{
constexpr std::string_view clone_open = " [clone .";

constexpr std::string_view operator_spellings[]{
    "<=>", "<<=", ">>=", "->*", "()", "[]", "->", "<<", ">>", "<=", ">=", "==", "!=",
    "&&",  "||",  "++",  "--",  "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<",
    ">",   "+",   "-",   "*",   "/",  "%",  "^",  "&",  "|",  "~",  "!",  "=",  ",",
};

constexpr std::string_view qualifiers[]{" const", " volatile", " restrict", " &&", " &"};

auto demangle_whole(std::string_view raw) -> std::optional<std::string>
{
  std::string const                           terminated{raw};
  int                                         status = 0;
  std::unique_ptr<char, decltype(&std::free)> text{
      abi::__cxa_demangle(terminated.c_str(), nullptr, nullptr, &status), &std::free};
  if(status != 0 or text == nullptr)
  {
    return std::nullopt;
  }
  return std::string{text.get()};
}

auto is_word_char(char c) -> bool
{
  return (c >= 'a' and c <= 'z') or c == '_';
}

auto is_digit(char c) -> bool
{
  return c >= '0' and c <= '9';
}

auto is_identifier_char(char c) -> bool
{
  return is_word_char(c) or is_digit(c) or (c >= 'A' and c <= 'Z');
}

auto clone_groups(std::string_view suffix) -> std::string
{
  std::string groups;
  std::size_t at = 0;
  while(at < suffix.size())
  {
    auto end = at + 1;
    if(end >= suffix.size() or suffix[at] != '.' or not is_word_char(suffix[end]))
    {
      auto const rest = suffix.substr(at + (suffix[at] == '.' ? 1 : 0));
      return groups + std::string{clone_open} + std::string{rest} + "]";
    }
    while(end < suffix.size() and is_word_char(suffix[end]))
    {
      ++end;
    }
    while(end + 1 < suffix.size() and suffix[end] == '.' and is_digit(suffix[end + 1]))
    {
      end += 2;
      while(end < suffix.size() and is_digit(suffix[end]))
      {
        ++end;
      }
    }
    groups += std::string{clone_open} + std::string{suffix.substr(at + 1, end - at - 1)} + "]";
    at = end;
  }
  return groups;
}

auto is_transparent(std::string_view group) -> bool
{
  constexpr std::string_view lto_priv = ".lto_priv.";
  if(group == ".localalias")
  {
    return true;
  }
  return group.starts_with(lto_priv)
     and group.size() > lto_priv.size()
     and std::ranges::all_of(group.substr(lto_priv.size()), is_digit);
}

void drop_transparent_groups(std::string& text)
{
  std::size_t at = 0;
  while((at = text.find(clone_open, at)) != std::string::npos)
  {
    auto const body  = at + clone_open.size() - 1;
    auto const close = text.find(']', body);
    if(close == std::string::npos)
    {
      return;
    }
    if(is_transparent(std::string_view{text}.substr(body, close - body)))
    {
      text.erase(at, close + 1 - at);
    }
    else
    {
      at = close + 1;
    }
  }
}

auto trailing_clone_start(std::string_view text) -> std::size_t
{
  auto end = text.size();
  while(end > 0 and text[end - 1] == ']')
  {
    auto const open = text.rfind(clone_open, end - 1);
    if(open == std::string_view::npos)
    {
      break;
    }
    auto const body = text.substr(open + clone_open.size(), end - 1 - (open + clone_open.size()));
    if(body.empty() or body.contains(']'))
    {
      break;
    }
    end = open;
  }
  return end;
}
}

namespace detail
{
auto demangle(std::string_view raw, std::size_t max_bytes) -> std::string
{
  if(not raw.starts_with("_Z") or raw.size() > max_bytes)
  {
    return {};
  }
  auto text = demangle_whole(raw);
  if(not text)
  {
    auto const dot = raw.find('.');
    if(dot == std::string_view::npos)
    {
      return {};
    }
    text = demangle_whole(raw.substr(0, dot));
    if(not text)
    {
      return {};
    }
    *text += clone_groups(raw.substr(dot));
  }
  drop_transparent_groups(*text);
  return std::move(*text);
}

auto qualified_name(std::string_view raw, std::string_view demangled, bool keep_clone)
    -> std::optional<std::string_view>
{
  if(raw.starts_with("_ZT") or raw.starts_with("_ZG"))
  {
    return std::nullopt;
  }
  auto       text   = demangled;
  auto const stable = trailing_clone_start(text);
  if(stable != text.size())
  {
    if(not keep_clone)
    {
      return std::nullopt;
    }
    text = text.substr(0, stable);
  }

  auto end     = text.size();
  bool changed = true;
  while(changed)
  {
    changed = false;
    for(auto const qualifier : qualifiers)
    {
      if(text.substr(0, end).ends_with(qualifier))
      {
        end -= qualifier.size();
        changed = true;
      }
    }
  }
  if(end == 0)
  {
    return std::nullopt;
  }

  auto name_end = end;
  if(text[end - 1] == ')')
  {
    int  depth = 0;
    auto at    = static_cast<std::ptrdiff_t>(end) - 1;
    for(; at >= 0; --at)
    {
      if(text[static_cast<std::size_t>(at)] == ')')
      {
        ++depth;
      }
      else if(text[static_cast<std::size_t>(at)] == '(')
      {
        --depth;
        if(depth == 0)
        {
          break;
        }
      }
    }
    if(at <= 0)
    {
      return std::nullopt;
    }
    name_end = static_cast<std::size_t>(at);
    if(text[name_end - 1] == ')' and not text.substr(0, name_end).ends_with("operator()"))
    {
      return std::nullopt;
    }
  }

  int         depth = 0;
  std::size_t start = 0;
  std::size_t at    = 0;
  while(at < name_end)
  {
    auto const c = text[at];
    if(text.substr(at).starts_with("operator")
       and (at == 0 or text[at - 1] == ' ' or text[at - 1] == ':')
       and depth == 0)
    {
      auto const after = at + 8;
      if(text.substr(after).starts_with("\"\""))
      {
        at = after + 2;
        if(at < name_end and text[at] == ' ')
        {
          ++at;
        }
        while(at < name_end and is_identifier_char(text[at]))
        {
          ++at;
        }
        continue;
      }
      if(after < name_end and text[after] == ' ')
      {
        break;
      }
      at = after;
      for(auto const spelling : operator_spellings)
      {
        if(text.substr(after).starts_with(spelling))
        {
          at = after + spelling.size();
          break;
        }
      }
      if(text.substr(at).starts_with(" <"))
      {
        ++at;
      }
      continue;
    }
    if(c == '<' or c == '(' or c == '[' or c == '{')
    {
      ++depth;
    }
    else if(c == '>' or c == ')' or c == ']' or c == '}')
    {
      --depth;
    }
    else if(c == ' ' and depth == 0)
    {
      start = at + 1;
    }
    ++at;
  }
  return text.substr(start, name_end - start);
}

void demangle_symbols(std::vector<symbol>& symbols, std::size_t budget)
{
  std::size_t total = 0;
  for(auto& sym : symbols)
  {
    if(not sym.name.starts_with("_Z"))
    {
      continue;
    }
    if(total >= budget)
    {
      return;
    }
    sym.demangled = demangle(sym.name);
    total += sym.demangled.size();
  }
}
}

auto demangle(std::string_view raw) -> std::string
{
  return detail::demangle(raw);
}
}
