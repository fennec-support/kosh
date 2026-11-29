/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file scans balanced shell regions without producing tokens. Lexing,
 * formatting, and highlighting use the separate scanner to skip nested
 * substitutions and heredoc bodies without running the full parser.
 */

#include "Errors.hpp"
#include "Lexer.hpp"
#include "Toiletline.hpp"
#include "Tokens.hpp"
#include "base/Arena.hpp"
#include "base/Common.hpp"
#include "base/Debug.hpp"
#include "base/Trace.hpp"
#include "platform/Platform.hpp"
#include "util/Utils.hpp"

namespace koshka {

namespace lexer {

enum class balanced_scan_keyword : u8
{
  case_word,
  in_word,
  esac_word,
  command_word,
  inert_word,
};

constexpr static_string_entry<balanced_scan_keyword>
    BALANCED_SCAN_KEYWORD_ENTRIES[] = {
        {SSK("case"),     balanced_scan_keyword::case_word   },
        {SSK("coproc"),   balanced_scan_keyword::command_word},
        {SSK("do"),       balanced_scan_keyword::command_word},
        {SSK("done"),     balanced_scan_keyword::inert_word  },
        {SSK("elif"),     balanced_scan_keyword::command_word},
        {SSK("else"),     balanced_scan_keyword::command_word},
        {SSK("esac"),     balanced_scan_keyword::esac_word   },
        {SSK("fi"),       balanced_scan_keyword::inert_word  },
        {SSK("for"),      balanced_scan_keyword::inert_word  },
        {SSK("function"), balanced_scan_keyword::inert_word  },
        {SSK("if"),       balanced_scan_keyword::command_word},
        {SSK("in"),       balanced_scan_keyword::in_word     },
        {SSK("then"),     balanced_scan_keyword::command_word},
        {SSK("time"),     balanced_scan_keyword::command_word},
        {SSK("until"),    balanced_scan_keyword::command_word},
        {SSK("while"),    balanced_scan_keyword::command_word},
};

constexpr StaticStringMap BALANCED_SCAN_KEYWORDS{BALANCED_SCAN_KEYWORD_ENTRIES};

consteval fn
every_lexer_keyword_has_a_balanced_scan_kind() wontthrow -> bool
{
  for (let const &keyword : KEYWORD_ENTRIES) {
    bool has_kind = false;

    for (let const &entry : BALANCED_SCAN_KEYWORD_ENTRIES) {
      if (entry.key == keyword.key) has_kind = true;
    }

    if (!has_kind) return false;
  }

  return true;
}

static_assert(every_lexer_keyword_has_a_balanced_scan_kind(),
              "A lexer keyword reaches the balanced scanner with no kind, so "
              "the scanner cannot tell whether a command follows it.");

fn
unquote_heredoc_delimiter(StringView word, Allocator allocator) throws
    -> String
{
  let  delimiter = String{allocator};
  char quote     = 0;

  /* e.g. word = a"b\"c"\d
       a: pushed, delimiter is a
       ": opens quotes, b: pushed, delimiter is ab
       \" inside quotes: pushes ", delimiter is ab"
       c: pushed, delimiter is ab"c
       ": closes quotes, \d outside quotes: pushes d, delimiter is ab"cd */
  for (usize position = 0; position < word.length; position++) {
    let const byte = word[position];

    /* $'...' decodes its escapes, and $"..." quotes as "..." does. */
    if (quote == 0 && byte == '$' && position + 1 < word.length &&
        word[position + 1] == '\'')
    {
      let const body_start = position + 2;
      usize     body_end   = body_start;

      while (body_end < word.length && word[body_end] != '\'') {
        body_end += word[body_end] == '\\' ? 2 : 1;
      }
      body_end = body_end < word.length ? body_end : word.length;
      utils::decode_ansi_c_quote(
          delimiter,
          word.substring_of_length(body_start, body_end - body_start));
      position = body_end;
      continue;
    }
    if (quote == 0 && byte == '$' && position + 1 < word.length &&
        word[position + 1] == '"')
    {
      continue;
    }

    if (byte == '\\' && quote != '\'' && position + 1 < word.length &&
        word[position + 1] == '\n')
    {
      position++;
    } else if (quote != 0 && byte == quote) {
      quote = 0;
    } else if (byte == '\\' && position + 1 < word.length &&
               (quote == 0 || (quote == '"' && is_backtick_escape_stripped(
                                                   word[position + 1], true))))
    {
      delimiter.push(word[++position]);
    } else if (quote == 0 && (byte == '\'' || byte == '"')) {
      quote = byte;
    } else {
      delimiter.push(byte);
    }
  }

  return delimiter;
}

pure fn
heredoc_line_content(StringView line) wontthrow -> StringView
{
  if (!line.is_empty() && line[line.length - 1] == '\r') {
    return line.substring_of_length(0, line.length - 1);
  }

  return line;
}

pure fn
is_shift_or_comment_at(StringView line, usize position) wontthrow -> bool
{
  usize arithmetic_depth = 0;
  char  quote            = '\0';

  /* quoted text holds no (( and a comment holds no heredoc. */
  for (usize k = 0; k < position; k++) {
    let const byte = line[k];

    if (quote != '\0') {
      if (byte == quote) {
        quote = '\0';
      } else if (quote == '"' && byte == '\\') {
        k++;
      }

      continue;
    }

    if (byte == '\\') {
      k++;
    } else if (byte == '\'' || byte == '"') {
      quote = byte;
    } else if (byte == '#' && (k == 0 || is_whitespace(line[k - 1]))) {
      return true;
    } else if (k + 1 < position && byte == '(' && line[k + 1] == '(') {
      arithmetic_depth++;
      k++;
    } else if (k + 1 < position && byte == ')' && line[k + 1] == ')' &&
               arithmetic_depth > 0)
    {
      arithmetic_depth--;
      k++;
    }
  }

  return arithmetic_depth > 0;
}

pure fn
read_heredoc_operator_tail(StringView source, usize after_operator) wontthrow
    -> heredoc_operator_tail
{
  usize     position = after_operator;
  let const should_strip_tabs =
      position < source.length && source[position] == '-';

  if (should_strip_tabs) position++;

  let const operator_end = position;

  while (position < source.length && is_whitespace(source[position]))
    position++;

  return {operator_end, position, balanced_scan_delimiter_end(source, position),
          should_strip_tabs};
}

pure fn
balanced_scan_delimiter_end(StringView source, usize position)
    wontthrow -> usize
{
  char quote         = 0;
  bool is_ansi_quote = false;

  while (position < source.length) {
    let const byte = source[position];

    if (quote != 0) {
      if (byte == '\\' && (quote == '"' || is_ansi_quote) &&
          position + 1 < source.length)
      {
        position += 2;
        continue;
      }

      position++;
      if (byte == quote) {
        quote         = 0;
        is_ansi_quote = false;
      }
      continue;
    }

    switch (byte) {
    case '\\': position += position + 1 < source.length ? 2 : 1; continue;
    case '$':
      is_ansi_quote =
          position + 1 < source.length && source[position + 1] == '\'';
      position++;
      continue;
    case '\'':
    case '"':
      quote = byte;
      position++;
      continue;
    case '\r':
      /* a carriage return before a line feed ends the word, as the line
         feed does, in text that keeps its CRLF line endings. */
      if (position + 1 < source.length && source[position + 1] == '\n') {
        return position;
      }
      position++;
      continue;
    case ' ':
    case '\t':
    case '\n':
    case '|':
    case '(':
    case ')':
    case '&':
    case ';':
    case '<':
    case '>':  return position;
    default:   position++; continue;
    }
  }

  return position;
}

fn
match_heredoc_line(StringView line, const PendingHeredoc &heredoc) wontthrow
    -> heredoc_line_match
{
  usize content_start = 0;

  /* e.g. delimiter is "EOF", both policy flags are true, and state is empty.
     "\tE\\" loses its tab and continues with text "E". state becomes
     {1, true, false}, and the result is {1, 2, false}.
     "\tOF" keeps its tab because logical-line text exists. it differs from
     the remainder "OF". state resets, and the result is {0, 3, false}.
     "\tEOF" loses its tab and matches "EOF". state resets, and the result
     is {1, 3, true}. */
  if (heredoc.should_strip_tabs && !heredoc.join_state.has_logical_line_text) {
    while (content_start < line.length && line[content_start] == '\t') {
      content_start++;
    }
  }

  let const content = heredoc_line_content(line.substring(content_start));
  let const is_terminator =
      advance_heredoc_join(heredoc.join_state, content,
                           heredoc.delimiter.view(), heredoc.should_join_lines);

  return {content_start, content.length, is_terminator};
}

fn
advance_heredoc_join(heredoc_join_state &state,
                     StringView          content,
                     StringView          delimiter,
                     bool                should_join_lines) wontthrow -> bool
{
  let const is_continued =
      should_join_lines &&
      count_backslashes_before(content, content.length) % 2 == 1;
  let const text      = is_continued
                            ? content.substring_of_length(0, content.length - 1)
                            : content;
  let const remainder = delimiter.substring(state.matched_byte_count);

  if (is_continued) {
    state.has_mismatch = state.has_mismatch || !remainder.starts_with(text);
    state.matched_byte_count += state.has_mismatch ? 0 : text.length;
    state.has_logical_line_text =
        state.has_logical_line_text || !text.is_empty();

    return false;
  }

  let const is_terminator = !state.has_mismatch && remainder == text;

  state = heredoc_join_state{};

  return is_terminator;
}

pure fn
heredoc_word_joins_lines(StringView word) wontthrow -> bool
{
  for (usize position = 0; position < word.length; position++) {
    let const byte = word[position];

    if (byte == '\'' || byte == '"') {
      return false;
    }

    if (byte == '\\') {
      if (position + 1 >= word.length || word[position + 1] != '\n') {
        return false;
      }

      position++;
    }
  }

  return true;
}

/* memory: none.
   time:   O(b) for the b bytes from position through the terminator line of
           the last pending heredoc, or to the end of source when none
   exists. */
fn
skip_balanced_scan_heredoc_bodies(
    StringView                       source,
    usize                            position,
    const ArrayList<PendingHeredoc> &pending) wontthrow -> usize
{
  for (let const &heredoc : pending) {
    while (position < source.length) {
      let const line_start = position;

      while (position < source.length && source[position] != '\n') {
        position++;
      }

      let const is_terminator =
          match_heredoc_line(
              source.substring_of_length(line_start, position - line_start),
              heredoc)
              .is_terminator;

      if (position < source.length) position++;
      if (is_terminator) break;
    }
  }

  return position;
}

pure fn
skip_backtick_run(StringView source, usize position) wontthrow -> usize
{
  while (position < source.length) {
    let const byte = source[position++];

    if (byte == '`') break;
    if (byte == '\\' && position < source.length) {
      position++;
    }
  }

  return position;
}

/* the end of the $( or ${ group whose opening bracket is at position. */
static fn
scan_dollar_group(StringView          source,
                  usize               position,
                  bool                is_in_double_quotes,
                  shell_quoting_rules rules,
                  usize               nesting_depth,
                  bool               *was_nesting_too_deep) throws -> Maybe<usize>
{
  if (source[position] == '(') {
    return scan_balanced_shell_region(source, position + 1, ')',
                                      nesting_depth + 1, was_nesting_too_deep,
                                      rules);
  }

  if (position + 1 < source.length &&
      (is_whitespace(source[position + 1]) || source[position + 1] == '\n' ||
       source[position + 1] == '|'))
  {
    return scan_balanced_shell_region(source, position + 1, '}',
                                      nesting_depth + 1, was_nesting_too_deep,
                                      rules);
  }

  return scan_parameter_expansion(source, position + 1, is_in_double_quotes,
                                  false, rules, nesting_depth + 1,
                                  was_nesting_too_deep);
}

static fn
scan_quoted_parameter_word(StringView          source,
                           usize               position,
                           shell_quoting_rules rules,
                           usize               nesting_depth,
                           bool               *was_nesting_too_deep) throws
    -> Maybe<usize>
{
  while (position < source.length) {
    let const byte = source[position++];

    if (byte == '"') return position;

    if (byte == '\\') {
      position += position < source.length ? 1 : 0;
    } else if (byte == '`') {
      position = skip_backtick_run(source, position);
    } else if (byte == '$' && position < source.length &&
               (source[position] == '(' || source[position] == '{'))
    {
      let const nested = scan_dollar_group(source, position, true, rules,
                                           nesting_depth, was_nesting_too_deep);

      if (!nested.has_value()) return None;
      position = *nested;
    }
  }

  return None;
}

fn
scan_parameter_expansion(StringView          source,
                         usize               position,
                         bool                is_in_double_quotes,
                         bool                is_function_substitution,
                         shell_quoting_rules rules,
                         usize               nesting_depth,
                         bool               *was_nesting_too_deep) throws
    -> Maybe<usize>
{
  if (nesting_depth > MAX_SUBSTITUTION_NESTING_DEPTH ||
      os::is_stack_nearly_exhausted())
  {
    if (was_nesting_too_deep != nullptr) *was_nesting_too_deep = true;

    return None;
  }

  usize brace_depth = 1;

  /* e.g. source = x:-"${y:-"}"}"}, position 0
       " at 3 opens a quoted word, whose ${ at 4 nests one more scan
       " at 9 opens a quoted word that holds the } at 10
       } at 12 ends the nested scan, " at 13 ends the quoted word
       } at 14 brings brace_depth to 0, return 15 */
  while (position < source.length) {
    let const byte = source[position++];

    switch (byte) {
    case '\\': position += position < source.length ? 1 : 0; break;

    case '\'': {
      if (is_in_double_quotes && rules.is_single_quote_literal_in_parameter) {
        break;
      }

      while (position < source.length && source[position] != '\'') {
        position++;
      }

      if (position >= source.length) return None;
      position++;
    } break;

    case '"': {
      let const nested = scan_quoted_parameter_word(
          source, position, rules, nesting_depth, was_nesting_too_deep);

      if (!nested.has_value()) return None;
      position = *nested;
    } break;

    case '`': position = skip_backtick_run(source, position); break;

    case '$': {
      if (position >= source.length) return None;

      if (source[position] == '\'' && rules.has_ansi_c_quotes &&
          !is_in_double_quotes)
      {
        position++;

        while (position < source.length && source[position] != '\'') {
          position += source[position] == '\\' ? 2 : 1;
        }

        if (position >= source.length) return None;
        position++;
      } else if (source[position] == '(' || source[position] == '{') {
        let const nested =
            scan_dollar_group(source, position, is_in_double_quotes, rules,
                              nesting_depth, was_nesting_too_deep);

        if (!nested.has_value()) return None;
        position = *nested;
      }
    } break;

    case '{':
      if (is_function_substitution) brace_depth++;
      break;

    case '}':
      brace_depth--;
      if (brace_depth == 0) return position;
      break;

    default: break;
    }
  }

  return None;
}

pure fn
scan_arithmetic_end(StringView source,
                    usize      body_position,
                    char       closing_byte) wontthrow -> Maybe<usize>
{
  let const opening_byte = closing_byte == ')' ? '(' : '[';
  usize     depth        = 0;

  for (usize position = body_position; position < source.length; position++) {
    let const byte = source[position];

    if (byte == opening_byte) {
      depth++;
    } else if (byte == closing_byte) {
      if (depth > 0) {
        depth--;
      } else if (closing_byte == ']') {
        return position + 1;
      } else if (position + 1 < source.length && source[position + 1] == ')') {
        return position + 2;
      } else {
        return None;
      }
    } else if (byte == '`') {
      position = skip_backtick_run(source, position + 1) - 1;
    } else {
      let const end = skip_quoted_run(source, position);

      if (end == position && (byte == '\'' || byte == '"')) return None;
      position = end;
    }
  }

  return None;
}

fn
scan_balanced_shell_region(StringView          source,
                           usize               position,
                           char                closing_byte,
                           usize               nesting_depth,
                           bool               *was_nesting_too_deep,
                           shell_quoting_rules rules) throws
    -> Maybe<usize>
{
  if (nesting_depth > MAX_SUBSTITUTION_NESTING_DEPTH ||
      os::is_stack_nearly_exhausted())
  {
    if (was_nesting_too_deep != nullptr) *was_nesting_too_deep = true;

    return None;
  }

  let const has_shell_commands =
      closing_byte == ')' ||
      (position < source.length &&
       (is_whitespace(source[position]) || source[position] == '\n' ||
        source[position] == '|'));
  if (closing_byte == ')' && position > 0 && position < source.length &&
      source[position - 1] == '(' && source[position] == '(' &&
      (rules.has_ansi_c_quotes ||
       (position >= 2 && source[position - 2] == '$')))
  {
    let const end = scan_arithmetic_end(source, position + 1, ')');

    if (end.has_value()) return end;
  }

  /* at this point: nesting_depth is at most MAX_SUBSTITUTION_NESTING_DEPTH.
     helper calls can add native stack frames within each nesting level. */
  let       pending_heredocs      = ArrayList<PendingHeredoc>{heap_allocator()};
  let       case_pattern_depths   = ArrayList<usize>{heap_allocator()};
  usize     depth                 = 1;
  usize     pattern_depth         = 0;
  usize     word_start_position   = position;
  char      quote                 = 0;
  char      previous_byte         = 0;
  bool      has_seen_case_keyword = false;
  bool      is_case_pattern_expected = false;
  bool      is_command_position      = true;
  bool      is_token_start           = true;
  bool      is_ansi_c_quote          = false;
  let const opening_byte             = closing_byte == ')' ? '(' : '{';

  /* e.g. source = "case x in a) echo hi;; esac)", position 0, closing ')'
       "case" at 0: starts a case, position 4
       "in" at 7: pushes depth 1 onto case_pattern_depths, pattern expected
       ")" at 11: closes the pattern at depth 1, depth stays 1
       ";;" at 20: pattern expected again
       "esac" at 23: pops depth 1, position 27
       ")" at 27: depth 0, return 28 */
  while (position < source.length) {
    let const byte = source[position++];

    if (quote != 0) {
      if (byte == '\\' && (quote != '\'' || is_ansi_c_quote) &&
          position < source.length)
      {
        position++;
        previous_byte = byte;
        continue;
      }

      if (byte == '$' && quote == '"' && position < source.length &&
          (source[position] == '(' || source[position] == '{'))
      {
        let const nested_closing = source[position] == '(' ? ')' : '}';
        let const nested         = scan_dollar_group(
            source, position, true, rules, nesting_depth, was_nesting_too_deep);

        if (!nested.has_value()) return None;
        position      = *nested;
        previous_byte = nested_closing;
        continue;
      }

      if (byte == quote) quote = 0;
      previous_byte = byte;
      continue;
    }

    if (pattern_depth > 0 && is_shell_sentinel(byte)) {
      if (byte == '(') pattern_depth++;
      if (byte == ')') pattern_depth--;
      previous_byte = byte;
      continue;
    }

    if (is_extglob_operator(byte) && position < source.length &&
        source[position] == '(')
    {
      pattern_depth++;
      position++;
      previous_byte       = '(';
      is_token_start      = false;
      is_command_position = false;
      continue;
    }

    if (is_token_start) word_start_position = position - 1;
    if (byte == '[' && position - 1 > word_start_position &&
        word_is_variable_name(source.substring_of_length(
            word_start_position, position - 1 - word_start_position)))
    {
      let const end = scan_arithmetic_end(source, position, ']');

      if (end.has_value() && *end < source.length &&
          (source[*end] == '=' ||
           (source[*end] == '+' && *end + 1 < source.length &&
            source[*end + 1] == '=')))
      {
        position            = *end;
        previous_byte       = ']';
        is_token_start      = false;
        is_command_position = false;
        continue;
      }
    }

    if (byte >= 'a' && byte <= 'z' && is_token_start) {
      let const word_start = position - 1;
      let const word_end   = balanced_scan_delimiter_end(source, word_start);
      let const word =
          source.substring_of_length(word_start, word_end - word_start);
      let const keyword           = BALANCED_SCAN_KEYWORDS.find(word);
      bool      did_match_keyword = keyword.has_value();
      bool      is_next_command   = false;

      if (did_match_keyword) {
        switch (*keyword) {
        case balanced_scan_keyword::case_word:
          did_match_keyword     = is_command_position;
          has_seen_case_keyword = did_match_keyword;
          break;

        case balanced_scan_keyword::in_word:
          did_match_keyword = has_seen_case_keyword;
          if (did_match_keyword) {
            has_seen_case_keyword = false;
            case_pattern_depths.push(depth);
            is_case_pattern_expected = true;
          }

          break;

        case balanced_scan_keyword::esac_word:
          did_match_keyword = !case_pattern_depths.is_empty() &&
                              (is_command_position || is_case_pattern_expected);
          if (did_match_keyword) {
            case_pattern_depths.pop_back();
            is_case_pattern_expected = false;
          }

          break;

        case balanced_scan_keyword::command_word:
          did_match_keyword = is_command_position;
          is_next_command   = did_match_keyword;
          break;

        case balanced_scan_keyword::inert_word:
          did_match_keyword = false;
          break;
        }
      }

      if (did_match_keyword) {
        position            = word_end;
        previous_byte       = source[word_end - 1];
        is_command_position = is_next_command;
        is_token_start      = false;
        continue;
      }
    }

    switch (byte) {
    case '\\':
      if (position < source.length) {
        if (source[position++] == '\n') continue;
        is_token_start      = false;
        is_command_position = false;
        previous_byte       = byte;
        continue;
      }

      break;

    case '$':
      if (position < source.length &&
          (source[position] == '{' || source[position] == '('))
      {
        let const nested =
            scan_dollar_group(source, position, false, rules, nesting_depth,
                              was_nesting_too_deep);

        if (!nested.has_value()) return None;
        position            = *nested;
        previous_byte       = source[position - 1];
        is_token_start      = false;
        is_command_position = false;
        continue;
      }
      if (position < source.length && source[position] == '[' &&
          rules.has_ansi_c_quotes)
      {
        let const end = scan_arithmetic_end(source, position + 1, ']');

        if (end.has_value()) {
          position            = *end;
          previous_byte       = ']';
          is_token_start      = false;
          is_command_position = false;
          continue;
        }
      }

      break;

    case '\'':
    case '"':
    case '`':
      quote               = byte;
      is_ansi_c_quote     = byte == '\'' && previous_byte == '$';
      previous_byte       = byte;
      is_token_start      = false;
      is_command_position = false;
      continue;

    case '#':
      if (has_shell_commands && is_token_start && pattern_depth == 0) {
        while (position < source.length && source[position] != '\n') {
          position++;
        }

        previous_byte = '#';
        continue;
      }

      break;

    case '\n':
      position =
          skip_balanced_scan_heredoc_bodies(source, position, pending_heredocs);
      pending_heredocs.clear();

      previous_byte       = '\n';
      is_command_position = true;
      is_token_start      = true;
      continue;

    case '(':
      if (is_token_start && rules.has_ansi_c_quotes &&
          position < source.length && source[position] == '(')
      {
        let const end = scan_arithmetic_end(source, position + 1, ')');

        if (end.has_value()) {
          position            = *end;
          previous_byte       = ')';
          is_token_start      = true;
          is_command_position = false;
          continue;
        }
      }
      break;

    case '>':
    case '<':
      if (position < source.length && source[position] == '(') {
        let const end = scan_balanced_shell_region(source, position + 1, ')',
                                                   nesting_depth + 1,
                                                   was_nesting_too_deep, rules);
        if (!end.has_value()) return None;
        position            = *end;
        previous_byte       = ')';
        is_token_start      = false;
        is_command_position = false;
        continue;
      }
      if (byte == '>') break;

      if (position + 1 < source.length && source[position] == '<' &&
          source[position + 1] == '<')
      {
        position += 2;
        previous_byte  = '<';
        is_token_start = true;
        continue;
      }

      if (has_shell_commands && position < source.length &&
          source[position] == '<')
      {
        let const tail = read_heredoc_operator_tail(source, position + 1);

        position = tail.word_end;

        let const delimiter_word = source.substring_of_length(
            tail.word_start, tail.word_end - tail.word_start);
        is_token_start = delimiter_word.is_empty();
        if (!is_token_start) {
          let delimiter =
              unquote_heredoc_delimiter(delimiter_word, heap_allocator());
          pending_heredocs.push(
              PendingHeredoc{steal(delimiter), tail.should_strip_tabs,
                             heredoc_word_joins_lines(delimiter_word)});
        }

        previous_byte = source[position - 1];
        continue;
      }

      break;

    default: break;
    }

    if (byte == opening_byte) {
      depth++;
      is_command_position = true;
    } else if (byte == closing_byte) {
      if (is_case_pattern_expected && !case_pattern_depths.is_empty() &&
          depth == case_pattern_depths.back())
      {
        is_case_pattern_expected = false;
        is_command_position      = true;
        previous_byte            = byte;
        is_token_start           = true;
        continue;
      }

      depth--;
      if (depth == 0) return position;
    }

    if (byte == ';' || byte == '&' || byte == '|') {
      is_command_position = true;

      if (byte == ';' && !case_pattern_depths.is_empty() &&
          position < source.length &&
          (source[position] == ';' || source[position] == '&'))
      {
        is_case_pattern_expected = true;
      }
    } else if (byte == '{' || byte == '}' || byte == '!') {
      is_command_position = true;
    } else if (!is_whitespace(byte) && byte != opening_byte &&
               byte != closing_byte)
    {
      is_command_position = false;
    }

    previous_byte  = byte;
    is_token_start = pattern_depth == 0 && !is_part_of_identifier(byte);
  }

  return None;
}

} /* namespace lexer */

} /* namespace koshka */
