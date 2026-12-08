#pragma once

#include <popcorn/image/image.hpp>

#include <cstddef>
#include <optional>
#include <string_view>
#include <vector>

namespace popcorn::image::detail
{
/** @brief Longest mangled name demangle() takes, in bytes. */
inline constexpr std::size_t max_mangled_bytes = 4096;

/** @brief Bytes of demangled text one image holds before later symbols keep `demangled` empty. */
inline constexpr std::size_t demangled_budget = std::size_t{16} << 20;

/**
 * @brief The text of popcorn::image::demangle() with the name length cap as a parameter.
 * @param raw A symbol name.
 * @param max_bytes Longest @p raw to demangle.
 * @return The demangled text, empty for a name longer than @p max_bytes.
 */
[[nodiscard]] auto demangle(std::string_view raw, std::size_t max_bytes = max_mangled_bytes)
    -> std::string;

/**
 * @brief The qualified name of a demangled symbol: its scope and name, without parameters, return
 *        type, qualifiers and clone suffixes. A template keeps its arguments and an ABI tag stays.
 * @param raw The mangled name. A vtable, typeinfo, thunk, guard variable or TLS wrapper
 *        (`_ZT`, `_ZG`) has none.
 * @param demangled The text of demangle() for @p raw.
 * @param keep_clone Strip the trailing ` [clone .x]` groups instead of refusing a clone.
 * @return A view into @p demangled, empty when the symbol has no qualified name: a clone and not
 *         @p keep_clone, a special name, or a function returning a function pointer.
 */
[[nodiscard]] auto
    qualified_name(std::string_view raw, std::string_view demangled, bool keep_clone = false)
        -> std::optional<std::string_view>;

/**
 * @brief Sets `demangled` of every symbol of @p symbols whose name starts `_Z`, in vector order.
 * @param symbols Symbols to complete.
 * @param budget Before each symbol, when the demangled texts set so far total at least this many
 *        bytes, that symbol and the later ones keep `demangled` empty. The symbol that crosses the
 *        budget keeps its text.
 */
void demangle_symbols(std::vector<symbol>& symbols, std::size_t budget = demangled_budget);
}
