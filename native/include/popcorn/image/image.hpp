#pragma once

#include <popcorn/arch/arch.hpp>
#include <popcorn/core/types.hpp>
#include <popcorn/export.hpp>

#include <reflex/enum.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace popcorn::image
{
/** @brief Loadable part of an image, an ELF PT_LOAD segment or a block of a bin or HEX file. */
struct segment
{
  /** @brief Name for messages: ELF segment index or section name, file name for bin or HEX. */
  std::string name{};
  /** @brief Guest address of the first byte, the ELF load address. */
  address start{};
  /** @brief Bytes to load. */
  std::vector<std::byte> bytes{};
  /** @brief Size in guest memory, at least the byte count, the rest zero-filled. */
  std::uint32_t memory_size{};
  /** @brief Whether the segment holds code. */
  bool executable{};
  /** @brief Whether the guest may write the segment. */
  bool writable{};

  /** @brief Member-wise equality. */
  friend auto operator==(segment const&, segment const&) -> bool = default;
};

/** @brief Form of the name a symbol is looked up by, in the order lookup tries them. */
enum class lookup_tier
{
  /** @brief The exact ELF name, `symbol::name`. */
  exact,
  /** @brief The demangled text, `symbol::demangled`. */
  demangled,
  /** @brief The scope and name without parameters, `app::counter::bump`. */
  qualified,
};

/** @brief Kind of a symbol. */
enum class[[= reflex::derive{reflex::Format}]] symbol_kind
{
  function,
  object,
  other,
};

/** @brief Symbol of the image. */
struct symbol
{
  /** @brief Name. */
  std::string name{};
  /** @brief Value, the address, with the Arm Thumb bit cleared for a function. */
  address value{};
  /** @brief Size in bytes, 0 when unknown. */
  std::uint32_t size{};
  /** @brief Kind. */
  symbol_kind kind{symbol_kind::other};
  /** @brief Whether the symbol has global binding. lookup() prefers the global one of several
   * symbols sharing a name. */
  bool global{};
  /** @brief The C++ name with its parameters, `app::counter::bump(unsigned long)`, without the
   * `.lto_priv.N` and `.localalias` suffixes of the link and with any other clone suffix as
   * ` [clone .isra.0]`. Empty when `name` is not a mangled C++ name, when the demangler refuses it,
   * when the name has more than 4096 bytes, and for the symbols past the first 16 MiB of demangled
   * text of an image, in symbol table order. Such a symbol is found by its raw name only and
   * display_name() returns `name`. A hand-built image sets the field itself. */
  std::string demangled{};

  /** @brief The text to show for the symbol: `demangled`, or `name` when it is empty. */
  [[nodiscard]] auto display_name() const noexcept -> std::string const&
  {
    return demangled.empty() ? name : demangled;
  }

  /** @brief Member-wise equality. */
  friend auto operator==(symbol const&, symbol const&) -> bool = default;
};

/** @brief Row of a line table: the source position of the instructions from its address up to
 * the next row's address. An end-of-sequence row has line 0: it ends the previous sequence at its
 * address and covers no instruction itself. */
struct line_row
{
  /** @brief First address the row covers. */
  address addr{};
  /** @brief Index of the source file in `image::files`. */
  std::uint32_t file{};
  /** @brief Source line, 0 for code with no line. */
  std::uint32_t line{};
  /** @brief Whether the row starts a statement, the DWARF is_stmt flag. Rows without it are kept
   * too, they carry the line of inlined and scheduled code. */
  bool is_stmt{};

  /** @brief Member-wise equality. */
  friend auto operator==(line_row const&, line_row const&) -> bool = default;
};

/** @brief Function of the debug information with contiguous code, and where its source declares
 * it. */
struct debug_function
{
  /** @brief First address of its code, DW_AT_low_pc with the Arm Thumb bit cleared. */
  address low{};
  /** @brief Address past its code, DW_AT_high_pc with the Arm Thumb bit cleared. */
  address high{};
  /** @brief Index of the declaring source file in `image::files`, DW_AT_decl_file. */
  std::uint32_t file{};
  /** @brief Declaration line, DW_AT_decl_line, never 0. */
  std::uint32_t line{};

  /** @brief Member-wise equality. */
  friend auto operator==(debug_function const&, debug_function const&) -> bool = default;
};

/**
 * @brief Firmware image: segments to load, symbols, line table, entry and calling convention.
 *        Plain data, built by load_elf() and the other file loaders, or by the object linker. The
 * machine checks the segments against the description's regions when loading it.
 */
struct POPCORN_API image
{
  /** @brief Loadable segments, in address order. */
  std::vector<segment> segments{};
  /** @brief Symbols, in address order. */
  std::vector<symbol> symbols{};
  /** @brief Source file paths the line table indexes: the name, prefixed while relative by its
   * directory then by the compilation directory, lexically normalized with `/` separators. */
  std::vector<std::string> files{};
  /** @brief Line table, all rows, ordered by address. Empty without debug information. */
  std::vector<line_row> lines{};
  /** @brief Functions of the debug information, a DW_TAG_subprogram with DW_AT_low_pc,
   * DW_AT_high_pc and a declaration each, sorted by low, high, file then line. Empty without
   * debug information or when its DIEs cannot be read. A declaration file no row uses comes after
   * the rows' files in `files`. */
  std::vector<debug_function> functions{};
  /** @brief Entry point from the file header, empty when the file has none. */
  std::optional<address> entry{};
  /** @brief Floating-point calling convention: soft unless the ELF header flags set
   * EF_ARM_ABI_FLOAT_HARD, then hard_double for AAPCS-VFP whatever the FPU precision, or soft
   * when `.ARM.attributes` sets Tag_ABI_VFP_args to the base AAPCS. */
  arch::float_abi abi{arch::float_abi::soft};
  /** @brief SHA-256 of the loadable content, lower-case hex, what a saved snapshot checks. */
  std::string digest{};
  /** @brief ELF `e_machine` of the file the image was loaded from, 0 for an image that is not
   * an ELF. Selects the code analysis of coverage reports, see arch::find_code_analysis. */
  std::uint16_t elf_machine{};

  /**
   * @brief Looks a symbol up by name: tries the exact name, then the demangled text, then the
   *        qualified name without parameters, see find().
   * @param name ELF name, demangled text or qualified name.
   * @return The symbol.
   * @throws symbol_error when no symbol matches, with the closest names, or when several do, with
   * every match, `ambiguous()` true.
   */
  [[nodiscard]] auto lookup(std::string_view name) const -> symbol const&;

  /**
   * @brief Looks a symbol up by one form of its name.
   * @param name Name to match.
   * @param tier Form of the name: the exact ELF name, the demangled text, or the qualified name
   *        without parameters. Of the exact name, one global symbol out of several of that name
   *        is the match. Of the other two, symbols at one address with one demangled text, such
   *        as the `C1` and `C2` constructors, are one match and the global one, then the smaller
   *        raw name, represents them.
   * @return The symbol, null when none matches.
   * @throws symbol_error with `ambiguous()` true when several symbols match, naming each by its
   * demangled text when unique among them, else its raw name, else the raw name with its address
   * as `name@0x08000040`.
   */
  [[nodiscard]] auto find(std::string_view name, lookup_tier tier) const -> symbol const*;

  /**
   * @brief Locates an address: the function or object containing it, and the line of the row
   *        with the greatest address not above @p addr, as addr2line does.
   * @param addr Guest address.
   * @return The location, symbol and file empty when unknown. The symbol is the demangled text of
   * a C++ symbol. Its views point into this image.
   */
  [[nodiscard]] auto locate(address addr) const -> location;

  /** @brief Member-wise equality. */
  friend auto operator==(image const&, image const&) -> bool = default;
};

/**
 * @brief Loads an ELF32 file: PT_LOAD segments, symbols, line table, entry, calling convention
 *        and digest.
 * @param file Path of the ELF.
 * @return The image.
 * @throws image_error when the file is not a loadable ELF32 for a supported machine.
 */
POPCORN_API auto load_elf(std::filesystem::path const& file) -> image;

/**
 * @brief The C++ name of a mangled symbol name, as symbol::demangled holds it.
 * @param raw A symbol name, with its clone suffixes.
 * @return The name with its parameters. A suffix the demangler rejects, as on a data symbol, is cut
 *         before demangling and shows as ` [clone .x]`. The `.lto_priv.N` and `.localalias` groups
 *         are removed. Empty unless @p raw starts `_Z`, has at most 4096 bytes and demangles.
 */
POPCORN_API auto demangle(std::string_view raw) -> std::string;

/** @brief One distinct macro definition and the compile units whose program ends with it. */
struct macro_entry
{
  /** @brief The name, without parameters. */
  std::string name{};
  /** @brief The text after the name: `(a, b) body` for a function-like macro, the body after one
   * space for an object-like one, empty for `#define X`. */
  std::string text{};
  /** @brief Whether the name is directly followed by `(` in the definition. */
  bool function_like{};
  /** @brief Indexes into macro_index::units, ascending, of the units that end with it. */
  std::vector<std::uint32_t> units{};

  /** @brief Member-wise equality. */
  friend auto operator==(macro_entry const&, macro_entry const&) -> bool = default;
};

/** @brief The macros of one file, deduplicated across its compile units. */
struct macro_index
{
  /** @brief DW_AT_name of each compile unit with macros, in .debug_info order. */
  std::vector<std::string> units{};
  /** @brief Distinct (name, text, function_like) entries, sorted by name, text, then
   * function_like. */
  std::vector<macro_entry> entries{};
  /** @brief Imports of offset 0 skipped as left by a linker that discarded their target, see
   * read_macros(). The macros of those targets are missing from entries. */
  std::uint64_t discarded_imports{};

  /** @brief Member-wise equality. */
  friend auto operator==(macro_index const&, macro_index const&) -> bool = default;
};

/**
 * @brief Reads the `.debug_macro` section of an ELF32 file, DWARF 5 or GNU version 4: the
 *        definitions in effect at the end of each compile unit's macro program, merged into
 *        distinct entries. Not part of image: macros do not belong to the loaded content.
 * @param file Path of the ELF.
 * @return The index, empty when the file has no `.debug_macro` or no DWARF. When offset 0
 *         holds a compile unit's own macro unit, an import of offset 0 is skipped and counted
 *         in macro_index::discarded_imports: GNU ld writes 0 for an import whose target section
 *         it discarded, and GCC never imports a compile unit's own macro unit. When no compile
 *         unit's macros start at 0, an import of 0 runs.
 * @throws image_error when the file is not an ELF32 or its DWARF or macro program is malformed,
 *         holds an import cycle, more than 64 nested imports, more than 2^24 operations for one
 *         compile unit or 2^26 for the file, or an operation of a supplementary file.
 */
POPCORN_API auto read_macros(std::filesystem::path const& file) -> macro_index;
}
