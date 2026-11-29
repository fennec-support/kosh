/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements command, process, redirect, and function substitution.
 * It captures output, manages pipes and children, preserves nested source
 * frames, isolates evaluator state when required, and cleans up outstanding
 * substitutions. The split confines process lifetimes and stream handling
 * outside the word-expansion coordinator.
 */

#include "CLI.hpp"
#include "Errors.hpp"
#include "Eval.hpp"
#include "Expressions.hpp"
#include "Lexer.hpp"
#include "Parser.hpp"
#include "base/Arena.hpp"
#include "base/Debug.hpp"
#include "base/Trace.hpp"
#include "platform/Platform.hpp"
#include "util/Utils.hpp"

namespace koshka {

static fn
mark_substitution_frames_printed(SourceStore &store) wontthrow -> void
{
  for (let &frame : store.source_frames()) {
    if (!frame.is_source_changing) frame.was_printed = true;
  }
}

static fn
finish_captured_output(String        &captured,
                       EvalContext   &cxt,
                       SourceLocation location) throws -> void
{
  let const &runtime = cxt.runtime_state();

  let const should_drop_nul_bytes =
      (runtime.is_bash_compatible() || runtime.is_posix_mode()) &&
      captured.view().find_character('\0').has_value();

  if (!should_drop_nul_bytes) {
    captured.strip_trailing_newlines();

    return;
  }

  let kept = String{heap_allocator()};

  kept.reserve(captured.count());

  let remaining = captured.view();

  /* e.g. captured = "ab\0cd\n" in Bash-compatible or POSIX mode
     -> the loop appends "ab" and remaining becomes "cd\n"
     -> no NUL remains, so the final append gives "abcd\n"
     -> strip_trailing_newlines() gives "abcd" */
  while (let const nul = remaining.find_character('\0')) {
    kept.append(remaining.substring_of_length(0, *nul));
    remaining = remaining.substring(*nul + 1);
  }

  kept.append(remaining);
  kept.strip_trailing_newlines();
  captured = steal(kept);
  if (runtime.is_bash_compatible()) {
    cxt.show_runtime_warning_at(
        location,
        "The command substitution dropped the null bytes of its output");
  }
}

static fn
is_script_fatal_error(const std::exception_ptr &error) wontthrow -> bool
{
  try {
    std::rethrow_exception(error);
  } catch (const ErrorBase &caught_error) {
    return caught_error.is_script_fatal();
  } catch (...) {
    return false;
  }
}

static fn
contained_substitution_status(const std::exception_ptr &error,
                              bool                      is_posix_mode) wontthrow -> i32
{
  try {
    std::rethrow_exception(error);
  } catch (const ErrorBase &caught_error) {
    if (!caught_error.is_script_fatal()) return 1;

    return is_posix_mode ? 2 : static_cast<i32>(caught_error.command_status());
  } catch (...) {
    return 1;
  }
}

fn
EvalContext::render_contained_substitution_error(
    const std::exception_ptr &error, StringView source) throws -> void
{
  try {
    std::rethrow_exception(error);
  } catch (ErrorWithLocationAndDetails &e) {
    if (e.was_rendered()) return;
    show_message(e.to_string(source, this));
    show_message(e.details_to_string(source, this));
    print_source_backtrace(e.location());
    e.set_rendered();
  } catch (ErrorWithLocation &e) {
    if (e.was_rendered()) return;
    show_message(e.to_string(source, this));
    print_source_backtrace(e.location());
    e.set_rendered();
  } catch (const Error &e) {
    show_message(e.to_string());
    print_source_backtrace();
  }
}

fn
EvalContext::register_embedded_source(StringView            inner,
                                      const SourceLocation &parent_location,
                                      const String         *body) throws -> bool
{
  let const   *parent       = source_store().current_source();
  Maybe<usize> inner_offset = None;
  let const    span         = parent != nullptr && parent_location.length != 0
                                  ? source_text_in_span(parent_location, 0)
                                  : StringView{};

  if (!span.is_empty() && !inner.is_empty()) {
    static constexpr usize PREFIX_LENGTHS[] = {2, 1, 0};

    for (let const prefix_length : PREFIX_LENGTHS) {
      if (span.length >= prefix_length &&
          span.substring(prefix_length).starts_with(inner))
      {
        inner_offset = prefix_length;
        break;
      }
    }
  }

  if (!inner_offset.has_value() && body == nullptr) {
    return false;
  }

  /* at this point: inner_offset has a value or body is non-null. */

  source_store().push_embedded_source(embedded_source{
      inner_offset.has_value() ? inner : StringView{}, parent, parent_location,
      inner_offset.has_value() ? *inner_offset : 0, body,
      function_store().call_frames().count(),
      source_depth_floor(source_store().source_frames().count()),
      inner_offset.has_value()});

  return true;
}

fn
EvalContext::unregister_embedded_source() wontthrow -> void
{
  source_store().pop_embedded_source();
}

SubstitutionFrame::~SubstitutionFrame()
{
  if (m_did_register_embedded) m_context.unregister_embedded_source();
  pop_source_frame();
}

fn
SubstitutionFrame::push_source_frame(const WordSegment &segment,
                                     StringView         origin) throws -> void
{
  ASSERT(!m_did_push_source_frame);
  m_did_push_source_frame =
      m_context.push_substitution_source_frame(segment, origin);
}

fn
SubstitutionFrame::push_source_frame(const SourceLocation &location,
                                     StringView            origin) throws -> void
{
  ASSERT(!m_did_push_source_frame);
  m_did_push_source_frame =
      m_context.push_substitution_source_frame(location, origin);
}

fn
SubstitutionFrame::register_embedded(StringView            inner,
                                     const SourceLocation &parent_location,
                                     const String         *body) throws -> void
{
  ASSERT(!m_did_register_embedded);
  m_did_register_embedded =
      m_context.register_embedded_source(inner, parent_location, body);
}

fn
SubstitutionFrame::pop_source_frame() wontthrow -> void
{
  if (!m_did_push_source_frame) return;

  m_context.pop_root_source_frame();
  m_did_push_source_frame = false;
}

fn
EvalContext::map_embedded_site(StringView     &rendered_source,
                               SourceLocation &location) const wontthrow
    -> const String *
{
  const String *mapped_parent   = nullptr;
  usize         remaining_steps = source_store().embedded_sources().count();

  while (remaining_steps-- > 0) {
    const embedded_source *match = nullptr;

    for (usize index = source_store().embedded_sources().count(); index > 0;
         index--)
    {
      let const &candidate = source_store().embedded_sources()[index - 1];

      if (candidate.is_mapped && candidate.text.data == rendered_source.data &&
          candidate.text.length == rendered_source.length)
      {
        match = &candidate;
        break;
      }
    }

    if (match == nullptr) break;

    location.position =
        static_cast<u32>(match->parent_location.position + match->inner_offset +
                         location.position);
    location.source_name_index = match->parent_location.source_name_index;
    mapped_parent              = match->parent;
    rendered_source            = match->parent->view();
  }

  return mapped_parent;
}

pure fn
EvalContext::embedded_source_name_index() const wontthrow -> Maybe<u32>
{
  const embedded_source *entry = nullptr;

  for (let const &candidate : source_store().embedded_sources()) {
    if (candidate.is_mapped) entry = &candidate;
  }

  if (entry == nullptr) return None;

  for (usize step = 0; step < source_store().embedded_sources().count(); step++)
  {
    const embedded_source *outer = nullptr;

    for (let const &candidate : source_store().embedded_sources()) {
      if (candidate.is_mapped &&
          candidate.text.data == entry->parent->view().data &&
          candidate.text.length == entry->parent->view().length)
      {
        outer = &candidate;
      }
    }

    if (outer == nullptr) break;

    entry = outer;
  }

  return entry->parent_location.source_name_index;
}

static constexpr usize DRAIN_CHUNK_LENGTH = 4096;

struct command_substitution_drain_context
{
  char          *data;
  usize          length;
  usize          capacity;
  os::descriptor read_fd;
  bool           is_read_fd_closed{false};
};

/* a command left running keeps the capture pipe open and the reader blocked,
   so the shell ends from the frame that holds the reader's context. */
wontreturn static fn
finish_shell_after_held_signal(EvalContext &cxt) throws -> void
{
  if (cxt.in_subshell()) {
    unused(cxt.run_subshell_exit_trap());
  } else {
    cxt.run_exit_trap();
  }

  utils::quit(0);
}

/* memory: drain->data grows by doubling from DRAIN_CHUNK_LENGTH, allocated
           with uncached_heap_allocator(). the caller frees it with
           free_array(). a failed growth closes the read end, so a writer stops
           with a pipe error and does not fill the pipe forever.
   time:   O(n) in the bytes read. each read() returns at least one byte or
           ends the loop, and the capacity doubles on each growth, so the
           reallocations copy O(n) bytes in total. */
static fn
drain_command_substitution_pipe(opaque *raw_context) wontthrow -> void
{
  let drain = static_cast<command_substitution_drain_context *>(raw_context);

  loop {
    if (drain->length + DRAIN_CHUNK_LENGTH > drain->capacity) {
      usize grown_capacity =
          drain->capacity == 0 ? DRAIN_CHUNK_LENGTH * 2 : drain->capacity * 2;

      while (grown_capacity < drain->length + DRAIN_CHUNK_LENGTH)
        grown_capacity *= 2;

      let const allocator = uncached_heap_allocator();

      try {
        drain->data = static_cast<char *>(allocator.raw_realloc(
            drain->data, drain->capacity, grown_capacity, alignof(char)));
      } catch (...) {
        LOG(Info, "the substitution output outgrew memory at %zu bytes",
            drain->length);
        os::close_fd(drain->read_fd);
        drain->is_read_fd_closed = true;
        break;
      }

      drain->capacity = grown_capacity;
    }

    let const bytes_read =
        os::read_fd(drain->read_fd, drain->data + drain->length,
                    drain->capacity - drain->length);

    if (!bytes_read.has_value() || *bytes_read == 0) {
      break;
    }

    drain->length += static_cast<usize>(*bytes_read);
  }
}

template <typename Consume>
static fn
read_substitution_file(EvalContext &cxt,
                       const Word  &word,
                       Consume      do_consume) throws -> void
{
  let const filename = cxt.expand_word_for_assignment(word);
  let const file =
      os::open_file_descriptor(filename.view(), os::file_open_mode::Read);
  let const do_report_error = [&]() {
    let const reason = os::last_system_error_message();
    cxt.show_runtime_error_at(cxt.source_store().current_location(),
                              "Unable to read '" + filename + "': " + reason);
    cxt.execution_store().set_last_exit_status(1);
  };

  if (!file.has_value()) {
    do_report_error();
    return;
  }
  defer { os::close_fd(*file); };

  char buffer[16384];
  loop {
    let const count = os::read_fd(*file, buffer, sizeof(buffer));
    if (!count.has_value()) {
      do_report_error();
      return;
    }
    if (*count == 0) break;
    do_consume(StringView{buffer, *count});
  }

  cxt.execution_store().set_last_exit_status(0);
}

/* memory: the returned String in heap_allocator() holds the whole file and is
           owned by the caller. the parse arena is released before the return.
   time:   O(file bytes + source bytes). */
fn
EvalContext::read_redirect_substitution(StringView source) throws
    -> Maybe<String>
{
  usize i = 0;

  while (i < source.length &&
         (source[i] == ' ' || source[i] == '\t' || source[i] == '\n'))
  {
    i++;
  }

  if (i >= source.length || source[i] != '<') {
    return None;
  }

  if (arena_store().parse_arena() == nullptr) return None;

  let const ast_mark = arena_store().parse_arena()->mark();

  defer { arena_store().parse_arena()->release(ast_mark); };

  let        lexer    = Lexer{source, *arena_store().parse_arena(), None,
                    runtime_state().get_mood()};
  let const *redirect = lexer.next_shell_token();
  while (redirect != nullptr && redirect->kind() == Token::Kind::Newline) {
    redirect = lexer.next_shell_token();
  }
  if (redirect == nullptr || redirect->kind() != Token::Kind::Less) {
    return None;
  }

  Token *name = lexer.next_shell_token();

  if (name == nullptr || name->kind() != Token::Kind::Word) {
    return None;
  }

  Token *after = lexer.next_shell_token();

  while (after != nullptr && after->kind() == Token::Kind::Newline) {
    after = lexer.next_shell_token();
  }

  if (after != nullptr && after->kind() != Token::Kind::EndOfFile) {
    return None;
  }

  let const &word = static_cast<const tokens::WordToken *>(name)->word();
  refuse_command_in_data_expansion("command substitution");
  if (!word.has_fact(Word::Fact::IsStaticName)) {
    enter_substitution();
    defer { leave_substitution(); };
    let const body = String{heap_allocator(), source};
    defer {
      utils::invalidate_line_number_cache_for(body.view());
    };
    return run_captured_substitution(nullptr, body, None, &word);
  }

  let result = String{heap_allocator()};
  read_substitution_file(*this, word,
                         [&](StringView bytes) { result.append(bytes); });
  finish_captured_output(result, *this, source_store().current_location());

  return result;
}

fn
EvalContext::capture_command_substitution(
    const String         &source,
    Maybe<StringView>     filename,
    const SourceLocation *call_site,
    const WordSegment    *cache_segment) throws -> String
{
  LOG(Debug, "capturing a command substitution of %zu bytes", source.count());
  if (Maybe<String> file = read_redirect_substitution(source.view());
      file.has_value())
    return steal(*file);

  if (arena_store().parse_arena() == nullptr)
    throw Error{"Unable to run the command substitution because no script is "
                "being parsed"};

  let cache_arena = static_cast<BumpArena *>(nullptr);
  let cache       = static_cast<segment_eval_cache *>(nullptr);

  if (cache_segment != nullptr && !source.view().find_character('\r')) {
    cache_arena = cache_segment->is_substitution_cache_in_function_arena
                      ? arena_store().function_arena()
                      : arena_store().parse_arena();
    if (cache_arena != nullptr)
      cache = &cache_segment->get_eval_cache(cache_arena);
    if (cache != nullptr && !cache_arena->owns(cache)) cache = nullptr;
  }

  /* at this point: source is not a bare file read, and parse_arena() is
     non-null. */
  let const ast_mark =
      cache == nullptr
          ? Maybe<BumpArena::arena_mark>{arena_store().parse_arena()->mark()}
          : None;

  defer {
    if (ast_mark.has_value()) arena_store().parse_arena()->release(*ast_mark);
  };

  enter_substitution();
  defer { leave_substitution(); };

  let normalized_source = source.clone();

  normalized_source.normalize_crlf_line_endings();

  let frame = SubstitutionFrame{*this};

  if (call_site != nullptr) {
    frame.push_source_frame(*call_site, StringView{"command substitution"});
    frame.register_embedded(normalized_source.view(), *call_site);
  }

  const Expression *ast =
      cache != nullptr && cache->substitution_ast != nullptr &&
              cache_arena->is_lifetime_valid(cache->substitution_lifetime)
          ? cache->substitution_ast
          : nullptr;

  if (ast == nullptr) {
    let const allocation_kind =
        cache != nullptr &&
                cache_segment->is_substitution_cache_in_function_arena
            ? ParseSession::AllocationKind::FunctionBody
            : ParseSession::AllocationKind::Syntax;
    let parser = Parser{
        Lexer{cache != nullptr ? cache_segment->text.view()
                               : normalized_source.view(),
              cache != nullptr ? *cache_arena : *arena_store().parse_arena(),
              steal(filename), runtime_state().get_mood(), allocation_kind}
    };

    try {
      ast = parser.construct_ast();
    } catch (...) {
      frame.pop_source_frame();
      mark_substitution_frames_printed(source_store());
      render_contained_substitution_error(std::current_exception(),
                                          normalized_source.view());
      throw;
    }

    if (cache != nullptr) {
      cache->substitution_ast      = ast;
      cache->substitution_lifetime = cache_arena->register_lifetime();
    }
  }

  ASSERT(ast != nullptr);

  return run_captured_substitution(ast, normalized_source,
                                   call_site != nullptr
                                       ? Maybe<SourceLocation>{*call_site}
                                       : Maybe<SourceLocation>{None});
}

fn
EvalContext::setup_process_substitution(const WordSegment &segment)
    throws -> String
{
  return setup_process_substitution(
      segment.text.view(),
      segment.get_source_location(
          source_store().current_location().source_name_index),
      &segment);
}

/* memory: substitution_source is a String local to this call. the pending
           entry keeps launch.retained_fd and launch.child until
           cleanup_process_substitutions() or hold_process_substitutions()
           removes it.
   time:   one os::launch_process_substitution() call. in the child branch, the
           loop over pending process substitutions costs O(pending). */
fn
EvalContext::setup_process_substitution(
    StringView            text,
    Maybe<SourceLocation> segment_location,
    const WordSegment    *cache_segment) throws -> String
{
  refuse_command_in_data_expansion("process substitution");
  if (arena_store().parse_arena() == nullptr)
    throw Error{"Unable to run the process substitution because no script is "
                "being parsed"};
  ASSERT(!text.is_empty());
  /* at this point: text is non-empty, and parse_arena() is non-null. */

  let const direction              = text[0];
  let const is_command_pipe_writer = direction == '<';

  LOG(Debug, "setting up a process substitution where the command %s",
      is_command_pipe_writer ? "writes to the pipe"
                             : "takes input from the pipe");

  let cache_arena = static_cast<BumpArena *>(nullptr);
  let cache       = static_cast<segment_eval_cache *>(nullptr);

  if (cache_segment != nullptr) {
    cache_arena = cache_segment->is_substitution_cache_in_function_arena
                      ? arena_store().function_arena()
                      : arena_store().parse_arena();
    ASSERT(cache_arena != nullptr);
    cache = &cache_segment->get_eval_cache(cache_arena);
    if (!cache_arena->owns(cache)) cache = nullptr;
  }

  let const has_cached_ast =
      cache != nullptr && cache->substitution_ast != nullptr &&
      cache_arena->is_lifetime_valid(cache->substitution_lifetime);
  let const ast_mark =
      cache == nullptr
          ? Maybe<BumpArena::arena_mark>{arena_store().parse_arena()->mark()}
          : None;

  defer {
    if (ast_mark.has_value()) arena_store().parse_arena()->release(*ast_mark);
  };

  let const substitution_source = String{heap_allocator(), text.substring(1)};
  let       frame               = SubstitutionFrame{*this};

  if (segment_location.has_value()) {
    frame.push_source_frame(*segment_location,
                            StringView{"process substitution"});
    frame.register_embedded(substitution_source.view(), *segment_location,
                            &substitution_source);
  }

  const Expression *ast = has_cached_ast ? cache->substitution_ast : nullptr;

  if (ast == nullptr) {
    LOG(Debug, "process substitution ast cache miss, parsing");

    let const allocation_kind =
        cache_segment != nullptr &&
                cache_segment->is_substitution_cache_in_function_arena
            ? ParseSession::AllocationKind::FunctionBody
            : ParseSession::AllocationKind::Syntax;
    let &parse_arena =
        cache != nullptr ? *cache_arena : *arena_store().parse_arena();
    let const parse_text =
        cache != nullptr ? text.substring(1) : substitution_source.view();
    let parser = Parser{
        Lexer{parse_text, parse_arena, None, runtime_state().get_mood(),
              allocation_kind}
    };

    try {
      ast = parser.construct_ast();
    } catch (...) {
      render_contained_substitution_error(std::current_exception(),
                                          substitution_source.view());
      throw;
    }

    if (cache != nullptr) {
      cache->substitution_ast      = ast;
      cache->substitution_lifetime = cache_arena->register_lifetime();
    }
  }

  ASSERT(ast != nullptr);

  let bootstrap = os::SubshellBootstrap{};

  let const do_launch =
      [&]() throws -> os::process_substitution_launch {
    try {
      /* the substitution traces one level deeper than its parent. */
      execution_store().xtrace_indirection_depth()++;
      defer { execution_store().xtrace_indirection_depth()--; };

      let const evaluator = make_child_evaluator_state(bootstrap);

      bootstrap.evaluation_mode = root_evaluation_mode::ContainedSubstitution;
      set_child_source_origin(bootstrap, substitution_source.view(),
                              SourceLocation{});

      let const launch_direction =
          is_command_pipe_writer
              ? os::process_substitution_direction::CommandWrites
              : os::process_substitution_direction::CommandReads;

      return os::launch_process_substitution(os::process_substitution_options{
          .source               = substitution_source.view(),
          .should_trace_sources = diagnostics_store().source_traces_enabled(),
          .evaluator            = evaluator,
          .direction            = launch_direction});
    } catch (const ErrorBase &error) {
      if (!segment_location.has_value() ||
          source_store().current_source() == nullptr)
      {
        throw;
      }

      try {
        relocate_error(error, *segment_location);
      } catch (...) {
        render_contained_substitution_error(
            std::current_exception(), source_store().current_source()->view());
        throw;
      }
    }
  };

  let launch = do_launch();

  if (launch.should_evaluate_child) {
    if (launch.child_close_fd.has_value()) os::close_fd(*launch.child_close_fd);

    for (let &pending : expansion_store().pending_process_substitutions()) {
      if (pending.shell_fd != KOSH_INVALID_FD) os::close_fd(pending.shell_fd);
      pending.shell_fd = KOSH_INVALID_FD;
    }

    enter_subshell();
    execution_store().xtrace_indirection_depth()++;
    execution_store().substitution_subshell_depth() =
        execution_store().subshell_depth();
    expansion_store().substitution_depth()++;
    hide_coprocess_descriptors();
    job_table_store().inherit_parent_jobs(false);

    i32       status       = 0;
    let const source_scope = enter_source_scope(
        &substitution_source, String{heap_allocator(), "process substitution"});

    clear_inherited_exit_trap();
    reset_inherited_signal_traps();

    /* the child runs its own EXIT trap before it exits, as a command
       substitution does. */
    try {
      ast->evaluate(*this);
      if (control_flow_store().has_pending()) {
        if (control_flow_store().pending().kind == control_flow::Kind::Exit) {
          execution_store().set_last_exit_status(
              static_cast<i32>(control_flow_store().pending().value));
        }
        control_flow_store().clear();
      }
      unused(run_subshell_exit_trap());
      status = execution_store().last_exit_status();
    } catch (...) {
      LOG(Debug,
          "the process substitution child swallowed an error, exiting with "
          "status 1");
      render_contained_substitution_error(std::current_exception(),
                                          substitution_source.view());
      status = 1;
    }

    koshka::flush();
    os::exit_process_immediately(status);
  }

  ASSERT(launch.retained_fd.has_value());
  ASSERT(launch.child != KOSH_INVALID_PROCESS);

  let const location   = source_store().current_location();
  let const source     = source_store().current_source() != nullptr
                             ? source_store().current_source()->view()
                             : StringView{};
  let const process_id = os::process_id_of(launch.child);

  expansion_store().pending_process_substitutions().push(
      process_substitution{*launch.retained_fd, launch.child, process_id,
                           launch.cleanup, location, source});
  job_table_store().set_last_background_pid(process_id);

  LOG(Debug, "the process substitution is reachable at '%s'",
      launch.path.c_str());

  return steal(launch.path);
}

fn
EvalContext::mark_process_substitutions() const wontthrow
    -> process_substitution_mark
{
  return {expansion_store().pending_process_substitutions().count()};
}

fn
EvalContext::hold_process_substitutions(process_substitution_mark mark)
    wontthrow
    -> void
{
  let &pending = expansion_store().pending_process_substitutions();
  let &held    = expansion_store().held_process_substitutions();

  for (usize i = mark.pending; i < pending.count(); i++) {
    process_substitution &sub = pending[i];

    if (sub.shell_fd != KOSH_INVALID_FD) os::close_fd(sub.shell_fd);
    sub.shell_fd = KOSH_INVALID_FD;
    os::finish_process_substitution(sub.platform_cleanup);
    sub.platform_cleanup = nullptr;
    sub.source           = StringView{};
    sub.location         = SourceLocation{};

    try {
      held.push(sub);
    } catch (...) {
      LOG(Debug, "holding a process substitution failed, it is left unreaped");
    }
  }

  pending.truncate(mark.pending);
}

fn
EvalContext::release_finished_held_process_substitutions() wontthrow -> void
{
  let &held = expansion_store().held_process_substitutions();

  for (usize i = held.count(); i > 0; i--) {
    process_substitution &sub = held[i - 1];

    if (sub.child != KOSH_INVALID_PROCESS) {
      i32       status = 0;
      let const state  = os::poll_process(sub.child, status);

      if (state != os::process_state::Exited &&
          state != os::process_state::Lost)
      {
        continue;
      }
      sub.child = KOSH_INVALID_PROCESS;
      job_table_store().remember_finished_status(sub.process_id, status);
    }

    if (!os::release_finished_process_substitution(sub.platform_cleanup))
      continue;

    held.remove(i - 1);
  }
}

fn
EvalContext::wait_for_process_substitution(i64  process_id,
                                           bool should_block) wontthrow
    -> Maybe<i32>
{
  let const do_reap_matching = [&](process_substitution &sub)
                                   wontthrow -> bool {
    if (sub.process_id != process_id || sub.child == KOSH_INVALID_PROCESS) {
      return false;
    }

    i32 status = 127;

    if (!should_block) {
      let const state = os::poll_process(sub.child, status);

      if (state != os::process_state::Exited &&
          state != os::process_state::Lost)
      {
        return false;
      }
    } else {
      try {
        status = os::reap_process_quietly(sub.child);
      } catch (...) {
        LOG(Debug, "waiting for a process substitution failed");
      }
    }

    sub.child = KOSH_INVALID_PROCESS;
    job_table_store().remember_finished_status(process_id, status);

    return true;
  };

  bool was_pending = false;

  for (process_substitution &sub :
       expansion_store().pending_process_substitutions())
  {
    if (do_reap_matching(sub)) {
      was_pending = true;
      break;
    }
  }

  let &held = expansion_store().held_process_substitutions();

  for (usize i = held.count(); !was_pending && i > 0; i--) {
    if (!do_reap_matching(held[i - 1])) continue;

    if (os::release_finished_process_substitution(held[i - 1].platform_cleanup))
      held.remove(i - 1);

    break;
  }

  return job_table_store().find_finished_status(process_id);
}

pure fn
EvalContext::is_pending_process_substitution(i64 process_id) const wontthrow
    -> bool
{
  let const do_matches = [&](const process_substitution &sub)
                             wontthrow -> bool {
    return sub.process_id == process_id && sub.child != KOSH_INVALID_PROCESS;
  };

  for (let const &sub : expansion_store().pending_process_substitutions())
    if (do_matches(sub)) return true;

  for (let const &sub : expansion_store().held_process_substitutions())
    if (do_matches(sub)) return true;

  return false;
}

fn
EvalContext::cleanup_process_substitutions(
    process_substitution_mark mark) wontthrow -> void
{
  if (!expansion_store().held_process_substitutions().is_empty())
    release_finished_held_process_substitutions();

  LOG(Debug, "cleaning up %zu pending process substitutions",
      expansion_store().pending_process_substitutions().count() - mark.pending);

  for (usize i = mark.pending;
       i < expansion_store().pending_process_substitutions().count(); i++)
  {
    process_substitution &sub =
        expansion_store().pending_process_substitutions()[i];

    os::finish_process_substitution(sub.platform_cleanup);
    if (sub.shell_fd != KOSH_INVALID_FD) os::close_fd(sub.shell_fd);
    sub.shell_fd = KOSH_INVALID_FD;
  }

  for (usize i = mark.pending;
       i < expansion_store().pending_process_substitutions().count(); i++)
  {
    process_substitution &sub =
        expansion_store().pending_process_substitutions()[i];

    if (sub.child == KOSH_INVALID_PROCESS) continue;

    try {
      job_table_store().remember_finished_status(
          sub.process_id, os::reap_process_quietly(sub.child));
    } catch (const Error &e) {
      LOG(Debug, "a process substitution reap failed and was swallowed: %s",
          e.message().c_str());
      if (!runtime_state().is_bash_compatible()) {
        try {
          let const text =
              "A process substitution child could not be reaped. " +
              e.message();

          show_message(sub.source.is_empty()
                           ? Warning{text}.to_string()
                           : WarningWithLocation{sub.location, text}.to_string(
                                 sub.source, this));
        } catch (...) {
          LOG(Debug, "showing the reap warning failed, the error is swallowed");
        }
      }
    } catch (...) {
      LOG(Debug, "a process substitution reap failed with an unknown error, "
                 "swallowed");
      if (!runtime_state().is_bash_compatible()) {
        try {
          let const text =
              StringView{"A process substitution child could not be reaped."};

          show_message(sub.source.is_empty()
                           ? Warning{text}.to_string()
                           : WarningWithLocation{sub.location, text}.to_string(
                                 sub.source, this));
        } catch (...) {
          LOG(Debug, "showing the fallback reap warning failed, the error is "
                     "swallowed");
        }
      }
    }
  }

  expansion_store().pending_process_substitutions().truncate(mark.pending);
}

fn
EvalContext::capture_command_substitution(const WordSegment &segment)
    throws -> String
{
  if (Maybe<String> file = read_redirect_substitution(segment.text.view());
      file.has_value())
    return steal(*file);

  if (arena_store().parse_arena() == nullptr)
    throw Error{"Unable to run the command substitution because no script is "
                "being parsed"};

  release_finished_coprocess();
  enter_substitution();
  defer { leave_substitution(); };

  let cache_arena = segment.is_substitution_cache_in_function_arena
                        ? arena_store().function_arena()
                        : arena_store().parse_arena();

  ASSERT(cache_arena != nullptr);

  let frame = SubstitutionFrame{*this};

  frame.push_source_frame(segment, StringView{"command substitution"});

  let &cache = segment.get_eval_cache(cache_arena);

  if (cache.substitution_ast == nullptr ||
      !cache_arena->is_lifetime_valid(cache.substitution_lifetime))
  {
    LOG(Debug, "command substitution ast cache miss, reparsing");

    let const segment_location = segment.get_source_location(
        source_store().current_location().source_name_index);
    let reparse_frame = SubstitutionFrame{*this};

    if (segment_location.has_value())
      reparse_frame.register_embedded(segment.text.view(), *segment_location);

    let const allocation_kind = segment.is_substitution_cache_in_function_arena
                                    ? ParseSession::AllocationKind::FunctionBody
                                    : ParseSession::AllocationKind::Syntax;
    let       parser          = Parser{
        Lexer{segment.text.view(), *cache_arena, None,
              runtime_state().get_mood(), allocation_kind}
    };

    try {
      cache.substitution_ast = parser.construct_ast();
    } catch (...) {
      frame.pop_source_frame();
      mark_substitution_frames_printed(source_store());
      render_contained_substitution_error(std::current_exception(),
                                          segment.text.view());
      throw;
    }

    cache.substitution_lifetime = cache_arena->register_lifetime();
  }

  ASSERT(cache.substitution_ast != nullptr);

  return run_captured_substitution(
      cache.substitution_ast, String{heap_allocator(), segment.text.view()},
      segment.get_source_location(
          source_store().current_location().source_name_index));
}

fn
EvalContext::push_substitution_source_frame(const WordSegment &segment,
                                            StringView         origin) throws
    -> bool
{
  let const location = segment.get_source_location(
      source_store().current_location().source_name_index);

  if (!location.has_value()) return false;

  return push_substitution_source_frame(*location, origin);
}

fn
EvalContext::push_substitution_source_frame(const SourceLocation &location,
                                            StringView            origin) throws
    -> bool
{
  if (!diagnostics_store().source_traces_enabled() ||
      source_store().current_source() == nullptr || location.length == 0)
  {
    return false;
  }

  source_store().source_frames().push(SourceFrame{
      String{heap_allocator(), origin},
      location,
      source_store().current_source(),
      source_generation_for(source_store().current_source()),
      String{heap_allocator()},
      source_frame_kind::Ordinary
  });
  source_store().source_frames().back().function_call_depth =
      function_store().call_frames().count();
  source_store().source_frames().back().is_source_changing = false;

  return true;
}

/* memory: the returned String is in heap_allocator() and owned by the caller.
           the in-process path drains into a buffer from
           uncached_heap_allocator(), freed before the call returns.
   time:   O(output bytes) to drain the pipe, plus either one fork() with the
           child evaluating ast, or one in-process evaluation of ast. */
fn
EvalContext::run_captured_substitution(const Expression     *ast,
                                       const String         &source,
                                       Maybe<SourceLocation> call_site,
                                       const Word           *redirect_word) throws
    -> String
{
  ASSERT((ast != nullptr) != (redirect_word != nullptr));
  refuse_command_in_data_expansion("command substitution");
  LOG(Debug, "running a captured substitution body of %zu bytes",
      source.count());

  let const substitution_mark = expansion_store().scratch_arena().mark();

  defer {
    expansion_store().scratch_arena().release(substitution_mark);
  };

  let const saved_command = execution_store().save_current_command();

  defer {
    execution_store().restore_current_command(saved_command);
  };

  let frame = SubstitutionFrame{*this};

  if (call_site.has_value())
    frame.register_embedded(source.view(), *call_site, &source);

  let const source_scope =
      enter_source_scope(&source, String{source_store().current_origin()});
  let const previous_source   = source_scope.get_source();
  let const previous_location = source_scope.get_location();

  job_table_store().forget_waited_jobs();

  let const do_evaluate = [&]() throws {
    if (redirect_word == nullptr) {
      ast->evaluate(*this);
      return;
    }

    let const mark = mark_process_substitutions();
    defer { cleanup_process_substitutions(mark); };
    read_substitution_file(*this, *redirect_word, [](StringView bytes) {
      if (!os::write_all(KOSH_STDOUT, bytes.data, bytes.length))
        throw Error{"Could not write file substitution output"};
    });
  };

  Maybe<eval_state_snapshot> in_process_snapshot;
  let                        active_functions = HashSet{scratch_allocator()};
  bool                       should_evaluate_in_process =
      ast != nullptr && !execution_store().shell_is_interactive() &&
      expansion_store().substitution_depth() <= 16 &&
      trap_store().count() == 0 &&
      ast->can_evaluate_in_process_substitution(*this, active_functions);

  if (should_evaluate_in_process) {
    try {
      /* the commands that pass the in-process check cannot change the
         working directory. */
      in_process_snapshot = snapshot_state(false);
    } catch (const Error &) {
      should_evaluate_in_process = false;
    }
  }

  if (!should_evaluate_in_process && !os::can_fork_evaluator()) {
    in_process_snapshot        = snapshot_state();
    should_evaluate_in_process = true;
  }

  if (!should_evaluate_in_process) {
    LOG(Debug, "running the captured substitution in a child process");
    prepare_child_environment();

    let const pipe = os::make_pipe();

    if (!pipe)
      throw ErrorWithLocation{previous_location,
                              "Could not open a pipe for command substitution"};

    bool was_pipe_handed_off = false;

    defer {
      if (!was_pipe_handed_off) {
        os::close_fd(pipe->in);
        os::close_fd(pipe->out);
      }
    };

    if (!job_table_store().jobs().is_empty()) job_table_store().update_jobs();
    koshka::flush();

    let const forked_child =
        os::try_fork_compound_stage(os::fork_compound_stage_options{
            .out_fd            = pipe->out,
            .location          = previous_location,
            .diagnostic_source = previous_source != nullptr
                                     ? previous_source->view()
                                     : StringView{}});

    was_pipe_handed_off = true;

    if (!forked_child.has_value()) {
      os::close_fd(pipe->in);
      os::close_fd(pipe->out);
      in_process_snapshot = snapshot_state();
    } else {
      let const child = *forked_child;

      if (child == 0) {
        os::close_fd(pipe->in);
        if (execution_store().shell_is_interactive()) {
          unused(os::ignore_stop_key());
        }

        execution_store().set_shell_is_interactive(false);
        enter_subshell();
        execution_store().xtrace_indirection_depth()++;
        execution_store().substitution_subshell_depth() =
            execution_store().subshell_depth();
        hide_coprocess_descriptors();
        job_table_store().inherit_parent_jobs(!runtime_state().is_posix_mode());
        if (runtime_state().get_mood() == mimic_mood::Bash &&
            !is_shopt_enabled(shopt_option_id::InheritErrexit))
        {
          runtime_state().set_error_exit(false);
        }

        clear_inherited_exit_trap();
        reset_inherited_signal_traps();
        execution_store().allow_terminal_exec_at_current_depth();

        std::exception_ptr error;

        try {
          do_evaluate();
        } catch (...) {
          error = std::current_exception();
        }

        if (control_flow_store().has_pending()) {
          if (control_flow_store().pending().kind == control_flow::Kind::Exit)
            execution_store().set_last_exit_status(
                static_cast<i32>(control_flow_store().pending().value));
          control_flow_store().clear();
        }

        if (!error) {
          try {
            unused(run_subshell_exit_trap());
          } catch (...) {
            error = std::current_exception();
          }
        }

        if (error) {
          render_contained_substitution_error(error, source.view());
          execution_store().set_last_exit_status(contained_substitution_status(
              error, runtime_state().is_posix_mode()));
        }

        koshka::flush();
        os::exit_process_immediately(execution_store().last_exit_status());
      }

      os::close_fd(pipe->out);

      /* at this point: pipe->out is closed in this process, so the read from
         pipe->in returns end of file once the child exits and no descendant
         still holds the write end. */
      bool is_input_open    = true;
      bool has_reaped_child = false;

      defer {
        if (is_input_open) os::close_fd(pipe->in);
        if (!has_reaped_child) {
          unused(os::signal_process(child, 9));
          os::reap_process_quietly(child);
        }
      };

      let       captured = os::is_termination_signal_held()
                               ? Maybe<String>{None}
                               : os::read_fd_to_string(pipe->in, heap_allocator());
      let const was_read_interrupted =
          !captured.has_value() && os::INTERRUPT_REQUESTED;

      os::close_fd(pipe->in);
      is_input_open = false;

      if (was_read_interrupted) {
        if (!os::is_termination_signal_held()) {
          unused(os::signal_process(child, 2));
          os::reap_process_quietly(child);
        }

        has_reaped_child        = true;
        os::INTERRUPT_REQUESTED = 0;
        throw InterruptErrorWithLocation{previous_location};
      }

      let       was_stopped = false;
      let const status      = os::wait_and_monitor_process(child, &was_stopped);

      has_reaped_child = true;
      unused(was_stopped);

      if (os::INTERRUPT_REQUESTED) {
        os::INTERRUPT_REQUESTED = 0;
        throw InterruptErrorWithLocation{previous_location};
      }

      execution_store().set_last_exit_status(status);
      if (!captured.has_value())
        throw ErrorWithLocation{previous_location,
                                "Could not read command substitution output"};

      finish_captured_output(*captured, *this,
                             source_store().current_location());

      return steal(*captured);
    }
  }

  LOG(Debug, "running the captured substitution in process");
  ASSERT(in_process_snapshot.has_value());

  let  snapshot              = steal(*in_process_snapshot);
  bool did_begin_restoration = false;

  let const do_evaluate_in_process = [&]() throws -> String {
    let pipe = os::make_pipe();

    if (!pipe) throw Error{"Could not open a pipe for command substitution"};

    let const capture_floor = os::get_capture_descriptor_floor();

    pipe->in  = os::move_descriptor_out_of_reach(pipe->in, capture_floor);
    pipe->out = os::move_descriptor_out_of_reach(pipe->out, capture_floor);

    bool is_pipe_input_open  = true;
    bool is_pipe_output_open = true;

    defer {
      if (is_pipe_output_open) os::close_fd(pipe->out);
      if (is_pipe_input_open) os::close_fd(pipe->in);
    };

    let captured = String{heap_allocator()};
    let drain_context =
        command_substitution_drain_context{nullptr, 0, 0, pipe->in, false};
    /* the reader thread drains the pipe because this process writes to it.
       a write blocks once the pipe buffer is full, so the output must be read
       while ast is evaluated. */
    let const reader =
        os::start_thread(drain_command_substitution_pipe, &drain_context);

    if (!reader) {
      os::close_fd(pipe->in);
      is_pipe_input_open = false;
      os::close_fd(pipe->out);
      is_pipe_output_open = false;
      throw Error{"Could not start a thread for command substitution"};
    }

    bool           is_reader_running            = true;
    bool           is_stdout_redirected         = false;
    bool           did_change_interactive_state = false;
    bool           did_enter_subshell           = false;
    os::descriptor saved_stdout                 = KOSH_INVALID_FD;
    let const      was_interactive = execution_store().shell_is_interactive();
    let const did_ignore_stop_key  = was_interactive && os::ignore_stop_key();

    let const saved_substitution_depth =
        execution_store().substitution_subshell_depth();

    let const do_cleanup = [&]() wontthrow -> void {
      if (did_ignore_stop_key) os::restore_stop_key();

      if (did_enter_subshell) {
        leave_subshell();
        execution_store().xtrace_indirection_depth()--;
        execution_store().substitution_subshell_depth() =
            saved_substitution_depth;
        did_enter_subshell = false;
      }

      if (did_change_interactive_state) {
        execution_store().set_shell_is_interactive(was_interactive);
        did_change_interactive_state = false;
      }

      if (is_stdout_redirected) {
        koshka::flush();
        os::restore_stdout(saved_stdout);
        is_stdout_redirected = false;
      }

      if (is_pipe_output_open) {
        os::close_fd(pipe->out);
        is_pipe_output_open = false;
      }

      if (is_reader_running) {
        os::join_thread(*reader);
        is_reader_running = false;
      }

      if (drain_context.is_read_fd_closed) is_pipe_input_open = false;

      if (is_pipe_input_open) {
        os::close_fd(pipe->in);
        is_pipe_input_open = false;
      }
    };

    defer {
      do_cleanup();
      uncached_heap_allocator().free_array(drain_context.data,
                                           drain_context.capacity);
    };

    koshka::flush();
    saved_stdout         = os::redirect_stdout(pipe->out, capture_floor);
    is_stdout_redirected = true;

    execution_store().set_shell_is_interactive(false);
    did_change_interactive_state = true;

    enter_subshell();
    execution_store().xtrace_indirection_depth()++;
    execution_store().substitution_subshell_depth() =
        execution_store().subshell_depth();
    did_enter_subshell = true;
    hide_coprocess_descriptors();
    if (runtime_state().get_mood() == mimic_mood::Bash &&
        !is_shopt_enabled(shopt_option_id::InheritErrexit))
    {
      runtime_state().set_error_exit(false);
    }

    clear_inherited_exit_trap();
    reset_inherited_signal_traps();

    std::exception_ptr error;

    try {
      do_evaluate();
    } catch (...) {
      error = std::current_exception();
    }

    if (control_flow_store().has_pending()) {
      if (control_flow_store().pending().kind == control_flow::Kind::Exit)
        execution_store().set_last_exit_status(
            static_cast<i32>(control_flow_store().pending().value));
      control_flow_store().clear();
    }

    if (os::is_termination_signal_held()) {
      is_reader_running  = false;
      is_pipe_input_open = false;
      do_cleanup();
      did_begin_restoration = true;
      restore_state(steal(snapshot));
      finish_shell_after_held_signal(*this);
    }

    if (!error) {
      try {
        unused(run_subshell_exit_trap());
      } catch (...) {
        error = std::current_exception();
      }
    }

    if (error) render_contained_substitution_error(error, source.view());
    do_cleanup();

    if (drain_context.is_read_fd_closed)
      throw Error{"Could not read command substitution output"};

    if (drain_context.data != nullptr) {
      captured.append(StringView{drain_context.data, drain_context.length});
    }

    did_begin_restoration = true;
    restore_state(steal(snapshot));
    note_subshell_child_exit();

    if (error) {
      LOG(Debug, "the command substitution failed, containing the error");
      execution_store().set_last_exit_status(contained_substitution_status(
          error, runtime_state().is_posix_mode()));
    }

    finish_captured_output(captured, *this, source_store().current_location());

    return captured;
  };

  try {
    return do_evaluate_in_process();
  } catch (...) {
    if (!did_begin_restoration) {
      let const error = std::current_exception();

      try {
        restore_state(steal(snapshot));
        note_subshell_child_exit();
      } catch (...) {
        LOG(Debug, "restoring an interrupted command substitution failed");
      }

      std::rethrow_exception(error);
    }

    throw;
  }
}

fn
EvalContext::capture_function_substitution(const WordSegment &segment)
    throws -> String
{
  refuse_command_in_data_expansion("function substitution");
  if (arena_store().parse_arena() == nullptr)
    throw Error{"Unable to run the function substitution because no script is "
                "being parsed"};

  let cache_arena = segment.is_substitution_cache_in_function_arena
                        ? arena_store().function_arena()
                        : arena_store().parse_arena();

  ASSERT(cache_arena != nullptr);

  let frame = SubstitutionFrame{*this};

  frame.push_source_frame(segment, StringView{"function substitution"});

  let const text                  = segment.text.view();
  let const is_value_substitution = !text.is_empty() && text[0] == '|';
  let const body  = is_value_substitution ? text.substring(1) : text;
  let      &cache = segment.get_eval_cache(cache_arena);

  if (cache.substitution_ast == nullptr ||
      !cache_arena->is_lifetime_valid(cache.substitution_lifetime))
  {
    LOG(Debug, "function substitution ast cache miss, reparsing");

    let const allocation_kind = segment.is_substitution_cache_in_function_arena
                                    ? ParseSession::AllocationKind::FunctionBody
                                    : ParseSession::AllocationKind::Syntax;
    let       parser          = Parser{
        Lexer{body, *cache_arena, None, runtime_state().get_mood(),
              allocation_kind}
    };

    try {
      cache.substitution_ast = parser.construct_ast();
    } catch (...) {
      render_contained_substitution_error(std::current_exception(), body);
      throw;
    }

    cache.substitution_lifetime = cache_arena->register_lifetime();
  }

  ASSERT(cache.substitution_ast != nullptr);

  return run_function_substitution(cache.substitution_ast,
                                   String{heap_allocator(), body},
                                   is_value_substitution);
}

fn
EvalContext::capture_function_substitution(
    StringView text, const SourceLocation *call_site) throws -> String
{
  refuse_command_in_data_expansion("function substitution");
  if (arena_store().parse_arena() == nullptr)
    throw Error{"Unable to run the function substitution because no script is "
                "being parsed"};

  let const ast_mark = arena_store().parse_arena()->mark();

  defer { arena_store().parse_arena()->release(ast_mark); };

  let const is_value_substitution = !text.is_empty() && text[0] == '|';
  let       source                = String{heap_allocator(),
                      is_value_substitution ? text.substring(1) : text};

  source.normalize_crlf_line_endings();

  let frame = SubstitutionFrame{*this};

  if (call_site != nullptr) {
    frame.push_source_frame(*call_site, StringView{"function substitution"});
    frame.register_embedded(source.view(), *call_site);
  }

  let parser = Parser{
      Lexer{source.view(), *arena_store().parse_arena(), None,
            runtime_state().get_mood()}
  };
  const Expression *ast;

  try {
    ast = parser.construct_ast();
  } catch (...) {
    frame.pop_source_frame();
    mark_substitution_frames_printed(source_store());
    render_contained_substitution_error(std::current_exception(),
                                        source.view());
    throw;
  }

  ASSERT(ast != nullptr);

  return run_function_substitution(ast, source, is_value_substitution);
}

fn
EvalContext::run_function_substitution(
    const Expression *ast,
    const String     &source,
    bool              is_value_substitution) throws -> String
{
  LOG(Debug, "running a function substitution body of %zu bytes",
      source.count());
  let const source_scope = enter_source_scope(
      &source, String{heap_allocator(), "function substitution"});

  let reply = String{heap_allocator()};

  let const do_evaluate_body = [&]() throws -> std::exception_ptr {
    let const was_interactive = execution_store().shell_is_interactive();

    execution_store().set_shell_is_interactive(false);
    defer {
      execution_store().set_shell_is_interactive(was_interactive);
    };
    source_store().set_function_substitution_depth(
        source_store().function_substitution_depth() + 1);

    defer {
      source_store().set_function_substitution_depth(
          source_store().function_substitution_depth() - 1);
    };

    enter_function_scope();
    defer { leave_function_scope(); };

    std::exception_ptr body_error;

    try {
      if (is_value_substitution) declare_local("REPLY", false);
      ast->evaluate(*this);
    } catch (...) {
      body_error = std::current_exception();
    }

    if (control_flow_store().has_pending() &&
        control_flow_store().pending().kind == control_flow::Kind::Return)
    {
      control_flow_store().clear();
    }

    if (is_value_substitution) {
      reply = get_variable_value(StringView{"REPLY"})
                  .value_or(String{heap_allocator()});
    }

    return body_error;
  };

  let const do_contain_error = [&](const std::exception_ptr
                                       &body_error) throws {
    if (!body_error) return;

    LOG(Debug,
        "the function substitution failed, containing the error with status 1");
    render_contained_substitution_error(body_error, source.view());
    execution_store().set_last_exit_status(1);
    if (is_script_fatal_error(body_error)) std::rethrow_exception(body_error);
  };

  if (is_value_substitution) {
    let const body_error = do_evaluate_body();

    do_contain_error(body_error);

    return reply;
  }

  koshka::flush();

  let pipe = os::make_pipe();

  if (!pipe) throw Error{"Could not open a pipe for function substitution"};

  /* the body runs in this process, so a redirection in it can address every
     descriptor the capture would hold at a low number. */
  let const capture_floor = os::get_capture_descriptor_floor();

  pipe->in  = os::move_descriptor_out_of_reach(pipe->in, capture_floor);
  pipe->out = os::move_descriptor_out_of_reach(pipe->out, capture_floor);

  let captured = String{heap_allocator()};
  let drain_context =
      command_substitution_drain_context{nullptr, 0, 0, pipe->in, false};
  let const reader =
      os::start_thread(drain_command_substitution_pipe, &drain_context);

  if (!reader) {
    os::close_fd(pipe->in);
    os::close_fd(pipe->out);
    throw Error{"Could not start a thread for function substitution"};
  }

  /* at this point: pipe is open at both ends, and the reader thread drains
     pipe->in into drain_context. */

  os::descriptor saved = KOSH_INVALID_FD;

  try {
    saved = os::redirect_stdout(pipe->out, capture_floor);
  } catch (...) {
    os::close_fd(pipe->out);
    os::join_thread(*reader);
    if (!drain_context.is_read_fd_closed) os::close_fd(pipe->in);
    uncached_heap_allocator().free_array(drain_context.data,
                                         drain_context.capacity);
    throw;
  }

  let const did_ignore_stop_key =
      execution_store().shell_is_interactive() && os::ignore_stop_key();
  let const body_descriptor_epoch = os::get_descriptor_epoch();
  let const error                 = do_evaluate_body();
  let const did_body_rebind_descriptor =
      os::get_descriptor_epoch() != body_descriptor_epoch;

  if (did_ignore_stop_key) os::restore_stop_key();

  koshka::flush();
  os::restore_stdout(saved);
  if (did_body_rebind_descriptor) os::detach_descriptors_from_pipe(pipe->out);
  os::close_fd(pipe->out);

  if (os::is_termination_signal_held()) finish_shell_after_held_signal(*this);

  os::join_thread(*reader);
  if (!drain_context.is_read_fd_closed) os::close_fd(pipe->in);

  if (drain_context.data != nullptr && !drain_context.is_read_fd_closed) {
    captured.append(StringView{drain_context.data, drain_context.length});
  }

  uncached_heap_allocator().free_array(drain_context.data,
                                       drain_context.capacity);

  do_contain_error(error);

  if (drain_context.is_read_fd_closed)
    throw Error{"Could not read function substitution output"};

  finish_captured_output(captured, *this, source_store().current_location());

  return captured;
}

} /* namespace koshka */
