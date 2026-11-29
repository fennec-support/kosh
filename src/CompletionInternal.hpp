/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file declares private completion scanners, token bounds, quoting,
 * candidate collection, and cache helpers shared by completion source files.
 * It keeps implementation-only types out of the public Completion interface.
 */

#pragma once

#include "Completion.hpp"
#include "Eval.hpp"
#include "base/Allocator.hpp"
#include "base/Arena.hpp"
#include "base/Containers.hpp"
#include "base/HashSet.hpp"
#include "base/String.hpp"
#include "base/StringView.hpp"

namespace koshka {

namespace utils {
struct DecodedShellWord;
struct leading_expansion;
} /* namespace utils */

namespace completion::internal {

extern BumpArena COMPLETION_ARENA;
extern BumpArena HIGHLIGHT_ARENA;
extern usize     DEBUG_HIGHLIGHT_INPUT_BYTE_COUNT;

inline fn
completion_allocator() wontthrow -> Allocator
{
  return bump_allocator(COMPLETION_ARENA);
}

static pure alwaysinline fn
is_blank(char byte) wontthrow -> bool
{
  return byte == ' ' || byte == '\t';
}

static pure alwaysinline fn
skip_blanks(StringView text, usize from) wontthrow -> usize
{
  while (from < text.length && is_blank(text[from])) {
    from++;
  }

  return from;
}

struct token_bounds
{
  usize start;
  usize end;
};

struct path_token
{
  StringView directory_part;
  StringView basename_part;
};

pure fn
quoted_run_end(StringView line, usize position) wontthrow -> usize;
pure fn
find_token_bounds(StringView line,
                  usize      cursor,
                  bool       should_stop_at_shell_operator = false) wontthrow
    -> token_bounds;
pure fn
is_active_token_boundary(StringView line, usize position) wontthrow -> bool;
fn
is_in_command_position(StringView line, usize token_start) wontthrow -> bool;
/* whether the word before a command-position token is the builtin command,
   so only builtins can follow. */
fn
is_after_builtin_prefix(StringView line, usize token_start) wontthrow -> bool;
pure fn
command_segment_start(StringView line, usize cursor) wontthrow -> usize;
/* the byte after the last of the command segment that holds position, where
   an unquoted separator or parenthesis ends it. */
pure fn
command_segment_end(StringView line, usize position) wontthrow -> usize;

pure fn
split_path_token(StringView token) wontthrow -> path_token;
pure fn
trim_editor_path_root(StringView directory) wontthrow -> StringView;
pure fn
path_candidate_needs_quoting(StringView candidate) wontthrow -> bool;
fn
quote_path_candidate(StringView candidate) throws -> String;
fn
append_with_quoted_controls(String &candidate, StringView text) throws
    -> void;

pure fn
shell_syntax_candidate_is_unchanged(StringView                     raw_token,
                                    const utils::DecodedShellWord &decoded_word,
                                    StringView decoded_candidate,
                                    bool       should_quote_words) wontthrow -> bool;
fn
rebuild_shell_syntax_candidate(StringView                     raw_token,
                               const utils::DecodedShellWord &decoded_word,
                               StringView                     decoded_candidate,
                               bool should_quote_words = true) throws
    -> String;

fn
resolve_listing_directory(
    StringView                      directory_part,
    const Path                     &base_directory,
    EvalContext                    &context,
    const utils::leading_expansion &leading) throws -> Path;

fn
command_word_of(StringView line) wontthrow -> StringView;
pure fn
token_has_glob_metacharacter(StringView token) wontthrow -> bool;
fn
resolve_completion_alias(StringView   command,
                         EvalContext &context) throws -> String;
fn
resolve_completion_command(StringView   command,
                           EvalContext &context) throws -> String;

fn
split_completion_words(StringView line,
                       usize      cursor,
                       usize     &cword) throws -> ArrayList<String>;

fn
best_tier_matches(StringView                   token,
                  const ArrayList<StringView> &names) throws
    -> ArrayList<String>;

pure fn
word_is_function_name(StringView word) wontthrow -> bool;
pure fn
word_defines_function(StringView line, usize word_end, usize end) wontthrow
    -> bool;
fn
advance_shell_keyword_state(StringView                     word,
                            usize                          frame_depth,
                            completion::ShellLexicalState &state) throws
    -> Maybe<bool>;

/* the minimum byte distance between recorded highlight restart points. */
constexpr usize HIGHLIGHT_RESTART_GAP_BYTE_COUNT = 4096;

struct highlight_restart_sink
{
  ArrayList<highlight_restart> *restarts;
  usize                         last_position;
};

fn
scan_highlight_range(
    StringView                 line,
    usize                      begin,
    usize                      end,
    EvalContext               &context,
    ArrayList<highlight_span> &spans,
    HashSet                   &line_variable_names,
    HashSet                   &function_names,
    bool                       should_stop_at_closing_parenthesis = false,
    highlight_restart_sink    *restart_sink = nullptr) throws -> usize;

fn
second_word_of(StringView line) wontthrow -> Maybe<StringView>;
fn
manpage_text_for(StringView page_name, EvalContext &context) throws
    -> StringView;
fn
help_text_of(StringView command, EvalContext &context) throws
    -> StringView;

fn
complete_from_man_subcommands(StringView                  line,
                              StringView                  token,
                              usize                       token_start,
                              EvalContext                &context,
                              completion::completion_mode mode) throws
    -> Maybe<ArrayList<String>>;
fn
complete_from_manpage(StringView                  line,
                      StringView                  token,
                      EvalContext                &context,
                      StringMap<String>          &descriptions,
                      completion::completion_mode mode) throws
    -> Maybe<ArrayList<String>>;
fn
complete_from_help(StringView                  line,
                   StringView                  token,
                   usize                       token_start,
                   EvalContext                &context,
                   StringMap<String>          &descriptions,
                   completion::completion_mode mode) throws
    -> Maybe<ArrayList<String>>;
fn
complete_from_help_subcommands(StringView                  line,
                               StringView                  token,
                               usize                       token_start,
                               EvalContext                &context,
                               StringMap<String>          &descriptions,
                               completion::completion_mode mode) throws
    -> Maybe<ArrayList<String>>;

fn
complete_from_process_arguments(StringView                  line,
                                StringView                  token,
                                usize                       token_start,
                                completion::completion_mode mode) throws
    -> Maybe<ArrayList<String>>;
fn
complete_from_tools_with_targets(
    StringView                  line,
    StringView                  token,
    usize                       token_start,
    EvalContext                &context,
    completion::completion_mode mode) throws
    -> Maybe<ArrayList<String>>;
fn
complete_from_builtin_flags(StringView                  line,
                            StringView                  token,
                            usize                       token_start,
                            EvalContext                &context,
                            completion::completion_mode mode,
                            bool                       &is_tier_ranked) throws
    -> Maybe<ArrayList<String>>;
fn
complete_from_spec(StringView                  line,
                   StringView                  token,
                   usize                       cursor,
                   EvalContext                &context,
                   StringMap<String>          &descriptions,
                   completion::completion_mode mode,
                   u32 &option_mask) throws -> Maybe<ArrayList<String>>;
fn
complete_from_initial_word_spec(StringView                  line,
                                StringView                  token,
                                usize                       cursor,
                                bool                        is_line_empty,
                                EvalContext                &context,
                                StringMap<String>          &descriptions,
                                completion::completion_mode mode,
                                u32                        &option_mask) throws
    -> Maybe<ArrayList<String>>;

struct completion_command_range
{
  usize start;
  usize end;
};

struct shell_lexical_scan_target
{
  usize                    cursor;
  completion_command_range range;
  usize                    frame_depth{0};
  bool                     should_stop_at_token_boundary{false};
};

fn
advance_shell_lexical_state(
    StringView                     source,
    usize                          end,
    completion::ShellLexicalState &state,
    shell_lexical_scan_target     *target = nullptr) throws -> void;

fn
command_substitution_range(StringView line, usize cursor) throws
    -> completion_command_range;

/* the start of the line that holds cursor, or of the first line a backslash
   continues onto it, when that line starts outside quotes, comments,
   heredocs, and substitutions. otherwise the start of the last such line. */
fn
statement_line_start(StringView line, usize cursor) throws -> usize;

fn
collect_case_pattern_ends(
    StringView                                      line,
    SortedArrayList<usize, OrderComparator<usize>> &positions) throws
    -> void;

} /* namespace completion::internal */

} /* namespace koshka */
