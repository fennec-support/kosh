/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file declares completion results, matching and tab-selector modes,
 * selector-name conversion, lexical construct state, highlight spans, and the
 * incremental highlight cache. The editor and language server share this
 * interface. Individual providers remain private.
 */

#pragma once

#include "Heredoc.hpp"
#include "Highlight.hpp"
#include "MimicMood.hpp"
#include "base/Arena.hpp"
#include "base/Common.hpp"
#include "base/HashSet.hpp"
#include "base/Maybe.hpp"
#include "base/Path.hpp"
#include "base/StaticStringMap.hpp"
#include "base/String.hpp"
#include "base/StringMap.hpp"
#include "base/StringView.hpp"
#include "platform/Platform.hpp"

namespace koshka {

class EvalContext;

enum class tab_selector_mode : u8
{
  Interactive,
  External,
  Plain,
};

inline pure fn
parse_tab_selector_name(StringView name) throws
    -> Maybe<tab_selector_mode>
{
  static constexpr static_string_entry<tab_selector_mode>
      TAB_SELECTOR_ENTRIES[] = {
          {SSK("interactive"), tab_selector_mode::Interactive},
          {SSK("external"),    tab_selector_mode::External   },
          {SSK("plain"),       tab_selector_mode::Plain      },
  };
  static constexpr StaticStringMap TAB_SELECTORS{TAB_SELECTOR_ENTRIES};

  return TAB_SELECTORS.find(name);
}

inline pure fn
tab_selector_name(tab_selector_mode selector) wontthrow -> StringView
{
  switch (selector) {
  case tab_selector_mode::Interactive: return "interactive";
  case tab_selector_mode::External:    return "external";
  case tab_selector_mode::Plain:       return "plain";
  }

  return "interactive";
}

namespace completion {

enum class completion_mode : u8
{
  Ghost,
  Listing,
};

enum class completion_origin : u8
{
  Other,
  EditorTab,
  EditorMenu,
};

enum class command_match_mode : u8
{
  Prefix,
  Glob,
};

enum class completion_filesystem_mode : u8
{
  Files,
  Directories,
};

/* complete() resets completion-arena storage from the previous gather.
   callers consume or copy arena-backed candidates, descriptions, preview
   paths, and prefix text before the next call. */
struct completion_result
{
  ArrayList<String> candidates;
  StringMap<String> descriptions{heap_allocator()};
  String            longest_common_prefix;
  usize             candidate_count;
  usize             source_candidate_scan_count;
  usize             materialized_candidate_count;
  usize             token_start;
  usize             token_end;
  StringMap<Path>   preview_paths{heap_allocator()};
  bool              is_command_position : 1 {false};
  bool              is_tier_ranked : 1 {false};
  bool              is_space_suppressed : 1 {false};
  bool              is_spec_completion : 1 {false};
  bool              is_initial_insert : 1 {false};
  bool              can_search_paths : 1 {false};
  bool              is_path_completion : 1 {false};
  ArrayList<bool>   glob_row_is_directory{heap_allocator()};
};

fn
complete(StringView                   line,
         usize                        cursor,
         EvalContext                 &context,
         const Path                  &base_directory,
         const ArrayList<StringView> *extra_command_names            = nullptr,
         bool            should_complete_external_arguments_in_posix = false,
         completion_mode mode = completion_mode::Ghost,
         const ArrayList<StringView> *extra_variable_names = nullptr,
         bool                         is_interactive_menu = false,
         completion_origin            origin = completion_origin::Other) throws
    -> completion_result;

fn
editor_path_search_start(StringView   token,
                         EvalContext &context,
                         const Path  &base_directory) throws -> usize;

enum class editor_path_tier : u8
{
  Basename,
  FoldedBasename,
  Prefix,
  FoldedPrefix,
  PathPrefix,
  FoldedPathPrefix,
  Subsequence,
  NoMatch,
};

struct editor_path_entry
{
  usize            basename_start;
  u32              parent_id;
  u16              basename_length;
  editor_path_tier tier;
  bool             is_directory : 1;
  bool             needs_quoting : 1;
};

struct editor_path_rank_block
{
  u32 first_row;
  u32 first_id;
};

struct editor_path_tier_index
{
  ArrayList<editor_path_rank_block> blocks{heap_allocator()};
  usize                             count{0};
};

struct editor_path_search
{
  ArrayList<u32>                    directories{heap_allocator()};
  ArrayList<editor_path_entry>      entries{heap_allocator()};
  ArrayList<u32>                    matches{heap_allocator()};
  editor_path_tier_index tiers[static_cast<usize>(editor_path_tier::NoMatch)];
  String                            basenames{heap_allocator()};
  String                            root{heap_allocator()};
  String                            directory{heap_allocator()};
  String                            query{heap_allocator()};
  String                            relative{heap_allocator()};
  String                            candidate{heap_allocator()};
  String                            comparison{heap_allocator()};
  ArrayList<u32>                    ancestry{heap_allocator()};
  os::DirectoryCursor               children;
  usize                             raw_directory_length{0};
  usize                             directory_length{0};
  usize                             next_directory_index{0};
  usize                             scanned_count{0};
  usize                             heap_first{0};
  usize                             heap_count{0};
  u32                               directory_id{0};
  editor_path_tier                  best_tier{editor_path_tier::Subsequence};
  bool                              is_sorted{false};
  bool                              is_raw{false};
};

fn
editor_path_row_id(const editor_path_search &search, usize row)
    wontthrow -> u32;
fn
editor_path_row_of(const editor_path_search &search,
                   u32                       id,
                   usize                     previous_row) wontthrow -> usize;
fn
editor_path_row_name(editor_path_search &search, usize row) throws
    -> const char *;

fn
search_editor_path(StringView          token,
                   EvalContext        &context,
                   const Path         &base_directory,
                   usize              &query_start,
                   editor_path_search &search) throws -> bool;

fn
search_raw_editor_paths(StringView          token,
                        usize               root_length,
                        EvalContext        &context,
                        const Path         &base_directory,
                        editor_path_search &search) throws -> bool;

fn
complete_editor_path_siblings(StringView       token,
                              EvalContext     &context,
                              const Path      &base_directory,
                              StringMap<Path> &preview_paths) throws
    -> ArrayList<String>;

fn
complete_command_names(StringView                   token,
                       EvalContext                 &context,
                       const ArrayList<StringView> *extra_command_names,
                       command_match_mode           match_mode,
                       bool                         is_builtin_only = false) throws
    -> ArrayList<String>;

fn
warm_cdpath_indexes(EvalContext &context) throws -> void;

fn
complete_command_names_by_prefix(StringView   token,
                                 EvalContext &context) throws
    -> ArrayList<String>;

fn
complete_filesystem_names_by_prefix(
    StringView                 token,
    EvalContext               &context,
    const Path                &base_directory,
    completion_filesystem_mode mode =
        completion_filesystem_mode::Files) throws -> ArrayList<String>;

fn
compute_longest_common_prefix(const ArrayList<String> &candidates,
                              bool                     should_ignore_ascii_case) throws
    -> String;

fn
collect_compgen_candidates(EvalContext      &context,
                           u32               action_mask,
                           Maybe<StringView> glob_pattern,
                           StringView        word) throws -> ArrayList<String>;

fn
remove_compgen_filtered(EvalContext       &context,
                        StringView         filter_pattern,
                        StringView         word,
                        ArrayList<String> &candidates) throws -> void;

class ScopedCompletionScratch
{
public:
  ScopedCompletionScratch() throws;
  ~ScopedCompletionScratch();

  ScopedCompletionScratch(const ScopedCompletionScratch &) = delete;
  ScopedCompletionScratch &
  operator=(const ScopedCompletionScratch &) = delete;

private:
  BumpArena::arena_mark m_saved;
};

enum class shell_lexical_frame_kind : u8
{
  command,
  backtick,
  arithmetic,
  bracket_arithmetic,
  parameter,
};

enum class highlight_construct : u8
{
  if_,
  while_until,
  for_,
  case_,
  function,
  conditional,
};

enum class highlight_construct_phase : u8
{
  condition,
  body,
  for_variable,
  for_in,
  for_do,
  function_name,
};

struct shell_lexical_construct
{
  usize                     frame_depth;
  highlight_construct       kind;
  highlight_construct_phase phase;
};

struct shell_lexical_frame
{
  usize                    body_start;
  usize                    group_depth;
  usize                    case_depth{0};
  usize                    array_value_group_depth{0};
  shell_lexical_frame_kind kind;
  char                     parent_quote;
  bool                     has_seen_case_keyword{false};
  bool                     is_case_pattern_expected{false};
  bool                     is_command_position{true};
  bool                     is_in_array_value{false};
  u8                       case_pattern_group_depth{0};
  bool                     is_case_pattern_parenthesized{false};
};

static_assert(sizeof(usize) != 8 || sizeof(shell_lexical_frame) == 40);

struct ShellLexicalState
{
  explicit ShellLexicalState(Allocator allocator)
      : frames{allocator}, pending_heredocs{allocator}, constructs{allocator}
  {}

  ArrayList<shell_lexical_frame>     frames;
  ArrayList<lexer::PendingHeredoc>   pending_heredocs;
  ArrayList<shell_lexical_construct> constructs;
  shell_lexical_frame root_frame{0, 0, 0, 0, shell_lexical_frame_kind::command,
                                 0};
  usize               source_position{0};
  usize               active_heredoc_index{0};
  char                quote{0};
  bool                is_in_ansi_c_quote{false};
  bool                is_in_comment{false};
  bool                is_in_heredoc{false};
};

class ShellHighlightCache
{
public:
  explicit ShellHighlightCache(Allocator allocator) wontthrow
      : m_source{allocator}, m_pieces{allocator}, m_line_spans{allocator},
        m_allocator{allocator}
  {}

  /* Source comparison and scanning run once before a document traversal.
     spans_for() also prepares independently supplied source buffers. */
  fn
  prepare_source(StringView source, EvalContext &context) throws
      -> void;
  /* the returned list belongs to this cache. its contents are overwritten by
     the next spans_for_line() or spans_for() call. */
  fn
  spans_for_line(usize line_start, usize line_end) throws
      -> const ArrayList<highlight_span> *;

  fn
  spans_for(StringView   source,
            usize        line_start,
            usize        line_end,
            EvalContext &context) throws
      -> const ArrayList<highlight_span> *;

private:
  String                    m_source;
  ArrayList<highlight_span> m_pieces;
  ArrayList<highlight_span> m_line_spans;
  Allocator                 m_allocator;
  mimic_mood                m_mood{mimic_mood::Default};
};

fn
highlight_line(StringView line, EvalContext &context) throws
    -> ArrayList<highlight_span>;

/* a line start where the highlight scan holds no open construct, with the
   assigned variables and the functions it collected before it. A scan that
   starts there colors the rest as a scan from the start does. */
struct highlight_restart
{
  usize   position;
  HashSet variable_names;
  HashSet function_names;
};

/* highlights line from begin, which is 0 or the position of restart, and adds
   the restart points the scan passes to restarts. */
fn
highlight_line_from(StringView                    line,
                    const highlight_restart      *restart,
                    EvalContext                  &context,
                    ArrayList<highlight_restart> &restarts) throws
    -> ArrayList<highlight_span>;

enum class typed_pair_role : u8
{
  none,
  opens,
  closes,
};

fn
classify_typed_pair_byte(StringView line,
                         usize      cursor,
                         char       byte) throws -> typed_pair_role;

fn
find_matching_bracket(StringView                       line,
                      const ArrayList<highlight_span> &spans,
                      usize cursor) throws -> Maybe<bracket_pair>;

fn
append_highlighted_range(String                          &output,
                         StringView                       text,
                         const ArrayList<highlight_span> &spans,
                         usize                            range_start,
                         usize                            range_end,
                         const highlight_theme           &theme) throws -> void;

fn
append_highlighted_source(String                &output,
                          StringView             source,
                          EvalContext           &context,
                          const highlight_theme &theme) throws -> void;

#if !defined NDEBUG
pure fn
debug_highlight_input_byte_count() wontthrow -> usize;
pure fn
debug_shell_lexical_scan_byte_count() wontthrow -> usize;
fn
debug_diagnostic_cache_is_stable(EvalContext &context) throws -> bool;
#endif

fn
command_word_resolves(StringView line, EvalContext &context) throws
    -> bool;

fn
compose_command_hint(StringView   line,
                     usize        cursor,
                     EvalContext &context,
                     String      &out) throws -> bool;

struct idle_documentation_progress
{
  bool did_finish_load{false};
  bool is_loading{false};
};

fn
step_idle_documentation(StringView   line,
                        usize        cursor,
                        EvalContext &context,
                        bool         should_start_load) throws
    -> idle_documentation_progress;

fn
abandon_idle_documentation() throws -> void;

struct documentation_pending
{};

using slow_gather_notice = void (*)();

fn
set_slow_gather_notice(slow_gather_notice notice) wontthrow -> void;
fn
notice_slow_gather() wontthrow -> void;

class ScopedDocumentationDeferral
{
public:
  explicit ScopedDocumentationDeferral(bool should_defer) wontthrow;
  ~ScopedDocumentationDeferral();

  ScopedDocumentationDeferral(const ScopedDocumentationDeferral &) = delete;
  ScopedDocumentationDeferral &
  operator=(const ScopedDocumentationDeferral &) = delete;

private:
  bool m_was_deferring;
};

fn
describe_syntax_problem(StringView line,
                        usize      cursor,
                        mimic_mood mood,
                        String    &out) throws -> bool;

fn
describe_analysis_finding(StringView   line,
                          EvalContext &context,
                          String      &out) throws -> bool;

} /* namespace completion */

} /* namespace koshka */
