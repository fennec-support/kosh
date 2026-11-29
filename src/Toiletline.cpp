/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the shell interface to the vendored interactive
 * editor. It owns prompts, history, completion, highlighting, key handling,
 * and terminal-state integration. This implementation is compiled when the
 * editor is enabled, and ToiletlineStubs provides the same interface for
 * KOSH_NO_TOILETLINE builds.
 */

/* the toiletline configuration macros are defined here, so Toiletline.hpp is
   not included. */

#include "CLI.hpp"
#include "CLIColors.hpp"
#include "Completion.hpp"
#include "CompletionInternal.hpp"
#include "Errors.hpp"
#include "Eval.hpp"
#include "ExecContext.hpp"
#include "Formatter.hpp"
#include "Koshconf.hpp"
#include "Koshkit.hpp"
#include "Lexer.hpp"
#include "Options.hpp"
#include "ToiletlineHistory.hpp"
#include "base/Allocator.hpp"
#include "base/Debug.hpp"
#include "base/ErrorOr.hpp"
#include "base/Path.hpp"
#include "base/Trace.hpp"
#include "platform/Platform.hpp"
#include "util/Utils.hpp"

namespace toiletline {
fn
decode_prompt(koshka::StringView         prompt,
              const koshka::EvalContext &context,
              bool                       should_quote) throws -> koshka::String;
fn
get_default_prompt_template() -> koshka::String;

enum class edit_mode : u8
{
  Emacs,
  Vi,
  ViNormal,
};

fn
get_codepoint_byte_offset(const char *bytes,
                          usize       byte_length,
                          usize       codepoint_index) -> usize;

fn
get_escape_sequence_end(koshka::StringView text, usize byte_offset) -> usize;

fn
get_utf8_length(const char *bytes, usize byte_count) -> usize;

} /* namespace toiletline */

#if !defined KOSH_NO_TOILETLINE

namespace {

constexpr usize TL_ALLOC_HEADER = 16;

fn
tl_block_base(opaque *payload) -> char *
{
  return static_cast<char *>(payload) - TL_ALLOC_HEADER;
}

fn
tl_block_capacity(opaque *payload) -> usize &
{
  return *reinterpret_cast<usize *>(tl_block_base(payload));
}

fn
tl_arena_malloc(usize length) -> opaque *
{
  if (length > static_cast<usize>(-1) - TL_ALLOC_HEADER) return nullptr;

  let const allocation_length = length + TL_ALLOC_HEADER;
  let const base              = static_cast<char *>(
      koshka::heap_allocator().raw_alloc(allocation_length, alignof(char)));
  if (base == nullptr) return nullptr;

  *reinterpret_cast<usize *>(base) = length;

  return base + TL_ALLOC_HEADER;
}

fn
tl_arena_free(opaque *pointer) -> void
{
  if (pointer == nullptr) return;

  let const allocation_length = tl_block_capacity(pointer) + TL_ALLOC_HEADER;
  koshka::heap_allocator().free_array(tl_block_base(pointer),
                                      allocation_length);
}

fn
tl_arena_realloc(opaque *pointer, usize length) -> opaque *
{
  if (pointer == nullptr) return tl_arena_malloc(length);

  let const old_capacity = tl_block_capacity(pointer);
  if (old_capacity >= length) return pointer;

  let const fresh = tl_arena_malloc(length);
  if (fresh == nullptr) return nullptr;
  memcpy(fresh, pointer, old_capacity);
  tl_arena_free(pointer);

  return fresh;
}

#define TL_MALLOC  tl_arena_malloc
#define TL_REALLOC tl_arena_realloc
#define TL_FREE    tl_arena_free
#define TL_ABORT() GUARANTEE(false, "Toiletline allocation failed")

#define TL_NO_SUSPEND
#define TL_CTRL_Z_UNDO
/* the large editor buffers stay outside thread-local storage. */
#define TL_SHARED_EDITOR_BUFFERS
#if defined KOSH_VENDORED_REGEX
#define TL_REGEX_HEADER "../../vendor/regex/regex.h"
#endif
#define TL_ASSERT           GUARANTEE
#define TL_HISTORY_MAX_SIZE (1024 * 4)
#define TL_STRING_MAX_LEN   65535

} /* namespace */

#define TOILETLINE_IMPLEMENTATION
#if K_COMPILER_IS(K_CLANG | K_GCC)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "toiletline/toiletline.h"
#if K_COMPILER_IS(K_CLANG | K_GCC)
#pragma GCC diagnostic pop
#endif

static_assert(toiletline::HISTORY_RECORD_MAX_DECODED_BYTE_COUNT ==
              ITL_STRING_MAX_LEN);
static_assert(toiletline::HISTORY_ENTRY_MAX_BYTE_COUNT ==
              ITL_HISTORY_ENTRY_MAX_BYTES);

#if !defined NDEBUG
namespace toiletline {

fn
get_width_interval(bool is_wide, usize index, u32 &first, u32 &last) -> bool;

} /* namespace toiletline */

template <usize Count>
static fn
does_width_table_match(bool is_wide,
                       const itl_cp_interval_t (&intervals)[Count]) -> bool
{
  u32 first = 0;
  u32 last  = 0;

  for (usize i = 0; i < Count; i++) {
    if (!toiletline::get_width_interval(is_wide, i, first, last)) return false;
    if (first != intervals[i].first || last != intervals[i].last) return false;
  }

  return !toiletline::get_width_interval(is_wide, Count, first, last);
}

/* a debug build checks at startup that the width tables in
   ToiletlineCommon.cpp copy the ones of the vendored editor. */
[[maybe_unused]] static const bool ARE_WIDTH_TABLES_COPIED = [] {
  ASSERT(does_width_table_match(false, itl_zero_width_intervals));
  ASSERT(does_width_table_match(true, itl_wide_intervals));

  return true;
}();
#endif

namespace {

static fn
restore_terminal_for_exit() wontthrow -> void
{
  if (!::itl_g_entered_raw_mode) return;

#if K_PLATFORM_IS K_WIN32
  if (::itl_g_full_screen) {
    static constexpr char leave_screen[] = ITL_MOUSE_OFF "\x1b[?1049l";

    unused(::itl_tty_write(leave_screen, sizeof(leave_screen) - 1));
  }
  if (::itl_g_vi_cursor_shape != ITL_VI_CURSOR_DEFAULT_SHAPE)
    unused(::itl_tty_write("\x1b[0 q", 5));

  unused(SetConsoleMode(KOSH_STDIN, ::itl_g_original_tty_in_mode));
  unused(SetConsoleMode(KOSH_STDOUT, ::itl_g_original_tty_out_mode));
  unused(SetConsoleCP(::itl_g_original_tty_cp));
  unused(SetConsoleOutputCP(::itl_g_original_tty_output_cp));
  unused(_setmode(STDIN_FILENO, ::itl_g_original_mode));
#else
  ::tl_restore_terminal_for_exit();
#endif
  ::itl_g_entered_raw_mode = false;
}

enum class selector_outcome : u8;

/* the byte distance between the codepoint marks of the highlight cache. */
constexpr usize CODEPOINT_MARK_BYTE_COUNT = 4096;

static fn
kosh_completion_preview(const char *,
                        const char  *detail_key,
                        const char **heading,
                        const char **footer,
                        const char **marker,
                        size_t      *entry_row_count,
                        size_t      *entry_count,
                        int         *is_file_description) -> const char *;

static fn
reset_preview_cache() -> void;

struct CompletionSession
{
  koshka::EvalContext                   *context{nullptr};
  const koshka::Path                    *base_directory{nullptr};
  koshka::completion::completion_result *result{nullptr};
  koshka::ArrayList<const char *> candidate_pointers{koshka::heap_allocator()};
  koshka::ArrayList<const char *> description_pointers{
      koshka::heap_allocator()};
  koshka::ArrayList<const char *> detail_key_pointers{koshka::heap_allocator()};
  koshka::completion::editor_path_search path_search;
  bool                                   is_highlight_color_enabled{false};
  bool                                   should_show_hints{true};
  bool                                   should_show_diagnostics{true};
  bool                                   has_pending_gather{false};
  koshka::tab_selector_mode              tab_selector{
      koshka::tab_selector_mode::Interactive};

  fn
  attach_prompt(const koshka::Path                    *directory,
                koshka::completion::completion_result *storage) -> void
  {
    base_directory        = directory;
    result                = storage;
    has_highlighted_spans = false;
  }

  fn
  detach_prompt() -> void
  {
    base_directory        = nullptr;
    result                = nullptr;
    has_analyzed_line     = false;
    has_idle_settled_line = false;
    analyzed_line.clear();
    analysis_finding.clear();
    reset_preview_cache();
    path_search = {};
  }

  fn
  run_selector(koshka::completion::completion_result &out_result,
               usize token_codepoint_count) throws -> selector_outcome;
  fn
  select_history(const char *const *entries,
                 size_t             count,
                 const char       **out_selected) -> int;
  fn
  set_path_details(tl_completion *out) throws -> void;
  fn
  complete(const char    *buffer,
           size_t         cursor,
           tl_completion *out,
           int            is_for_listing) -> int;
  fn
  highlight(const char         *buffer,
            tl_highlight       *out,
            koshka::EvalContext *highlight_context) -> int;
  fn
  validate_ghost(const char *entry) const -> int;
  fn
  hint(const char *buffer, size_t cursor) -> const char *;
  fn
  idle(const char *buffer, size_t cursor) -> int;

  koshka::String     hint_row{koshka::heap_allocator()};
  koshka::String     preview_key{koshka::heap_allocator()};
  koshka::String     preview_text{koshka::heap_allocator()};
  koshka::String     preview_heading{koshka::heap_allocator()};
  koshka::String     preview_footer{koshka::heap_allocator()};
  koshka::String     sibling_parent{koshka::heap_allocator()};
  const char        *preview_marker{nullptr};
  usize              preview_entry_row_count{0};
  usize              preview_entry_count{0};
  bool               is_preview_file_description{false};
  koshka::String     syntax_checked_line{koshka::heap_allocator()};
  koshka::String     syntax_problem{koshka::heap_allocator()};
  koshka::mimic_mood syntax_checked_mood{koshka::mimic_mood::Default};
  bool               has_syntax_checked_line{false};
  bool               was_syntax_checked_at_line_end{false};
  koshka::String     analyzed_line{koshka::heap_allocator()};
  /* the line and caret of the last idle documentation step that started no
     load, so the same line does not look for one again. */
  koshka::String idle_settled_line{koshka::heap_allocator()};
  usize          idle_settled_cursor{0};
  bool           has_idle_settled_line{false};
  koshka::String analysis_finding{koshka::heap_allocator()};
  bool           has_analyzed_line{false};
  koshka::String highlighted_line{koshka::heap_allocator()};
  koshka::ArrayList<koshka::highlight_span> highlighted_spans{
      koshka::heap_allocator()};
  koshka::ArrayList<koshka::completion::highlight_restart> highlighted_restarts{
      koshka::heap_allocator()};
  /* entry i holds the codepoint count of the first i * 4096 bytes of
     highlighted_line, filled when the spans are scanned. */
  koshka::ArrayList<usize> highlighted_codepoint_marks{
      koshka::heap_allocator()};
  bool  has_highlighted_spans{false};
  char  bracket_styles[4][48]{};
  usize bracket_style_count{0};
};

CompletionSession COMPLETION_SESSION{};

struct file_picker_session
{
  koshka::EvalContext                   *context;
  koshka::Maybe<koshka::Path>            directory;
  koshka::completion::editor_path_search search;
  koshka::String                         parent{koshka::heap_allocator()};
  koshka::String                         quoted{koshka::heap_allocator()};
};

file_picker_session *FILE_PICKER = nullptr;

using path_search_provider = koshka::completion::editor_path_search &(*)();

static fn
get_session_path_search() -> koshka::completion::editor_path_search &
{
  return COMPLETION_SESSION.path_search;
}

static fn
get_picker_path_search() -> koshka::completion::editor_path_search &
{
  return FILE_PICKER->search;
}

template <path_search_provider get_search>
static fn
get_path_row_id(size_t row) -> uint32_t
{
  return koshka::completion::editor_path_row_id(get_search(), row);
}

template <path_search_provider get_search>
static fn
get_path_row_of(uint32_t id, size_t previous_row) -> size_t
{
  return koshka::completion::editor_path_row_of(get_search(), id, previous_row);
}

template <path_search_provider get_search, bool should_return_empty>
static fn
get_path_row_name(size_t row) -> const char *
{
  try {
    return koshka::completion::editor_path_row_name(get_search(), row);
  } catch (...) {
    return should_return_empty ? "" : nullptr;
  }
}

template <path_search_provider get_search, bool should_return_empty>
static fn
set_path_row_callbacks(tl_completion *out) -> void
{
  out->path_row_id   = get_path_row_id<get_search>;
  out->path_row_of   = get_path_row_of<get_search>;
  out->path_row_name = get_path_row_name<get_search, should_return_empty>;
}

constexpr koshka::StringView SELECTOR_COMMAND_VARIABLE{
    "KOSH_FZF_COMPLETION_COMMAND"};
constexpr koshka::StringView SELECTOR_OPTIONS_VARIABLE{
    "KOSH_FZF_COMPLETION_OPTS"};

constexpr koshka::StringView DEFAULT_SELECTOR_COMMAND{"fzf"};
constexpr koshka::StringView DEFAULT_SELECTOR_OPTIONS_WITHOUT_RECORD_FRAMING{
    "--multi --layout=reverse --height=~40% --min-height=3"};

fn
resolve_selector_program_or_report_why_it_cannot_run(
    koshka::EvalContext &context) throws
    -> koshka::ErrorOr<koshka::Path>
{
  if (context.runtime_state().option_is_enabled(
          koshka::shell_option_id::Restricted))
  {
    return koshka::Error{"A restricted shell cannot run a tab selector"};
  }

  let const configured = context.get_variable_value(SELECTOR_COMMAND_VARIABLE);
  if (configured.has_value() && configured->is_empty()) {
    return koshka::Error{SELECTOR_COMMAND_VARIABLE +
                         " is empty and gives no tab selector"};
  }

  let const command_name =
      configured.has_value() ? configured->view() : DEFAULT_SELECTOR_COMMAND;

  let const resolved = context.program_resolver().search(
      command_name, koshka::ProgramResolver::SearchMode::First,
      koshka::ProgramResolver::Requirement::Execution,
      koshka::ProgramResolver::CachePolicy::ReadOnly);

  if (resolved.is_empty()) {
    return koshka::Error{koshka::StringView{"The tab selector '"} +
                         command_name + "' was not found"};
  }

  /* at this point: configured is unset or non-empty, and resolved holds at
     least one match, so resolved[0] is valid. */
  return koshka::Path{resolved[0].text()};
}

fn
selector_failure_note_with_variable_values(
    koshka::EvalContext &context) throws -> koshka::String
{
  let note = koshka::String{koshka::heap_allocator()};

  let const do_append_variable =
      [&note, &context](koshka::StringView name,
                        koshka::StringView fallback) -> void {
    note.append(name);
    note.append(" is ");

    let const value = context.get_variable_value(name);
    if (!value.has_value()) {
      note.append("unset and defaults to '");
      note.append(fallback);
      note.push('\'');

      return;
    }

    note.push('\'');
    note.append(value->view());
    note.push('\'');
  };

  do_append_variable(SELECTOR_COMMAND_VARIABLE, DEFAULT_SELECTOR_COMMAND);
  note.append(", and ");
  do_append_variable(SELECTOR_OPTIONS_VARIABLE,
                     DEFAULT_SELECTOR_OPTIONS_WITHOUT_RECORD_FRAMING);

  note.append(". Set ");
  note.append(SELECTOR_COMMAND_VARIABLE);
  note.append(" to a program that filters the candidates, or choose another "
              "presentation with `koshconf set "
              "completion.menu_style`");

  return note;
}

fn
build_nul_separated_selector_input(
    const koshka::completion::completion_result &result) throws
    -> koshka::String
{
  let       input            = koshka::String{koshka::heap_allocator()};
  let const has_descriptions = result.descriptions.count() > 0;

  for (let const &candidate : result.candidates) {
    input.append(candidate.view());
    if (has_descriptions) {
      if (let const description = result.descriptions.find(candidate.view());
          description.has_value() && !description->is_empty())
      {
        input.push('\t');
        input.append(description->view());
      }
    }
    input.push('\0');
  }

  return input;
}

fn
build_selector_args(koshka::EvalContext &context,
                    const koshka::Path  &program) throws
    -> koshka::ArrayList<koshka::String>
{
  let args = koshka::ArrayList<koshka::String>{koshka::heap_allocator()};

  args.push_managed(program.view());

  args.push_managed("--read0");
  args.push_managed("--print0");

  let const options     = context.get_variable_value(SELECTOR_OPTIONS_VARIABLE);
  let const option_text = options.has_value()
                              ? options->view()
                              : DEFAULT_SELECTOR_OPTIONS_WITHOUT_RECORD_FRAMING;

  for (let const &option :
       context.expand_wordlist_to_fields(option_text, false))
    args.push_managed(option.view());

  return args;
}

/* memory: the returned ArrayList holds a heap copy of each kept record, owned
           by the caller.
   time:   O(reply.length), one pass over reply. */
fn
parse_selector_reply_stripping_descriptions(
    koshka::StringView reply, bool has_descriptions) throws
    -> koshka::ArrayList<koshka::String>
{
  let   selected = koshka::ArrayList<koshka::String>{koshka::heap_allocator()};
  usize start    = 0;

  /* e.g. reply = "a\tdesc\0\0b\n\0", has_descriptions = true
       "a\tdesc" -> "a"; the empty record between NULs is skipped;
       "b\n" -> "b". result: ["a", "b"] */
  for (usize i = 0; i <= reply.length; i++) {
    if (i != reply.length && reply[i] != '\0') {
      continue;
    }

    if (i > start) {
      let record = reply.substring_of_length(start, i - start);

      if (has_descriptions) {
        if (let const tab = record.find_character('\t'); tab.has_value())
          record = record.substring_of_length(0, *tab);
      }

      while (!record.is_empty() && record[record.length - 1] == '\n') {
        record = record.substring_of_length(0, record.length - 1);
      }

      if (!record.is_empty()) selected.push_managed(record);
    }

    start = i + 1;
  }

  return selected;
}

enum class selector_outcome : u8
{
  NotRun,
  Selected,
  Dismissed,
};

constexpr i64 STOPPED_PROGRAM_POLL_NANOS = 100'000'000;

fn
is_continue_signal_supported() throws -> bool
{
  let const continue_signal = koshka::os::signal_number_from_name("CONT");

  return continue_signal.has_value() &&
         koshka::os::is_process_signal_supported(*continue_signal);
}

constexpr usize STOPPED_PROGRAM_CONTINUE_LIMIT = 32;

fn
signal_program_group(koshka::os::process child,
                     koshka::StringView  signal_name) throws -> bool
{
  let const signal_number = koshka::os::signal_number_from_name(signal_name);

  if (!signal_number.has_value() ||
      !koshka::os::is_process_signal_supported(*signal_number))
  {
    return false;
  }

  let const group = koshka::os::process_group_of(child);

  defer { koshka::os::close_process_reference(group); };

  return koshka::os::signal_process(group, *signal_number);
}

fn
is_suspension_status(i32 stop_status) throws -> bool
{
  for (let const name :
       {koshka::StringView{"TSTP"}, koshka::StringView{"STOP"}})
  {
    let const signal_number = koshka::os::signal_number_from_name(name);

    if (signal_number.has_value() && stop_status == 128 + *signal_number) {
      return true;
    }
  }

  return false;
}

fn
continue_stopped_program(koshka::os::process child,
                         i32                 stop_status,
                         usize              &continue_count) throws -> bool
{
  let const should_continue = !koshka::os::INTERRUPT_REQUESTED &&
                              continue_count < STOPPED_PROGRAM_CONTINUE_LIMIT &&
                              is_suspension_status(stop_status);

  if (should_continue && signal_program_group(child, "CONT")) {
    continue_count++;

    return true;
  }

  LOG(Info,
      "ending a picker or editor stopped with status %d after %zu "
      "continues",
      stop_status, continue_count);
  unused(signal_program_group(child, "KILL"));

  return false;
}

fn
wait_for_continued_program(koshka::os::process child) throws -> i32
{
  usize continue_count = 0;

  loop {
    bool      was_stopped = false;
    let const status =
        koshka::os::wait_and_monitor_process(child, &was_stopped);

    if (!was_stopped) return status;
    if (!continue_stopped_program(child, status, continue_count)) {
      unused(koshka::os::reap_process_quietly(child));

      return status;
    }
  }
}

/* memory: captured holds the child output in heap storage, and the caller owns
           the returned String. without a continue signal, the whole output is
           read by read_fd_to_string().
   time:   one read_fd() per readable event. each wait_for_fd_readable() call
           waits up to STOPPED_PROGRAM_POLL_NANOS when no output arrives. the
           loop ends at end of file, or on a failed wait or read. */
fn
read_while_continuing_program(
    koshka::os::descriptor fd,
    koshka::os::process    child,
    koshka::Maybe<i32>    &out_exit_status) throws
    -> koshka::Maybe<koshka::String>
{
  if (!is_continue_signal_supported()) {
    return koshka::os::read_fd_to_string(fd, koshka::heap_allocator());
  }

  let   captured = koshka::String{koshka::heap_allocator()};
  char  buffer[4096];
  usize continue_count = 0;

  loop {
    let const readiness =
        koshka::os::wait_for_fd_readable(fd, STOPPED_PROGRAM_POLL_NANOS);

    if (readiness < 0) return koshka::None;

    if (readiness == 0) {
      if (out_exit_status.has_value()) continue;

      i32       status = 0;
      let const state  = koshka::os::poll_process(child, status);

      if (state == koshka::os::process_state::Stopped) {
        if (!continue_stopped_program(child, status, continue_count)) {
          unused(koshka::os::reap_process_quietly(child));
          out_exit_status = status;
        }
      } else if (state == koshka::os::process_state::Exited ||
                 state == koshka::os::process_state::Lost)
      {
        out_exit_status = status;
      }

      continue;
    }

    let const read_count = koshka::os::read_fd(fd, buffer, sizeof(buffer));

    if (!read_count.has_value()) return koshka::None;
    if (*read_count == 0) return koshka::Maybe<koshka::String>{steal(captured)};

    /* at this point: read_count is nonzero and no read error occurred, so
       buffer holds the new output bytes. */
    captured.append(koshka::StringView{buffer, *read_count});
  }
}

fn
report_selector_failure_above_repainted_prompt(
    koshka::StringView message,
    koshka::StringView note,
    bool               should_hand_back_screen) throws -> void
{
  if (should_hand_back_screen) {
    koshka::flush();
    if (::tl_begin_external_screen() != TL_SUCCESS) return;
    if (::tl_end_external_screen() != TL_SUCCESS) return;
  }

  koshka::show_message(koshka::ErrorWithDetails{message, note}.to_string());
}

fn
run_selector_program(
    koshka::EvalContext               &context,
    koshka::StringView                 input,
    bool                               has_descriptions,
    koshka::ArrayList<koshka::String> &out_selected) throws
    -> selector_outcome
{
  if (!::itl_g_is_active) return selector_outcome::NotRun;
  if (!koshka::os::shell_has_controlling_terminal())
    return selector_outcome::NotRun;

  let const program =
      resolve_selector_program_or_report_why_it_cannot_run(context);

  if (program.is_error()) {
    let const note = selector_failure_note_with_variable_values(context);
    report_selector_failure_above_repainted_prompt(program.error().message(),
                                                   note.view(), true);

    return selector_outcome::NotRun;
  }

  let const &selector_program = program.value();

  let const input_fd = koshka::os::write_to_temp_file(input);

  if (!input_fd.has_value()) return selector_outcome::NotRun;

  let const output_pipe = koshka::os::make_pipe();

  if (!output_pipe.has_value()) {
    koshka::os::close_fd(*input_fd);

    return selector_outcome::NotRun;
  }

  bool is_child_descriptor_pair_owned = true;
  bool is_read_end_open               = true;

  defer {
    if (is_child_descriptor_pair_owned) {
      koshka::os::close_fd(*input_fd);
      koshka::os::close_fd(output_pipe->out);
    }
    if (is_read_end_open) koshka::os::close_fd(output_pipe->in);
  };

  /* at this point: program holds a resolved selector, input_fd and
     output_pipe are open, and the defer above owns them until
     is_child_descriptor_pair_owned is cleared. */
  let arg_locations =
      koshka::ArrayList<koshka::SourceLocation>{koshka::heap_allocator()};
  let selector = koshka::ExecContext::make_from_resolved(
      koshka::SourceLocation{},
      koshka::ResolvedCommand::from_program(
          koshka::Path{selector_program.text()}),
      build_selector_args(context, selector_program), steal(arg_locations));

  selector.in_fd  = *input_fd;
  selector.out_fd = output_pipe->out;

  koshka::flush();
  if (::tl_begin_external_screen() != TL_SUCCESS)
    return selector_outcome::NotRun;

  bool is_editor_suspended = true;

  defer {
    if (is_editor_suspended) unused(::tl_end_external_screen());
  };

  is_child_descriptor_pair_owned = false;

  let const child = koshka::os::execute_program(
      selector, koshka::os::program_execution_options{
                    .fallback = koshka::os::script_fallback_policy::Reject,
                    .handoff  = koshka::os::terminal_handoff::BeforeStart});

  bool is_terminal_lent = true;

  defer {
    if (is_terminal_lent) koshka::os::reclaim_controlling_terminal();
  };

  koshka::Maybe<i32> exit_status = koshka::None;
  let const          captured =
      read_while_continuing_program(output_pipe->in, child, exit_status);

  koshka::os::close_fd(output_pipe->in);
  is_read_end_open = false;

  let const status = exit_status.has_value()
                         ? *exit_status
                         : wait_for_continued_program(child);
  koshka::os::reclaim_controlling_terminal();
  is_terminal_lent                = false;
  koshka::os::INTERRUPT_REQUESTED = 0;

  is_editor_suspended = false;
  if (::tl_end_external_screen() != TL_SUCCESS) return selector_outcome::NotRun;

  if (status != 0) {
    if (status == 1 || status == 130) {
      return selector_outcome::Dismissed;
    }

    let const note = selector_failure_note_with_variable_values(context);

    report_selector_failure_above_repainted_prompt(
        koshka::StringView{"The tab selector '"} + selector_program.view() +
            "' exited with status " +
            koshka::String::from(status, koshka::heap_allocator()),
        note.view(), false);

    return selector_outcome::NotRun;
  }

  if (!captured.has_value()) return selector_outcome::NotRun;

  out_selected = parse_selector_reply_stripping_descriptions(captured->view(),
                                                             has_descriptions);
  if (out_selected.is_empty()) return selector_outcome::Dismissed;

  return selector_outcome::Selected;
}

fn
CompletionSession::run_selector(koshka::completion::completion_result &result,
                                usize token_codepoint_count) throws
    -> selector_outcome
{
  if (tab_selector != koshka::tab_selector_mode::External)
    return selector_outcome::NotRun;

  if (::tl_utf8_strlen(result.longest_common_prefix.c_str()) >
      token_codepoint_count)
  {
    return selector_outcome::NotRun;
  }

  if (result.candidates.count() < 2) return selector_outcome::NotRun;

  let selected = koshka::ArrayList<koshka::String>{koshka::heap_allocator()};
  let const outcome = run_selector_program(
      *context, build_nul_separated_selector_input(result).view(),
      result.descriptions.count() > 0, selected);

  if (outcome != selector_outcome::Selected) return outcome;

  let replacement = koshka::String{koshka::heap_allocator()};

  for (usize i = 0; i < selected.count(); i++) {
    if (i > 0) replacement.push(' ');
    replacement.append(selected[i].view());
  }

  if (replacement.length() > TL_STRING_MAX_LEN) {
    report_selector_failure_above_repainted_prompt(
        koshka::StringView{"The tab selector returned "} +
            koshka::String::from(static_cast<i64>(replacement.length()),
                                 koshka::heap_allocator()) +
            " bytes, more than a line holds, so the line is kept",
        koshka::StringView{}, false);

    return selector_outcome::Dismissed;
  }

  result.candidates.clear();
  result.descriptions.clear();
  result.longest_common_prefix =
      koshka::String{koshka::heap_allocator(), replacement.view()};
  result.candidates.push(steal(replacement));
  result.candidate_count = 1;

  return selector_outcome::Selected;
}

koshka::String SELECTED_HISTORY_ENTRY{koshka::heap_allocator()};

fn
CompletionSession::select_history(const char *const *entries,
                                  size_t             count,
                                  const char       **out_selected) -> int
{
  if (context == nullptr) return 0;
  if (tab_selector != koshka::tab_selector_mode::External) return 0;
  if (entries == nullptr || count == 0) {
    return 0;
  }
  /* at this point: context is non-null, tab_selector is External, and entries
     is non-null with a nonzero count. */

  try {
    let input = koshka::String{koshka::heap_allocator()};

    for (size_t i = 0; i < count; i++) {
      input.append(koshka::StringView{entries[i]});
      input.push('\0');
    }

    let selected = koshka::ArrayList<koshka::String>{koshka::heap_allocator()};
    let const outcome =
        run_selector_program(*context, input.view(), false, selected);

    if (outcome == selector_outcome::NotRun) return 0;
    if (outcome == selector_outcome::Dismissed) return -1;
    if (selected.is_empty()) return 0;

    SELECTED_HISTORY_ENTRY =
        koshka::String{koshka::heap_allocator(), selected[0].view()};
    *out_selected = SELECTED_HISTORY_ENTRY.c_str();

    return 1;
  } catch (...) {
    return 0;
  }
}

fn
kosh_history_select_callback(const char *const *entries,
                             size_t             count,
                             const char       **out_selected) -> int
{
  return COMPLETION_SESSION.select_history(entries, count, out_selected);
}

constexpr koshka::StringView LINE_EDITOR_NOTE{
    "Ctrl-X Ctrl-E runs VISUAL, then EDITOR, then vi"};
constexpr koshka::StringView LINE_EDITOR_VARIABLES[] = {"VISUAL", "EDITOR"};

fn
get_line_editor_words(koshka::EvalContext &context) throws
    -> koshka::ArrayList<koshka::String>
{
  for (let const name : LINE_EDITOR_VARIABLES) {
    let const value = context.get_variable_value(name);
    if (!value.has_value() || value->is_empty()) {
      continue;
    }

    let words = context.expand_wordlist_to_fields(value->view(), false);

    if (!words.is_empty()) return words;
  }

  let words = koshka::ArrayList<koshka::String>{koshka::heap_allocator()};

  words.push_managed("vi");

  return words;
}

fn
run_line_editor(koshka::EvalContext &context,
                koshka::StringView   line,
                koshka::String      &out_edited) throws -> bool
{
  if (!::itl_g_is_active) return false;
  if (!koshka::os::shell_has_controlling_terminal()) return false;

  if (context.runtime_state().option_is_enabled(
          koshka::shell_option_id::Restricted))
  {
    report_selector_failure_above_repainted_prompt(
        "A restricted shell cannot run an editor", LINE_EDITOR_NOTE, true);

    return false;
  }

  let       words    = get_line_editor_words(context);
  let const resolved = context.program_resolver().search(
      words[0].view(), koshka::ProgramResolver::SearchMode::First,
      koshka::ProgramResolver::Requirement::Execution,
      koshka::ProgramResolver::CachePolicy::ReadOnly);

  if (resolved.is_empty()) {
    report_selector_failure_above_repainted_prompt(
        koshka::StringView{"The editor '"} + words[0].view() +
            "' was not found",
        LINE_EDITOR_NOTE, true);

    return false;
  }

  let const temp_path = koshka::os::write_to_named_temp_file(
      koshka::Path::temp_directory(), "kosh-edit", line);

  if (!temp_path.has_value()) {
    report_selector_failure_above_repainted_prompt(
        koshka::StringView{"Unable to write the line to a temporary file: "} +
            koshka::os::last_system_error_message(),
        LINE_EDITOR_NOTE, true);

    return false;
  }
  defer {
    unused(koshka::os::remove_file(temp_path->text().view()));
  };

  /* at this point: resolved is non-empty, and temp_path is the file that the
     defer above removes on return. */
  let const program = koshka::Path{resolved[0].text()};

  words[0] = koshka::String{words[0].allocator(), program.view()};
  words.push(
      koshka::String{koshka::heap_allocator(), temp_path->text().view()});

  let arg_locations =
      koshka::ArrayList<koshka::SourceLocation>{koshka::heap_allocator()};
  let editor = koshka::ExecContext::make_from_resolved(
      koshka::SourceLocation{},
      koshka::ResolvedCommand::from_program(koshka::Path{program.text()}),
      steal(words), steal(arg_locations));

  koshka::flush();
  if (::tl_begin_external_screen() != TL_SUCCESS) return false;

  bool is_editor_suspended = true;

  defer {
    if (is_editor_suspended) unused(::tl_end_external_screen());
  };

  let const child = koshka::os::execute_program(
      editor, koshka::os::program_execution_options{
                  .fallback = koshka::os::script_fallback_policy::Reject,
                  .handoff  = koshka::os::terminal_handoff::BeforeStart});

  bool is_terminal_lent = true;

  defer {
    if (is_terminal_lent) koshka::os::reclaim_controlling_terminal();
  };

  let const status = wait_for_continued_program(child);

  koshka::os::reclaim_controlling_terminal();
  is_terminal_lent                = false;
  koshka::os::INTERRUPT_REQUESTED = 0;

  is_editor_suspended = false;
  if (::tl_end_external_screen() != TL_SUCCESS) return false;

  if (status != 0) {
    report_selector_failure_above_repainted_prompt(
        koshka::StringView{"The editor '"} + program.view() +
            "' exited with status " +
            koshka::String::from(status, koshka::heap_allocator()),
        LINE_EDITOR_NOTE, false);

    return false;
  }

  let edited = temp_path->read_entire_file();

  if (!edited.has_value()) {
    report_selector_failure_above_repainted_prompt(
        koshka::StringView{"Unable to read the edited line from '"} +
            temp_path->text().view() +
            "': " + koshka::os::last_system_error_message(),
        LINE_EDITOR_NOTE, false);

    return false;
  }

  if (edited->view().find_character('\0').has_value()) {
    report_selector_failure_above_repainted_prompt(
        koshka::StringView{"The edited line in '"} + temp_path->text().view() +
            "' contains a NUL byte, so the line is kept",
        LINE_EDITOR_NOTE, false);

    return false;
  }

  edited->normalize_crlf_line_endings();

  while (!edited->is_empty() && edited->back() == '\n') {
    edited->pop_back();
  }

  out_edited = steal(*edited);

  return true;
}

koshka::EvalContext *EDITOR_COMMAND_CONTEXT = nullptr;
koshka::String       EDITED_LINE{koshka::heap_allocator()};
koshka::String       OPTION_RESULT{koshka::heap_allocator()};

/* the text of the value that a koshconf file stores for option. */
fn
get_persisted_option_value(
    const koshka::EvalContext      &cxt,
    const koshka::OptionDescriptor &option) throws -> koshka::String
{
  let const text = koshka::read_option_text(cxt, option);

  if (option.type == koshka::option_type::String) return text;

  return koshka::format_option_number(
      option, *koshka::parse_option_number(option, text.view()));
}

fn
complete_option_name(koshka::StringView prefix) throws -> const char *
{
  bool has_match = false;

  for (let const &option : koshka::get_option_registry()) {
    let const name = koshka::StringView{option.koshconf_name};

    if (name.is_empty() || !name.starts_with(prefix)) {
      continue;
    }
    if (!has_match) {
      OPTION_RESULT = koshka::String{koshka::heap_allocator(), name};
      has_match     = true;
      continue;
    }

    usize common = prefix.length;

    while (common < OPTION_RESULT.length() && common < name.length &&
           OPTION_RESULT[common] == name[common])
    {
      common++;
    }

    OPTION_RESULT.truncate(common);
  }

  return has_match ? OPTION_RESULT.c_str() : nullptr;
}

fn
list_option_names(koshka::StringView prefix) throws -> const char *
{
  OPTION_RESULT = koshka::String{koshka::heap_allocator()};

  for (let const &option : koshka::get_option_registry()) {
    let const name = koshka::StringView{option.koshconf_name};

    if (name.is_empty() || !name.starts_with(prefix)) {
      continue;
    }
    if (!OPTION_RESULT.is_empty()) OPTION_RESULT += '\n';
    OPTION_RESULT += name;
  }

  return OPTION_RESULT.c_str();
}

fn
describe_unknown_option(koshka::StringView name) throws -> const char *
{
  let const suggestion = koshka::suggest_koshconf_option_name(name);

  OPTION_RESULT = koshka::StringView{"Unknown option '"} + name + "'";
  if (suggestion.has_value()) {
    OPTION_RESULT += ", did you mean '";
    OPTION_RESULT += suggestion->view();
    OPTION_RESULT += "'?";
  }

  return OPTION_RESULT.c_str();
}

fn
show_option(koshka::EvalContext            &cxt,
            const koshka::OptionDescriptor &option) throws -> const
    char *
{
  OPTION_RESULT = koshka::StringView{option.koshconf_name} + "=" +
                  koshka::read_option_text(cxt, option);

  return OPTION_RESULT.c_str();
}

fn
set_option(koshka::EvalContext            &cxt,
           const koshka::OptionDescriptor &option,
           koshka::StringView              value) throws -> const char *
{
  if (let const problem = koshka::find_koshconf_value_problem(option, value);
      problem.has_value())
  {
    OPTION_RESULT = koshka::String{koshka::heap_allocator(), problem->view()};

    return OPTION_RESULT.c_str();
  }

  koshka::write_option_text(cxt, option, value,
                            koshka::option_origin::Koshconf);

  return show_option(cxt, option);
}

fn
save_options(koshka::EvalContext &cxt, const char *name) throws -> const
    char *
{
  let const path = koshka::get_user_koshconf_path();

  if (!path.has_value()) {
    OPTION_RESULT = koshka::String{koshka::heap_allocator(),
                                   "The user configuration file is unknown"};

    return OPTION_RESULT.c_str();
  }

  if (name == nullptr) {
    koshka::persist_koshconf_snapshot(*path, cxt);
    OPTION_RESULT = koshka::StringView{"Saved every option to "} + path->view();

    return OPTION_RESULT.c_str();
  }

  let const *option = koshka::find_option_by_koshconf_name(
      koshka::StringView{name, strlen(name)});

  if (option == nullptr) {
    return describe_unknown_option(koshka::StringView{name, strlen(name)});
  }
  if (!option->is_configurable()) {
    OPTION_RESULT = koshka::StringView{"The '"} + option->koshconf_name +
                    "' option cannot be saved";

    return OPTION_RESULT.c_str();
  }

  koshka::persist_koshconf_setting(
      *path, *option, get_persisted_option_value(cxt, *option).view());
  OPTION_RESULT = koshka::StringView{"Saved '"} + option->koshconf_name +
                  "' to " + path->view();

  return OPTION_RESULT.c_str();
}

koshka::String FORMAT_RESULT{koshka::heap_allocator()};

/* formats a row or the whole buffer for the editor's format commands in the
   mood the shell runs in. A source that does not parse reports its first
   error. */
fn
kosh_format_callback(const char *text, const char **out_text) -> int
{
  *out_text = nullptr;
  if (EDITOR_COMMAND_CONTEXT == nullptr) return 0;

  let &cxt = *EDITOR_COMMAND_CONTEXT;

  try {
    let arena     = koshka::BumpArena{};
    let errors    = koshka::ArrayList<koshka::String>{koshka::heap_allocator()};
    let formatted = koshka::format_shell_source(
        koshka::StringView{text, strlen(text)}, arena, errors, nullptr,
        cxt.arena_store().function_arena(), cxt.runtime_state().get_mood());

    if (!formatted.has_value()) {
      FORMAT_RESULT = errors.is_empty()
                          ? koshka::String{koshka::heap_allocator(),
                                           "Unable to format the source"}
                          : errors[0].clone();
      *out_text     = FORMAT_RESULT.c_str();

      return 0;
    }

    FORMAT_RESULT = steal(*formatted);
    *out_text     = FORMAT_RESULT.c_str();

    return 1;
  } catch (const koshka::Error &error) {
    FORMAT_RESULT =
        koshka::String{koshka::heap_allocator(), error.message().view()};
    *out_text = FORMAT_RESULT.c_str();

    return 0;
  } catch (...) {
    return 0;
  }
}

/* answers the editor's option commands through the koshconf registry. A bare
   name sets a boolean option on, a no prefix sets it off, and any other bare
   name shows its value, as the vi :set command does. */
fn
kosh_option_callback(tl_option_action action,
                     const char      *name,
                     const char      *value) -> const char *
{
  if (EDITOR_COMMAND_CONTEXT == nullptr) return nullptr;

  let &cxt = *EDITOR_COMMAND_CONTEXT;

  try {
    if (action == TL_OPTION_COMPLETE) {
      return complete_option_name(koshka::StringView{name, strlen(name)});
    }
    if (action == TL_OPTION_LIST) {
      return list_option_names(koshka::StringView{name, strlen(name)});
    }

    let const is_restricted = cxt.runtime_state().option_is_enabled(
        koshka::shell_option_id::Restricted);

    if (is_restricted && action != TL_OPTION_GET) {
      OPTION_RESULT =
          koshka::String{koshka::heap_allocator(),
                         "Changing options is forbidden in a restricted shell"};

      return OPTION_RESULT.c_str();
    }

    if (action == TL_OPTION_SAVE) return save_options(cxt, name);

    let const  text   = koshka::StringView{name, strlen(name)};
    let const *option = koshka::find_option_by_koshconf_name(text);

    if (action == TL_OPTION_GET) {
      return option != nullptr ? show_option(cxt, *option)
                               : describe_unknown_option(text);
    }
    if (value != nullptr) {
      return option != nullptr
                 ? set_option(cxt, *option,
                              koshka::StringView{value, strlen(value)})
                 : describe_unknown_option(text);
    }
    if (option != nullptr) {
      return option->type == koshka::option_type::Boolean
                 ? set_option(cxt, *option, "on")
                 : show_option(cxt, *option);
    }
    if (text.starts_with("no")) {
      let const *negated =
          koshka::find_option_by_koshconf_name(text.substring(2));

      if (negated != nullptr && negated->type == koshka::option_type::Boolean) {
        return set_option(cxt, *negated, "off");
      }
    }

    return describe_unknown_option(text);
  } catch (const koshka::Error &error) {
    OPTION_RESULT =
        koshka::String{koshka::heap_allocator(), error.message().view()};
    return OPTION_RESULT.c_str();
  } catch (...) {
    return nullptr;
  }
}

fn
kosh_edit_callback(const char *buffer, const char **out_edited) -> int
{
  if (EDITOR_COMMAND_CONTEXT == nullptr) return 0;

  try {
    if (!run_line_editor(*EDITOR_COMMAND_CONTEXT,
                         koshka::StringView{buffer, strlen(buffer)},
                         EDITED_LINE))
    {
      return 0;
    }

    *out_edited = EDITED_LINE.c_str();

    return 1;
  } catch (...) {
    return 0;
  }
}

static fn
completion_directory_identity(const char *word, char *out, usize capacity)
    -> bool
{
  using namespace koshka;
  using namespace completion::internal;
  if (COMPLETION_SESSION.context == nullptr ||
      COMPLETION_SESSION.base_directory == nullptr)
  {
    return false;
  }

  try {
    let const scratch = completion::ScopedCompletionScratch{};
    let const decoded = utils::decode_shell_word(StringView{word, strlen(word)},
                                                 completion_allocator());
    let const path    = resolve_listing_directory(
        decoded.text.view(), *COMPLETION_SESSION.base_directory,
        *COMPLETION_SESSION.context, decoded.leading);
    let const text    = path.view();
    let const trimmed = trim_editor_path_root(text);
    if (trimmed.length >= capacity) return false;
    memcpy(out, trimmed.data, trimmed.length);
    out[trimmed.length] = '\0';

    return true;
  } catch (...) {
    return false;
  }
}

fn
completion_path_parent(const char *candidate) -> const char *
{
  using namespace koshka;
  using namespace completion::internal;
  try {
    let const scratch   = completion::ScopedCompletionScratch{};
    let const allocator = completion_allocator();
    let const token     = StringView{candidate, strlen(candidate)};
    let const decoded   = utils::decode_shell_word(token, allocator);
    let const part      = split_path_token(decoded.text.view()).directory_part;
    let parent = part.is_empty()
                     ? String{allocator, "./"}
                     : rebuild_shell_syntax_candidate(token, decoded, part);
    if (!part.is_empty() && decoded.quote_character != 0)
      parent.push(decoded.quote_character);
    COMPLETION_SESSION.sibling_parent.clear();
    COMPLETION_SESSION.sibling_parent.append(parent.view());

    return COMPLETION_SESSION.sibling_parent.c_str();
  } catch (...) {
    return nullptr;
  }
}

fn
CompletionSession::set_path_details(tl_completion *out) -> void
{
  detail_key_pointers.clear();
  if (result->preview_paths.count() == 0) return;

  detail_key_pointers.reserve(result->candidates.count());
  for (let const &candidate : result->candidates) {
    let const path = result->preview_paths.find(candidate.view());
    detail_key_pointers.push(path.has_value() ? path->c_str() : nullptr);
  }
  out->detail_keys = detail_key_pointers.begin();
  out->preview     = kosh_completion_preview;
  out->path_parent = completion_path_parent;
}

static fn
clear_completion_storage(koshka::completion::completion_result &storage) -> void
{
  storage.candidates.clear();
  storage.descriptions.clear();
  storage.preview_paths.clear();
  storage.longest_common_prefix.clear();
}

fn
CompletionSession::complete(const char    *buffer,
                            size_t         cursor,
                            tl_completion *out,
                            int            is_for_listing) -> int
{
  if (context == nullptr || result == nullptr) {
    return 0;
  }

  if (out->is_path_search || out->should_search_siblings) {
    try {
      let const byte_count = strlen(buffer);
      let const token_byte = toiletline::get_codepoint_byte_offset(
          buffer, byte_count, out->token_start);
      let const end_position = out->is_path_search ? out->token_end : cursor;
      let const end_byte     = toiletline::get_codepoint_byte_offset(
          buffer, byte_count, end_position);

      if (end_byte < token_byte) return 0;

      let const token =
          koshka::StringView{buffer + token_byte, end_byte - token_byte};
      usize query_start = 0;
      if (out->path_query_start != 0) {
        let const query_byte = toiletline::get_codepoint_byte_offset(
            buffer, byte_count, out->path_query_start);
        if (query_byte < token_byte || query_byte > end_byte) return 0;
        query_start = query_byte - token_byte;
      }

      if (out->is_path_search) {
        out->has_more_paths = koshka::completion::search_editor_path(
            token, *context, *base_directory, query_start, path_search);
        if (query_start != 0) {
          out->path_query_start =
              out->token_start + ::tl_utf8_strnlen(token.data, query_start);
        }
        out->count = path_search.matches.count();
        set_path_row_callbacks<get_session_path_search, false>(out);

        return 1;
      }

      candidate_pointers.clear();
      clear_completion_storage(*result);
      result->candidates = koshka::completion::complete_editor_path_siblings(
          token, *context, *base_directory, result->preview_paths);
      candidate_pointers.reserve(result->candidates.count());
      for (let const &candidate : result->candidates)
        candidate_pointers.push(candidate.c_str());
      out->candidates = candidate_pointers.begin();
      out->count      = candidate_pointers.count();
      set_path_details(out);

      return out->count != 0;
    } catch (...) {
      return 0;
    }
  }

  try {
    let const is_explicit_completion = is_for_listing != 0;

    has_pending_gather = false;

    let const deferral =
        koshka::completion::ScopedDocumentationDeferral{is_explicit_completion};

    if (is_explicit_completion) {
      reset_preview_cache();

      context->program_resolver().begin_explicit_completion(
          koshka::ProgramResolver::CompletionRefresh::Listings);
    }

    defer {
      if (is_explicit_completion)
        context->program_resolver().end_explicit_completion();
    };

    let const has_signal_keys_lent_to_completion_spec =
        is_explicit_completion && ::tl_set_signal_keys(1) == TL_SUCCESS;

    defer {
      if (has_signal_keys_lent_to_completion_spec)
        unused(::tl_set_signal_keys(0));
      koshka::os::INTERRUPT_REQUESTED = 0;
    };

    const usize byte_count = strlen(buffer);
    let         line       = koshka::StringView{buffer, byte_count};

    const usize byte_cursor =
        toiletline::get_codepoint_byte_offset(buffer, byte_count, cursor);
    using koshka::completion::completion_origin;
    let const origin = !is_explicit_completion ? completion_origin::Other
                       : ::itl_g_loading_is_menu_reload
                           ? completion_origin::EditorMenu
                           : completion_origin::EditorTab;

    koshka::arm_message_leading_newline(true);
    clear_completion_storage(*result);
    *result = koshka::completion::complete(
        line, byte_cursor, *context, *base_directory, nullptr, false,
        is_for_listing != 0 ? koshka::completion::completion_mode::Listing
                            : koshka::completion::completion_mode::Ghost,
        nullptr,
        is_explicit_completion &&
            tab_selector == koshka::tab_selector_mode::Interactive,
        origin);
    let const &completions = *result;

    koshka::arm_message_leading_newline(false);

    if (koshka::os::INTERRUPT_REQUESTED) return 0;

    let const token_start_codepoint =
        ::tl_utf8_strnlen(buffer, completions.token_start);
    let const token_end_codepoint =
        ::tl_utf8_strnlen(buffer, completions.token_end);
    out->token_start = token_start_codepoint;
    out->token_end   = token_end_codepoint;
    if (completions.can_search_paths && completions.candidate_count == 0 &&
        tab_selector == koshka::tab_selector_mode::Interactive)
    {
      let const end   = completions.token_end < byte_cursor
                            ? completions.token_end
                            : byte_cursor;
      let const token = line.substring_of_length(completions.token_start,
                                                 end - completions.token_start);
      out->can_search_paths = koshka::completion::editor_path_search_start(
                                  token, *context, *base_directory) != 0;
    }
    let const token_codepoint_count =
        completions.is_initial_insert
            ? 0
            : token_end_codepoint - token_start_codepoint;
    if (is_explicit_completion &&
        run_selector(*result, token_codepoint_count) ==
            selector_outcome::Dismissed)
    {
      return 0;
    }

    if (completions.candidate_count == 0) return 0;

    candidate_pointers.clear();
    if (is_for_listing != 0) {
      candidate_pointers.reserve(completions.candidates.count());

      for (let const &candidate : completions.candidates)
        candidate_pointers.push(candidate.c_str());
    }

    description_pointers.clear();
    out->descriptions = nullptr;
    if (is_for_listing != 0 && completions.descriptions.count() > 0) {
      description_pointers.reserve(completions.candidates.count());

      for (let const &candidate : completions.candidates) {
        if (let const found_description =
                completions.descriptions.find(candidate.view());
            found_description.has_value())
          description_pointers.push(found_description->c_str());
        else
          description_pointers.push("");
      }

      out->descriptions = description_pointers.begin();
    }

    if (is_explicit_completion) set_path_details(out);

    out->candidates =
        is_for_listing != 0 ? candidate_pointers.begin() : nullptr;
    out->count                 = completions.candidate_count;
    out->longest_common_prefix = completions.longest_common_prefix.c_str();
    out->is_tier_ranked        = completions.is_tier_ranked ? 1 : 0;
    out->is_space_suppressed =
        completions.is_space_suppressed ||
        (origin == completion_origin::EditorTab &&
         ::itl_g_completion_menu_enabled && completions.candidate_count == 1 &&
         completions.is_path_completion);
    out->is_spec_completion = completions.is_spec_completion ? 1 : 0;
    out->is_initial_insert  = completions.is_initial_insert ? 1 : 0;

    return 1;
  } catch (koshka::completion::documentation_pending &) {
    koshka::arm_message_leading_newline(false);
    /* defer_idle_load() and adopt_idle_load() produce documentation_pending.
       itl_complete_gather() consumes TL_COMPLETE_PENDING and retries the
       listing callback through CompletionSession::idle(). */
    has_pending_gather = true;

    return TL_COMPLETE_PENDING;
  } catch (koshka::ErrorBase &error) {
    koshka::arm_message_leading_newline(false);
    LOG(Debug, "completion swallowed an error: %s", error.message().c_str());

    return 0;
  } catch (...) {
    koshka::arm_message_leading_newline(false);
    LOG(Debug, "completion swallowed an unknown throw");

    return 0;
  }
}

fn
kosh_completion_callback(const char    *buffer,
                         size_t         cursor,
                         tl_completion *out,
                         int            is_for_listing) -> int
{
  return COMPLETION_SESSION.complete(buffer, cursor, out, is_for_listing);
}

static fn
reset_preview_cache() -> void
{
  let &session = COMPLETION_SESSION;

  session.preview_text.clear();
  session.preview_heading.clear();
  session.preview_footer.clear();
  session.preview_key.clear();
  session.is_preview_file_description = false;
  session.preview_marker              = nullptr;
  session.preview_entry_row_count     = 0;
  session.preview_entry_count         = 0;
}

static fn
format_preview_status(const koshka::os::file_status &status,
                      koshka::Allocator              allocator,
                      koshka::String                &stats) throws -> void
{
  using namespace koshka;

  let const mode = os::format_mode_string(status.mode);
  let const modified =
      os::format_local_time("%Y-%m-%d %H:%M", status.modification_time);

  stats.append(mode.view());
  stats.append(", modified ");
  stats.append(modified.is_empty() ? StringView{"unknown"} : modified.view());
  let const now_seconds =
      static_cast<i64>(os::realtime_microseconds() / 1000000);
  if (!modified.is_empty() && now_seconds != 0) {
    let const is_future = status.modification_time > now_seconds;
    let const age_seconds =
        is_future ? static_cast<u64>(status.modification_time) - now_seconds
                  : static_cast<u64>(now_seconds) - status.modification_time;
    let const unit_seconds = age_seconds >= 86400  ? 86400u
                             : age_seconds >= 3600 ? 3600u
                                                   : 60u;

    stats.append(" (");
    if (is_future) stats.append("in ");
    stats.append(String::from(age_seconds / unit_seconds, allocator).view());
    stats.push(unit_seconds == 86400 ? 'd' : unit_seconds == 3600 ? 'h' : 'm');
    stats.append(is_future ? ")" : " ago)");
  }
}

static fn
append_preview_directory(const koshka::Path &path,
                         koshka::Allocator   allocator,
                         koshka::String     &text,
                         usize              &row_count,
                         usize              &entry_count,
                         const char        *&marker) throws -> void
{
  using namespace koshka;

  struct preview_entry
  {
    StringView name;
    String     sort_key;
    bool       is_directory;
  };

  struct preview_before
  {
    fn
    operator()(const preview_entry &left, const preview_entry &right) const
        -> bool
    {
      if (left.is_directory != right.is_directory) return left.is_directory;

      return left.sort_key < right.sort_key;
    }
  };

  let const *entries =
      utils::read_directory_cached(path, utils::directory_validation::Cached,
                                   utils::directory_listing_order::Unsorted);

  if (entries == nullptr) {
    text.append("(unavailable)");

    return;
  }

  constexpr usize MAX_PREVIEW_ENTRIES = 15;
  let             ordered = SortedArrayList<preview_entry, preview_before>{
      allocator, preview_before{}};

  ordered.reserve(MAX_PREVIEW_ENTRIES + 1);

  for (let const &entry : *entries) {
    let const name = entry.name.view();

    if (name == "." || name == "..") continue;

    ++entry_count;

    let const is_directory = entry.kind == Path::EntryKind::Directory;
    let sort_key = completion::internal::path_candidate_needs_quoting(name)
                       ? completion::internal::quote_path_candidate(name)
                       : String{allocator, name};

    if (is_directory) sort_key.push('/');

    let preview_item = preview_entry{name, steal(sort_key), is_directory};
    let position     = ordered.upper_bound(preview_item);
    if (position >= MAX_PREVIEW_ENTRIES) continue;

    ordered.insert_at(position, steal(preview_item));
    if (ordered.count() > MAX_PREVIEW_ENTRIES) ordered.pop_back();
  }

  row_count = ordered.count();

  for (usize index = 0; index < row_count; ++index) {
    let const &entry = ordered[index];

    if (!text.is_empty()) text.push('\n');
    completion::internal::append_with_quoted_controls(text, entry.name);
    if (entry.is_directory) text.push('/');
  }

  if (ordered.is_empty()) marker = "<empty>";
}

static fn
kosh_completion_preview(const char *,
                        const char  *detail_key,
                        const char **heading,
                        const char **footer,
                        const char **marker,
                        size_t      *entry_row_count,
                        size_t      *entry_count,
                        int         *is_file_description) -> const char *
{
  using namespace koshka;

  if (detail_key == nullptr || *detail_key == '\0') return nullptr;

  let &key       = COMPLETION_SESSION.preview_key;
  let &text      = COMPLETION_SESSION.preview_text;
  let &title     = COMPLETION_SESSION.preview_heading;
  let &stats     = COMPLETION_SESSION.preview_footer;
  let &suffix    = COMPLETION_SESSION.preview_marker;
  let &row_count = COMPLETION_SESSION.preview_entry_row_count;
  let &count     = COMPLETION_SESSION.preview_entry_count;

  const char *preview_text = nullptr;

  if (key.view() == detail_key) {
    preview_text = text.is_empty() ? nullptr : text.c_str();
  } else {
    reset_preview_cache();

    try {
      let const do_build = [&]() throws -> const char * {
        key.append(detail_key);

        let const scratch   = completion::ScopedCompletionScratch{};
        let const allocator = completion::internal::completion_allocator();
        let const path      = Path{key.view(), allocator};
        os::file_status status{};

        let const has_status = os::stat_path(path.view(), status);
        let const is_link    = has_status
                                   ? os::file_type_letter(status.mode) == 'l'
                                   : os::path_is_symbolic_link(path.view());
        if (is_link) {
          let const target = os::read_symlink(path.view(), allocator);

          title.append("symbolic link -> ");
          if (target.has_value()) {
            completion::internal::append_with_quoted_controls(title,
                                                              target->view());
          } else {
            title.append("(unavailable)");
          }

          let const has_target = os::stat_path_following(path.view(), status);

          if (!has_target || os::file_type_letter(status.mode) == 'l') {
            text.append(!has_target && os::last_system_error_is_missing_file()
                            ? "dangling target"
                            : "target unavailable");
            return text.c_str();
          }
        } else if (!has_status) {
          return nullptr;
        }

        format_preview_status(status, allocator, stats);

        let const type_letter = os::file_type_letter(status.mode);

        if (type_letter != 'd') {
          COMPLETION_SESSION.is_preview_file_description = true;
#if !defined KOSH_NO_KOSHKIT
          if (type_letter == '-') {
            let const description = koshkit::describe_file_type(
                path.view(), status, allocator, true);

            if (description.has_value()) {
              text.append(description->view());

              return text.c_str();
            }
          }
#endif
          text.append(koshkit::file_type_name(status));

          return text.c_str();
        }

        append_preview_directory(path, allocator, text, row_count, count,
                                 suffix);

        return text.c_str();
      };

      preview_text = do_build();
    } catch (...) {
      reset_preview_cache();
    }
  }

  *heading             = title.is_empty() ? nullptr : title.c_str();
  *footer              = stats.is_empty() ? nullptr : stats.c_str();
  *marker              = suffix;
  *entry_row_count     = row_count;
  *entry_count         = count;
  *is_file_description = COMPLETION_SESSION.is_preview_file_description;

  return preview_text;
}

fn
CompletionSession::highlight(const char         *buffer,
                             tl_highlight       *out,
                             koshka::EvalContext *highlight_context) -> int
{
  if (highlight_context == nullptr || !is_highlight_color_enabled) {
    return 0;
  }

  try {
    const usize byte_count = strlen(buffer);
    let         line       = koshka::StringView{buffer, byte_count};
    /* the scan runs left to right, so the spans of a prefix do not depend on
       the text after it. Only the text through the line under the drawn rows
       is needed. */
    usize needed_byte_count = byte_count;

    if (out->visible_end != SIZE_MAX) {
      needed_byte_count = toiletline::get_codepoint_byte_offset(
          buffer, byte_count, out->visible_end);

      let const *line_feed = static_cast<const char *>(memchr(
          buffer + needed_byte_count, '\n', byte_count - needed_byte_count));

      needed_byte_count = line_feed != nullptr
                              ? static_cast<usize>(line_feed - buffer) + 1
                              : byte_count;
    }

    let const needed = line.substring_of_length(0, needed_byte_count);
    /* cached text longer than the buffer holds spans past its end. */
    let const is_cached = has_highlighted_spans &&
                          highlighted_line.length() <= byte_count &&
                          highlighted_line.view().starts_with(needed);

    if (!is_cached) {
      /* text that only grew past the scanned part is scanned whole once, so
         the window can move over it without another scan. */
      let const scanned =
          has_highlighted_spans && line.starts_with(highlighted_line.view())
              ? line
              : needed;
      /* the scan starts again from the last restart point before the first
         changed byte, and the spans before that point stay. */
      usize same_byte_count = 0;

      if (has_highlighted_spans) {
        let const scanned_before = highlighted_line.view();
        let const shorter_length = scanned_before.length < scanned.length
                                       ? scanned_before.length
                                       : scanned.length;

        /* whole blocks first, then the bytes of the block that differs. */
        while (same_byte_count + 256 <= shorter_length &&
               memcmp(scanned_before.data + same_byte_count,
                      scanned.data + same_byte_count, 256) == 0)
        {
          same_byte_count += 256;
        }

        while (same_byte_count < scanned_before.length &&
               same_byte_count < scanned.length &&
               scanned_before[same_byte_count] == scanned[same_byte_count])
        {
          same_byte_count++;
        }
      }

      usize kept_restart_count = 0;

      while (kept_restart_count < highlighted_restarts.count() &&
             highlighted_restarts[kept_restart_count].position <=
                 same_byte_count)
      {
        kept_restart_count++;
      }
      highlighted_restarts.truncate(kept_restart_count);

      let const *restart = kept_restart_count > 0
                               ? &highlighted_restarts[kept_restart_count - 1]
                               : nullptr;
      let const  begin   = restart != nullptr ? restart->position : 0;
      usize      kept_span_count = 0;

      while (kept_span_count < highlighted_spans.count() &&
             highlighted_spans[kept_span_count].start < begin)
      {
        kept_span_count++;
      }
      highlighted_spans.truncate(kept_span_count);
      /* a throw from the scan leaves the cache empty, so the next call
         scans from the start. */
      has_highlighted_spans = false;

      let const result = koshka::completion::highlight_line_from(
          scanned, restart, *highlight_context, highlighted_restarts);

      highlighted_line.clear();
      highlighted_line.append(scanned);
      highlighted_spans.reserve(kept_span_count + result.count());

      for (let const &span : result)
        highlighted_spans.push(span);

      /* the marks at or before the first changed byte still hold. */
      let const kept_mark_count =
          same_byte_count / CODEPOINT_MARK_BYTE_COUNT + 1;

      if (kept_mark_count < highlighted_codepoint_marks.count()) {
        highlighted_codepoint_marks.truncate(kept_mark_count);
      }

      for (usize mark =
               highlighted_codepoint_marks.count() * CODEPOINT_MARK_BYTE_COUNT;
           mark <= highlighted_line.length(); mark += CODEPOINT_MARK_BYTE_COUNT)
      {
        let const previous = highlighted_codepoint_marks.is_empty()
                                 ? 0
                                 : highlighted_codepoint_marks.back();
        let const counted =
            mark == 0
                ? 0
                : toiletline::get_utf8_length(highlighted_line.data() + mark -
                                                  CODEPOINT_MARK_BYTE_COUNT,
                                              CODEPOINT_MARK_BYTE_COUNT);

        highlighted_codepoint_marks.push(previous + counted);
      }

      has_highlighted_spans = true;
    }

    let const &theme = koshka::colors::noninteractive_highlight_theme();
    let const  emphasis =
        theme.style_for(koshka::highlight_role::matching_bracket);
    let const bracket = koshka::completion::find_matching_bracket(
        line, highlighted_spans, out->cursor);
    usize range_starts[2] = {0, 0};
    usize range_ends[2]   = {0, 0};
    usize range_count     = 0;

    if (bracket.has_value() && emphasis != koshka::colors::color::None) {
      range_starts[0] = bracket->open_start;
      range_ends[0]   = bracket->open_end;
      range_starts[1] = bracket->close_start;
      range_ends[1]   = bracket->close_end;
      range_count     = 2;
    }

    bracket_style_count = 0;

    size_t filled             = 0;
    usize  byte_position      = 0;
    usize  codepoint_position = 0;

    let const do_advance = [&](usize target) -> void {
      if (target <= byte_position) return;

      /* the cached text matches the buffer through needed, so a mark before
         target there skips the count up to it. */
      let const mark =
          (target < needed_byte_count ? target : needed_byte_count) /
          CODEPOINT_MARK_BYTE_COUNT;

      if (mark < highlighted_codepoint_marks.count() &&
          mark * CODEPOINT_MARK_BYTE_COUNT > byte_position)
      {
        byte_position      = mark * CODEPOINT_MARK_BYTE_COUNT;
        codepoint_position = highlighted_codepoint_marks[mark];
      }

      codepoint_position += toiletline::get_utf8_length(buffer + byte_position,
                                                        target - byte_position);
      byte_position = target;
    };

    let const do_push = [&](usize start, usize end, const char *sgr) -> void {
      if (start >= end || sgr == nullptr || filled >= out->capacity) {
        return;
      }

      do_advance(start);
      out->spans[filled].start = codepoint_position;
      do_advance(end);
      out->spans[filled].end = codepoint_position;
      out->spans[filled].sgr = sgr;
      /* a span above the drawn rows keeps no slot. */
      if (codepoint_position > out->visible_start) filled++;
    };

    let const do_emphasize = [&](koshka::colors::color value) -> const char * {
      let const style = koshka::colors::color_to_sv(value, theme.variant);
      let const emphasis_sgr =
          koshka::colors::color_to_sv(emphasis, theme.variant);
      let const fallback =
          value == koshka::colors::color::None ? nullptr : style.data;

      if (bracket_style_count == countof(bracket_styles)) return fallback;

      let &slot = bracket_styles[bracket_style_count];

      if (style.length + emphasis_sgr.length >= sizeof(slot)) return fallback;

      if (!style.is_empty()) memcpy(slot, style.data, style.length);
      memcpy(slot + style.length, emphasis_sgr.data, emphasis_sgr.length);
      slot[style.length + emphasis_sgr.length] = '\0';
      bracket_style_count++;

      return slot;
    };

    usize range_index = 0;

    let const do_push_styled = [&](usize start, usize end,
                                   koshka::colors::color style) -> void {
      let const sgr =
          style == koshka::colors::color::None
              ? nullptr
              : koshka::colors::color_to_sv(style, theme.variant).data;

      while (start < end) {
        while (range_index < range_count && range_ends[range_index] <= start) {
          range_index++;
        }

        if (range_index == range_count || range_starts[range_index] >= end) {
          do_push(start, end, sgr);

          return;
        }

        let const piece_start = range_starts[range_index] > start
                                    ? range_starts[range_index]
                                    : start;
        let const piece_end =
            range_ends[range_index] < end ? range_ends[range_index] : end;

        do_push(start, piece_start, sgr);
        do_push(piece_start, piece_end, do_emphasize(style));
        start = piece_end;
      }
    };

    /* a byte offset is never below its codepoint offset, so a span that ends
       at or before visible_start in bytes is above the drawn rows. the spans
       are sorted and apart, so their ends are sorted too. */
    usize first_drawn = 0;
    usize last_above  = highlighted_spans.count();

    while (first_drawn < last_above) {
      let const middle = first_drawn + (last_above - first_drawn) / 2;

      if (highlighted_spans[middle].end <= out->visible_start)
        first_drawn = middle + 1;
      else
        last_above = middle;
    }

    usize covered_end =
        first_drawn > 0 ? highlighted_spans[first_drawn - 1].end : 0;

    for (usize span_index = first_drawn; span_index < highlighted_spans.count();
         span_index++)
    {
      let const &span = highlighted_spans[span_index];

      if (filled >= out->capacity) break;
      /* the spans below the drawn rows color nothing on screen. */
      if (codepoint_position >= out->visible_end) break;

      do_push_styled(covered_end, span.start, koshka::colors::color::None);
      do_push_styled(span.start, span.end, theme.style_for(span.role));
      covered_end = span.end;
    }

    if (codepoint_position < out->visible_end) {
      do_push_styled(covered_end, byte_count, koshka::colors::color::None);
    }

    out->count = filled;

    return filled > 0 ? 1 : 0;
  } catch (...) {
    return 0;
  }
}

fn
kosh_highlight_callback(const char *buffer, tl_highlight *out) -> int
{
  return COMPLETION_SESSION.highlight(buffer, out, COMPLETION_SESSION.context);
}

koshka::EvalContext *JOB_CONTEXT = nullptr;
koshka::String       WAKE_NOTIFICATION_STASH{koshka::heap_allocator()};

fn
kosh_wake_callback(int phase) -> int
{
  try {
    if (phase == 0) {
      if (koshka::os::TERMINATION_SIGNAL != 0) {
        let const exit_code = 128 + koshka::os::TERMINATION_SIGNAL;

        LOG(Info, "pid 1 received signal %d at the prompt, so the shell exits",
            static_cast<int>(koshka::os::TERMINATION_SIGNAL));
        restore_terminal_for_exit();
        koshka::os::INTERRUPT_REQUESTED = 0;

        try {
          if (JOB_CONTEXT != nullptr) JOB_CONTEXT->run_exit_trap(exit_code);
        } catch (...) {
          LOG(Info, "the EXIT trap failed while pid 1 exits on a signal");
        }

        koshka::utils::quit(exit_code);
      }

      if (koshka::os::CHILD_STATE_CHANGED == 0) return 0;
      if (JOB_CONTEXT == nullptr ||
          !JOB_CONTEXT->runtime_state().option_is_enabled(
              koshka::shell_option_id::Notify))
      {
        return 0;
      }

      WAKE_NOTIFICATION_STASH =
          JOB_CONTEXT->job_table_store().format_done_job_notifications(
              "\r\n", JOB_CONTEXT->runtime_state().is_posix_option_on());
      koshka::os::CHILD_STATE_CHANGED = 0;

      return WAKE_NOTIFICATION_STASH.is_empty() ? 0 : 1;
    }

    koshka::print_error(WAKE_NOTIFICATION_STASH.view());
    koshka::flush();
    WAKE_NOTIFICATION_STASH.clear();

    return 0;
  } catch (...) {
    return 0;
  }
}

fn
CompletionSession::validate_ghost(const char *entry) const -> int
{
  if (context == nullptr) return 1;
  try {
    const usize byte_count = strlen(entry);

    return koshka::completion::command_word_resolves(
               koshka::StringView{entry, byte_count}, *context)
               ? 1
               : 0;
  } catch (...) {
    return 1;
  }
}

fn
kosh_ghost_validate_callback(const char *entry) -> int
{
  return COMPLETION_SESSION.validate_ghost(entry);
}

fn
CompletionSession::hint(const char *buffer, size_t cursor) -> const char *
{
  if (context == nullptr) return nullptr;

  try {
    let const byte_count = strlen(buffer);
    let const line       = koshka::StringView{buffer, byte_count};

    if (should_show_diagnostics) {
      let const mood                  = context->runtime_state().get_mood();
      let const is_cursor_at_line_end = cursor == byte_count &&
                                        byte_count > 0 &&
                                        buffer[byte_count - 1] == '\\';

      if (!has_syntax_checked_line || syntax_checked_line.view() != line ||
          syntax_checked_mood != mood ||
          was_syntax_checked_at_line_end != is_cursor_at_line_end)
      {
        has_syntax_checked_line = false;
        unused(koshka::completion::describe_syntax_problem(line, cursor, mood,
                                                           syntax_problem));
        syntax_checked_line.clear();
        syntax_checked_line.append(line);
        syntax_checked_mood            = mood;
        was_syntax_checked_at_line_end = is_cursor_at_line_end;
        has_syntax_checked_line        = true;
      }

      if (!syntax_problem.is_empty()) return syntax_problem.c_str();

      if (has_analyzed_line && !analysis_finding.is_empty() &&
          analyzed_line.view() == line)
      {
        return analysis_finding.c_str();
      }
    }

    if (!should_show_hints || !koshka::completion::compose_command_hint(
                                  line, cursor, *context, hint_row))
    {
      return nullptr;
    }

    return hint_row.c_str();
  } catch (...) {
    return nullptr;
  }
}

fn
kosh_hint_callback(const char *buffer, size_t cursor, const char **sgr) -> const
    char *
{
  unused(sgr);

  return COMPLETION_SESSION.hint(buffer, cursor);
}

fn
kosh_pair_role_callback(const char *buffer, size_t cursor, int byte) -> int
{
  try {
    let const line = koshka::StringView{buffer, strlen(buffer)};
    switch (koshka::completion::classify_typed_pair_byte(
        line, cursor, static_cast<char>(byte)))
    {
    case koshka::completion::typed_pair_role::opens:  return TL_PAIR_OPENS;
    case koshka::completion::typed_pair_role::closes: return TL_PAIR_CLOSES;
    case koshka::completion::typed_pair_role::none:   return TL_PAIR_NONE;
    }

    return TL_PAIR_NONE;
  } catch (...) {
    return TL_PAIR_NONE;
  }
}

constexpr int IDLE_DELAY_MS  = 250;
constexpr int IDLE_REPEAT_MS = 20;

fn
CompletionSession::idle(const char *buffer, size_t cursor) -> int
{
  if (context == nullptr) return 0;

  try {
    let const line    = koshka::StringView{buffer, strlen(buffer)};
    let       outcome = 0;

    koshka::completion::warm_cdpath_indexes(*context);

    let const should_analyze =
        should_show_diagnostics &&
        (!has_analyzed_line || analyzed_line.view() != line);

    if (should_analyze) {
      let const has_previous_finding = !analysis_finding.is_empty();

      analyzed_line     = koshka::String{analyzed_line.allocator(), line};
      has_analyzed_line = true;
      unused(koshka::completion::describe_analysis_finding(line, *context,
                                                           analysis_finding));
      if (has_previous_finding || !analysis_finding.is_empty()) {
        outcome |= TL_IDLE_REFRESH;
      }
    }

    if (!should_show_hints && !has_pending_gather) {
      return outcome;
    }

    if (has_idle_settled_line && !has_pending_gather &&
        idle_settled_cursor == cursor && idle_settled_line.view() == line)
    {
      return outcome;
    }

    let const progress = koshka::completion::step_idle_documentation(
        line, cursor, *context, !has_pending_gather);

    if (progress.did_finish_load) outcome |= TL_IDLE_REFRESH;
    if (progress.is_loading) outcome |= TL_IDLE_AGAIN;
    if (!progress.is_loading) has_pending_gather = false;

    has_idle_settled_line = !progress.is_loading && !progress.did_finish_load;
    if (has_idle_settled_line) {
      idle_settled_line.clear();
      idle_settled_line.append(line);
      idle_settled_cursor = cursor;
    }

    return outcome;
  } catch (...) {
    return 0;
  }
}

fn
kosh_idle_callback(const char *buffer, size_t cursor) -> int
{
  return COMPLETION_SESSION.idle(buffer, cursor);
}

} /* namespace */

namespace toiletline {

fn
is_history_contents_valid(koshka::StringView contents) -> bool;
fn
encode_history_record(koshka::String &output, koshka::StringView command)
    -> void;

using koshka::EvalContext;
using koshka::Maybe;
using koshka::Path;
using koshka::String;
using koshka::StringView;
namespace colors = koshka::colors;
namespace os     = koshka::os;
namespace utils  = koshka::utils;

struct input_result
{
  i32                  code;
  String               text;
  koshka::Maybe<usize> history_event_number{koshka::None};
};

static char *TL_BUFFER            = nullptr;
static usize TL_BUFFER_BYTE_COUNT = 0;

/* Grows the input buffer to hold the longest line the editor allows and a
   terminator. */
static fn
reserve_input_buffer() -> void
{
  let const wanted_byte_count = ::itl_g_line_max + 1;

  if (TL_BUFFER_BYTE_COUNT >= wanted_byte_count) return;

  let const grown = static_cast<char *>(realloc(TL_BUFFER, wanted_byte_count));

  if (grown == nullptr) {
    throw koshka::Error{"Toiletline: cannot allocate the input buffer: " +
                        koshka::os::last_system_error_message()};
  }

  TL_BUFFER            = grown;
  TL_BUFFER_BYTE_COUNT = wanted_byte_count;
}

static constexpr char DEFAULT_HISTORY_FILE[] = ".kosh_history";

static fn
resolve_history_path(StringView env_name, StringView default_file)
    -> koshka::Maybe<koshka::Path>
{
  if (let const override_path = koshka::os::get_environment_variable(env_name);
      override_path.has_value() && !override_path->is_empty())
  {
    return koshka::Path{override_path->view()};
  }

  static let const home = koshka::os::get_home_directory();

  if (!home.has_value()) return koshka::None;

  let path = home->clone();

  path.append(default_file);

  return path;
}

static constexpr char KOSH_CALC_HISTORY_FILE[] = ".kosh_calc_history";

struct HistoryFileTracking
{
  os::file_status status{};
  bool            has_status{false};
  bool            is_rewritable{false};
  bool            was_write_failure_reported{false};

  fn
  invalidate() -> void
  {
    has_status                 = false;
    is_rewritable              = false;
    was_write_failure_reported = false;
  }

  fn
  refresh_is_rewritable() -> void
  {
    is_rewritable = has_status && status.has_file_identity;
  }

  fn
  matches_identity(const os::file_status &current) const -> bool
  {
    return is_rewritable && has_status && status.has_file_identity &&
           current.has_file_identity && status.device_id == current.device_id &&
           status.file_id == current.file_id;
  }

  fn
  record(const Path &path, usize expected_byte_count) -> void
  {
    has_status = os::stat_path_following(path.view(), status) &&
                 status.size == expected_byte_count;
  }

  fn
  update_after_append(const HistoryFileTracking &previous,
                      const os::file_status     &appended,
                      bool                       was_empty) -> void
  {
    if (!appended.has_file_identity) {
      is_rewritable = false;
    } else if (previous.has_status && previous.status.has_file_identity) {
      is_rewritable = is_rewritable &&
                      previous.status.device_id == appended.device_id &&
                      previous.status.file_id == appended.file_id;
    } else {
      is_rewritable = was_empty;
    }
  }

  fn
  note_append(const Path                &path,
              const HistoryFileTracking &previous,
              bool                       was_empty,
              usize                      expected_byte_count) -> void
  {
    let appended = os::file_status{};
    unused(os::stat_path_following(path.view(), appended));
    update_after_append(previous, appended, was_empty);
    record(path, expected_byte_count);
  }
};

static HistoryFileTracking HISTORY_FILE{};

static fn
load_history(const Path &path, bool should_allow_missing)
    -> koshka::ErrorOr<koshka::ok>;
static fn
ensure_history_loaded(const Path &path, bool should_allow_missing)
    -> koshka::ErrorOr<koshka::ok>;

static fn
get_history_file_path() -> koshka::Maybe<koshka::Path>
{
  return resolve_history_path("KOSH_HISTORY_FILE", DEFAULT_HISTORY_FILE);
}

static fn
get_calc_history_file_path() -> koshka::Maybe<koshka::Path>
{
  return resolve_history_path("KOSH_CALC_HISTORY", KOSH_CALC_HISTORY_FILE);
}

static String HISTORY_SEARCH_SNAPSHOT{koshka::heap_allocator()};

/* the prompt of the last line read outside the full-screen layout. */
static String LAST_PROMPT{koshka::heap_allocator()};

static fn
get_active_history_file_path() -> koshka::Maybe<koshka::Path>;

/* memory: HISTORY_SEARCH_SNAPSHOT holds the copied history file until the next
           call replaces it. the returned out_contents pointer is valid until
           then.
   time:   at most HISTORY_RACE_ATTEMPT_COUNT attempts, each with one
           read_history_file() call. one lock per call. */
static fn
provide_history_search_snapshot(const char **out_contents, size_t *out_size)
    -> int
{
  if (out_contents == nullptr || out_size == nullptr) {
    return 0;
  }

  try {
    let const path = get_active_history_file_path();

    if (!path.has_value()) return 0;

    let const parent = path->parent_or_current();
    let       lock   = os::acquire_process_lock(parent.view());

    if (!lock.has_value()) return 0;
    defer { os::release_process_lock(lock.take()); };

    /* at this point: path has a value, and the process lock on its parent
       directory is held until the defer above releases it. */
    for (int attempt_index = 0; attempt_index < HISTORY_RACE_ATTEMPT_COUNT;
         attempt_index++)
    {
      let read = read_history_file(*path);

      if (read.is_missing) {
        HISTORY_SEARCH_SNAPSHOT.clear();
        *out_contents = HISTORY_SEARCH_SNAPSHOT.data();
        *out_size     = 0;

        return 1;
      }

      if (read.is_special_file || read.is_too_large ||
          os::file_type_letter(read.status.mode) == 'd')
      {
        return 0;
      }

      /* an append that runs during the read changes the size. */
      if (!read.contents.has_value() ||
          read.contents->count() != read.status.size)
      {
        continue;
      }

      HISTORY_SEARCH_SNAPSHOT = read.contents.take();
      *out_contents           = HISTORY_SEARCH_SNAPSHOT.data();
      *out_size               = HISTORY_SEARCH_SNAPSHOT.count();

      return 1;
    }
  } catch (...) {}

  return 0;
}

struct history_snapshot
{
  String                   path{koshka::heap_allocator()};
  String                   encoded_contents{koshka::heap_allocator()};
  koshka::ArrayList<usize> offsets{koshka::heap_allocator()};
  koshka::ArrayList<usize> durable_offsets{koshka::heap_allocator()};
  HistoryFileTracking      file_tracking{};
  usize                    total_count{0};
  usize                    last_event_number{0};
  usize                    file_byte_count{0};
  usize                    entry_limit{TL_HISTORY_MAX_SIZE};
  usize                    buffer_byte_offset{0};
  usize                    buffer_start_byte_offset{0};
  bool                     is_enabled{true};
  bool                     is_file_bad{false};
  int                      file_errno{0};
  bool                     has_trailing_newline{true};
  bool                     has_buffer{false};
  bool                     is_buffer_loaded{false};
  bool                     is_valid{false};
};

static fn
capture_history_snapshot(history_snapshot &snapshot) -> void
{
  snapshot.path.clear();
  if (::itl_g_history_path != nullptr)
    snapshot.path.append(StringView{::itl_g_history_path});

  snapshot.encoded_contents.clear();
  snapshot.has_buffer = ::itl_g_history_read_buffer != nullptr;
  if (snapshot.has_buffer) {
    snapshot.encoded_contents.append(StringView{
        ::itl_g_history_read_buffer->data, ::itl_g_history_read_buffer->size});
  }

  snapshot.offsets.clear();
  snapshot.durable_offsets.clear();
  snapshot.offsets.reserve(::itl_g_history_count);
  snapshot.durable_offsets.reserve(::itl_g_history_count);

  for (usize index = 0; index < ::itl_g_history_count; index++) {
    let const slot = (::itl_g_history_head + index) % TL_HISTORY_MAX_SIZE;
    snapshot.offsets.push(::itl_g_history_offsets[slot]);
    snapshot.durable_offsets.push(::itl_g_history_durable_offsets[slot]);
  }

  snapshot.file_tracking            = HISTORY_FILE;
  snapshot.total_count              = ::itl_g_history_total_count;
  snapshot.last_event_number        = ::itl_g_last_history_event_number;
  snapshot.file_byte_count          = ::itl_g_history_file_size;
  snapshot.entry_limit              = ::itl_g_history_limit;
  snapshot.buffer_byte_offset       = ::itl_g_history_read_buffer_offset;
  snapshot.buffer_start_byte_offset = ::itl_g_history_read_buffer_start;
  snapshot.is_enabled               = ::itl_g_history_enabled;
  snapshot.is_file_bad              = ::itl_g_history_file_is_bad;
  snapshot.file_errno               = ::itl_g_history_file_errno;
  snapshot.has_trailing_newline     = ::itl_g_history_ends_with_newline;
  snapshot.is_buffer_loaded         = ::itl_g_history_read_buffer_loaded;
  snapshot.is_valid                 = true;
}

static fn
restore_history_snapshot(const history_snapshot &snapshot) -> void
{
  ::itl_g_history_free();

  if (!snapshot.path.is_empty()) {
    ::itl_g_history_path =
        static_cast<char *>(::itl_malloc(snapshot.path.count() + 1));
    memcpy(::itl_g_history_path, snapshot.path.data(), snapshot.path.count());
    ::itl_g_history_path[snapshot.path.count()] = '\0';
  }

  for (usize index = 0; index < snapshot.offsets.count(); index++) {
    ::itl_g_history_offsets[index]         = snapshot.offsets[index];
    ::itl_g_history_durable_offsets[index] = snapshot.durable_offsets[index];
  }

  ::itl_g_history_head              = 0;
  ::itl_g_history_count             = snapshot.offsets.count();
  ::itl_g_history_total_count       = snapshot.total_count;
  ::itl_g_last_history_event_number = snapshot.last_event_number;
  ::itl_g_history_file_size         = snapshot.file_byte_count;
  ::itl_g_history_limit             = snapshot.entry_limit;
  ::itl_g_history_enabled           = snapshot.is_enabled;
  ::itl_g_history_file_is_bad       = snapshot.is_file_bad;
  ::itl_g_history_file_errno        = snapshot.file_errno;
  ::itl_g_history_ends_with_newline = snapshot.has_trailing_newline;

  if (snapshot.has_buffer) {
    ::itl_g_history_read_buffer = ::itl_char_buf_alloc();
    ::itl_char_buf_append_bytes(::itl_g_history_read_buffer,
                                snapshot.encoded_contents.data(),
                                snapshot.encoded_contents.count());
  }

  ::itl_g_history_read_buffer_loaded = snapshot.is_buffer_loaded;
  ::itl_g_history_read_buffer_offset = snapshot.buffer_byte_offset;
  ::itl_g_history_read_buffer_start  = snapshot.buffer_start_byte_offset;

  HISTORY_FILE = snapshot.file_tracking;
}

class CalcHistorySwap
{
public:
  pure fn
  is_active() const wontthrow -> bool
  {
    return m_is_active;
  }

  fn
  enter() -> void
  {
    let const did_restore_calc = exchange(m_shell, m_calc);

    m_is_active = true;

    if (did_restore_calc) return;

    if (koshka::Maybe<koshka::Path> calc = get_calc_history_file_path();
        calc.has_value())
    {
      unused(load_history(*calc, true));
    }
  }

  fn
  leave() -> void
  {
    m_is_active = false;
    unused(exchange(m_calc, m_shell));
  }

private:
  static fn
  exchange(history_snapshot &saved, history_snapshot &incoming) -> bool
  {
    capture_history_snapshot(saved);
    if (!incoming.is_valid) return false;

    restore_history_snapshot(incoming);
    incoming = history_snapshot{};

    return true;
  }

  history_snapshot m_shell{};
  history_snapshot m_calc{};
  bool             m_is_active{false};
};

static CalcHistorySwap CALC_HISTORY_SWAP{};

/* the shell history that enter_empty_history() set aside, valid until
   leave_empty_history() brings it back. */
static history_snapshot HIDDEN_SHELL_HISTORY{};

static fn
get_active_history_file_path() -> koshka::Maybe<koshka::Path>
{
  if (HIDDEN_SHELL_HISTORY.is_valid) return koshka::None;
  if (CALC_HISTORY_SWAP.is_active()) return get_calc_history_file_path();

  return get_history_file_path();
}

fn
enter_calc_history() -> void
{
  CALC_HISTORY_SWAP.enter();
}

fn
leave_calc_history() -> void
{
  CALC_HISTORY_SWAP.leave();
}

fn
enter_empty_history() -> void
{
  capture_history_snapshot(HIDDEN_SHELL_HISTORY);
  ::itl_g_history_free();
  ::itl_g_history_enabled = false;
  /* Up and Down also walk a snapshot of the history file, so its provider is
     detached until the history returns. */
  ::tl_set_history_search_snapshot_callback(nullptr);
}

fn
leave_empty_history() -> void
{
  if (!HIDDEN_SHELL_HISTORY.is_valid) return;

  restore_history_snapshot(HIDDEN_SHELL_HISTORY);
  HIDDEN_SHELL_HISTORY = history_snapshot{};
  ::tl_set_history_search_snapshot_callback(provide_history_search_snapshot);
}

fn
set_save_callback(int (*callback)(const char *text, const char **out_message))
    -> void
{
  ::tl_set_save_callback(callback);
}

fn
set_open_file_callback(tl_open_file_fn callback) -> void
{
  ::tl_set_open_file_callback(callback);
}

fn
set_saved_text(const char *text) -> void
{
  ::tl_set_saved_text(text);
}

fn
set_editor_title(const char *title) -> void
{
  ::tl_set_title(title);
}

fn
set_status(const char *status) -> void
{
  ::tl_set_status(status);
}

fn
get_last_prompt() -> koshka::StringView
{
  return LAST_PROMPT.view();
}

fn
set_full_screen(bool is_enabled) -> void
{
  ::tl_set_full_screen(is_enabled ? 1 : 0);
}

fn
set_line_max(usize byte_count) -> void
{
  ::tl_set_line_max(byte_count);
}

fn
set_start_line(usize line_number) -> void
{
  ::tl_set_predefined_line(line_number);
}

fn
get_history_path() -> koshka::Maybe<koshka::Path>
{
  return get_history_file_path();
}

static bool SHOULD_PERSIST_HISTORY = false;

static fn
is_history_persistent() -> bool
{
  return SHOULD_PERSIST_HISTORY || CALC_HISTORY_SWAP.is_active();
}

fn
set_history_persistent(bool should_persist) -> void
{
  SHOULD_PERSIST_HISTORY = should_persist;
}

static fn
reset_private_history(const Path &path) -> void
{
  ::itl_g_history_free();
  ::itl_g_history_path =
      static_cast<char *>(::itl_malloc(path.text().count() + 1));
  memcpy(::itl_g_history_path, path.text().data(), path.text().count());
  ::itl_g_history_path[path.text().count()] = '\0';
  ::itl_g_history_file_is_bad               = false;
  ::itl_g_history_file_errno                = 0;
  ::itl_g_history_read_buffer               = ::itl_char_buf_alloc();
  ::itl_g_history_read_buffer_loaded        = true;
  ::itl_g_history_read_buffer_offset        = 0;
  ::itl_g_history_read_buffer_start         = 0;
  HISTORY_FILE.invalidate();
}

static fn
find_history_record_end(StringView contents, usize start_offset)
    -> koshka::Maybe<usize>
{
  /* e.g. contents = a, backslash, newline, b, newline; start_offset = 0
       the backslash at index 1 escapes the newline at index 2, so no record
       ends there. the newline at index 4 ends the record and returns 5. */
  bool is_escape_pending = false;

  for (usize position = start_offset; position < contents.length; position++) {
    let const byte = contents[position];
    if (is_escape_pending) {
      is_escape_pending = false;
    } else if (byte == '\\') {
      is_escape_pending = true;
    } else if (byte == '\n') {
      return position + 1;
    }
  }

  return koshka::None;
}

static fn
append_encoded_records_to_private_branch_as_unwritten(StringView records)
    -> bool
{
  if (!::itl_history_ensure_read_buffer() && ::itl_g_history_count != 0) {
    return false;
  }

  let const buffered = ::itl_g_history_read_buffer == nullptr
                           ? StringView{}
                           : StringView{::itl_g_history_read_buffer->data,
                                        ::itl_g_history_read_buffer->size};
  let const private_end_offset =
      ::itl_g_history_read_buffer_offset + buffered.length;
  let const has_unterminated_tail =
      !::itl_g_history_ends_with_newline && !buffered.is_empty();
  usize unterminated_offset = ::itl_g_history_read_buffer_offset;

  if (has_unterminated_tail) {
    usize position = 0;

    for (let end = find_history_record_end(buffered, position); end.has_value();
         end     = find_history_record_end(buffered, position))
    {
      position = *end;
    }

    unterminated_offset += position;
  }

  let payload = String{koshka::heap_allocator()};

  payload.reserve(records.length + 1);
  if (has_unterminated_tail) payload.push('\n');
  payload.append(records);

  if (has_unterminated_tail && private_end_offset > unterminated_offset) {
    ::itl_history_push_offset(unterminated_offset, unterminated_offset);
    ::itl_g_history_total_count += 1;
  }

  let const first_record_offset =
      private_end_offset + (has_unterminated_tail ? 1 : 0);
  usize record_start_offset = 0;

  for (let end = find_history_record_end(records, record_start_offset);
       end.has_value();
       end = find_history_record_end(records, record_start_offset))
  {
    ::itl_history_push_offset(first_record_offset + record_start_offset,
                              UNWRITTEN_HISTORY_RECORD_BYTE_OFFSET);
    ::itl_g_history_total_count += 1;
    record_start_offset = *end;
  }

  ::itl_g_last_history_event_number = ::itl_g_history_total_count;
  ::itl_g_history_ends_with_newline = true;
  ::itl_history_append_read_buffer(private_end_offset, payload.data(),
                                   payload.count());

  return ::itl_g_history_read_buffer != nullptr;
}

fn
write_history() -> koshka::ErrorOr<koshka::ok>
{
  /* memory: written and durable_offsets are heap containers freed on return,
             and written holds a copy of every buffered record. the process
             lock is released by defer.
     time:   O(B) bytes for the record scan, because each record is scanned
             once from its start to its newline, plus one atomic write of
             the same size. B is the buffered history size in bytes. */
  let const path = get_history_file_path();

  if (!path.has_value()) return koshka::Error{"the path is unavailable"};

  let const parent = path->parent_or_current();
  let       lock   = os::acquire_process_lock(parent.view());

  if (!lock.has_value()) return koshka::Error{os::last_system_error_message()};
  defer { os::release_process_lock(lock.take()); };

  TRY(ensure_history_loaded(*path, true));
  if (!::itl_history_ensure_read_buffer() && ::itl_g_history_count != 0) {
    return koshka::Error{"the file contains invalid data"};
  }

  /* at this point: the process lock is held, and the read buffer holds
     every record, or the history has no records. */
  let written         = String{koshka::heap_allocator()};
  let durable_offsets = koshka::ArrayList<usize>{koshka::heap_allocator()};

  durable_offsets.reserve(::itl_g_history_count);
  let const private_contents =
      ::itl_g_history_read_buffer == nullptr
          ? StringView{}
          : StringView{::itl_g_history_read_buffer->data,
                       ::itl_g_history_read_buffer->size};

  for (usize index = 0; index < ::itl_g_history_count; index++) {
    let const start_offset = ::itl_history_index_to_offset(index);

    if (start_offset < ::itl_g_history_read_buffer_offset)
      return koshka::Error{"the file contains invalid data"};
    let const start_offset_in_buffer =
        start_offset - ::itl_g_history_read_buffer_offset;
    let const end_offset_in_buffer =
        find_history_record_end(private_contents, start_offset_in_buffer);

    if (!end_offset_in_buffer.has_value())
      return koshka::Error{"the file contains invalid data"};

    durable_offsets.push(written.count());
    written.append(private_contents.substring_of_length(
        start_offset_in_buffer,
        *end_offset_in_buffer - start_offset_in_buffer));
  }

  if (!write_history_file_atomically(*path, ".kosh_history_write",
                                     written.view()))
  {
    return koshka::Error{os::last_system_error_message()};
  }

  for (usize index = 0; index < ::itl_g_history_count; index++) {
    let const slot = (::itl_g_history_head + index) % TL_HISTORY_MAX_SIZE;
    ::itl_g_history_durable_offsets[slot] = durable_offsets[index];
  }

  ::itl_g_history_file_size   = written.count();
  ::itl_g_history_file_is_bad = false;
  HISTORY_FILE.record(*path, ::itl_g_history_file_size);
  HISTORY_FILE.refresh_is_rewritable();

  return koshka::Success;
}

static fn
load_history(const Path &path, bool should_allow_missing)
    -> koshka::ErrorOr<koshka::ok>
{
  HISTORY_FILE.invalidate();

  /* read_history() takes no process lock (see its call in
     src/builtins/History.cpp), so another shell can replace the file between
     tl_history_load() and the status checks. the loop retries up to
     HISTORY_RACE_ATTEMPT_COUNT times. */
  for (int attempt_index = 0; attempt_index < HISTORY_RACE_ATTEMPT_COUNT;
       attempt_index++)
  {
    let       status_before = os::file_status{};
    let const has_status_before =
        os::stat_path_following(path.view(), status_before);

    if (has_status_before) {
      let const type_letter = os::file_type_letter(status_before.mode);

      if (type_letter != '-' && type_letter != 'd') {
        return koshka::Error{"it is not a regular file"};
      }
    }

    if (::tl_history_load(path.c_str()) != TL_SUCCESS) {
      let const history_errno = errno;
      let const was_missing   = !::itl_g_history_file_is_bad;

      if (!should_allow_missing || !was_missing) {
        if (history_errno == EINVAL) {
          return koshka::Error{StringView{"the file contains invalid data"}};
        }

        let const reason = koshka::os::c_library_error_message(history_errno);

        return koshka::Error{reason.view()};
      }

      let status_after = os::file_status{};

      if (!os::stat_path_following(path.view(), status_after)) {
        if (os::last_system_error_is_missing_file()) {
          ::itl_history_offsets_reset();
          ::itl_g_last_history_event_number  = 0;
          ::itl_g_history_file_size          = 0;
          ::itl_g_history_ends_with_newline  = true;
          ::itl_g_history_file_is_bad        = false;
          ::itl_g_history_file_errno         = 0;
          HISTORY_FILE.is_rewritable         = false;
          ::itl_g_history_read_buffer        = ::itl_char_buf_alloc();
          ::itl_g_history_read_buffer_loaded = true;
          ::itl_g_history_read_buffer_offset = 0;
          ::itl_g_history_read_buffer_start  = 0;

          return koshka::Success;
        }

        return koshka::Error{os::last_system_error_message()};
      }

      continue;
    }

    let status_after = os::file_status{};

    if (!os::stat_path_following(path.view(), status_after)) continue;
    if (!has_status_before ||
        !os::file_status_matches(status_before, status_after))
    {
      continue;
    }

    HISTORY_FILE.status     = status_after;
    HISTORY_FILE.has_status = true;
    HISTORY_FILE.refresh_is_rewritable();

    return koshka::Success;
  }

  return koshka::Error{"the file kept changing"};
}

static fn
sync_history(const Path &path, bool should_allow_missing)
    -> koshka::ErrorOr<koshka::ok>
{
  let status = os::file_status{};

  if (::itl_g_history_path != nullptr &&
      StringView{::itl_g_history_path} == path.view() &&
      !::itl_g_history_file_is_bad && HISTORY_FILE.has_status &&
      os::stat_path_following(path.view(), status) &&
      os::file_status_matches(HISTORY_FILE.status, status))
  {
    return koshka::Success;
  }

  return load_history(path, should_allow_missing);
}

static fn
ensure_history_loaded(const Path &path, bool should_allow_missing)
    -> koshka::ErrorOr<koshka::ok>
{
  if (::itl_g_history_path != nullptr &&
      StringView{::itl_g_history_path} == path.view())
  {
    return koshka::Success;
  }

  return load_history(path, should_allow_missing);
}

fn
read_history() -> koshka::ErrorOr<koshka::ok>
{
  let const path = get_history_file_path();

  if (!path.has_value()) return koshka::Error{"the path is unavailable"};

  return sync_history(*path, false);
}

fn
sync_history() -> koshka::ErrorOr<koshka::ok>
{
  let const path = get_history_file_path();

  if (!path.has_value()) return koshka::Error{"the path is unavailable"};

  let const parent = path->parent_or_current();
  let       lock   = os::acquire_process_lock(parent.view());

  if (!lock.has_value()) return koshka::Error{os::last_system_error_message()};
  defer { os::release_process_lock(lock.take()); };

  return load_history(*path, true);
}

fn
clear_history() -> koshka::ErrorOr<koshka::ok>
{
  let const path = get_history_file_path();

  if (!path.has_value()) return koshka::Error{"the path is unavailable"};

  reset_private_history(*path);

  return koshka::Success;
}

fn
import_history(StringView contents) -> koshka::ErrorOr<koshka::ok>
{
  let const path = get_history_file_path();

  if (!path.has_value()) return koshka::Error{"the path is unavailable"};

  TRY(ensure_history_loaded(*path, true));
  if (::itl_g_history_limit == 0 || contents.is_empty()) {
    return koshka::Success;
  }

  /* at this point: the history is loaded, the history limit is nonzero,
     and contents is not empty. */
  let records = String{koshka::heap_allocator(), contents};

  if (contents[contents.length - 1] != '\n') records.push('\n');
  if (!append_encoded_records_to_private_branch_as_unwritten(records.view()))
    return koshka::Error{"the file contains invalid data"};

  return koshka::Success;
}

fn
append_unwritten_history() -> koshka::ErrorOr<koshka::ok>
{
  /* memory: payload holds the encoded unwritten records, and unwritten_slots
             and unwritten_byte_offsets hold one entry per unwritten record.
             all are freed on return. the process lock is released by defer.
     time:   O(count) to scan the slots and O(U) bytes to find the record ends,
             where U is the byte count of the unwritten records. one 1-byte
             read of the file end, then one append write of a separator and U
             bytes. */
  let const path = get_history_file_path();

  if (!path.has_value()) return koshka::Error{"the path is unavailable"};

  let const parent = path->parent_or_current();
  let       lock   = os::acquire_process_lock(parent.view());

  if (!lock.has_value()) return koshka::Error{os::last_system_error_message()};
  defer { os::release_process_lock(lock.take()); };

  TRY(ensure_history_loaded(*path, true));
  if (::itl_g_history_count == 0) return koshka::Success;
  if (!::itl_history_ensure_read_buffer())
    return koshka::Error{"the file contains invalid data"};

  /* at this point: the process lock is held, the history has at least
     one record, and the read buffer is valid. */
  let const buffered  = StringView{::itl_g_history_read_buffer->data,
                                   ::itl_g_history_read_buffer->size};
  let       payload   = String{koshka::heap_allocator()};
  let unwritten_slots = koshka::ArrayList<usize>{koshka::heap_allocator()};
  let unwritten_byte_offsets =
      koshka::ArrayList<usize>{koshka::heap_allocator()};

  for (usize index = 0; index < ::itl_g_history_count; index++) {
    let const slot = (::itl_g_history_head + index) % TL_HISTORY_MAX_SIZE;

    if (::itl_g_history_durable_offsets[slot] !=
        UNWRITTEN_HISTORY_RECORD_BYTE_OFFSET)
    {
      continue;
    }

    let const start_offset = ::itl_g_history_offsets[slot];

    if (start_offset < ::itl_g_history_read_buffer_offset)
      return koshka::Error{"the file contains invalid data"};

    let const start_offset_in_buffer =
        start_offset - ::itl_g_history_read_buffer_offset;
    let const end_offset_in_buffer =
        find_history_record_end(buffered, start_offset_in_buffer);

    if (!end_offset_in_buffer.has_value())
      return koshka::Error{"the file contains invalid data"};

    unwritten_slots.push(slot);
    unwritten_byte_offsets.push(payload.count());
    payload.append(buffered.substring_of_length(start_offset_in_buffer,
                                                *end_offset_in_buffer -
                                                    start_offset_in_buffer));
  }

  if (payload.is_empty()) return koshka::Success;

  let const file_byte_count =
      os::path_file_size(path->text().view()).value_or(0);
  bool should_add_file_separator = false;

  if (file_byte_count > 0) {
    let const readable =
        os::open_file_descriptor(path->view(), os::file_open_mode::Read);

    if (!readable.has_value())
      return koshka::Error{os::last_system_error_message()};

    let const read_fd   = readable.value();
    char      last_byte = '\n';
    let const was_positioned =
        os::seek_descriptor_from_start(read_fd, file_byte_count - 1);
    let const read_byte_count = was_positioned
                                    ? os::read_fd(read_fd, &last_byte, 1)
                                    : koshka::Maybe<usize>{};
    let const was_read = read_byte_count.has_value() && *read_byte_count == 1;

    if (!os::close_fd(read_fd) || !was_read) {
      return koshka::Error{os::last_system_error_message()};
    }

    should_add_file_separator = last_byte != '\n';
  }

  let written = String{koshka::heap_allocator()};

  if (should_add_file_separator) written.push('\n');
  written.append(payload.view());

  let const opened =
      os::open_file_descriptor(path->view(), os::file_open_mode::AppendPrivate);

  if (!opened.has_value())
    return koshka::Error{os::last_system_error_message()};

  let const fd = opened.value();

  if (!os::write_all(fd, written.data(), written.count())) {
    let const failure_message = os::last_system_error_message();
    unused(os::close_fd(fd));

    return koshka::Error{failure_message.view()};
  }

  if (!os::close_fd(fd)) return koshka::Error{os::last_system_error_message()};

  let const first_byte_offset =
      static_cast<usize>(file_byte_count) + (should_add_file_separator ? 1 : 0);

  for (usize index = 0; index < unwritten_slots.count(); index++) {
    ::itl_g_history_durable_offsets[unwritten_slots[index]] =
        first_byte_offset + unwritten_byte_offsets[index];
  }

  let const previous_tracking = HISTORY_FILE;

  ::itl_g_history_file_size = first_byte_offset + payload.count();
  HISTORY_FILE.note_append(*path, previous_tracking, file_byte_count == 0,
                           ::itl_g_history_file_size);

  return koshka::Success;
}

fn
set_history_enabled(bool is_enabled) -> void
{
  ::tl_set_history_enabled(is_enabled);
}

fn
set_history_limit(usize entry_count) -> void
{
  ::tl_set_history_limit(entry_count);
}

struct history_event
{
  usize  number;
  String command;
};

fn
get_newest_history_event_number() -> koshka::ErrorOr<koshka::Maybe<usize>>
{
  let const path = get_history_file_path();

  if (!path.has_value()) return koshka::Maybe<usize>{koshka::None};
  TRY(ensure_history_loaded(*path, true));
  if (::itl_g_history_count == 0) return koshka::Maybe<usize>{koshka::None};

  /* at this point: the history is loaded with at least one record. */
  return koshka::Maybe<usize>{::itl_g_history_total_count};
}

fn
get_history_events(koshka::Allocator    allocator,
                   koshka::Maybe<usize> after_event_number)
    -> koshka::ErrorOr<koshka::ArrayList<history_event>>
{
  let       events = koshka::ArrayList<history_event>{allocator};
  let const path   = get_history_file_path();

  if (!path.has_value()) return events;

  TRY(ensure_history_loaded(*path, true));
  if (::itl_g_history_count == 0) return events;
  if (!::itl_history_ensure_read_buffer())
    return koshka::Error{"the file contains invalid data"};

  /* at this point: the history is loaded with at least one record, and the
     read buffer is valid. */
  let const first_number =
      ::itl_g_history_total_count - ::itl_g_history_count + 1;
  usize first_index = 0;

  if (after_event_number.has_value() && *after_event_number >= first_number) {
    first_index = *after_event_number - first_number + 1;
  }

  char decoded[ITL_STRING_MAX_LEN + 1];

  for (usize index = first_index; index < ::itl_g_history_count; index++) {
    usize decoded_byte_count = 0;

    if (!::itl_history_decode_entry_buffered(
            ::itl_history_index_to_offset(index), decoded, sizeof(decoded),
            &decoded_byte_count))
    {
      return koshka::Error{"the file contains invalid data"};
    }

    events.push(history_event{
        first_number + index,
        koshka::String{allocator,
                       koshka::StringView{decoded, decoded_byte_count}}
    });
  }

  return events;
}

template <class Match>
static fn
find_history_event(koshka::Allocator    allocator,
                   koshka::Maybe<usize> before_event_number,
                   Match do_match) -> koshka::Maybe<history_event>
{
  let const path = get_history_file_path();
  if (!path.has_value() || ensure_history_loaded(*path, true).is_error()) {
    return koshka::None;
  }
  if (::itl_g_history_count == 0) return koshka::None;
  if (!::itl_history_ensure_read_buffer()) return koshka::None;

  /* at this point: the history is loaded with at least one record, and the
     read buffer is valid. */
  let const first_number =
      ::itl_g_history_total_count - ::itl_g_history_count + 1;
  char decoded[ITL_STRING_MAX_LEN + 1];

  for (usize index = ::itl_g_history_count; index > 0; index--) {
    let const number = first_number + index - 1;

    if (before_event_number.has_value() && number >= *before_event_number) {
      continue;
    }

    usize decoded_byte_count = 0;

    if (!::itl_history_decode_entry_buffered(
            ::itl_history_index_to_offset(index - 1), decoded, sizeof(decoded),
            &decoded_byte_count))
    {
      return koshka::None;
    }

    let const command = koshka::StringView{decoded, decoded_byte_count};

    if (do_match(number, command))
      return history_event{
          number, koshka::String{allocator, command}
      };
  }

  return koshka::None;
}

fn
get_relative_history_event(koshka::Allocator    allocator,
                           usize                distance,
                           koshka::Maybe<usize> before_event_number)
    -> koshka::Maybe<history_event>
{
  if (distance == 0) return koshka::None;

  usize remaining_event_count = distance;

  return find_history_event(
      allocator, before_event_number,
      [&](usize, StringView) { return --remaining_event_count == 0; });
}

fn
get_numbered_history_event(koshka::Allocator    allocator,
                           usize                wanted_number,
                           koshka::Maybe<usize> before_event_number)
    -> koshka::Maybe<history_event>
{
  return find_history_event(
      allocator, before_event_number,
      [&](usize number, StringView) { return number == wanted_number; });
}

fn
get_prefixed_history_event(koshka::Allocator    allocator,
                           StringView           prefix,
                           koshka::Maybe<usize> before_event_number)
    -> koshka::Maybe<history_event>
{
  return find_history_event(
      allocator, before_event_number,
      [&](usize, StringView command) { return command.starts_with(prefix); });
}

fn
get_containing_history_event(koshka::Allocator    allocator,
                             StringView           text,
                             koshka::Maybe<usize> before_event_number)
    -> koshka::Maybe<history_event>
{
  return find_history_event(allocator, before_event_number,
                            [&](usize, StringView command) {
                              return command.find_substring(text).has_value();
                            });
}

static fn
append_private_history_event(const itl_string_t *entry, StringView command)
    -> koshka::Maybe<usize>
{
  ::itl_g_last_history_event_number = 0;
  if (::itl_g_history_file_is_bad || entry->length <= 1) {
    return koshka::None;
  }

  if (::itl_g_history_count > 0) {
    if (!::itl_history_ensure_read_buffer()) return koshka::None;

    char  newest[ITL_STRING_MAX_LEN];
    usize newest_byte_count = 0;

    if (::itl_history_decode_entry_buffered(
            ::itl_history_index_to_offset(::itl_g_history_count - 1), newest,
            sizeof(newest), &newest_byte_count) &&
        ::itl_string_equal_bytes(entry, newest, newest_byte_count))
    {
      ::itl_g_last_history_event_number = ::itl_g_history_total_count;

      return ::itl_g_history_total_count;
    }
  }

  let record = String{koshka::heap_allocator()};

  encode_history_record(record, command);
  if (!append_encoded_records_to_private_branch_as_unwritten(record.view()))
    return koshka::None;

  return ::itl_g_last_history_event_number;
}

fn
append_history_event(StringView command) -> koshka::Maybe<usize>
{
  if (command.is_empty() || command.length > ITL_HISTORY_ENTRY_MAX_BYTES ||
      !is_history_contents_valid(command))
  {
    return koshka::None;
  }

  let const path = get_active_history_file_path();

  if (!path.has_value()) return koshka::None;

  let const parent = path->parent_or_current();
  let       lock   = os::acquire_process_lock(parent.view());

  if (!lock.has_value()) return koshka::None;
  defer { os::release_process_lock(lock.take()); };

  if (ensure_history_loaded(*path, true).is_error()) return koshka::None;
  if (::itl_g_history_limit == 0) return ::itl_g_history_total_count;

  itl_string_t *entry = ::itl_string_alloc();

  defer { ITL_STRING_FREE(entry); };

  if (!::itl_string_from_bytes(entry, command.data, command.length))
    return koshka::None;

  /* at this point: the process lock is held, the history is loaded with a
     nonzero limit, and entry holds a copy of command until the return. */
  if (!is_history_persistent())
    return append_private_history_event(entry, command);

  let const was_empty         = ::itl_g_history_total_count == 0;
  let const previous_tracking = HISTORY_FILE;

  if (!::itl_history_append_to_file(entry, false, false)) {
    /* the first write failure is reported once; later commands are not
       recorded until the file is loaded again. */
    if (::itl_g_history_file_is_bad && ::itl_g_history_file_errno != 0 &&
        !HISTORY_FILE.was_write_failure_reported)
    {
      HISTORY_FILE.was_write_failure_reported = true;
      let const reason =
          koshka::os::c_library_error_message(::itl_g_history_file_errno);

      koshka::show_message(
          koshka::Error{"Toiletline: could not save history: " + reason}
              .to_string());
    }

    return koshka::None;
  }
  HISTORY_FILE.note_append(*path, previous_tracking, was_empty,
                           ::itl_g_history_file_size);

  return ::itl_g_last_history_event_number;
}

fn
rewrite_history_events(usize                                        number,
                       const koshka::ArrayList<koshka::StringView> &expected,
                       const koshka::ArrayList<koshka::String> &replacements)
    -> bool
{
  /* memory: contents holds the durable file when should_rewrite_file is set,
             durable_rewritten and private_rewritten hold the rewritten
             contents, the span arrays hold one entry per removed record, and
             the offset arrays hold one usize per record. all are freed on
             return. the process lock is released by defer.
     time:   O(F + B) bytes for the reads, the copies, and the atomic write,
             where F is the durable file size and B is the private buffer size.
             the offset loops take O(count) steps, where count is the record
             count. */
  let const path = get_history_file_path();

  if (!path.has_value() || expected.is_empty()) {
    return false;
  }

  let const parent = path->parent_or_current();
  let       lock   = os::acquire_process_lock(parent.view());

  if (!lock.has_value()) return false;
  defer { os::release_process_lock(lock.take()); };

  if (ensure_history_loaded(*path, false).is_error()) return false;
  if (::itl_g_history_count == 0) return false;

  let const first_number =
      ::itl_g_history_total_count - ::itl_g_history_count + 1;
  let const removed_count = expected.count();

  if (number < first_number ||
      number - first_number + removed_count > ::itl_g_history_count)
  {
    return false;
  }

  let const index       = number - first_number;
  let const do_get_slot = [&](usize offset_from_index) {
    return (::itl_g_history_head + index + offset_from_index) %
           TL_HISTORY_MAX_SIZE;
  };
  let const private_start_offset = ::itl_g_history_offsets[do_get_slot(0)];
  let       private_spans =
      koshka::ArrayList<history_record_span>{koshka::heap_allocator()};
  let durable_spans =
      koshka::ArrayList<history_record_span>{koshka::heap_allocator()};

  bool should_rewrite_file = false;

  if (is_history_persistent()) {
    for (usize offset_from_index = 0; offset_from_index < removed_count;
         offset_from_index++)
    {
      if (::itl_g_history_durable_offsets[do_get_slot(offset_from_index)] !=
          UNWRITTEN_HISTORY_RECORD_BYTE_OFFSET)
      {
        should_rewrite_file = true;
        break;
      }
    }
  }

  let contents = String{koshka::heap_allocator()};

  if (should_rewrite_file) {
    let read_contents = path->read_entire_file();

    if (!read_contents.has_value()) return false;

    let current_status = os::file_status{};

    if (!os::stat_path_following(path->text().view(), current_status))
      return false;
    if (!HISTORY_FILE.matches_identity(current_status)) return false;

    contents = read_contents.take();

    let expected_encoded = koshka::String{koshka::heap_allocator()};

    for (usize offset_from_index = 0; offset_from_index < removed_count;
         offset_from_index++)
    {
      let const durable_offset =
          ::itl_g_history_durable_offsets[do_get_slot(offset_from_index)];

      if (durable_offset == UNWRITTEN_HISTORY_RECORD_BYTE_OFFSET) continue;

      let const end_offset =
          find_history_record_end(contents.view(), durable_offset);

      if (!end_offset.has_value()) return false;
      if (!durable_spans.is_empty() &&
          durable_offset < durable_spans.back().end_byte_offset)
      {
        return false;
      }

      expected_encoded.clear();
      encode_history_record(expected_encoded, expected[offset_from_index]);

      if (contents.view().substring_of_length(durable_offset,
                                              *end_offset - durable_offset) !=
          expected_encoded.view())
      {
        return false;
      }

      durable_spans.push(history_record_span{durable_offset, *end_offset});
    }
  }

  if (!::itl_history_ensure_read_buffer() ||
      private_start_offset < ::itl_g_history_read_buffer_offset)
  {
    return false;
  }
  let const private_contents = StringView{::itl_g_history_read_buffer->data,
                                          ::itl_g_history_read_buffer->size};
  let const private_start_offset_in_buffer =
      private_start_offset - ::itl_g_history_read_buffer_offset;

  char  decoded[ITL_STRING_MAX_LEN + 1];
  usize decoded_byte_count = 0;

  for (usize offset_from_index = 0; offset_from_index < removed_count;
       offset_from_index++)
  {
    let const private_offset =
        ::itl_g_history_offsets[do_get_slot(offset_from_index)];

    if (!::itl_history_decode_entry_buffered(
            private_offset, decoded, sizeof(decoded), &decoded_byte_count) ||
        koshka::StringView{decoded, decoded_byte_count} !=
            expected[offset_from_index])
    {
      return false;
    }

    let const start_in_buffer =
        private_offset - ::itl_g_history_read_buffer_offset;
    let const end_in_buffer =
        find_history_record_end(private_contents, start_in_buffer);

    if (!end_in_buffer.has_value()) return false;
    private_spans.push(history_record_span{start_in_buffer, *end_in_buffer});
  }

  let encoded_replacements = koshka::String{koshka::heap_allocator()};
  let replacement_byte_offsets =
      koshka::ArrayList<usize>{koshka::heap_allocator()};

  for (let const &replacement : replacements) {
    if (replacement.count() > ITL_HISTORY_ENTRY_MAX_BYTES ||
        !is_history_contents_valid(replacement.view()))
    {
      return false;
    }

    replacement_byte_offsets.push(encoded_replacements.count());
    encode_history_record(encoded_replacements, replacement.view());
  }

  let durable_rewritten = koshka::String{koshka::heap_allocator()};
  let private_rewritten = koshka::String{koshka::heap_allocator()};

  let const durable_start_offset =
      durable_spans.is_empty() ? usize{0} : durable_spans[0].start_byte_offset;
  let const durable_removed_byte_count =
      should_rewrite_file
          ? splice_history_spans(durable_rewritten, contents.view(),
                                 durable_spans, encoded_replacements.view())
          : usize{0};
  let const private_removed_byte_count =
      splice_history_spans(private_rewritten, private_contents, private_spans,
                           encoded_replacements.view());

  let private_offsets = koshka::ArrayList<usize>{koshka::heap_allocator()};
  let durable_offsets = koshka::ArrayList<usize>{koshka::heap_allocator()};
  let const resulting_count =
      ::itl_g_history_count - removed_count + replacements.count();

  private_offsets.reserve(resulting_count);
  durable_offsets.reserve(resulting_count);

  for (usize old_index = 0; old_index < index; old_index++) {
    let const old_slot =
        (::itl_g_history_head + old_index) % TL_HISTORY_MAX_SIZE;

    private_offsets.push(::itl_g_history_offsets[old_slot] -
                         ::itl_g_history_read_buffer_offset);
    durable_offsets.push(::itl_g_history_durable_offsets[old_slot]);
  }

  for (let const replacement_byte_offset : replacement_byte_offsets) {
    private_offsets.push(private_start_offset_in_buffer +
                         replacement_byte_offset);
    durable_offsets.push(should_rewrite_file
                             ? durable_start_offset + replacement_byte_offset
                             : UNWRITTEN_HISTORY_RECORD_BYTE_OFFSET);
  }

  for (usize old_index = index + removed_count;
       old_index < ::itl_g_history_count; old_index++)
  {
    let const old_slot =
        (::itl_g_history_head + old_index) % TL_HISTORY_MAX_SIZE;
    private_offsets.push(
        ::itl_g_history_offsets[old_slot] - ::itl_g_history_read_buffer_offset -
        private_removed_byte_count + encoded_replacements.count());

    let const old_durable_offset = ::itl_g_history_durable_offsets[old_slot];
    let const is_durable_offset_moved =
        should_rewrite_file &&
        old_durable_offset != UNWRITTEN_HISTORY_RECORD_BYTE_OFFSET;

    durable_offsets.push(is_durable_offset_moved
                             ? old_durable_offset - durable_removed_byte_count +
                                   encoded_replacements.count()
                             : old_durable_offset);
  }

  if (should_rewrite_file) {
    let const current_contents = path->read_entire_file();
    if (!current_contents.has_value() ||
        current_contents->view() != contents.view() ||
        !write_history_file_atomically(*path, ".kosh_history_fc",
                                       durable_rewritten.view()))
    {
      return false;
    }
  }

  /* at this point: the history lock is held, the history file holds
     durable_rewritten when should_rewrite_file is set, and the in-memory
     offsets still describe the records from before the replacement. */
  let const new_total_count =
      ::itl_g_history_total_count - removed_count + replacements.count();
  let const retained_count = private_offsets.count() < ::itl_g_history_limit
                                 ? private_offsets.count()
                                 : ::itl_g_history_limit;
  let const first_retained_index = private_offsets.count() - retained_count;

  for (usize new_index = 0; new_index < retained_count; new_index++) {
    ::itl_g_history_offsets[new_index] =
        private_offsets[first_retained_index + new_index];
    ::itl_g_history_durable_offsets[new_index] =
        durable_offsets[first_retained_index + new_index];
  }

  ::itl_g_history_head              = 0;
  ::itl_g_history_count             = retained_count;
  ::itl_g_history_total_count       = new_total_count;
  ::itl_g_last_history_event_number = 0;
  if (should_rewrite_file)
    ::itl_g_history_file_size = durable_rewritten.count();
  ::itl_g_history_ends_with_newline =
      private_rewritten.is_empty() || private_rewritten.back() == '\n';
  ::itl_g_history_file_is_bad = false;
  ::itl_history_read_fd_invalidate();
  ::itl_g_history_read_buffer = ::itl_char_buf_alloc();
  ::itl_char_buf_append_bytes(::itl_g_history_read_buffer,
                              private_rewritten.data(),
                              private_rewritten.count());
  ::itl_g_history_read_buffer_loaded = true;
  ::itl_g_history_read_buffer_offset = 0;
  ::itl_g_history_read_buffer_start  = 0;
  if (!should_rewrite_file) return true;

  HISTORY_FILE.record(*path, ::itl_g_history_file_size);
  HISTORY_FILE.refresh_is_rewritable();

  return HISTORY_FILE.is_rewritable;
}

fn
set_title(StringView title) -> void
{
  if (!::itl_g_is_active) return;

  let const output = koshka::colors::stdout_is_a_terminal()   ? KOSH_STDOUT
                     : koshka::colors::stderr_is_a_terminal() ? KOSH_STDERR
                                                              : KOSH_INVALID_FD;

  if (output == KOSH_INVALID_FD) return;

  /* memory: sequence reserves at most MAX_TITLE_LENGTH + 5 bytes and is freed
             on return.
     time:   O(title.count()) for the sanitizing loop, because each iteration
             advances position. at most one os::write_all() call writes the
             sequence. */
  static constexpr usize MAX_TITLE_LENGTH = 4096;
  let                    sequence         = String{koshka::heap_allocator()};

  let const nesting = os::get_environment_variable("KOSH_SSH_NESTING");
  let const prefix = nesting.has_value() && !nesting->is_empty()
                         ? StringView{"ssh: "}
                         : StringView{};
  let const title_length = title.count() + prefix.length;

  sequence.reserve(title_length < MAX_TITLE_LENGTH ? title_length + 5
                                                   : MAX_TITLE_LENGTH + 5);
  sequence += "\x1b]0;";
  sequence += prefix;

  bool was_space_appended = false;

  for (usize position = 0;
       position < title.count() && sequence.count() < MAX_TITLE_LENGTH + 4;)
  {
    let const byte          = title[position];
    let const unsigned_byte = static_cast<unsigned char>(byte);

    if (byte == '\t' || byte == '\n' || byte == '\r') {
      if (!was_space_appended) sequence.push(' ');
      was_space_appended = true;
      position++;
      continue;
    }

    if (byte == '\x1b' && position + 1 < title.count() &&
        (title[position + 1] == ']' || title[position + 1] == 'P' ||
         title[position + 1] == 'X' || title[position + 1] == '^' ||
         title[position + 1] == '_'))
    {
      position += 2;

      while (position < title.count()) {
        if (title[position] == '\a') {
          position++;
          break;
        }

        if (title[position] == '\x1b' && position + 1 < title.count() &&
            title[position + 1] == '\\')
        {
          position += 2;
          break;
        }

        position++;
      }

      continue;
    }

    if (byte == '\x1b' && position + 1 < title.count() &&
        title[position + 1] == '[')
    {
      let end_position = position + 2;

      while (end_position < title.count() &&
             (title[end_position] < '@' || title[end_position] > '~'))
      {
        end_position++;
      }

      if (end_position < title.count()) {
        position = end_position + 1;
        continue;
      }
    }

    if (unsigned_byte < 0x20 || unsigned_byte == 0x7f) {
      position++;
      continue;
    }

    if (unsigned_byte < 0x80) {
      sequence.push(byte);
      was_space_appended = byte == ' ';
      position++;
      continue;
    }

    let const decoded = utils::decode_strict_utf8(title, position);

    if (!decoded.has_value() ||
        (decoded->value >= 0x80u && decoded->value <= 0x9fu))
    {
      position++;
      continue;
    }

    if (sequence.count() + decoded->length > MAX_TITLE_LENGTH + 4) break;

    sequence.append(title.substring_of_length(position, decoded->length));
    was_space_appended = false;
    position += decoded->length;
  }

  sequence.push('\a');

  unused(os::write_all(output, sequence.data(), sequence.count()));
}

fn
set_idle_title() -> void
{
  static const String user =
      os::get_current_user().value_or(String{koshka::heap_allocator(), "???"});
  let const directory = Path::current_directory().text();
  let       title     = String{koshka::heap_allocator()};

  title.reserve(user.count() + directory.count() + 3);
  title += user;
  title += " @ ";
  title += directory;
  set_title(title.view());
}

fn
enable_editor_commands(koshka::EvalContext &context) -> void
{
  EDITOR_COMMAND_CONTEXT = &context;
  ::tl_set_edit_callback(kosh_edit_callback);
  ::tl_set_option_callback(kosh_option_callback);
  ::tl_set_format_callback(kosh_format_callback);
}

fn
enable_completion(koshka::EvalContext &context) -> void
{
  COMPLETION_SESSION.context = &context;
  ::tl_set_complete_callback(kosh_completion_callback);
  ::itl_g_close_path_search  = [] { COMPLETION_SESSION.path_search = {}; };
  ::itl_g_directory_identity = completion_directory_identity;
  if constexpr (!koshka::os::IS_FILESYSTEM_CASE_SENSITIVE) {
    ::itl_g_same_directory_identity = [](const char *first,
                                         const char *second) {
      return koshka::os::paths_are_same_file(first, second);
    };
  }
  ::tl_set_highlight_callback(kosh_highlight_callback);
  ::tl_set_highlight_follows_cursor(1);
  ::tl_set_ghost_validate_callback(kosh_ghost_validate_callback);
  ::tl_set_history_select_callback(kosh_history_select_callback);
  ::tl_set_pair_role_callback(kosh_pair_role_callback);
  enable_editor_commands(context);

  if (!context.get_variable_value(SELECTOR_COMMAND_VARIABLE).has_value())
    context.set_shell_variable(SELECTOR_COMMAND_VARIABLE,
                               DEFAULT_SELECTOR_COMMAND);

  if (!context.get_variable_value(SELECTOR_OPTIONS_VARIABLE).has_value())
    context.set_shell_variable(SELECTOR_OPTIONS_VARIABLE,
                               DEFAULT_SELECTOR_OPTIONS_WITHOUT_RECORD_FRAMING);
}

fn
disable_shell_completion() -> void
{
  COMPLETION_SESSION.context = nullptr;
  ::tl_set_complete_callback(nullptr);
  ::itl_g_close_path_search       = nullptr;
  ::itl_g_directory_identity      = nullptr;
  ::itl_g_same_directory_identity = nullptr;
  ::tl_set_highlight_callback(nullptr);
  ::tl_set_highlight_follows_cursor(0);
  ::tl_set_ghost_validate_callback(nullptr);
  ::tl_set_history_select_callback(nullptr);
  ::tl_set_pair_role_callback(nullptr);
  ::tl_set_format_callback(nullptr);
}

fn
disable_completion() -> void
{
  disable_shell_completion();
  EDITOR_COMMAND_CONTEXT = nullptr;
  ::tl_set_edit_callback(nullptr);
  ::tl_set_option_callback(nullptr);
  ::tl_set_format_callback(nullptr);
}

fn
is_completion_enabled() -> bool
{
  return COMPLETION_SESSION.context != nullptr;
}

fn
enable_job_notifications(koshka::EvalContext &context) -> void
{
  JOB_CONTEXT = &context;
  ::tl_set_wake_callback(kosh_wake_callback);
}

fn
set_ghost_enabled(bool is_enabled) -> void
{
  ::tl_set_ghost_enabled(is_enabled ? 1 : 0);
}

fn
set_space_after_completion(u8 mode) -> void
{
  ::tl_set_space_after_completion(static_cast<tl_space_after_completion>(mode));
}

fn
set_history_prefix_search(bool is_enabled) -> void
{
  ::tl_set_history_prefix_search(is_enabled ? 1 : 0);
}

fn
set_hint_row(bool should_show_hints, bool should_show_diagnostics) -> void
{
  COMPLETION_SESSION.should_show_hints       = should_show_hints;
  COMPLETION_SESSION.should_show_diagnostics = should_show_diagnostics;

  let const is_row_shown = should_show_hints || should_show_diagnostics;

  ::tl_set_hint_callback(is_row_shown ? kosh_hint_callback : nullptr);
  ::tl_set_idle_callback(kosh_idle_callback, IDLE_DELAY_MS, IDLE_REPEAT_MS);
  koshka::completion::set_slow_gather_notice(::tl_show_completion_loading);
}

fn
set_auto_pair(bool is_enabled) -> void
{
  ::tl_set_auto_pair(is_enabled ? 1 : 0);
}

fn
set_wrap_width(usize column_count) -> void
{
  ::tl_set_wrap_width(column_count);
}

fn
set_extended_keys(bool is_enabled) -> void
{
  ::tl_set_extended_keys(is_enabled ? 1 : 0);
}

fn
set_highlight_enabled(bool is_enabled) -> void
{
  ::tl_set_highlight_callback(is_enabled ? kosh_highlight_callback : nullptr);
}

fn
set_colors_enabled(bool is_enabled) -> void
{
  ::tl_set_colors_enabled(is_enabled ? 1 : 0);
}

fn
set_edit_mode(edit_mode mode) -> void
{
  switch (mode) {
  case edit_mode::Emacs:    ::tl_set_edit_mode(TL_EDIT_MODE_EMACS); break;
  case edit_mode::Vi:       ::tl_set_edit_mode(TL_EDIT_MODE_VI_INSERT); break;
  case edit_mode::ViNormal: ::tl_set_edit_mode(TL_EDIT_MODE_VI_COMMAND); break;
  }
}

fn
set_tab_selector(koshka::tab_selector_mode selector) -> void
{
  COMPLETION_SESSION.tab_selector = selector;
  ::tl_set_completion_menu_enabled(selector ==
                                   koshka::tab_selector_mode::Interactive);
}

fn
is_active() -> bool
{
  return ::itl_g_is_active;
}

fn
initialize() -> void
{
  if (koshka::Maybe<koshka::Path> kosh_history = get_history_file_path();
      kosh_history.has_value())
  {
    let const result = load_history(*kosh_history, true);

    if (result.is_error()) {
      koshka::show_message(koshka::Warning{
          koshka::StringView{"Cannot read history from '"} +
          kosh_history->text().view() + "': " + result.error().message()}
                               .to_string());
    }
  }

  koshka::os::install_fatal_exit_hook(restore_terminal_for_exit);

  if (::tl_init() != TL_SUCCESS) {
    throw koshka::ErrorWithDetails{
        "Toiletline: could not initialize the terminal: " +
            koshka::os::last_system_error_message(),
        "The input is not a terminal, pass `-` to read stdin or `-c`/`-s`"};
  }

  if (koshka::os::is_stdout_a_tty() && !::itl_tty_get_size(nullptr, nullptr)) {
    koshka::show_warning(
        "Could not determine the terminal size; using 80 columns and 24 rows.");
  }

  ::tl_set_history_search_snapshot_callback(provide_history_search_snapshot);
}

static fn
compact_history_file_from_locked_reread(usize entry_limit) -> bool
{
  if (!is_history_persistent()) return true;

  let const path = get_history_file_path();

  if (!path.has_value()) return true;

  let const parent = path->parent_or_current();
  let       lock   = os::acquire_process_lock(parent.view());

  if (!lock.has_value()) return false;
  defer { os::release_process_lock(lock.take()); };

  set_history_limit(entry_limit);
  if (load_history(*path, true).is_error()) return false;

  if (entry_limit == 0 || ::itl_g_history_total_count <= entry_limit ||
      entry_limit > ::itl_g_history_limit)
  {
    return true;
  }

  /* at this point: the process lock is held, the history is loaded, and
     entry_limit is nonzero and less than itl_g_history_total_count. */

  let contents = String{koshka::heap_allocator()};

  if (!::itl_history_ensure_read_buffer() && ::itl_g_history_count != 0) {
    return false;
  }

  char decoded[ITL_STRING_MAX_LEN + 1];

  for (usize index = 0; index < ::itl_g_history_count; index++) {
    usize decoded_byte_count = 0;

    if (!::itl_history_decode_entry_buffered(
            ::itl_history_index_to_offset(index), decoded, sizeof(decoded),
            &decoded_byte_count))
    {
      return false;
    }

    encode_history_record(contents, StringView{decoded, decoded_byte_count});
  }

  if (!write_history_file_atomically(*path, ".kosh_history_compact",
                                     contents.view()))
    return false;

  /* at this point: the file at path holds contents. */
  return !load_history(*path, false).is_error();
}

fn
exit(usize history_size_limit) -> void
{
  if (!compact_history_file_from_locked_reread(history_size_limit)) {
    if (::itl_g_history_file_is_bad && ::itl_g_history_file_errno == 0) {
      koshka::ErrorWithDetails error{
          "Toiletline: history was not saved because the history file "
          "contains invalid data",
          "Remove or repair the file to record history again"};
      koshka::show_message(error.to_string());
    } else {
      let const message =
          ::itl_g_history_file_errno != 0
              ? koshka::os::c_library_error_message(::itl_g_history_file_errno)
              : koshka::os::last_system_error_message();
      koshka::Error error{"Toiletline: could not save history: " + message};
      koshka::show_message(error.to_string());
    }
  }

  if (::tl_exit() != TL_SUCCESS) {
    throw koshka::ErrorWithDetails{
        "Toiletline: could not exit the line editor: " +
            koshka::os::last_system_error_message(),
        "The terminal may be left in raw mode, run `reset` to recover"};
  }

  ::tl_set_history_search_snapshot_callback(nullptr);

  ::tl_set_wake_callback(nullptr);
  JOB_CONTEXT = nullptr;
  WAKE_NOTIFICATION_STASH.clear();
}

namespace {

fn
picker_path_parent(const char *text) -> const char *
{
  using namespace koshka;
  try {
    let const directory =
        completion::internal::split_path_token(StringView{text, strlen(text)})
            .directory_part;
    let const root_length = os::path_root_length(directory);
    let       end         = directory.length;

    for (;;) {
      end = completion::internal::trim_editor_path_root(
                directory.substring_of_length(0, end))
                .length;
      if (end == root_length ||
          Path::filename(directory.substring_of_length(0, end)) != ".")
        break;
      --end;
    }
    if (end == root_length && root_length != 0) return nullptr;

    let &parent = FILE_PICKER->parent;
    parent.clear();
    let const trimmed = directory.substring_of_length(0, end);
    if (end == 0) {
      parent.append("../");
    } else if (Path::filename(trimmed) == "..") {
      parent.append(directory);
      parent.append("../");
    } else {
      let const prefix =
          completion::internal::split_path_token(trimmed).directory_part;
      parent.append(prefix.is_empty() ? StringView{"./"} : prefix);
    }
    return parent.c_str();
  } catch (const Error &) {
    return nullptr;
  }
}

fn
gather_picker_paths(const char *text, size_t root_length, tl_completion *out)
    -> int
{
  using namespace koshka;
  using namespace completion;
  try {
    let &picker = *FILE_PICKER;
    if (!picker.directory.has_value())
      picker.directory = os::read_current_directory();
    out->path_parent    = picker_path_parent;
    out->has_more_paths = search_raw_editor_paths(
        StringView{text, strlen(text)}, root_length, *picker.context,
        *picker.directory, picker.search);
    out->count = picker.search.matches.count();
    set_path_row_callbacks<get_picker_path_search, true>(out);
    return 1;
  } catch (const Error &) {
    *out = {};
    return 0;
  }
}

fn
seed_picker_path(const char *buffer,
                 size_t      cursor,
                 char       *text,
                 size_t      capacity,
                 size_t     *root_length,
                 size_t     *start,
                 size_t     *end) -> bool
{
  using namespace koshka;
  using namespace completion::internal;
  try {
    let const scratch = completion::ScopedCompletionScratch{};
    let const line    = StringView{buffer, strlen(buffer)};
    let const cursor_byte =
        get_codepoint_byte_offset(buffer, line.length, cursor);
    let const statement = statement_line_start(line, cursor_byte);
    let const command   = command_substitution_range(line.substring(statement),
                                                     cursor_byte - statement);
    let const command_start = statement + command.start;
    let const command_line =
        line.substring_of_length(command_start, command.end - command.start);
    let const segment =
        command_segment_start(command_line, cursor_byte - command_start);
    let const offset = command_start + segment;
    let const bounds = find_token_bounds(command_line.substring(segment),
                                         cursor_byte - offset, true);
    let const first  = offset + bounds.start;
    let const last   = offset + bounds.end;
    if (first >= cursor_byte) return true;

    let const token_end = ::tl_utf8_strnlen(buffer, last);
    let const arena     = completion_allocator();
    let const decoded   = utils::decode_shell_word(
        line.substring_of_length(first, cursor_byte - first), arena);
    let const raw               = decoded.text.view();
    let       has_safe_boundary = decoded.quote_character == 0;

    if (cursor_byte < last) {
      let const word = line.substring_of_length(first, last - first);
      has_safe_boundary =
          utils::decode_shell_word(word, arena).quote_character == 0;
    }
    if (has_safe_boundary) *start = *end = token_end;
    if (raw.is_empty()) return has_safe_boundary;

    let &picker = *FILE_PICKER;

    if (!picker.directory.has_value())
      picker.directory = os::read_current_directory();

    for (usize length = raw.length; length != 0;) {
      let const part      = raw.substring_of_length(0, length);
      let const directory = resolve_listing_directory(
          part, *picker.directory, *picker.context, decoded.leading);
      if (directory.is_directory()) {
        let const prefix = decoded.leading.is_tilde_active ||
                                   decoded.leading.is_variable_active
                               ? directory.view()
                               : part;
        let const needs_separator =
            !os::is_directory_separator(prefix[prefix.length - 1]);
        let const suffix        = raw.substring(length);
        let const prefix_length = prefix.length + needs_separator;

        if (prefix_length + suffix.length >= capacity) return has_safe_boundary;

        memcpy(text, prefix.data, prefix.length);
        if (needs_separator) text[prefix.length] = '/';
        *root_length = prefix_length;
        memcpy(text + *root_length, suffix.data, suffix.length);
        text[*root_length + suffix.length] = '\0';
        *start                             = ::tl_utf8_strnlen(buffer, first);
        *end                               = token_end;
        return true;
      }
      length = split_path_token(part.substring_of_length(0, length - 1))
                   .directory_part.length;
    }

    return has_safe_boundary;
  } catch (const Error &) {}

  return false;
}

fn
quote_picker_path(const char *path) -> const char *
{
  using namespace koshka;
  try {
    let const raw    = StringView{path, strlen(path)};
    let      &quoted = FILE_PICKER->quoted;
    quoted.clear();
    if (utils::append_ansi_c_quote_if_needed(
            quoted, raw,
            FILE_PICKER->context->get_glob_charset_for(raw) ==
                glob_charset::Utf8))
    {
      return quoted.c_str();
    }
    if (!completion::internal::path_candidate_needs_quoting(raw) &&
        !raw.starts_with("~") && !lexer::word_looks_like_assignment(raw))
    {
      return path;
    }

    append_shell_quoted_arg(quoted, raw, true);
    return quoted.c_str();
  } catch (const Error &) {
    return nullptr;
  }
}

} /* namespace */

fn
get_input(const String        &prompt,
          const String        &right_prompt,
          const Maybe<String> &transient_prompt,
          const Maybe<String> &transient_right_prompt,
          koshka::EvalContext *file_picker_context) -> input_result
{
  ::tl_set_right_prompt(right_prompt.is_empty() ? nullptr
                                                : right_prompt.c_str());
  ::tl_set_transient_prompt(
      transient_prompt.has_value() ? transient_prompt->c_str() : nullptr);
  ::tl_set_transient_right_prompt(transient_right_prompt.has_value()
                                      ? transient_right_prompt->c_str()
                                      : nullptr);

  let completion_base_directory = koshka::Maybe<Path>{};
  let completion_storage =
      koshka::Maybe<koshka::completion::completion_result>{};

  let const should_use_color = colors::stdout_wants_color();

  ::tl_set_colors_enabled(should_use_color ? 1 : 0);

  if (::itl_g_full_screen || is_completion_enabled()) {
    COMPLETION_SESSION.is_highlight_color_enabled = should_use_color;
  }
  if (!::itl_g_full_screen && is_completion_enabled()) {
    completion_base_directory = Path::current_directory();
    completion_storage = koshka::completion::completion_result{
        koshka::ArrayList<koshka::String>{koshka::heap_allocator()},
        koshka::StringMap<koshka::String>{koshka::heap_allocator()},
        koshka::String{koshka::heap_allocator()},
        0,
        0,
        0,
        0,
        0,
        false};
    COMPLETION_SESSION.attach_prompt(&*completion_base_directory,
                                     &*completion_storage);
  }

  let const history_path = get_active_history_file_path();

  if (history_path.has_value())
    unused(ensure_history_loaded(*history_path, true));
  ::itl_g_last_history_event_number = 0;

  let const previous_history_total_count = ::itl_g_history_total_count;
  let const was_history_empty            = previous_history_total_count == 0;
  let const previous_history_tracking    = HISTORY_FILE;

  ::itl_g_tty_changed_size = 1;
  if (!::itl_g_full_screen)
    LAST_PROMPT = String{koshka::heap_allocator(), prompt.view()};

  reserve_input_buffer();

  let picker = file_picker_session{file_picker_context,
                                   {},
                                   {},
                                   String{koshka::heap_allocator()},
                                   String{koshka::heap_allocator()}};
  if (file_picker_context != nullptr) {
    FILE_PICKER                = &picker;
    ::itl_g_file_picker_gather = gather_picker_paths;
    ::itl_g_file_picker_close  = [] { FILE_PICKER->search = {}; };
    ::itl_g_file_picker_quote =
        ::itl_g_open_file_callback == nullptr ? quote_picker_path : nullptr;
    ::itl_g_file_picker_seed =
        ::itl_g_file_picker_quote != nullptr ? seed_picker_path : nullptr;
  }
  i32 code = ::tl_get_input(TL_BUFFER, ::itl_g_line_max + 1, prompt.c_str());
  ::itl_g_file_picker_gather = nullptr;
  ::itl_g_file_picker_close  = nullptr;
  ::itl_g_file_picker_quote  = nullptr;
  ::itl_g_file_picker_seed   = nullptr;
  FILE_PICKER                = nullptr;

  try {
    koshka::completion::abandon_idle_documentation();
  } catch (...) {}

  ::tl_set_right_prompt(nullptr);
  ::tl_set_transient_prompt(nullptr);
  ::tl_set_transient_right_prompt(nullptr);
  if (history_path.has_value() &&
      ::itl_g_history_total_count != previous_history_total_count)
  {
    HISTORY_FILE.note_append(*history_path, previous_history_tracking,
                             was_history_empty, ::itl_g_history_file_size);
  }

  COMPLETION_SESSION.detach_prompt();
  if (code == TL_ERROR) {
    throw koshka::ErrorWithDetails{
        "Toiletline: could not read the input: " +
            koshka::os::last_system_error_message(),
        "Pass `-s` to read stdin without the editor"};
  }

  let const history_event_number =
      ::itl_g_last_history_event_number == 0
          ? koshka::Maybe<usize>{koshka::None}
          : koshka::Maybe<usize>{::itl_g_last_history_event_number};

  return input_result{
      code, String{koshka::heap_allocator(), TL_BUFFER},
       history_event_number
  };
}

fn
get_input(const String &prompt, koshka::EvalContext *file_picker_context)
    -> input_result
{
  let const no_prompt = String{koshka::heap_allocator()};

  return get_input(prompt, no_prompt, koshka::None, koshka::None,
                   file_picker_context);
}

fn
get_document_input(koshka::EvalContext &context, bool is_shell_script)
    -> input_result
{
  let *const previous_context            = EDITOR_COMMAND_CONTEXT;
  let const  previous_edit               = ::itl_g_edit_callback;
  let const  previous_option             = ::itl_g_option_callback;
  let const  previous_format             = ::itl_g_format_callback;
  let const  previous_highlight          = ::itl_g_highlight_callback;
  let const  did_highlight_follow_cursor = ::itl_g_highlight_follows_cursor;
  let const  previous_completion         = ::itl_g_complete_callback;
  let const  previous_idle               = ::itl_g_idle_callback;

  defer {
    EDITOR_COMMAND_CONTEXT = previous_context;
    ::tl_set_edit_callback(previous_edit);
    ::tl_set_option_callback(previous_option);
    ::tl_set_format_callback(previous_format);
    ::tl_set_highlight_callback(previous_highlight);
    ::tl_set_highlight_follows_cursor(did_highlight_follow_cursor);
    ::tl_set_complete_callback(previous_completion);
    ::itl_g_idle_callback = previous_idle;
    if (is_shell_script) COMPLETION_SESSION.has_highlighted_spans = false;
  };

  ::tl_set_complete_callback(nullptr);
  ::itl_g_idle_callback = nullptr;
  enable_editor_commands(context);
  if (is_shell_script) {
    COMPLETION_SESSION.has_highlighted_spans = false;
    ::tl_set_highlight_callback([](const char *buffer, tl_highlight *out) {
      return COMPLETION_SESSION.highlight(buffer, out, EDITOR_COMMAND_CONTEXT);
    });
  } else {
    ::tl_set_format_callback(nullptr);
    ::tl_set_highlight_callback(nullptr);
  }
  ::tl_set_highlight_follows_cursor(is_shell_script);

  return get_input(String{koshka::heap_allocator()}, &context);
}

fn
set_input(const String &input) -> void
{
  ::tl_set_predefined_input(input.c_str());
}

fn
enter_raw_mode() -> void
{
  if (::tl_enter_raw_mode() == TL_SUCCESS) return;
  if (koshka::os::reopen_terminal_as_stdin() &&
      ::tl_enter_raw_mode() == TL_SUCCESS)
  {
    return;
  }

  throw koshka::ErrorWithDetails{"Toiletline: could not enter raw mode: " +
                                     koshka::os::last_system_error_message(),
                                 "The input is not an interactive terminal"};
}

fn
exit_raw_mode() -> void
{
  if (::tl_exit_raw_mode() != TL_SUCCESS) {
    throw koshka::ErrorWithDetails{
        "Toiletline: could not leave raw mode: " +
            koshka::os::last_system_error_message(),
        "The terminal may be left in raw mode, run `reset` to recover"};
  }
}

fn
emit_newlines(StringView buffer) -> void
{
  if (::tl_emit_newlines(buffer.data) != TL_SUCCESS)
    throw koshka::Error{"Toiletline: could not write to the terminal: " +
                        koshka::os::last_system_error_message()};
}

struct prompt_cache_input
{
  String        name{koshka::heap_allocator()};
  Maybe<String> value{};
};

struct PromptCache
{
  String prompt_template{koshka::heap_allocator()};
  koshka::ArrayList<prompt_cache_input> inputs{koshka::heap_allocator()};
  String                                expansion{koshka::heap_allocator()};
  bool                                  is_valid{false};

  fn
  invalidate() -> void
  {
    is_valid = false;
  }

  fn
  matches(StringView current_template, EvalContext &context) const -> bool
  {
    if (!is_valid || current_template != prompt_template.view()) {
      return false;
    }

    for (let const &input : inputs) {
      let       current = context.get_variable_value(input.name.view());
      let const is_unset_in_both =
          !current.has_value() && !input.value.has_value();
      let const is_equal_in_both = current.has_value() &&
                                   input.value.has_value() &&
                                   current->view() == input.value->view();
      if (!is_unset_in_both && !is_equal_in_both) {
        return false;
      }
    }

    /* at this point: is_valid is true and prompt_template equals
       current_template, and every input matches its stored value, or is
       unset in both. */
    return true;
  }

  fn
  store(const String                           &current_template,
        koshka::ArrayList<prompt_cache_input> &&scanned_inputs,
        String                                &&rendered_expansion,
        EvalContext                            &context) -> void
  {
    for (let &input : scanned_inputs)
      input.value = context.get_variable_value(input.name.view());

    prompt_template = current_template;
    inputs          = steal(scanned_inputs);
    expansion       = steal(rendered_expansion);
    is_valid        = true;
  }
};

static PromptCache PROMPT_CACHE{};

static fn
scan_prompt_template_inputs_or_report_impure(
    StringView                             text,
    koshka::ArrayList<prompt_cache_input> &names) throws -> bool
{
  let const do_is_name_byte = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
  };

  let const do_add_name = [&](StringView name) throws {
    for (let const &known : names)
      if (known.name.view() == name) return;

    let input = prompt_cache_input{};

    input.name = String{koshka::heap_allocator(), name};
    names.push(steal(input));
  };

  /* e.g. text = "$a ${b}$a"
       i = 0, "$a": do_add_name() adds a, so the list is [a]
       i = 3, "${b}": do_add_name() adds b, so the list is [a, b]
       i = 7, "$a": do_add_name() finds a, so the list stays [a, b]
       returns true, so the template is cacheable */
  for (usize i = 0; i < text.length; i++) {
    let const byte = text[i];
    if (byte == '`') return false;
    if (byte != '$') continue;
    if (i + 1 >= text.length) continue;

    let const next = text[i + 1];
    if (next == '(') return false;
    if (next == '[') return false;
    if (next == '{') {
      usize j = i + 2;

      if (j < text.length &&
          (text[j] == ' ' || text[j] == '\t' || text[j] == '\n' ||
           text[j] == '|' || text[j] == '!'))
      {
        return false;
      }
      if (j < text.length && text[j] == '#') {
        j++;
      }

      usize name_start = j;

      while (j < text.length && do_is_name_byte(text[j])) {
        j++;
      }

      if (j == name_start) return false;
      do_add_name(text.substring_of_length(name_start, j - name_start));
      if (j < text.length && (text[j] == '=' || text[j] == '[')) {
        return false;
      }

      if (j + 1 < text.length && text[j] == ':' && text[j + 1] == '=') {
        return false;
      }

      i = j - 1;
      continue;
    }

    usize j = i + 1;

    /* $1x refers to $1 followed by x, so a digit is one parameter. */
    if (j < text.length && text[j] >= '0' && text[j] <= '9') {
      j++;
    } else {
      while (j < text.length && do_is_name_byte(text[j])) {
        j++;
      }
    }

    if (j > i + 1) {
      do_add_name(text.substring_of_length(i + 1, j - i - 1));
      i = j - 1;
      continue;
    }

    do_add_name(text.substring_of_length(i + 1, 1));
    i++;
  }

  return true;
}

static fn
strip_sgr_color_sequences_only(StringView text) throws -> String
{
  /* e.g. text = "\x1b[1mhi\x1b[0m!"
       i = 0: the m at index 3 ends the sequence, so i = 4
       i = 4, 5: h and i are appended, so out = "hi"
       i = 6: the m at index 9 ends the sequence, so i = 10
       i = 10: ! is appended, so out = "hi!" */
  let   out = String{koshka::heap_allocator()};
  usize i   = 0;

  while (i < text.length) {
    if (text[i] == '\x1b' && i + 1 < text.length && text[i + 1] == '[') {
      usize end = i + 2;

      while (end < text.length && (text[end] < '@' || text[end] > '~')) {
        end++;
      }

      if (end < text.length && text[end] == 'm') {
        i = end + 1;
        continue;
      }
    }

    out.push(text[i]);
    i++;
  }

  return out;
}

static fn
finish_prompt_dropping_width_markers(StringView expanded) throws
    -> String
{
  let shown = String{koshka::heap_allocator()};

  for (usize i = 0; i < expanded.length; i++) {
    if (expanded[i] != '\x01' && expanded[i] != '\x02') {
      shown.push(expanded[i]);
    }
  }

  if (!colors::stdout_wants_color())
    return strip_sgr_color_sequences_only(shown.view());

  return shown;
}

static fn
expand_decoded_prompt(EvalContext &context,
                      StringView   name,
                      StringView   decoded) throws -> Maybe<String>
{
  const i32     saved_status = context.execution_store().last_exit_status();
  Maybe<String> expanded     = koshka::None;

  try {
    let source_text = String{koshka::heap_allocator(), "$"};

    source_text.append(name);

    let const source_name = koshka::intern_source_name(source_text.view());
    let const source_location =
        koshka::SourceLocation{0, decoded.length, source_name};

    expanded =
        String{koshka::heap_allocator(),
               context.expand_heredoc_body(decoded, &source_location).view()};
  } catch (const koshka::ErrorBase &error) {
    koshka::show_message(error.to_string(decoded, &context));
    if (let const definition =
            context.special_variable_definition_location(name);
        definition.has_value())
      context.print_source_backtrace(definition);
  }

  context.execution_store().set_last_exit_status(saved_status);

  return expanded;
}

static fn
expand_prompt_variable(EvalContext &context,
                       StringView   name,
                       StringView   template_string,
                       StringView   decoded) throws -> String
{
  if (let expanded = expand_decoded_prompt(context, name, decoded);
      expanded.has_value())
    return steal(*expanded);

  return decode_prompt(template_string, context, false);
}

fn
build_prompt(EvalContext &context) -> String
{
  String ps1_template{koshka::heap_allocator()};
  if (Maybe<String> ps1 = context.get_variable_value("PS1");
      ps1.has_value() && !ps1->is_empty())
  {
    ps1_template = steal(*ps1);
  } else {
    ps1_template = get_default_prompt_template();
  }

  /* should_quote escapes $, backtick, and backslash in the values, because
     expand_decoded_prompt() expands the decoded text as a heredoc body. */
  let const decoded = decode_prompt(ps1_template.view(), context, true);
  let       scanned_inputs =
      koshka::ArrayList<prompt_cache_input>{koshka::heap_allocator()};
  let const is_cacheable = scan_prompt_template_inputs_or_report_impure(
      decoded.view(), scanned_inputs);

  if (is_cacheable && PROMPT_CACHE.matches(decoded.view(), context)) {
    return finish_prompt_dropping_width_markers(PROMPT_CACHE.expansion.view());
  }

  let expanded = expand_decoded_prompt(context, "PS1", decoded.view());

  PROMPT_CACHE.invalidate();
  if (!expanded.has_value()) {
    return finish_prompt_dropping_width_markers(
        decode_prompt(ps1_template.view(), context, false).view());
  }

  let rendered = finish_prompt_dropping_width_markers(expanded->view());

  if (is_cacheable)
    PROMPT_CACHE.store(decoded, steal(scanned_inputs), steal(*expanded),
                       context);

  return rendered;
}

static fn
render_prompt_variable(EvalContext &context,
                       StringView   name,
                       StringView   template_string) throws -> String
{
  let const decoded = decode_prompt(template_string, context, true);

  return finish_prompt_dropping_width_markers(
      expand_prompt_variable(context, name, template_string, decoded.view())
          .view());
}

static fn
trim_visible_prompt_spaces(StringView rendered) throws -> String
{
  let const do_escape_end = [&](usize position) -> usize {
    return rendered[position] == '\x1b'
               ? toiletline::get_escape_sequence_end(rendered, position)
               : position;
  };

  /* e.g. rendered = "  a b  "
       first pass: first_text_position = 2 and last_text_position = 4
       second pass: drops the spaces at 0, 1, 5, and 6, keeps the space at 3
       -> "a b" */
  usize first_text_position = rendered.length;
  usize last_text_position  = 0;
  usize i                   = 0;

  while (i < rendered.length) {
    if (let const escape_end = do_escape_end(i); escape_end != i) {
      i = escape_end;
      continue;
    }

    if (rendered[i] != ' ') {
      if (first_text_position == rendered.length) first_text_position = i;
      last_text_position = i;
    }

    i++;
  }

  let trimmed = String{koshka::heap_allocator()};

  i = 0;
  while (i < rendered.length) {
    if (let const escape_end = do_escape_end(i); escape_end != i) {
      trimmed.append(rendered.substring_of_length(i, escape_end - i));
      i = escape_end;
      continue;
    }

    let const is_outer_space = rendered[i] == ' ' && (i < first_text_position ||
                                                      i > last_text_position);

    if (!is_outer_space) trimmed.push(rendered[i]);
    i++;
  }

  return trimmed;
}

fn
build_right_prompt(EvalContext &context) -> String
{
  for (let const name : {StringView{"RPS1"}, StringView{"RPROMPT"}}) {
    Maybe<String> right_template = context.get_variable_value(name);

    if (right_template.has_value() && !right_template->is_empty()) {
      return trim_visible_prompt_spaces(
          render_prompt_variable(context, name, right_template->view()).view());
    }
  }

  return String{koshka::heap_allocator()};
}

fn
build_transient_prompt(EvalContext &context) -> Maybe<String>
{
  Maybe<String> transient_template =
      context.get_variable_value("KOSH_TRANSIENT_PS1");

  if (!transient_template.has_value() || transient_template->is_empty()) {
    return koshka::None;
  }

  return render_prompt_variable(context, "KOSH_TRANSIENT_PS1",
                                transient_template->view());
}

fn
build_transient_right_prompt(EvalContext &context) -> Maybe<String>
{
  Maybe<String> right_template =
      context.get_variable_value("KOSH_TRANSIENT_RPS1");

  if (!right_template.has_value() || right_template->is_empty()) {
    return koshka::None;
  }

  return trim_visible_prompt_spaces(
      render_prompt_variable(context, "KOSH_TRANSIENT_RPS1",
                             right_template->view())
          .view());
}

fn
render_ps0(EvalContext &context) -> String
{
  Maybe<String> ps0 = context.get_variable_value("PS0");

  if (!ps0.has_value() || ps0->is_empty()) {
    return String{koshka::heap_allocator()};
  }

  let const     decoded = decode_prompt(ps0->view(), context, true);
  Maybe<String> expanded =
      expand_decoded_prompt(context, "PS0", decoded.view());

  if (!expanded.has_value()) return String{koshka::heap_allocator()};

  /* at this point: ps0 is a non-empty PS0 template, and expanded holds
     a value. */
  return finish_prompt_dropping_width_markers(expanded->view());
}

fn
render_input_prompt(EvalContext &context, StringView name) -> String
{
  let const value = context.get_variable_value(name);

  if (!value.has_value() || value->is_empty()) {
    return String{koshka::heap_allocator()};
  }

  return render_prompt_variable(context, name, value->view());
}

static constexpr StringView SHELL_INTEGRATION_VARIABLE{
    "KOSH_SHELL_INTEGRATION"};
static constexpr StringView OSC_END{"\a"};

static fn
is_shell_integration_enabled(EvalContext &context) throws -> bool
{
  if (!colors::stdout_is_a_terminal()) return false;

  if (let const term = os::get_environment_variable("TERM");
      term.has_value() && term->view() == StringView{"dumb"})
  {
    return false;
  }

  if (let const value = context.get_variable_value(SHELL_INTEGRATION_VARIABLE);
      value.has_value() && value->view() == StringView{"0"})
  {
    return false;
  }

  /* at this point: stdout is a terminal, TERM is not dumb, and
     KOSH_SHELL_INTEGRATION is not 0. */
  return true;
}

static fn
is_vscode_terminal() throws -> bool
{
  let const program = os::get_environment_variable("TERM_PROGRAM");

  return program.has_value() && program->view() == StringView{"vscode"};
}

static fn
append_hex_byte(String &output, unsigned char byte) throws -> void
{
  static constexpr StringView DIGITS{"0123456789abcdef"};

  output.push(DIGITS[byte >> 4]);
  output.push(DIGITS[byte & 0x0f]);
}

static fn
append_file_uri_path(String &output, StringView directory) throws
    -> void
{
  let const is_drive_path = directory.count() >= 2 && directory[1] == ':';

  if (is_drive_path || (directory.count() > 0 && directory[0] == '\\')) {
    output.push('/');
  }

  for (usize index = 0; index < directory.count(); index++) {
    let const byte = static_cast<unsigned char>(directory[index]);
    let const is_plain =
        (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
        (byte >= '0' && byte <= '9') || byte == '-' || byte == '.' ||
        byte == '_' || byte == '~' || byte == '/' || byte == ':';

    if (is_plain) {
      output.push(static_cast<char>(byte));
    } else if (byte == '\\' && is_drive_path) {
      output.push('/');
    } else {
      output.push('%');
      append_hex_byte(output, byte);
    }
  }
}

static fn
append_uri_host(String &output, StringView host) throws -> void
{
  for (usize index = 0; index < host.count(); index++) {
    let const byte = static_cast<unsigned char>(host[index]);
    let const is_plain =
        (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
        (byte >= '0' && byte <= '9') || byte == '-' || byte == '.';

    if (is_plain) {
      output.push(static_cast<char>(byte));
    } else {
      output.push('%');
      append_hex_byte(output, byte);
    }
  }
}

static fn
append_vscode_property(String &output, StringView value) throws -> void
{
  for (usize index = 0; index < value.count(); index++) {
    let const byte      = static_cast<unsigned char>(value[index]);
    let const next_byte = static_cast<unsigned char>(
        index + 1 < value.count() ? value[index + 1] : '\0');
    let const is_c1_control =
        byte == 0xc2 && next_byte >= 0x80 && next_byte < 0xa0;

    if (byte == '\\') {
      output += "\\\\";
    } else if (is_c1_control) {
      output += "\\x";
      append_hex_byte(output, next_byte);
      index++;
    } else if (byte < 0x20 || byte == ';' || byte == 0x7f) {
      output += "\\x";
      append_hex_byte(output, byte);
    } else {
      output.push(static_cast<char>(byte));
    }
  }
}

fn
emit_command_end_mark(EvalContext &context, i32 exit_status) -> void
{
  if (!is_shell_integration_enabled(context)) return;

  let sequence = String{koshka::heap_allocator()};

  sequence += "\x1b]133;D;";
  sequence += String::from(exit_status, koshka::heap_allocator());
  sequence += OSC_END;
  koshka::print(sequence);
  koshka::flush();
}

/* memory: sequence is freed when the function returns.
   time:   O(directory length + host length) for the escaping.
           syscalls: a hostname lookup, a working directory lookup, and the
           output through koshka::print() and koshka::flush(). */
fn
emit_prompt_start_marks(EvalContext &context) -> void
{
  if (!is_shell_integration_enabled(context)) return;

  let const directory = Path::current_directory().text();
  let const host =
      os::get_hostname().value_or(String{koshka::heap_allocator(), ""});

  let sequence = String{koshka::heap_allocator()};

  sequence += "\x1b]7;file://";
  append_uri_host(sequence, host.view());
  append_file_uri_path(sequence, directory.view());
  sequence += OSC_END;
  if (is_vscode_terminal()) {
    sequence += "\x1b]633;P;Cwd=";
    append_vscode_property(sequence, directory.view());
    sequence += OSC_END;
  }

  sequence += "\x1b]133;A";
  sequence += OSC_END;
  koshka::print(sequence);
  koshka::flush();
}

fn
append_prompt_end_mark(EvalContext &context, String &prompt) -> void
{
  if (!is_shell_integration_enabled(context)) return;

  prompt += "\x1b]133;B";
  prompt += OSC_END;
}

fn
emit_command_start_marks(EvalContext &context, StringView command_line) -> void
{
  if (!is_shell_integration_enabled(context)) return;

  let sequence = String{koshka::heap_allocator()};

  if (is_vscode_terminal()) {
    sequence += "\x1b]633;E;";
    append_vscode_property(sequence, command_line);
    sequence += OSC_END;
  }

  sequence += "\x1b]133;C";
  sequence += OSC_END;
  koshka::print(sequence);
  koshka::flush();
}

} /* namespace toiletline */

#endif
