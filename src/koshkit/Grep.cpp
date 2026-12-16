/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the grep utility. It gathers patterns from operands,
 * -e values, and -f files, compiles each as a basic, extended, or fixed
 * pattern, and prints, counts, or lists the selected lines. A literal
 * prefilter and a segment matcher avoid the system regex engine when possible.
 */

#include "../CLI.hpp"
#include "../CLIColors.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../base/StaticStringMap.hpp"
#include "../util/Utils.hpp"

#include <ctype.h>

KOSHKIT_UTIL_DECL(
    "[-aEFHLiovwrnhcqslxzZ] [-A count] [-B count] [-C count] [-m count] "
    "[--color[=when]] [--include=glob] [--exclude=glob] [--one-file-system] "
    "[-e pattern] [-f file] [pattern] [file ...]",
    "The grep utility can print the lines of each file that match a pattern.");

FLAG(GREP_EXTENDED,
     Bool,
     'E',
     "extended-regexp",
     "Read patterns as extended regular expressions.");
FLAG(GREP_FIXED, Bool, 'F', "fixed-strings", "Read patterns as fixed strings.");
FLAG(GREP_TEXT, Bool, 'a', "text", "Read a file with NUL bytes as text.");
FLAG(GREP_EXPRESSION,
     ManyStrings,
     'e',
     "regexp",
     "Add a pattern. Newlines separate patterns.");
FLAG(GREP_PATTERN_FILE,
     ManyStrings,
     'f',
     "file",
     "Read patterns from a file, one per line.");
FLAG(GREP_COUNT, Bool, 'c', "count", "Print the count of selected lines.");
FLAG(GREP_LIST,
     Bool,
     'l',
     "files-with-matches",
     "Print the filename of each file containing a selected line.");
FLAG(GREP_QUIET,
     Bool,
     'q',
     "quiet",
     "Print nothing and stop at the first selected line.");
FLAG(GREP_NO_MESSAGES,
     Bool,
     's',
     "no-messages",
     "Suppress messages about unreadable files.");
FLAG(GREP_LINE_REGEXP,
     Bool,
     'x',
     "line-regexp",
     "Select only lines that match entirely.");
FLAG(GREP_IGNORE_CASE, Bool, 'i', "", "Match without regard to letter case.");
FLAG(GREP_INVERT, Bool, 'v', "", "Print the lines that do not match.");
FLAG(GREP_RECURSIVE, Bool, 'r', "recursive", "Search directories recursively.");
FLAG(GREP_ONE_FILE_SYSTEM,
     Bool,
     '\0',
     "one-file-system",
     "Do not descend into directories on other file systems with -r.");
FLAG(GREP_LINE_NUMBER,
     Bool,
     'n',
     "line-number",
     "Prefix matching lines with numbers.");
FLAG(
    GREP_NO_FILENAME, Bool, 'h', "no-filename", "Suppress file-name prefixes.");
FLAG(GREP_INCLUDE,
     ManyStrings,
     '\0',
     "include",
     "Search only files whose name matches this glob under -r.");
FLAG(GREP_EXCLUDE,
     ManyStrings,
     '\0',
     "exclude",
     "Skip files whose name matches this glob under -r.");
FLAG(GREP_ONLY_MATCHING,
     Bool,
     'o',
     "only-matching",
     "Print each matched part of a line on its own line.");
FLAG(GREP_WORD,
     Bool,
     'w',
     "word-regexp",
     "Select only matches bounded by non-word characters.");
FLAG(GREP_AFTER_CONTEXT,
     String,
     'A',
     "after-context",
     "Print this count of lines after each selected line.");
FLAG(GREP_BEFORE_CONTEXT,
     String,
     'B',
     "before-context",
     "Print this count of lines before each selected line.");
FLAG(GREP_CONTEXT,
     String,
     'C',
     "context",
     "Print this count of lines around each selected line.");
FLAG(GREP_WITH_FILENAME,
     Bool,
     'H',
     "with-filename",
     "Prefix every matching line with its filename.");
FLAG(GREP_LIST_MISSING,
     Bool,
     'L',
     "files-without-match",
     "Print the filename of each input with no selected line.");
FLAG(GREP_NULL_DATA,
     Bool,
     'z',
     "null-data",
     "End input and output lines with a NUL byte instead of a newline.");
FLAG(GREP_NULL,
     Bool,
     'Z',
     "null",
     "Print a NUL byte after each filename instead of a separator.");
FLAG(GREP_MAX_COUNT,
     String,
     'm',
     "max-count",
     "Stop selecting lines of an input after this count.");
FLAG_OPTIONAL(GREP_COLOR,
              '\0',
              "color",
              "Color matches, filenames, numbers, and separators; the default "
              "is auto.",
              koshka::koshkit::is_koshkit_color_when,
              "auto|always|never");

REGISTER_KOSHKIT_UTIL_FLAGS(Grep,
                            {.should_allow_options_after_operands = true});

namespace koshka::koshkit {

enum class grep_recursion_mode : u8
{
  Files,
  Recursive,
};

enum class grep_repeated_class : u8
{
  None       = 0,
  Alpha      = 1,
  Digit      = 2,
  Alnum      = 3,
  Space      = 4,
  AlphaSpace = 5,
  DigitSpace = 6,
  AlnumSpace = 7,
};

static constexpr static_string_entry<grep_repeated_class>
    GREP_REPEATED_CLASS_ENTRIES[] = {
        {SSK("[[:alpha:]]*"),  grep_repeated_class::Alpha     },
        {SSK("[[:digit:]]*"),  grep_repeated_class::Digit     },
        {SSK("[[:alnum:]]*"),  grep_repeated_class::Alnum     },
        {SSK("[[:alpha:] ]*"), grep_repeated_class::AlphaSpace},
        {SSK("[[:digit:] ]*"), grep_repeated_class::DigitSpace},
        {SSK("[[:alnum:] ]*"), grep_repeated_class::AlnumSpace},
};
static constexpr StaticStringMap GREP_REPEATED_CLASSES{
    GREP_REPEATED_CLASS_ENTRIES};

constexpr usize GREP_UNKNOWN_BATCH_COUNT = 512;
constexpr usize GREP_READ_BYTE_COUNT     = 256 * 1024;

static pure fn
is_literal_search_pattern(StringView pattern) wontthrow -> bool
{
  for (usize index = 0; index < pattern.length; index++) {
    switch (pattern[index]) {
    case '.':
    case '^':
    case '$':
    case '*':
    case '+':
    case '?':
    case '(':
    case ')':
    case '[':
    case ']':
    case '{':
    case '}':
    case '|':
    case '\\': return false;
    default:   break;
    }
  }

  return true;
}

static fn
is_grep_file_selected(
    StringView                                name,
    const ArrayList<utils::DecodedShellWord> &excludes,
    const ArrayList<utils::DecodedShellWord> &includes) throws -> bool
{
  for (let const &decoded : excludes) {
    if (utils::glob_matches(decoded.text.view(), name, decoded.glob_active, 0))
      return false;
  }

  if (includes.is_empty()) return true;

  for (let const &decoded : includes) {
    if (utils::glob_matches(decoded.text.view(), name, decoded.glob_active, 0))
      return true;
  }

  return false;
}

static pure fn
is_basic_regex_special(char character) wontthrow -> bool
{
  switch (character) {
  case '\\':
  case '.':
  case '[':
  case '*':
  case '^':
  case '$':  return true;
  default:   return false;
  }
}

static pure fn
is_ascii_pattern(StringView pattern) wontthrow -> bool
{
  for (usize index = 0; index < pattern.length; index++)
    if (static_cast<unsigned char>(pattern[index]) > 0x7f) return false;

  return true;
}

static pure fn
is_ascii_line(StringView line) wontthrow -> bool
{
  constexpr u64 HIGH_BITS = 0x8080808080808080ULL;
  usize         index     = 0;

  for (; index + sizeof(u64) <= line.length; index += sizeof(u64)) {
    u64 word = 0;

    memcpy(&word, line.data + index, sizeof(word));
    if ((word & HIGH_BITS) != 0) return false;
  }

  for (; index < line.length; index++)
    if (static_cast<unsigned char>(line[index]) > 0x7f) return false;

  return true;
}

static fn
find_required_regex_literal(StringView pattern, bool is_extended) wontthrow
    -> StringView
{
  if (!is_ascii_pattern(pattern) || pattern.find_character('\0').has_value() ||
      pattern.find_character('\n').has_value() ||
      pattern.find_substring("\\|").has_value() ||
      (is_extended && pattern.find_character('|').has_value()))
  {
    return {};
  }

  let   required_literal = StringView{};
  usize run_start        = 0;
  usize run_length       = 0;

  let const do_close_run = [&]() wontthrow -> void {
    if (run_length > required_literal.length)
      required_literal = pattern.substring_of_length(run_start, run_length);
    run_length = 0;
  };

  usize index = 0;

  /* e.g. pattern = "ab*cdef", basic regex
       index 0-1: run "ab", run_length 2
       index 2 '*': run_length 1, run "a" closes, required = "a"
       index 3-6: run "cdef", run_length 4
       end: run "cdef" closes, 4 > 1, required = "cdef"
     returns "cdef" */
  while (index < pattern.length) {
    let const character = pattern[index];

    if (character == '[' ||
        (is_extended && (character == '(' || character == ')')))
    {
      break;
    }

    if (is_extended && character == '{') {
      if (run_length != 0) run_length--;
      do_close_run();

      let const interval_end = pattern.substring(index + 1).find_character('}');

      index =
          interval_end.has_value() ? index + *interval_end + 2 : pattern.length;
      continue;
    }

    if (character == '\\') {
      if (index + 1 == pattern.length) break;

      let const escaped = pattern[index + 1];

      if (escaped == '(' || escaped == ')') {
        break;
      }

      if (escaped == '{' || escaped == '?' || escaped == '+') {
        if (run_length != 0) run_length--;
      }

      do_close_run();
      if (escaped == '{') {
        let const interval_end = pattern.find_substring("\\}", index + 2);

        index = interval_end.has_value() ? *interval_end + 2 : pattern.length;
        continue;
      }

      index += 2;
      continue;
    }

    switch (character) {
    case '+':
    case '?':
      if (is_extended) {
        if (run_length != 0) run_length--;
        do_close_run();
        break;
      }

      if (run_length == 0) run_start = index;
      run_length++;
      break;

    case '*':
      if (run_length != 0) run_length--;
      do_close_run();
      break;

    case '.':
    case '^':
    case '$': do_close_run(); break;

    default:
      if (run_length == 0) run_start = index;
      run_length++;
      break;
    }

    index++;
  }

  do_close_run();

  return required_literal;
}

/* memory: Path::read_directory_typed() and child_paths allocate in allocator,
           the eval scratch arena, once per directory. storage holds one Path
           per regular file. the arena frees all of them in bulk when it is
           released.
   time:   one directory read and one sort of its n entries, O(n log n), per
           directory. stat runs once per Unknown entry, in waves of
           GREP_UNKNOWN_BATCH_COUNT. recursion depth equals the tree depth. */
static fn
collect_recursive_sources(const ExecContext                        &ec,
                          EvalContext                              &cxt,
                          const Path                               &path,
                          Path::EntryKind                           path_kind,
                          Allocator                                 allocator,
                          const ArrayList<utils::DecodedShellWord> &excludes,
                          const ArrayList<utils::DecodedShellWord> &includes,
                          ArrayList<Path>                          &storage,
                          i32                                      &status,
                          bool       should_report_errors,
                          const u64 *operand_device_id = nullptr) throws
    -> void
{
  let const       is_one_file_system = FLAG_GREP_ONE_FILE_SYSTEM.is_enabled();
  os::file_status file_status{};
  bool            has_file_status = false;

  if (path_kind == Path::EntryKind::Unknown) {
    if (!os::stat_path(path.view(), file_status)) {
      if (should_report_errors) {
        KOSHKIT_REPORT_PATH_ERROR("read", path.text());
      }

      status = 2;

      return;
    }

    has_file_status = true;

    switch (os::file_type_letter(file_status.mode)) {
    case 'd': path_kind = Path::EntryKind::Directory; break;

    case '-': path_kind = Path::EntryKind::Regular; break;

    default: path_kind = Path::EntryKind::Other; break;
    }
  }

  if (path_kind != Path::EntryKind::Directory) {
    if (path_kind == Path::EntryKind::Regular &&
        is_grep_file_selected(path.filename(), excludes, includes))
    {
      storage.push(path.clone());
    }

    return;
  }

  u64 current_device_id = 0;

  if (is_one_file_system) {
    if (!has_file_status)
      has_file_status = os::stat_path(path.view(), file_status);

    if (has_file_status) {
      if (operand_device_id != nullptr &&
          file_status.device_id != *operand_device_id)
      {
        return;
      }

      current_device_id = file_status.device_id;
      if (operand_device_id == nullptr) operand_device_id = &current_device_id;
    }
  }

  let children = Path::read_directory_typed(path, allocator);

  if (!children.has_value()) {
    if (should_report_errors) {
      KOSHKIT_REPORT_PATH_ERROR("read", path.text());
    }

    status = 2;

    return;
  }

  /* at this point: path_kind is Directory, and children holds the entries
     read from path. */
  children->sort(
      [](const Path::DirectoryChild &left, const Path::DirectoryChild &right) {
        return left.name.view() < right.name.view();
      });

  if (os::INTERRUPT_REQUESTED) return;

  let child_paths = ArrayList<Path>{allocator};

  child_paths.reserve(children->count());

  usize unknown_count = 0;

  for (let const &child : *children) {
    let child_path = path.clone();

    child_path.append(child.name.view());
    child_paths.push(steal(child_path));
    if (child.kind == Path::EntryKind::Unknown) unknown_count++;
  }

  if (unknown_count != 0) {
    let       unknown_statuses = ArrayList<os::file_status>{allocator};
    let       unknown_indices  = ArrayList<usize>{allocator};
    let       results          = ArrayList<os::batch_result>{allocator};
    let       batch            = os::Batch{allocator};
    let const wave_count       = unknown_count < GREP_UNKNOWN_BATCH_COUNT
                                     ? unknown_count
                                     : GREP_UNKNOWN_BATCH_COUNT;

    unknown_statuses.reserve(wave_count);
    unknown_indices.reserve(wave_count);
    results.reserve(wave_count);
    batch.reserve(wave_count);

    let const do_flush_unknown = [&]() throws -> void {
      if (unknown_indices.is_empty()) return;

      batch.clear();

      for (usize index = 0; index < unknown_indices.count(); index++)
        batch.add(os::BatchOperation::lstat(child_paths[unknown_indices[index]],
                                            unknown_statuses[index]));

      batch.execute(results, os::batch_deduplication::Disabled);

      for (usize index = 0; index < unknown_indices.count(); index++) {
        let &kind = (*children)[unknown_indices[index]].kind;

        if (results[index].error_number != 0) {
          kind = Path::EntryKind::Other;
          if (should_report_errors) {
            os::set_last_system_error(results[index].error_number);
            KOSHKIT_REPORT_PATH_ERROR(
                "read", child_paths[unknown_indices[index]].text());
          }

          status = 2;
          continue;
        }

        switch (os::file_type_letter(unknown_statuses[index].mode)) {
        case 'd': kind = Path::EntryKind::Directory; break;

        case '-': kind = Path::EntryKind::Regular; break;

        default: kind = Path::EntryKind::Other; break;
        }
      }

      unknown_statuses.clear();
      unknown_indices.clear();
    };

    for (usize index = 0; index < children->count(); index++) {
      if ((*children)[index].kind != Path::EntryKind::Unknown) continue;

      unknown_statuses.push({});
      unknown_indices.push(index);
      if (unknown_indices.count() == GREP_UNKNOWN_BATCH_COUNT)
        do_flush_unknown();
    }

    do_flush_unknown();
  }

  for (usize index = 0; index < children->count(); index++) {
    if (os::INTERRUPT_REQUESTED) return;

    let const kind = (*children)[index].kind;

    if (kind == Path::EntryKind::Directory)
      collect_recursive_sources(ec, cxt, child_paths[index], kind, allocator,
                                excludes, includes, storage, status,
                                should_report_errors, operand_device_id);
    else if (kind == Path::EntryKind::Regular &&
             is_grep_file_selected(child_paths[index].filename(), excludes,
                                   includes))
    {
      storage.push(steal(child_paths[index]));
    }
  }
}

struct grep_fast_segment
{
  u32  start{0};
  u32  length{0};
  bool has_wildcard{false};
};

enum class grep_output_mode : u8
{
  Lines,
  Count,
  List,
  Quiet,
};

/* returns the length of the interval expression at the start of text, or 0
   when text does not begin with a valid {n}, {n,}, {,m}, or {n,m}. */
static fn
get_interval_length(StringView text) wontthrow -> usize
{
  usize index       = 1;
  usize digit_count = 0;
  bool  has_comma   = false;

  if (text.length == 0 || text[0] != '{') {
    return 0;
  }

  for (; index < text.length; index++) {
    let const character = text[index];

    if (character >= '0' && character <= '9') {
      digit_count++;
    } else if (character == ',' && !has_comma) {
      has_comma = true;
    } else {
      break;
    }
  }

  if (index >= text.length || text[index] != '}') {
    return 0;
  }

  if (digit_count == 0 && !has_comma) {
    return 0;
  }

  return index + 1;
}

/* e.g. pattern = "*a|{1}b|c{1", extended: the repetition operators that begin
   an expression apply to nothing and are dropped, and a brace that does not
   open a valid interval is literal. the result is "a|b|c\{1". */
static fn
append_extended_pattern(String &output, StringView pattern) throws
    -> void
{
  bool is_at_start = true;
  /* the output length before an unescaped ^ that the last token emitted. a
     repetition of ^ that allows zero matches drops the anchor, and one that
     needs a match keeps it. */
  let caret_start = Maybe<usize>{};

  for (usize index = 0; index < pattern.length;) {
    let const character   = pattern[index];
    let const after_caret = caret_start;

    caret_start = None;

    if (character == '^') {
      caret_start = output.length();
      output += character;
      index++;
      is_at_start = false;
    } else if (character == '\\' && index + 1 < pattern.length) {
      output += character;
      output += pattern[index + 1];
      index += 2;
      is_at_start = false;
    } else if (character == '[') {
      usize end = index + 1;

      if (end < pattern.length && pattern[end] == '^') {
        end++;
      }

      if (end < pattern.length && pattern[end] == ']') {
        end++;
      }

      while (end < pattern.length && pattern[end] != ']') {
        if (pattern[end] == '[' && end + 1 < pattern.length &&
            (pattern[end + 1] == ':' || pattern[end + 1] == '.' ||
             pattern[end + 1] == '='))
        {
          let terminator = end + 2;

          while (terminator + 1 < pattern.length &&
                 !(pattern[terminator] == pattern[end + 1] &&
                   pattern[terminator + 1] == ']'))
          {
            terminator++;
          }

          end = terminator + 2;

          continue;
        }

        end++;
      }

      if (end < pattern.length) end++;
      if (end > pattern.length) end = pattern.length;

      output += pattern.substring_of_length(index, end - index);
      index       = end;
      is_at_start = false;
    } else if (character == '(' || character == '|') {
      output += character;
      index++;
      is_at_start = true;
    } else if (character == '*' || character == '+' || character == '?') {
      /* a quantifier after ^ applies to the anchor, so the next one does
         too, as in ^**abc. */
      if (after_caret.has_value()) {
        if (character != '+') output.truncate(*after_caret);
        caret_start = after_caret;
      } else if (!is_at_start) {
        output += character;
      }
      index++;
    } else if (character == '{') {
      let const interval_length = get_interval_length(pattern.substring(index));

      if (interval_length == 0) {
        output += "\\{";
        index++;
        is_at_start = false;
      } else {
        if (after_caret.has_value()) {
          if (index + 1 < pattern.length &&
              (pattern[index + 1] == '0' || pattern[index + 1] == ','))
          {
            output.truncate(*after_caret);
          }
          caret_start = after_caret;
        } else if (!is_at_start) {
          output += pattern.substring_of_length(index, interval_length);
        }
        index += interval_length;
      }
    } else {
      output += character;
      index++;
      is_at_start = false;
    }
  }
}

struct grep_context_line
{
  String text;
  usize  number{0};
};

struct grep_options
{
  StringView          pattern;
  grep_recursion_mode recursion_mode{grep_recursion_mode::Files};
  grep_output_mode    output_mode{grep_output_mode::Lines};
  bool                should_ignore_case{false};
  bool                should_invert{false};
  bool                should_print_line_numbers{false};
  bool                should_suppress_names{false};
  bool                should_force_names{false};
  bool                should_list_missing{false};
  bool                has_max_count{false};
  u64                 max_count{0};
  bool                should_match_word{false};
  bool                should_print_only_matching{false};
  bool                has_context{false};
  usize               after_context_count{0};
  usize               before_context_count{0};
  bool                should_suppress_messages{false};
  bool                is_utf8{false};
  bool                is_extended{false};
  bool                is_fixed{false};
  bool                is_whole_line{false};
  bool                should_read_binary_as_text{false};
  bool                should_color{false};
  bool                should_highlight{false};
  bool                should_end_names_with_nul{false};
  char                line_terminator{'\n'};
};

static fn
default_grep_sgr(colors::color style) wontthrow -> StringView
{
  let const soft_style =
      colors::color_to_sv(style, colors::color_variant::Soft);

  return soft_style.substring_of_length(2, soft_style.length - 3);
}

struct grep_palette
{
  StringView selected_match{default_grep_sgr(colors::color::BoldRed)};
  StringView selected_line{};
  StringView context_line{};
  StringView file_name{default_grep_sgr(colors::color::Magenta)};
  StringView line_number{default_grep_sgr(colors::color::Green)};
  StringView separator{default_grep_sgr(colors::color::Cyan)};
  bool       is_reversed{false};
};

enum class grep_color_capability : u8
{
  SelectedMatch,
  MatchBoth,
  SelectedLine,
  ContextLine,
  FileName,
  LineNumber,
  Separator,
  Reverse,
};

static constexpr static_string_entry<grep_color_capability>
    GREP_COLOR_CAPABILITY_ENTRIES[] = {
        {SSK("ms"), grep_color_capability::SelectedMatch},
        {SSK("mt"), grep_color_capability::MatchBoth    },
        {SSK("sl"), grep_color_capability::SelectedLine },
        {SSK("cx"), grep_color_capability::ContextLine  },
        {SSK("fn"), grep_color_capability::FileName     },
        {SSK("ln"), grep_color_capability::LineNumber   },
        {SSK("se"), grep_color_capability::Separator    },
        {SSK("rv"), grep_color_capability::Reverse      },
};
static constexpr StaticStringMap GREP_COLOR_CAPABILITIES{
    GREP_COLOR_CAPABILITY_ENTRIES};

static fn
apply_grep_color_capability(grep_palette &palette,
                            StringView    name,
                            bool          has_value,
                            StringView    value) wontthrow -> void
{
  let const capability = GREP_COLOR_CAPABILITIES.find(name);

  if (!capability.has_value()) return;

  if (*capability == grep_color_capability::Reverse) {
    palette.is_reversed = true;

    return;
  }

  if (!has_value) return;

  switch (*capability) {
  case grep_color_capability::SelectedMatch:
  case grep_color_capability::MatchBoth:     palette.selected_match = value; break;

  case grep_color_capability::SelectedLine:
    palette.selected_line = value;
    break;

  case grep_color_capability::ContextLine: palette.context_line = value; break;

  case grep_color_capability::FileName: palette.file_name = value; break;

  case grep_color_capability::LineNumber: palette.line_number = value; break;

  case grep_color_capability::Separator: palette.separator = value; break;

  case grep_color_capability::Reverse: break;
  }
}

static fn
parse_grep_colors(grep_palette &palette, StringView specification) wontthrow
    -> void
{
  usize name_start  = 0;
  usize value_start = 0;
  bool  has_value   = false;

  for (usize index = 0;; index++) {
    let const byte = index < specification.length ? specification[index] : '\0';

    if (byte == ':' || byte == '\0') {
      let const name_end = has_value ? value_start - 1 : index;

      apply_grep_color_capability(
          palette,
          specification.substring_of_length(name_start, name_end - name_start),
          has_value,
          has_value ? specification.substring_of_length(value_start,
                                                        index - value_start)
                    : StringView{});
      if (byte == '\0') {
        return;
      }

      name_start = index + 1;
      has_value  = false;
    } else if (byte == '=') {
      if (index == name_start || has_value) {
        return;
      }

      has_value   = true;
      value_start = index + 1;
    } else if (has_value && byte != ';' && (byte < '0' || byte > '9')) {
      return;
    }
  }
}

struct grep_pattern_span
{
  u32  start{0};
  u32  length{0};
  bool is_fixed{false};
};

class GrepMatcher
{
public:
  GrepMatcher(Allocator allocator, const grep_options &options) throws
      : m_options(options), m_folded_pattern(allocator),
        m_fast_bytes(allocator), m_fast_segments(allocator)
  {
    let const pattern = m_options.pattern;

    m_is_ascii_pattern = is_ascii_pattern(pattern);
    m_should_use_literal_search =
        (m_options.is_fixed || is_literal_search_pattern(pattern)) &&
        (!m_options.should_ignore_case || m_is_ascii_pattern);
    prepare_fast_matcher();
    prepare_repeated_class_path();
    prepare_regex_prefix();
    prepare_candidate_literal();

    if (m_should_use_literal_search && m_options.should_ignore_case) {
      m_folded_pattern.assign_lowercase_ascii(pattern);
    }
  }

  fn
  compile_pattern() throws -> bool
  {
    let const is_span_regex_needed =
        (m_options.should_highlight || m_options.should_match_word ||
         m_options.should_print_only_matching) &&
        !m_should_use_literal_search;

    if (!is_span_regex_needed && (m_should_use_literal_search ||
                                  (m_has_fast_matcher && !m_has_utf8_wildcard)))
    {
      return true;
    }

    let const sensitivity = m_options.should_ignore_case
                                ? os::case_sensitivity::Insensitive
                                : os::case_sensitivity::Sensitive;

    if ((!m_has_fast_matcher || is_span_regex_needed) &&
        (!m_options.is_utf8 || m_is_ascii_pattern))
    {
      if (!compile_regex_into(m_regex, sensitivity)) return false;
    }

    if (!m_options.is_utf8) return true;

    let const scope = os::RegexUtf8Scope{true};

    return compile_regex_into(m_utf8_regex, sensitivity);
  }

  pure fn
  get_candidate_literal() const wontthrow -> StringView
  {
    return m_candidate_literal;
  }

  pure fn
  get_pattern() const wontthrow -> StringView
  {
    return m_options.pattern;
  }

  pure fn
  is_literal_hit_sufficient() const wontthrow -> bool
  {
    return m_should_use_literal_search && !m_options.is_whole_line;
  }

  pure fn
  is_utf8_regex_compiled() const wontthrow -> bool
  {
    return m_utf8_regex.has_value();
  }

  fn
  match_regex(StringView value) throws -> bool
  {
    let &selected = m_utf8_regex.has_value() &&
                            (!m_is_ascii_pattern || !is_ascii_line(value))
                        ? *m_utf8_regex
                        : *m_regex;

    if (!m_options.is_whole_line)
      return os::regex_matches(*selected.get(), value);

    let const report = os::execute_regex(
        *selected.get(), os::regex_execution_options{value, heap_allocator()});

    return report.result == os::regex_match_result::Matched &&
           report.spans[0].start == 0 &&
           static_cast<usize>(report.spans[0].end) == value.length;
  }

  fn
  find_span(StringView   value,
            usize        from,
            usize       &out_start,
            usize       &out_end,
            Maybe<usize> maximum_end = None) throws -> bool
  {
    if (m_should_use_literal_search) {
      let const needle = m_options.should_ignore_case
                             ? StringView{m_folded_pattern.view()}
                             : m_options.pattern;

      /* A fixed match has no shorter alternative at the same start. */
      if (maximum_end.has_value()) return false;
      if (from > value.length || needle.length > value.length - from) {
        return false;
      }
      if (needle.is_empty()) {
        out_start = out_end = from;
        return true;
      }

      if (!m_options.should_ignore_case) {
        let const start = value.find_substring(needle, from);

        if (!start.has_value()) return false;

        out_start = *start;
        out_end   = *start + needle.length;

        return true;
      }

      for (usize start = from; start + needle.length <= value.length; start++) {
        usize offset = 0;

        while (offset < needle.length &&
               utils::ascii_to_lower(value[start + offset]) == needle[offset])
        {
          offset++;
        }

        if (offset == needle.length) {
          out_start = start;
          out_end   = start + needle.length;

          return true;
        }
      }

      return false;
    }

    if (m_options.should_match_word && !m_options.is_whole_line) {
      let      &selected = m_utf8_regex.has_value() ? *m_utf8_regex : *m_regex;
      let const span     = os::find_regex_span(*selected.get(), value, from,
                                               maximum_end.value_or(value.length));
      if (!span.has_value()) return false;

      out_start = static_cast<usize>(span->start);
      out_end   = static_cast<usize>(span->end);
      return true;
    }

    let      &selected = m_utf8_regex.has_value() &&
                            (!m_is_ascii_pattern || !is_ascii_line(value))
                             ? *m_utf8_regex
                             : *m_regex;
    let const report   = os::execute_regex(
        *selected.get(),
        os::regex_execution_options{
            value.substring(from), heap_allocator(),
            from == 0 ? os::regex_start_position::Beginning
                        : os::regex_start_position::NotBeginning});

    if (report.result != os::regex_match_result::Matched) return false;

    out_start = from + static_cast<usize>(report.spans[0].start);
    out_end   = from + static_cast<usize>(report.spans[0].end);

    return true;
  }

private:
  fn
  compile_regex_into(Maybe<CompiledRegex> &target,
                     os::case_sensitivity  sensitivity) throws -> bool
  {
    let const pattern  = m_options.pattern;
    let const compiled = m_options.should_match_word && !m_options.is_whole_line
                             ? os::compile_word_regex(pattern, sensitivity,
                                                      m_options.is_extended)
                         : m_options.is_extended
                             ? os::compile_regex(pattern, sensitivity)
                             : os::compile_basic_regex(pattern, sensitivity);

    if (!compiled.has_value()) return false;

    target = CompiledRegex{*compiled};

    return true;
  }

  fn
  close_fast_segment(usize segment_start) throws -> void
  {
    let const length = m_fast_bytes.count() - segment_start;

    if (length == 0) return;

    let has_wildcard = false;

    for (usize index = segment_start; index < m_fast_bytes.count(); index++)
      if (m_fast_bytes[index] == '\0') has_wildcard = true;

    m_fast_segments.push({static_cast<u32>(segment_start),
                          static_cast<u32>(length), has_wildcard});
  }

  fn
  prepare_fast_matcher() throws -> void
  {
    let const pattern = m_options.pattern;

    if (m_should_use_literal_search) return;

    usize body_start = 0;
    usize body_end   = pattern.length;

    if (body_end != 0 && pattern[0] == '^') {
      m_is_fast_start_anchored = true;
      body_start               = 1;
    }

    if (body_end > body_start && pattern[body_end - 1] == '$') {
      m_is_fast_end_anchored = true;
      body_end--;
    }

    let   has_any_gap         = false;
    let   has_leading_gap     = false;
    let   has_trailing_gap    = false;
    usize segment_start       = 0;
    let   did_fail            = false;
    let   has_single_wildcard = false;

    for (usize index = body_start; index < body_end; index++) {
      let const character = pattern[index];

      if (character == '.') {
        if (index + 1 < body_end && pattern[index + 1] == '*') {
          close_fast_segment(segment_start);
          segment_start = m_fast_bytes.count();
          if (m_fast_segments.is_empty() && !has_any_gap) {
            has_leading_gap = true;
          }

          has_any_gap      = true;
          has_trailing_gap = true;
          index++;
        } else {
          m_fast_bytes += '\0';
          has_single_wildcard = true;
          has_trailing_gap    = false;
        }

        continue;
      }

      switch (character) {
      case '\0':
      case '\n':
      case '\\':
      case '[':
      case '*':
      case '^':
      case '$':
      case '+':
      case '?':
      case '(':
      case ')':
      case '{':
      case '}':
      case '|':  did_fail = true; break;

      default: did_fail = static_cast<unsigned char>(character) > 0x7f; break;
      }

      if (did_fail) break;

      m_fast_bytes += m_options.should_ignore_case
                          ? utils::ascii_to_lower(character)
                          : character;
      has_trailing_gap = false;
    }

    if (did_fail || m_fast_bytes.count() > 0x7fffffff) {
      m_fast_bytes.clear();
      m_fast_segments.clear();
      m_is_fast_start_anchored = false;
      m_is_fast_end_anchored   = false;

      return;
    }

    /* at this point: m_fast_bytes holds at most 0x7fffffff bytes, so the u32
       start and length fields of each segment do not truncate. */
    if (m_options.is_whole_line) {
      m_is_fast_start_anchored = true;
      m_is_fast_end_anchored   = true;
    }

    close_fast_segment(segment_start);
    if (m_fast_segments.is_empty()) {
      m_is_fast_empty_line_only =
          m_is_fast_start_anchored && m_is_fast_end_anchored && !has_any_gap;
    }

    /* a leading .* or trailing .* lets the first or last segment match at any
       column, so the anchor flag for that side cannot hold. */
    if (has_leading_gap) m_is_fast_start_anchored = false;
    if (has_trailing_gap) m_is_fast_end_anchored = false;
    m_has_utf8_wildcard = m_options.is_utf8 && has_single_wildcard;
    m_has_fast_matcher  = true;
  }

  fn
  does_fast_segment_match_at(const grep_fast_segment &segment,
                             StringView               value,
                             usize                    position) const wontthrow -> bool
  {
    let const needle =
        m_fast_bytes.view().substring_of_length(segment.start, segment.length);

    for (usize index = 0; index < segment.length; index++) {
      let const wanted = needle[index];

      if (wanted == '\0') continue;

      let const actual = value[position + index];

      if ((m_options.should_ignore_case ? utils::ascii_to_lower(actual)
                                        : actual) != wanted)
      {
        return false;
      }
    }

    return true;
  }

  fn
  find_fast_segment(const grep_fast_segment &segment,
                    StringView               value,
                    usize                    from,
                    usize                    limit) const wontthrow -> Maybe<usize>
  {
    if (limit < from || limit - from < segment.length) {
      return None;
    }

    if (!segment.has_wildcard && !m_options.should_ignore_case) {
      let const needle = m_fast_bytes.view().substring_of_length(
          segment.start, segment.length);

      return value.substring_of_length(0, limit).find_substring(needle, from);
    }

    /* at this point: limit - from is at least segment.length, so last_start
       does not underflow. */
    let const last_start = limit - segment.length;

    for (usize start = from; start <= last_start; start++)
      if (does_fast_segment_match_at(segment, value, start)) return start;

    return None;
  }

  /* memory: none.
     time:   O(value.length * L) worst case, L the longest segment. each scan
             starts where the previous match ended, so scans do not overlap.
             called once per line from match_line(). */
  fn
  match_fast_line(StringView value) const wontthrow -> bool
  {
    let const segment_count = m_fast_segments.count();

    if (segment_count == 0)
      return !m_is_fast_empty_line_only || value.length == 0;

    usize position = 0;
    usize first    = 0;
    usize last     = segment_count;
    usize limit    = value.length;

    if (m_is_fast_start_anchored) {
      let const &head = m_fast_segments[0];

      if (value.length < head.length ||
          !does_fast_segment_match_at(head, value, 0))
      {
        return false;
      }

      if (segment_count == 1 && m_is_fast_end_anchored) {
        return value.length == head.length;
      }

      position = head.length;
      first    = 1;
    }

    if (m_is_fast_end_anchored) {
      last--;
      let const &tail = m_fast_segments[last];

      if (value.length < tail.length || value.length - tail.length < position ||
          !does_fast_segment_match_at(tail, value, value.length - tail.length))
      {
        return false;
      }

      limit = value.length - tail.length;
    }

    /* at this point: position is at most limit, and the anchored head and
       tail, when present, matched at their ends. */
    for (usize index = first; index < last; index++) {
      let const found =
          find_fast_segment(m_fast_segments[index], value, position, limit);

      if (!found.has_value()) return false;

      position = *found + m_fast_segments[index].length;
    }

    return true;
  }

  fn
  prepare_repeated_class_path() wontthrow -> void
  {
    let const pattern = m_options.pattern;

    if (m_should_use_literal_search || m_has_fast_matcher ||
        m_options.should_ignore_case || pattern.length < 4 ||
        pattern[0] != '^' || pattern[pattern.length - 1] != '$' ||
        pattern.find_character('\0').has_value() ||
        pattern.find_character('\n').has_value())
    {
      return;
    }

    let const body = pattern.substring_of_length(1, pattern.length - 2);
    let const class_position = body.find_character('[');

    if (!class_position.has_value()) return;

    let const class_and_suffix    = body.substring(*class_position);
    let const repetition_position = class_and_suffix.find_character('*');

    if (!repetition_position.has_value()) return;

    let const class_expression =
        class_and_suffix.substring_of_length(0, *repetition_position + 1);
    let const repeated_class = GREP_REPEATED_CLASSES.find(class_expression);
    let const prefix         = body.substring_of_length(0, *class_position);
    let const suffix = class_and_suffix.substring(*repetition_position + 1);

    if (repeated_class.has_value() && is_literal_search_pattern(prefix) &&
        is_literal_search_pattern(suffix) && is_ascii_pattern(prefix) &&
        is_ascii_pattern(suffix))
    {
      m_fast_regex_prefix = prefix;
      m_fast_regex_suffix = suffix;
      m_fast_regex_class  = *repeated_class;
    }
  }

  fn
  prepare_regex_prefix() wontthrow -> void
  {
    let const pattern = m_options.pattern;

    if (m_should_use_literal_search || m_options.should_ignore_case ||
        pattern.length <= 1 || pattern[0] != '^' ||
        pattern.find_substring("\\|").has_value() ||
        (m_options.is_extended && pattern.find_character('|').has_value()))
    {
      return;
    }

    usize prefix_length = 0;

    for (usize index = 1; index < pattern.length; index++) {
      let const character = pattern[index];

      if (character == '*' || character == '\\' ||
          (m_options.is_extended &&
           (character == '+' || character == '?' || character == '{')))
      {
        if (prefix_length != 0) prefix_length--;
        break;
      }

      if (character == '.' || character == '[' || character == '$' ||
          character == '^' || character == '\n' || character == '\0' ||
          static_cast<unsigned char>(character) > 0x7f ||
          (m_options.is_extended && (character == '(' || character == ')')))
      {
        break;
      }

      prefix_length++;
    }

    if (prefix_length != 0)
      m_regex_prefix = pattern.substring_of_length(1, prefix_length);
  }

  fn
  prepare_candidate_literal() wontthrow -> void
  {
    if (m_options.should_ignore_case) return;

    if (m_should_use_literal_search) {
      m_candidate_literal = m_options.pattern;
    } else {
      m_candidate_literal =
          find_required_regex_literal(m_options.pattern, m_options.is_extended);
      if (m_regex_prefix.length > m_candidate_literal.length)
        m_candidate_literal = m_regex_prefix;
    }

    if (m_candidate_literal.find_character('\n').has_value())
      m_candidate_literal = {};
  }

  fn
  match_repeated_class_line(StringView value) throws -> bool
  {
    if (value.length <
            m_fast_regex_prefix.length + m_fast_regex_suffix.length ||
        !value.starts_with(m_fast_regex_prefix) ||
        value.substring(value.length - m_fast_regex_suffix.length) !=
            m_fast_regex_suffix)
    {
      return false;
    }

    /* at this point: value starts with m_fast_regex_prefix and ends with
       m_fast_regex_suffix, and the two do not overlap, so middle_end is at
       least m_fast_regex_prefix.length. */
    let const class_bits = static_cast<u8>(m_fast_regex_class);
    let const middle_end = value.length - m_fast_regex_suffix.length;

    for (usize index = m_fast_regex_prefix.length; index < middle_end; index++)
    {
      let const byte = static_cast<unsigned char>(value[index]);

      if (byte == 0 || byte >= 0x80) {
        return match_regex(value);
      }

      u8 byte_class = 0;

      if (isalpha(byte) != 0)
        byte_class = 1;
      else if (isdigit(byte) != 0)
        byte_class = 2;
      else if (byte == ' ')
        byte_class = 4;
      if ((byte_class & class_bits) == 0) return false;
    }

    return true;
  }

public:
  fn
  match_line(StringView value) throws -> bool
  {
    if (m_should_use_literal_search) {
      if (m_options.is_whole_line) {
        return value.length == m_options.pattern.length &&
               (m_options.should_ignore_case
                    ? utils::contains_case_insensitive_ascii(
                          value, m_folded_pattern.view())
                    : value == m_options.pattern);
      }

      return m_options.should_ignore_case
                 ? utils::contains_case_insensitive_ascii(
                       value, m_folded_pattern.view())
                 : value.find_substring(m_options.pattern).has_value();
    }

    if (m_has_fast_matcher && (!m_has_utf8_wildcard || is_ascii_line(value))) {
      return match_fast_line(value);
    }

    if (!m_regex_prefix.is_empty() && !value.starts_with(m_regex_prefix)) {
      return false;
    }

    /* at this point: value starts with m_regex_prefix, or m_regex_prefix is
       empty. */
    if (m_fast_regex_class != grep_repeated_class::None)
      return match_repeated_class_line(value);

    return match_regex(value);
  }

private:
  grep_options                 m_options;
  String                       m_folded_pattern;
  String                       m_fast_bytes;
  ArrayList<grep_fast_segment> m_fast_segments;
  StringView                   m_fast_regex_prefix;
  StringView                   m_fast_regex_suffix;
  StringView                   m_regex_prefix;
  StringView                   m_candidate_literal;
  Maybe<CompiledRegex>         m_regex;
  Maybe<CompiledRegex>         m_utf8_regex;
  grep_repeated_class          m_fast_regex_class{grep_repeated_class::None};
  bool                         m_should_use_literal_search{false};
  bool                         m_has_fast_matcher{false};
  bool                         m_has_utf8_wildcard{false};
  bool                         m_is_ascii_pattern{false};
  bool                         m_is_fast_start_anchored{false};
  bool                         m_is_fast_end_anchored{false};
  bool                         m_is_fast_empty_line_only{false};
};

class GrepSearch
{
public:
  GrepSearch(const ExecContext                  &ec,
             EvalContext                        &cxt,
             const ArrayList<SourceLocation>    &operand_locations,
             const grep_options                 &options,
             String                              pattern_text,
             const ArrayList<grep_pattern_span> &pattern_spans,
             usize                               first_source_index) throws
      : m_ec(ec), m_cxt(cxt), m_operand_locations(operand_locations),
        m_options(options), m_first_source_index(first_source_index),
        m_allocator(cxt.scratch_allocator()),
        m_pattern_text(steal(pattern_text)), m_matchers(m_allocator),
        m_recursive_storage(m_allocator), m_sources(m_allocator),
        m_source_line_numbers(m_allocator), m_source_match_counts(m_allocator),
        m_source_binary_states(m_allocator),
        m_source_operand_indices(m_allocator), m_output(m_allocator),
        m_line(m_allocator), m_before_lines(m_allocator)
  {
    m_matchers.reserve(pattern_spans.count());

    for (let const &span : pattern_spans) {
      let matcher_options = m_options;

      matcher_options.pattern =
          m_pattern_text.view().substring_of_length(span.start, span.length);
      matcher_options.is_fixed    = span.is_fixed;
      matcher_options.is_extended = m_options.is_extended && !span.is_fixed;
      m_matchers.push(GrepMatcher{m_allocator, matcher_options});
    }

    if (m_matchers.count() == 1) {
      m_candidate_literal         = m_matchers[0].get_candidate_literal();
      m_is_literal_hit_sufficient = m_matchers[0].is_literal_hit_sufficient() &&
                                    !m_options.should_match_word;
    }

    if (m_candidate_literal.find_character(m_options.line_terminator)
            .has_value())
    {
      m_candidate_literal         = {};
      m_is_literal_hit_sufficient = false;
    }
  }

  GrepSearch(const GrepSearch &) = delete;
  GrepSearch &
  operator=(const GrepSearch &) = delete;

  fn
  set_palette(const grep_palette &palette) wontthrow -> void
  {
    m_palette = palette;
  }

  fn
  find_invalid_pattern() throws -> Maybe<StringView>
  {
    for (let &matcher : m_matchers) {
      if (!matcher.compile_pattern()) return matcher.get_pattern();
      m_has_utf8_regex = m_has_utf8_regex || matcher.is_utf8_regex_compiled();
    }

    return None;
  }

  fn
  collect_sources(const ArrayList<String> &operands) throws -> void
  {
    let const is_recursive =
        m_options.recursion_mode == grep_recursion_mode::Recursive;
    let operand_sources =
        source_list_from_operands(operands, m_allocator, m_first_source_index);
    let const is_working_directory_implied =
        is_recursive && operands.count() <= m_first_source_index;

    if (is_working_directory_implied) {
      operand_sources.clear();
      operand_sources.push(".");
    }

    bool has_directory_operand = false;

    if (is_recursive) {
      let const do_decode = [&](const auto &flags) {
        ArrayList<utils::DecodedShellWord> patterns{m_allocator};
        patterns.reserve(flags.count());
        for (usize i = 0; i < flags.count(); i++)
          patterns.push(utils::decode_shell_word(flags.get(i), m_allocator));
        return patterns;
      };
      let const excludes = do_decode(FLAG_GREP_EXCLUDE);
      let const includes = do_decode(FLAG_GREP_INCLUDE);

      for (usize operand_index = 0; operand_index < operand_sources.count();
           operand_index++)
      {
        let const source = operand_sources[operand_index];

        if (source == "-") {
          m_source_operand_indices.push(operand_index);
          continue;
        }

        if (os::path_is_directory(source)) has_directory_operand = true;

        let const source_path = Path{source, m_allocator};

        let const first = m_recursive_storage.count();
        collect_recursive_sources(
            m_ec, m_cxt, source_path, Path::EntryKind::Unknown, m_allocator,
            excludes, includes, m_recursive_storage, m_status,
            !m_options.should_suppress_messages);
        for (usize i = first; i < m_recursive_storage.count(); i++)
          m_source_operand_indices.push(operand_index);
      }

      m_sources.reserve(m_source_operand_indices.count());
      usize walked_index = 0;
      for (let const operand_index : m_source_operand_indices) {
        if (operand_sources[operand_index] == "-") {
          m_sources.push("-");
          continue;
        }
        let const view = m_recursive_storage[walked_index++].view();

        if (is_working_directory_implied && view.starts_with("./")) {
          m_sources.push(view.substring(2));
        } else {
          m_sources.push(view);
        }
      }
    } else {
      m_sources = steal(operand_sources);
    }

    m_should_print_names = !m_options.should_suppress_names &&
                           (m_options.should_force_names ||
                            m_sources.count() > 1 || has_directory_operand);

    m_source_match_counts.reserve(m_sources.count());

    for (usize index = 0; index < m_sources.count(); index++)
      m_source_match_counts.push(0);

    if (m_options.should_print_line_numbers) {
      m_source_line_numbers.reserve(m_sources.count());

      for (usize index = 0; index < m_sources.count(); index++)
        m_source_line_numbers.push(1);
    }

    if (m_options.output_mode == grep_output_mode::Lines) {
      m_source_binary_states.reserve(m_sources.count());

      for (usize index = 0; index < m_sources.count(); index++)
        m_source_binary_states.push(BinaryState::Text);
    }
  }

  fn
  run() throws -> i32
  {
    let const scope = os::RegexUtf8Scope{m_has_utf8_regex};
    let const is_recursive =
        m_options.recursion_mode == grep_recursion_mode::Recursive;
    let reader = SourceBatchReader{
        m_ec,
        m_sources,
        m_allocator,
        m_options.has_max_count && m_options.max_count == 0
            ? 0
            : GREP_READ_BYTE_COUNT,
        SourceBatchReader::SourceDashMode::TreatAsStdin,
        is_recursive ? SourceBatchReader::SourceKindMode::KnownRegular
                     : SourceBatchReader::SourceKindMode::Probe,
        is_recursive ? SourceBatchReader::SourceReadMode::Sequential
                     : SourceBatchReader::SourceReadMode::Batched};
    let       chunks   = ArrayList<SourceBatchReader::chunk>{m_allocator};
    let const is_quiet = m_options.output_mode == grep_output_mode::Quiet;

    loop {
      let const read_result = reader.read_next_ordered(chunks);

      if (read_result == SourceBatchReader::ReadResult::Complete) break;
      if (read_result == SourceBatchReader::ReadResult::Interrupted) return 130;

      for (let const &chunk : chunks) {
        process_chunk(chunk);
        if (is_quiet && m_has_any_match) {
          return 0;
        }
        if (chunk.completion != source_completion_state::Complete &&
            is_source_decided(chunk.source_index))
        {
          m_line.clear();
          reader.finish_source(chunk.source_index);
          print_source_summary(chunk.source_index,
                               m_sources[chunk.source_index]);
        }
      }
    }

    /* at this point: the reader reported Complete, so no source has chunks
       left to read. */
    m_ec.print_to_stdout(m_output);
    if (m_status == 2) return 2;

    if (m_options.should_list_missing) return m_has_listed_missing ? 0 : 1;

    return m_has_any_match ? 0 : 1;
  }

private:
  /* true when the rest of a source cannot change the output. a pending -A
     group keeps a source that reached -m open. */
  pure fn
  is_source_decided(usize source_index) const wontthrow -> bool
  {
    if (m_options.output_mode == grep_output_mode::List &&
        m_source_match_counts[source_index] != 0)
    {
      return true;
    }

    if (m_options.output_mode == grep_output_mode::Lines &&
        m_source_binary_states[source_index] == BinaryState::Reported)
    {
      return true;
    }

    return m_options.has_max_count &&
           m_source_match_counts[source_index] >= m_options.max_count &&
           m_after_remaining_count == 0;
  }

  fn
  match_line(StringView value) throws -> bool
  {
    if (m_options.should_match_word && !m_options.is_whole_line) {
      usize start = 0;
      usize end   = 0;

      return find_best_span(value, 0, start, end, false);
    }

    for (let &matcher : m_matchers)
      if (matcher.match_line(value)) return true;

    return false;
  }

  static fn
  is_word_byte(char byte) wontthrow -> bool
  {
    let const value = static_cast<u8>(byte);

    return value >= 0x80 || value == '_' || (value >= '0' && value <= '9') ||
           (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
  }

  /* the first span of matcher at or after position with no word byte on
     either side. a span that ends beside a word byte gives way to a shorter
     span at the same start. */
  fn
  find_word_span(GrepMatcher &matcher,
                 StringView   value,
                 usize        position,
                 usize       &out_start,
                 usize       &out_end) throws -> bool
  {
    while (position <= value.length) {
      usize start = 0;
      usize end   = 0;

      if (!matcher.find_span(value, position, start, end)) return false;

      if (start == 0 || !is_word_byte(value[start - 1])) {
        while (true) {
          if (end == value.length || !is_word_byte(value[end])) {
            out_start = start;
            out_end   = end;

            return true;
          }

          usize shorter_start = 0;

          if (end == start ||
              !matcher.find_span(value, start, shorter_start, end, end - 1) ||
              shorter_start != start)
          {
            break;
          }
        }
      }

      position = start + 1;
    }

    return false;
  }

  /* the leftmost longest span of every pattern at or after position. */
  fn
  find_best_span(StringView value,
                 usize      position,
                 usize     &best_start,
                 usize     &best_end,
                 bool       should_skip_empty_patterns) throws -> bool
  {
    let did_find = false;

    for (let &matcher : m_matchers) {
      if (should_skip_empty_patterns && matcher.get_pattern().is_empty()) {
        continue;
      }

      usize start = 0;
      usize end   = 0;

      let const is_found =
          m_options.should_match_word
              ? find_word_span(matcher, value, position, start, end)
              : matcher.find_span(value, position, start, end);

      if (!is_found) continue;

      if (!did_find || start < best_start ||
          (start == best_start && end > best_end))
      {
        best_start = start;
        best_end   = end;
        did_find   = true;
      }
    }

    return did_find;
  }

  pure fn
  is_context_active() const wontthrow -> bool
  {
    return m_options.output_mode == grep_output_mode::Lines &&
           !m_options.should_print_only_matching && m_options.has_context;
  }

  fn
  append_line_prefix(StringView source,
                     usize      number,
                     char       separator) throws -> void
  {
    if (m_should_print_names) {
      append_source_name(source);
      append_name_separator(separator);
    }

    if (m_options.should_print_line_numbers) {
      append_line_number(number);
      append_separator(separator);
    }
  }

  fn
  append_only_matching(usize      source_index,
                       StringView source,
                       StringView value) throws -> void
  {
    let const number = m_options.should_print_line_numbers
                           ? m_source_line_numbers[source_index]
                           : 0;

    if (m_options.should_invert) return;

    usize position = 0;

    while (position <= value.length) {
      usize start = 0;
      usize end   = value.length;

      if (!m_options.is_whole_line &&
          !find_best_span(value, position, start, end, true))
      {
        break;
      }

      if (end == start) {
        position = start + 1;
        continue;
      }

      let const span = value.substring_of_length(start, end - start);

      append_line_prefix(source, number, ':');

      if (m_options.should_color)
        append_sgr_text(m_palette.selected_match, span);
      else
        m_output += span;

      m_output += m_options.line_terminator;
      position = end;

      if (m_options.is_whole_line) break;
    }

    flush_output_if_full();
  }

  fn
  begin_context_source(usize source_index) wontthrow -> void
  {
    if (m_context_source_index == source_index) return;

    m_context_source_index  = source_index;
    m_before_line_count     = 0;
    m_after_remaining_count = 0;
    m_has_context_gap       = true;
  }

  fn
  flush_context_before(StringView source) throws -> void
  {
    if (m_has_printed_context_group && m_has_context_gap) {
      m_output += "--\n";
    }

    let const capacity = m_options.before_context_count;
    let const oldest_slot =
        m_before_next_slot >= m_before_line_count
            ? m_before_next_slot - m_before_line_count
            : m_before_next_slot + (capacity - m_before_line_count);

    for (usize index = 0; index < m_before_line_count; index++) {
      let const  slot = (oldest_slot + index) % capacity;
      let const &line = m_before_lines[slot];

      append_line_prefix(source, line.number, '-');
      m_output += line.text.view();
      m_output += m_options.line_terminator;
    }

    m_before_line_count         = 0;
    m_has_context_gap           = false;
    m_has_printed_context_group = true;
  }

  fn
  process_unselected_context_line(usize      source_index,
                                  StringView source,
                                  StringView value) throws -> void
  {
    if (m_source_binary_states[source_index] != BinaryState::Text) {
      m_after_remaining_count = 0;

      return;
    }

    let const number = m_options.should_print_line_numbers
                           ? m_source_line_numbers[source_index]
                           : 0;

    if (m_after_remaining_count != 0) {
      m_after_remaining_count--;
      append_line_prefix(source, number, '-');
      m_output += value;
      m_output += m_options.line_terminator;
      flush_output_if_full();

      return;
    }

    let const capacity = m_options.before_context_count;

    if (capacity == 0) {
      m_has_context_gap = true;

      return;
    }

    if (m_before_line_count == capacity) {
      m_has_context_gap = true;
    } else {
      m_before_line_count++;
    }

    /* the ring grows to the lines it holds, so a large -B costs no memory on
       a short input. */
    if (m_before_next_slot == m_before_lines.count())
      m_before_lines.push(grep_context_line{String{m_allocator}, 0});

    let &line = m_before_lines[m_before_next_slot];

    line.text.clear();
    line.text += value;
    line.number        = number;
    m_before_next_slot = (m_before_next_slot + 1) % capacity;
  }

  fn
  append_sgr_text(StringView sgr, StringView text) throws -> void
  {
    if (sgr.is_empty() || text.is_empty()) {
      m_output += text;

      return;
    }

    m_output += "\x1b[";
    m_output += sgr;
    m_output += 'm';
    m_output += text;
    m_output += colors::color_to_sv(colors::color::Reset);
  }

  pure fn
  get_selected_line_sgr() const wontthrow -> StringView
  {
    return m_options.should_invert && m_palette.is_reversed
               ? m_palette.context_line
               : m_palette.selected_line;
  }

  fn
  source_location_of(usize source_index) const throws -> SourceLocation
  {
    let const operand_index =
        m_first_source_index + (m_source_operand_indices.is_empty()
                                    ? source_index
                                    : m_source_operand_indices[source_index]);

    return operand_index < m_operand_locations.count()
               ? m_operand_locations[operand_index]
               : m_ec.source_location();
  }

  fn
  report_binary_match(usize source_index, StringView source) throws
      -> void
  {
    let message = String{m_cxt.scratch_allocator()};

    if (source == "-")
      message += "Standard input";
    else
      message = String{m_cxt.scratch_allocator(), "'"} + source + "'";
    message += " holds a NUL byte, so matching lines from the line with that "
               "byte on are not shown";

    m_ec.print_to_stdout(m_output);
    m_output.clear();
    report_soft_koshkit_warning(m_ec, m_cxt, source_location_of(source_index),
                                message.view());
  }

  fn
  append_source_name(StringView source) throws -> void
  {
    let const name = source == "-" ? StringView{"(standard input)"} : source;

    if (m_options.should_color) {
      append_sgr_text(m_palette.file_name, name);

      return;
    }

    m_output += name;
  }

  fn
  append_separator(char separator = ':') throws -> void
  {
    if (m_options.should_color) {
      append_sgr_text(m_palette.separator, StringView{&separator, 1});

      return;
    }

    m_output += separator;
  }

  fn
  append_name_separator(char separator = ':') throws -> void
  {
    if (m_options.should_end_names_with_nul) {
      m_output += '\0';

      return;
    }

    append_separator(separator);
  }

  pure fn
  get_name_terminator() const wontthrow -> char
  {
    return m_options.should_end_names_with_nul ? '\0' : '\n';
  }

  fn
  append_line_number(usize number) throws -> void
  {
    char      line_number[20];
    let const text =
        utils::uint_to_text_into(number, line_number, sizeof(line_number));

    if (m_options.should_color) {
      append_sgr_text(m_palette.line_number, text);

      return;
    }

    m_output += text;
  }

  fn
  append_highlighted_text(StringView value) throws -> void
  {
    if (m_options.is_whole_line) {
      append_sgr_text(m_palette.selected_match, value);

      return;
    }

    usize position    = 0;
    usize plain_start = 0;

    while (position <= value.length) {
      usize best_start = 0;
      usize best_end   = 0;

      if (!find_best_span(value, position, best_start, best_end, true)) break;

      if (best_end == best_start) {
        position = best_start + 1;
        continue;
      }

      append_sgr_text(
          get_selected_line_sgr(),
          value.substring_of_length(plain_start, best_start - plain_start));
      append_sgr_text(
          m_palette.selected_match,
          value.substring_of_length(best_start, best_end - best_start));
      position    = best_end;
      plain_start = best_end;
    }

    append_sgr_text(get_selected_line_sgr(), value.substring(plain_start));
  }

  fn
  flush_output_if_full() throws -> void
  {
    if (m_output.count() < 65536) return;

    m_ec.print_to_stdout(m_output);
    m_output.clear();
  }

  fn
  process_line(usize      source_index,
               StringView source,
               StringView value,
               bool       is_match) throws -> void
  {
    if (is_context_active()) begin_context_source(source_index);

    let const is_past_limit =
        m_options.has_max_count &&
        m_source_match_counts[source_index] >= m_options.max_count;

    if (is_match != m_options.should_invert && !is_past_limit) {
      m_source_match_counts[source_index]++;
      m_has_any_match = true;
      switch (m_options.output_mode) {
      case grep_output_mode::Lines:
        /* the first match on or after the line with the first NUL byte
           reports one warning, and later matches print nothing. */
        if (m_source_binary_states[source_index] != BinaryState::Text) {
          if (m_source_binary_states[source_index] == BinaryState::Binary) {
            m_source_binary_states[source_index] = BinaryState::Reported;
            report_binary_match(source_index, source);
          }

          break;
        }

        if (m_options.should_print_only_matching) {
          append_only_matching(source_index, source, value);
          break;
        }

        if (is_context_active()) {
          flush_context_before(source);
          m_after_remaining_count = m_options.after_context_count;
        }

        append_line_prefix(source,
                           m_options.should_print_line_numbers
                               ? m_source_line_numbers[source_index]
                               : 0,
                           ':');

        if (!m_options.should_color)
          m_output += value;
        else if (m_options.should_highlight)
          append_highlighted_text(value);
        else
          append_sgr_text(get_selected_line_sgr(), value);
        m_output += m_options.line_terminator;
        flush_output_if_full();
        break;

      case grep_output_mode::Count: break;

      case grep_output_mode::List:
        if (m_source_match_counts[source_index] == 1 &&
            !m_options.should_list_missing)
        {
          append_source_name(source);
          m_output += get_name_terminator();
          flush_output_if_full();
        }

        break;

      case grep_output_mode::Quiet: break;
      }
    } else if (is_context_active() &&
               (!is_past_limit || m_after_remaining_count != 0))
    {
      process_unselected_context_line(source_index, source, value);
    }

    m_line.clear();
  }

  fn
  print_source_count(usize source_index, StringView source) throws
      -> void
  {
    char count_text[20];

    if (m_should_print_names) {
      append_source_name(source);
      append_name_separator();
    }

    m_output += utils::uint_to_text_into(m_source_match_counts[source_index],
                                         count_text, sizeof(count_text));
    m_output += '\n';
    flush_output_if_full();
  }

  fn
  finish_pending_line(usize source_index, StringView source) throws
      -> void
  {
    process_line(source_index, source, m_line.view(),
                 match_line(m_line.view()));
    if (m_options.should_print_line_numbers)
      m_source_line_numbers[source_index]++;
  }

  fn
  skip_candidate_free_lines(usize      source_index,
                            StringView source,
                            StringView lines) throws -> void
  {
    let const should_visit_lines =
        m_options.should_invert || is_context_active();

    if (!should_visit_lines && !m_options.should_print_line_numbers) {
      return;
    }

    if (!should_visit_lines) {
      usize terminator_count = 0;

      for (usize index = 0; index < lines.length; index++)
        terminator_count += lines[index] == m_options.line_terminator ? 1 : 0;

      m_source_line_numbers[source_index] += terminator_count;

      return;
    }

    usize position = 0;

    while (position < lines.length) {
      let const line_end = position + *lines.substring(position).find_character(
                                          m_options.line_terminator);

      process_line(source_index, source,
                   lines.substring_of_length(position, line_end - position),
                   false);

      if (m_options.should_print_line_numbers)
        m_source_line_numbers[source_index]++;

      position = line_end + 1;
    }
  }

  fn
  scan_chunk_candidates(const SourceBatchReader::chunk &chunk,
                        StringView                      source) throws -> usize
  {
    let const terminator      = m_options.line_terminator;
    let const content         = chunk.content;
    let const last_terminator = content.find_last_character(terminator);

    if (!last_terminator.has_value()) return 0;

    /* at this point: content contains a terminator, so the terminator
       searches below succeed. */
    usize position = 0;

    if (!m_line.is_empty()) {
      let const first_terminator = *content.find_character(terminator);

      m_line.append(content.substring_of_length(0, first_terminator));
      finish_pending_line(chunk.source_index, source);
      position = first_terminator + 1;
    }

    let const lines_end = *last_terminator + 1;

    while (position < lines_end) {
      let const hit = content.find_substring(m_candidate_literal, position);

      if (!hit.has_value() || *hit >= lines_end) {
        skip_candidate_free_lines(
            chunk.source_index, source,
            content.substring_of_length(position, lines_end - position));
        break;
      }

      let const hit_line_offset =
          content.substring_of_length(position, *hit - position)
              .find_last_character(terminator);
      let const candidate_start = hit_line_offset.has_value()
                                      ? position + *hit_line_offset + 1
                                      : position;

      skip_candidate_free_lines(
          chunk.source_index, source,
          content.substring_of_length(position, candidate_start - position));

      let const candidate_end =
          *hit + *content.substring(*hit).find_character(terminator);
      let const candidate = content.substring_of_length(
          candidate_start, candidate_end - candidate_start);

      process_line(chunk.source_index, source, candidate,
                   m_is_literal_hit_sufficient || match_line(candidate));
      if (m_options.should_print_line_numbers)
        m_source_line_numbers[chunk.source_index]++;

      position = candidate_end + 1;
    }

    return lines_end;
  }

  fn
  split_chunk(const SourceBatchReader::chunk &chunk,
              StringView                      source,
              usize                           position) throws -> void
  {
    while (position < chunk.content.length) {
      let const remaining = chunk.content.substring(position);
      let const terminator_offset =
          remaining.find_character(m_options.line_terminator);
      let const delimiter_position = terminator_offset.has_value()
                                         ? position + *terminator_offset
                                         : chunk.content.length;

      let const segment = chunk.content.substring_of_length(
          position, delimiter_position - position);

      if (delimiter_position == chunk.content.length) {
        m_line.append(segment);
        break;
      }

      if (m_line.is_empty()) {
        process_line(chunk.source_index, source, segment, match_line(segment));
        if (m_options.should_print_line_numbers)
          m_source_line_numbers[chunk.source_index]++;
      } else {
        m_line.append(segment);
        finish_pending_line(chunk.source_index, source);
      }

      position = delimiter_position;
      position++;
    }
  }

  fn
  process_chunk(const SourceBatchReader::chunk &chunk) throws -> void
  {
    let const source = m_sources[chunk.source_index];
    let const do_split =
        [&](const SourceBatchReader::chunk &part) throws {
          let const scanned_length = m_candidate_literal.is_empty()
                                         ? 0
                                         : scan_chunk_candidates(part, source);

          split_chunk(part, source, scanned_length);
        };
    let rest = chunk;

    /* the complete lines before the line that holds the first NUL byte print
       as text, and the rest of the source counts as binary. */
    if (m_options.output_mode == grep_output_mode::Lines &&
        !m_options.should_read_binary_as_text &&
        m_options.line_terminator != '\0' &&
        m_source_binary_states[chunk.source_index] == BinaryState::Text &&
        chunk.content.length > 0)
    {
      let const *nul = static_cast<const char *>(
          memchr(chunk.content.data, '\0', chunk.content.length));

      if (nul != nullptr) {
        let const last_newline =
            chunk.content
                .substring_of_length(
                    0, static_cast<usize>(nul - chunk.content.data))
                .find_last_character('\n');

        if (last_newline.has_value()) {
          let const text_length = *last_newline + 1;
          let       head        = chunk;
          head.content    = chunk.content.substring_of_length(0, text_length);
          head.completion = source_completion_state::Pending;
          do_split(head);
          rest.content = chunk.content.substring(text_length);
        }

        m_source_binary_states[chunk.source_index] = BinaryState::Binary;
      }
    }

    /* the lines of a source whose binary match was reported print nothing,
       so they are not searched. */
    if (m_options.output_mode == grep_output_mode::Lines &&
        m_source_binary_states[chunk.source_index] == BinaryState::Reported)
    {
      m_line.clear();
    } else {
      do_split(rest);
    }

    if (chunk.completion != source_completion_state::Complete) return;

    if (chunk.error_number != 0) {
      m_line.clear();
      m_status = 2;
      if (m_options.should_suppress_messages) return;

      os::set_last_system_error(chunk.error_number);

      let const source_location = source_location_of(chunk.source_index);

      m_ec.print_to_stdout(m_output);
      m_output.clear();
      report_soft_koshkit_error(
          m_ec, m_cxt, source_location,
          path_error_message("read", source, m_cxt.scratch_allocator()));

      return;
    }

    /* at this point: chunk is the final chunk of its source and was read
       without error. m_line holds the unterminated tail of the source, or is
       empty. */
    if (!m_line.is_empty()) finish_pending_line(chunk.source_index, source);
    print_source_summary(chunk.source_index, source);
  }

  fn
  print_source_summary(usize source_index, StringView source) throws
      -> void
  {
    if (m_options.output_mode == grep_output_mode::Count)
      print_source_count(source_index, source);
    if (m_options.should_list_missing &&
        m_source_match_counts[source_index] == 0)
    {
      m_has_listed_missing = true;
      append_source_name(source);
      m_output += get_name_terminator();
      flush_output_if_full();
    }
  }

  const ExecContext               &m_ec;
  EvalContext                     &m_cxt;
  const ArrayList<SourceLocation> &m_operand_locations;
  grep_options                     m_options;
  usize                            m_first_source_index;
  Allocator                        m_allocator;
  String                           m_pattern_text;
  ArrayList<GrepMatcher>           m_matchers;
  ArrayList<Path>                  m_recursive_storage;
  ArrayList<StringView>            m_sources;
  ArrayList<usize>                 m_source_line_numbers;
  ArrayList<usize>                 m_source_match_counts;
  /* Text until a chunk of the source holds a NUL byte, then Binary until its
     first match reports the binary match warning. */
  enum class BinaryState : u8
  {
    Text,
    Binary,
    Reported,
  };
  ArrayList<BinaryState> m_source_binary_states;
  /* the operand index of each source of a recursive search. */
  ArrayList<usize>             m_source_operand_indices;
  String                       m_output;
  String                       m_line;
  ArrayList<grep_context_line> m_before_lines;
  usize                        m_before_line_count{0};
  usize                        m_before_next_slot{0};
  usize                        m_after_remaining_count{0};
  usize                        m_context_source_index{static_cast<usize>(-1)};
  bool                         m_has_context_gap{false};
  bool                         m_has_printed_context_group{false};
  StringView                   m_candidate_literal;
  i32                          m_status{0};
  grep_palette                 m_palette{};
  bool                         m_is_literal_hit_sufficient{false};
  bool                         m_has_utf8_regex{false};
  bool                         m_should_print_names{false};
  bool                         m_has_any_match{false};
  bool                         m_has_listed_missing{false};
};

fn
Grep::execute(const ExecContext               &ec,
              EvalContext                     &cxt,
              const ArrayList<String>         &args,
              const ArrayList<SourceLocation> &arg_locations) const throws -> i32
{
  KOSHKIT_PARSE_OPERANDS_OR_HELP(args, arg_locations);

  let const has_pattern_flag =
      !FLAG_GREP_EXPRESSION.is_empty() || !FLAG_GREP_PATTERN_FILE.is_empty();

  if (operands.is_empty() && !has_pattern_flag) {
    return report_usage_error(ec, cxt, args[0].view());
  }

  if (FLAG_GREP_EXTENDED.is_enabled() && FLAG_GREP_FIXED.is_enabled()) {
    report_soft_koshkit_error(ec, cxt, "The -E and -F options conflict");

    return 2;
  }

  let options = grep_options{};

  options.recursion_mode = FLAG_GREP_RECURSIVE.is_enabled()
                               ? grep_recursion_mode::Recursive
                               : grep_recursion_mode::Files;
  options.should_list_missing =
      FLAG_GREP_LIST_MISSING.is_enabled() && !FLAG_GREP_QUIET.is_enabled();
  options.output_mode =
      FLAG_GREP_QUIET.is_enabled() ? grep_output_mode::Quiet
      : FLAG_GREP_LIST.is_enabled() || options.should_list_missing
          ? grep_output_mode::List
      : FLAG_GREP_COUNT.is_enabled() ? grep_output_mode::Count
                                     : grep_output_mode::Lines;
  options.should_force_names = FLAG_GREP_WITH_FILENAME.is_enabled();

  let const do_parse_count = [](StringView text,
                                u64       &count) throws -> bool {
    let const parsed = parse_strict_count(text);

    if (parsed.is_error()) return false;

    count = parsed.value();

    return true;
  };

  if (FLAG_GREP_MAX_COUNT.is_set()) {
    if (!do_parse_count(FLAG_GREP_MAX_COUNT.value(), options.max_count)) {
      report_soft_koshkit_error(ec, cxt,
                                "The -m option takes a count of lines");

      return 2;
    }

    options.has_max_count = true;
  }

  u64 context_count = 0;
  u64 after_count   = 0;
  u64 before_count  = 0;

  if ((FLAG_GREP_CONTEXT.is_set() &&
       !do_parse_count(FLAG_GREP_CONTEXT.value(), context_count)) ||
      (FLAG_GREP_AFTER_CONTEXT.is_set() &&
       !do_parse_count(FLAG_GREP_AFTER_CONTEXT.value(), after_count)) ||
      (FLAG_GREP_BEFORE_CONTEXT.is_set() &&
       !do_parse_count(FLAG_GREP_BEFORE_CONTEXT.value(), before_count)))
  {
    report_soft_koshkit_error(
        ec, cxt, "The -A, -B, and -C options take a count of lines");

    return 2;
  }

  options.after_context_count = static_cast<usize>(
      FLAG_GREP_AFTER_CONTEXT.is_set() ? after_count : context_count);
  options.before_context_count = static_cast<usize>(
      FLAG_GREP_BEFORE_CONTEXT.is_set() ? before_count : context_count);
  options.has_context = FLAG_GREP_CONTEXT.is_set() ||
                        FLAG_GREP_AFTER_CONTEXT.is_set() ||
                        FLAG_GREP_BEFORE_CONTEXT.is_set();
  options.should_match_word          = FLAG_GREP_WORD.is_enabled();
  options.should_print_only_matching = FLAG_GREP_ONLY_MATCHING.is_enabled();

  options.should_ignore_case = FLAG_GREP_IGNORE_CASE.is_enabled();
  options.should_invert      = FLAG_GREP_INVERT.is_enabled();
  options.should_print_line_numbers =
      FLAG_GREP_LINE_NUMBER.is_enabled() &&
      options.output_mode == grep_output_mode::Lines;
  options.should_suppress_names    = FLAG_GREP_NO_FILENAME.is_enabled();
  options.should_suppress_messages = FLAG_GREP_NO_MESSAGES.is_enabled();
  options.is_utf8       = cxt.get_glob_charset() == glob_charset::Utf8;
  options.is_extended   = FLAG_GREP_EXTENDED.is_enabled();
  options.is_fixed      = FLAG_GREP_FIXED.is_enabled();
  options.is_whole_line = FLAG_GREP_LINE_REGEXP.is_enabled();
  options.should_read_binary_as_text = FLAG_GREP_TEXT.is_enabled();
  options.should_end_names_with_nul  = FLAG_GREP_NULL.is_enabled();
  options.line_terminator = FLAG_GREP_NULL_DATA.is_enabled() ? '\0' : '\n';
  options.should_color    = resolve_koshkit_color_flag(
      FLAG_GREP_COLOR.is_enabled(), FLAG_GREP_COLOR.has_value(),
      FLAG_GREP_COLOR.value());
  options.should_highlight = options.should_color && !options.should_invert &&
                             options.output_mode == grep_output_mode::Lines;

  let pattern_text  = String{cxt.scratch_allocator()};
  let pattern_spans = ArrayList<grep_pattern_span>{cxt.scratch_allocator()};

  let const do_add_pattern = [&](StringView pattern) throws -> void {
    let const should_escape = options.is_fixed && options.should_ignore_case &&
                              !is_ascii_pattern(pattern);
    let const start = pattern_text.count();

    if (options.is_extended && !options.is_fixed) {
      append_extended_pattern(pattern_text, pattern);
      pattern_spans.push({static_cast<u32>(start),
                          static_cast<u32>(pattern_text.count() - start),
                          false});

      return;
    }

    for (usize index = 0; index < pattern.length; index++) {
      if (should_escape && is_basic_regex_special(pattern[index])) {
        pattern_text += '\\';
      }

      pattern_text += pattern[index];
    }

    pattern_spans.push({static_cast<u32>(start),
                        static_cast<u32>(pattern_text.count() - start),
                        options.is_fixed && !should_escape});
  };

  let const do_add_pattern_list = [&](StringView list) throws -> void {
    let const patterns = utils::split_lines(list, cxt.scratch_allocator());

    for (let const &pattern : patterns) {
      do_add_pattern(pattern);
    }
  };

  usize first_source_index = has_pattern_flag ? 0 : 1;

  if (!has_pattern_flag) do_add_pattern_list(operands[0].view());

  for (usize index = 0; index < FLAG_GREP_EXPRESSION.count(); index++)
    do_add_pattern_list(FLAG_GREP_EXPRESSION.get(index));

  for (usize index = 0; index < FLAG_GREP_PATTERN_FILE.count(); index++) {
    let const file_name = FLAG_GREP_PATTERN_FILE.get(index);
    let const contents =
        Path{file_name, cxt.scratch_allocator()}.read_entire_file();

    if (!contents.has_value()) {
      KOSHKIT_REPORT_PATH_ERROR_AT(FLAG_GREP_PATTERN_FILE.get_location(index),
                                   "read", file_name);

      return 2;
    }

    if (contents->is_empty()) continue;

    let list = contents->view();

    if (list[list.length - 1] == '\n')
      list = list.substring_of_length(0, list.length - 1);
    do_add_pattern_list(list);
  }

  let search                = GrepSearch{ec,
                          cxt,
                          operand_locations,
                          options,
                          steal(pattern_text),
                          pattern_spans,
                          first_source_index};
  let color_variable        = Maybe<String>{};
  let legacy_color_variable = Maybe<String>{};

  if (options.should_color) {
    grep_palette palette{};

    legacy_color_variable = cxt.get_variable_value("GREP_COLOR");
    if (legacy_color_variable.has_value() && !legacy_color_variable->is_empty())
    {
      palette.selected_match = legacy_color_variable->view();
    }

    color_variable = cxt.get_variable_value("GREP_COLORS");
    if (color_variable.has_value())
      parse_grep_colors(palette, color_variable->view());
    search.set_palette(palette);
  }

  let const invalid_pattern = search.find_invalid_pattern();

  if (invalid_pattern.has_value()) {
    report_soft_koshkit_error(
        ec, cxt, has_pattern_flag ? ec.source_location() : operand_locations[0],
        "The pattern '" + String{cxt.scratch_allocator(), *invalid_pattern} +
            "' is not a valid regex");

    return 2;
  }

  /* at this point: every matcher in search compiled its pattern, and search
     owns pattern_text in the scratch arena. */
  search.collect_sources(operands);

  return search.run();
}

} /* namespace koshka::koshkit */
