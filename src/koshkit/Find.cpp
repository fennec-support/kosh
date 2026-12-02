/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the find utility. It parses name, type, depth, print,
 * and exec predicates, then walks directory trees without following symbolic
 * links, printing each match or running the exec commands for it.
 */

#include "../CLI.hpp"
#include "../CLIColors.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../base/Arena.hpp"
#include "../base/Path.hpp"
#include "../base/StaticStringMap.hpp"
#include "../base/Trace.hpp"
#include "../util/Utils.hpp"

KOSHKIT_UTIL_DECL(
    "[path ...] [-name glob] [-iname glob] [-type fdl] "
    "[-maxdepth n] [-mindepth n] [-xdev] [-mount] [-print] "
    "[-print0] "
    "[-exec command [argument ...] {} ;|+]",
    "The find utility can walk each path and print every entry under it.");

REGISTER_KOSHKIT_UTIL_FLAGS(Find);

namespace koshka::koshkit {

struct find_options
{
  const ArrayList<StringView> *name_patterns{nullptr};
  const ArrayList<bool>       *name_pattern_ignore_case{nullptr};
  const ArrayList<Bitset>     *name_pattern_masks{nullptr};
  glob_charset                 name_charset{glob_charset::Bytes};
  bool                         has_case_insensitive_name_pattern{false};
  usize                        early_name_count{0};
  char                         type_filter{0};
  i64                          max_depth{-1};
  i64                          min_depth{0};
  bool                         should_stay_on_device{false};
};

enum class find_action_kind : uchar
{
  Print,
  PrintNull,
  Execute,
  ExecuteBatch,
  Name,
  Type,
};

struct find_action
{
  find_action_kind          kind{find_action_kind::Print};
  ArrayList<String>         command{heap_allocator()};
  ArrayList<SourceLocation> command_locations{heap_allocator()};
  ArrayList<String>         batch_paths{heap_allocator()};
  usize                     batch_byte_count{0};
  usize                     pattern_index{0};
  char                      type_filter{0};
};

enum class find_predicate_kind : uchar
{
  Help,
  Version,
  Print,
  PrintNull,
  Execute,
  Name,
  Iname,
  Type,
  MaximumDepth,
  MinimumDepth,
  StayOnDevice,
};

static constexpr static_string_entry<find_predicate_kind>
    FIND_PREDICATE_ENTRIES[] = {
        {SSK("--help"),    find_predicate_kind::Help        },
        {SSK("--version"), find_predicate_kind::Version     },
        {SSK("-print"),    find_predicate_kind::Print       },
        {SSK("-print0"),   find_predicate_kind::PrintNull   },
        {SSK("-exec"),     find_predicate_kind::Execute     },
        {SSK("-name"),     find_predicate_kind::Name        },
        {SSK("-iname"),    find_predicate_kind::Iname       },
        {SSK("-type"),     find_predicate_kind::Type        },
        {SSK("-maxdepth"), find_predicate_kind::MaximumDepth},
        {SSK("-mindepth"), find_predicate_kind::MinimumDepth},
        {SSK("-xdev"),     find_predicate_kind::StayOnDevice},
        {SSK("-mount"),    find_predicate_kind::StayOnDevice},
};
static constexpr StaticStringMap FIND_PREDICATES{FIND_PREDICATE_ENTRIES};
constexpr usize                  FIND_OUTPUT_BUFFER_BYTE_COUNT = 64 * 1024;
constexpr usize                  FIND_UNKNOWN_BATCH_COUNT      = 512;
constexpr usize                  FIND_BATCH_BYTE_LIMIT         = 128 * 1024;

static fn
replace_find_braces(StringView source,
                    StringView path,
                    Allocator  allocator) throws -> String
{
  String replaced{allocator};
  usize  position = 0;

  while (position < source.length) {
    if (source.substring(position).starts_with("{}")) {
      replaced += path;
      position += 2;
      continue;
    }

    replaced += source[position++];
  }

  return replaced;
}

static fn
find_entry_matches(char                type_letter,
                   StringView          filename,
                   usize               depth,
                   const find_options &options,
                   Allocator           allocator) throws -> bool
{
  if (static_cast<i64>(depth) < options.min_depth) return false;
  if (options.max_depth >= 0 && static_cast<i64>(depth) > options.max_depth) {
    return false;
  }

  if (options.type_filter != 0 && type_letter != options.type_filter) {
    return false;
  }

  String locale_independent_folded_filename{allocator};

  if (options.has_case_insensitive_name_pattern) {
    locale_independent_folded_filename.reserve(filename.length);
    locale_independent_folded_filename.assign_lowercase_ascii(filename);
  }

  if (options.name_patterns != nullptr) {
    for (usize index = 0; index < options.early_name_count; index++) {
      let const pattern = (*options.name_patterns)[index];
      let const should_ignore_case =
          options.name_pattern_ignore_case != nullptr &&
          (*options.name_pattern_ignore_case)[index];
      let const candidate = should_ignore_case
                                ? locale_independent_folded_filename.view()
                                : filename;

      if (!utils::glob_matches(pattern, candidate,
                               (*options.name_pattern_masks)[index], 0,
                               extglob_mode::Disabled, options.name_charset))
      {
        return false;
      }
    }
  }

  /* at this point: depth is within the depth limits, type_letter matches
     type_filter when one is set, and filename matches every name pattern
     when any is set. */
  return true;
}

static pure fn
get_find_type_letter(Path::EntryKind kind) wontthrow -> char
{
  switch (kind) {
  case Path::EntryKind::Directory: return 'd';
  case Path::EntryKind::Regular:   return '-';
  case Path::EntryKind::Symlink:   return 'l';
  case Path::EntryKind::Other:
  case Path::EntryKind::Unknown:   return '?';
  }

  return '?';
}

class FindWalker
{
public:
  FindWalker(const ExecContext      &ec,
             EvalContext            &cxt,
             const find_options     &options,
             ArrayList<find_action> *actions,
             String                 &output,
             i32                    &exit_status,
             Allocator               allocator)
      : m_ec(ec), m_cxt(cxt), m_options(options), m_actions(actions),
        m_output(output), m_exit_status(exit_status), m_allocator(allocator)
  {}

  fn
  finish() throws -> void
  {
    if (m_actions == nullptr) return;

    for (let &action : *m_actions) {
      if (action.kind == find_action_kind::ExecuteBatch) run_batch(action);
    }
  }

  /* memory: directory listings and temporary paths use the evaluator scratch
             arena and are released at their enclosing walk or child mark.
             this walker owns reusable heap buffers for unknown-type probes.
             batched exec paths remain on the heap until run_batch().
     time:   each visited directory lists and sorts its children. unknown child
             types require one lstat() each. matching, output, and exec actions
             add their own work for each selected entry. */
  fn
  walk(StringView path_text,
       StringView display,
       usize      depth,
       char       type_letter) throws -> void
  {
    let &scratch_arena = m_cxt.expansion_store().scratch_arena();
    let const directory_scratch = scratch_arena.mark();

    defer { scratch_arena.release(directory_scratch); };

    if (find_entry_matches(type_letter, get_filename(path_text), depth,
                           m_options, m_allocator))
    {
      report_match(display, StringView{}, get_filename(path_text), type_letter);
    }

    let const should_descend = m_options.max_depth < 0 ||
                               static_cast<i64>(depth) < m_options.max_depth;

    if (!should_descend || type_letter != 'd') {
      return;
    }

    if (m_options.should_stay_on_device && !is_on_root_device(path_text, depth))
    {
      return;
    }

    let children =
        Path::read_directory_typed(Path{path_text, m_allocator}, m_allocator);

    if (!children.has_value()) {
      report_soft_koshkit_error(m_ec, m_cxt,
                                "'" + String{m_allocator, display} +
                                    "': " + os::last_system_error_message());
      m_exit_status = 1;

      return;
    }

    let const child_depth = depth + 1;
    let const is_terminal_depth =
        m_options.max_depth >= 0 &&
        static_cast<i64>(child_depth) == m_options.max_depth;

    if (is_terminal_depth &&
        (m_options.early_name_count != 0 || m_options.type_filter != 0 ||
         static_cast<i64>(child_depth) < m_options.min_depth))
    {
      discard_nonmatching_children(*children, child_depth);
    }

    children->sort([](const Path::DirectoryChild &left,
                      const Path::DirectoryChild &right) {
      return left.name.view() < right.name.view();
    });

    usize unknown_count = 0;

    for (let const &child : *children)
      if (child.kind == Path::EntryKind::Unknown) unknown_count++;

    if (unknown_count != 0) {
      resolve_unknown_children(*children, path_text, unknown_count);
    }

    let const is_every_child_matched = is_terminal_depth && unknown_count == 0;

    for (usize index = 0; index < children->count(); index++) {
      if (os::INTERRUPT_REQUESTED) return;

      let const child_scratch = scratch_arena.mark();

      defer { scratch_arena.release(child_scratch); };

      let const &child_entry       = (*children)[index];
      let const  child_type_letter = get_find_type_letter(child_entry.kind);
      let const  should_descend_child =
          child_type_letter == 'd' && !is_terminal_depth;

      if (should_descend_child) {
        walk_child(path_text, display, child_entry, child_depth,
                   child_type_letter);
        continue;
      }

      if (!is_every_child_matched &&
          !find_entry_matches(child_type_letter, child_entry.name.view(),
                              child_depth, m_options, m_allocator))
      {
        continue;
      }

      report_match(display, child_entry.name.view(), child_entry.name.view(),
                   child_type_letter);
    }
  }

private:
  fn
  is_on_root_device(StringView path_text, usize depth) wontthrow -> bool
  {
    os::file_status status{};

    if (!os::stat_path(path_text, status)) return true;

    if (depth == 0) m_root_device_id = status.device_id;

    return status.device_id == m_root_device_id;
  }

  static pure fn
  get_filename(StringView path_text) wontthrow -> StringView
  {
    usize filename_end = path_text.length;

    while (filename_end > 0 &&
           os::is_directory_separator(path_text[filename_end - 1]))
    {
      filename_end--;
    }

    if (filename_end == 0 && path_text.length > 0) {
      return path_text.substring_of_length(0, 1);
    }

    usize filename_start = 0;

    for (usize index = filename_end; index > 0; index--) {
      if (os::is_directory_separator(path_text[index - 1])) {
        filename_start = index;
        break;
      }
    }

    return path_text.substring_of_length(filename_start,
                                         filename_end - filename_start);
  }

  fn
  flush_full_output() throws -> void
  {
    if (m_output.length() < FIND_OUTPUT_BUFFER_BYTE_COUNT) return;

    m_ec.print_to_stdout(m_output);
    m_output.clear();
  }

  fn
  report_match(StringView display,
               StringView child_name,
               StringView filename,
               char       type_letter) throws -> void
  {
    let const do_append_path = [&](String &target) throws -> void {
      target += display;
      if (child_name.is_empty()) return;
      if (!display.is_empty() && display[display.length - 1] != '/') {
        target += '/';
      }

      target += child_name;
    };

    let const do_print_path = [&]() throws -> void {
      if (!m_should_color) {
        do_append_path(m_output);
      } else {
        os::file_status status{};

        let path = String{m_allocator};

        do_append_path(path);
        append_report_text(
            m_output, path.view(),
            os::stat_path(path.view(), status)
                ? colors::file_entry_color(
                      colors::file_entry_type_of_mode(status.mode))
                : colors::ColorStyle{},
            true);
      }

      m_output += '\n';
      flush_full_output();
    };

    if (m_actions == nullptr) {
      do_print_path();

      return;
    }

    String folded{m_allocator};
    for (let &action : *m_actions) {
      switch (action.kind) {
      case find_action_kind::Type:
        if (type_letter != action.type_filter) return;
        break;
      case find_action_kind::Name: {
        let const i         = action.pattern_index;
        let       candidate = filename;
        if ((*m_options.name_pattern_ignore_case)[i]) {
          if (folded.is_empty()) folded.assign_lowercase_ascii(filename);
          candidate = folded.view();
        }
        if (!utils::glob_matches((*m_options.name_patterns)[i], candidate,
                                 (*m_options.name_pattern_masks)[i], 0,
                                 extglob_mode::Disabled,
                                 m_options.name_charset))
          return;
        break;
      }
      case find_action_kind::Print: do_print_path(); break;

      case find_action_kind::PrintNull:
        do_append_path(m_output);
        m_output += '\0';
        flush_full_output();
        break;

      case find_action_kind::Execute: {
        let path    = String{m_allocator};
        let command = ArrayList<String>{m_allocator};

        do_append_path(path);

        for (let const &part : action.command)
          command.push(
              replace_find_braces(part.view(), path.view(), m_allocator));

        m_ec.print_to_stdout(m_output);
        m_output.clear();
        if (run_command(steal(command), action.command_locations) != 0) return;
        break;
      }
      case find_action_kind::ExecuteBatch: {
        /* batch_paths keeps the path after this scratch scope ends. */
        let path = String{heap_allocator()};

        do_append_path(path);
        action.batch_byte_count += path.count() + 1;
        action.batch_paths.push(steal(path));
        if (action.batch_byte_count >= FIND_BATCH_BYTE_LIMIT) run_batch(action);
        break;
      }
      }
    }
  }

  fn
  run_batch(find_action &action) throws -> void
  {
    if (action.batch_paths.is_empty()) return;

    let command   = ArrayList<String>{m_allocator};
    let locations = ArrayList<SourceLocation>{m_allocator};

    for (usize index = 0; index + 1 < action.command.count(); index++) {
      command.push(action.command[index].clone());
      locations.push(action.command_locations[index]);
    }

    for (let &path : action.batch_paths) {
      command.push(steal(path));
      locations.push(m_ec.source_location());
    }

    action.batch_paths.clear();
    action.batch_byte_count = 0;
    m_ec.print_to_stdout(m_output);
    m_output.clear();
    if (run_command(steal(command), locations) != 0) m_exit_status = 1;
  }

  fn
  run_command(ArrayList<String>                command,
              const ArrayList<SourceLocation> &locations) throws -> i32
  {
    let command_locations = ArrayList<SourceLocation>{m_allocator};

    for (usize index = 0; index < command.count(); index++)
      command_locations.push(index < locations.count()
                                 ? locations[index]
                                 : m_ec.source_location());

    Maybe<ExecContext> sub;

    try {
      sub = ExecContext::make_from(
          m_ec.source_location(), m_cxt.source_store().current_source_view(),
          steal(command), m_cxt,
          m_cxt.is_shopt_enabled(shopt_option_id::Checkhash),
          m_cxt.program_resolver(), steal(command_locations));
    } catch (const CommandResolutionErrorWithLocation &resolution_error) {
      show_message(resolution_error.to_string(
          m_cxt.source_store().current_source_view(), &m_cxt));

      return static_cast<i32>(resolution_error.command_status());
    }

    /* at this point: sub holds the prepared command context, and the
       command words were moved into it. */
    let snapshot = m_cxt.snapshot_state();

    m_cxt.enter_subshell();

    i32 command_status = 0;

    try {
      command_status = utils::execute_context(steal(*sub), m_cxt,
                                              execution_mode::Foreground);
    } catch (...) {
      m_cxt.leave_subshell();
      m_cxt.restore_state(steal(snapshot));
      throw;
    }

    if (m_cxt.control_flow_store().has_pending()) {
      command_status =
          static_cast<i32>(m_cxt.control_flow_store().pending().value);
      m_cxt.control_flow_store().clear();
    }

    m_cxt.leave_subshell();
    m_cxt.restore_state(steal(snapshot));

    return command_status;
  }

  fn
  walk_child(StringView                  path_text,
             StringView                  display,
             const Path::DirectoryChild &child_entry,
             usize                       child_depth,
             char                        child_type_letter) throws -> void
  {
    let const child_name = child_entry.name.view();
    String    child_display{m_allocator, display};
    let const has_separator =
        !child_display.is_empty() && child_display.back() != '/';
    let const separator_length = has_separator ? usize{1} : usize{0};

    if (display.length <= SIZE_MAX - separator_length &&
        display.length + separator_length <= SIZE_MAX - child_name.length)
    {
      child_display.reserve(display.length + separator_length +
                            child_name.length);
    }

    if (has_separator) {
      child_display += '/';
    }

    child_display += child_name;

    let child_path = Path{path_text, m_allocator};

    child_path.append(child_name);
    walk(child_path.view(), child_display.view(), child_depth,
         child_type_letter);
  }

  fn
  discard_nonmatching_children(ArrayList<Path::DirectoryChild> &children,
                               usize child_depth) throws -> void
  {
    usize kept_count = 0;

    for (usize index = 0; index < children.count(); index++) {
      let const child_scratch = m_cxt.expansion_store().scratch_arena().mark();

      defer {
        m_cxt.expansion_store().scratch_arena().release(child_scratch);
      };

      let const &child = children[index];

      if (child.kind != Path::EntryKind::Unknown &&
          !find_entry_matches(get_find_type_letter(child.kind),
                              child.name.view(), child_depth, m_options,
                              m_allocator))
      {
        continue;
      }

      if (kept_count != index) children[kept_count] = steal(children[index]);
      kept_count++;
    }

    children.truncate(kept_count);
  }

  fn
  resolve_unknown_children(ArrayList<Path::DirectoryChild> &children,
                           StringView                       path_text,
                           usize unknown_count) throws -> void
  {
    let const wave_count = unknown_count < FIND_UNKNOWN_BATCH_COUNT
                               ? unknown_count
                               : FIND_UNKNOWN_BATCH_COUNT;

    m_unknown_paths.reserve(wave_count);
    m_unknown_statuses.reserve(wave_count);
    m_unknown_indices.reserve(wave_count);
    m_unknown_results.reserve(wave_count);
    m_unknown_batch.reserve(wave_count);

    for (usize index = 0; index < children.count(); index++) {
      if (children[index].kind != Path::EntryKind::Unknown) continue;

      let child_path = Path{path_text, heap_allocator()};

      child_path.append(children[index].name.view());
      m_unknown_paths.push(steal(child_path));
      m_unknown_statuses.push({});
      m_unknown_indices.push(index);
      if (m_unknown_indices.count() == FIND_UNKNOWN_BATCH_COUNT)
        resolve_unknown_wave(children);
    }

    resolve_unknown_wave(children);
  }

  fn
  resolve_unknown_wave(ArrayList<Path::DirectoryChild> &children) throws
      -> void
  {
    if (m_unknown_indices.is_empty()) return;

    /* each position pairs a path and status slot with its original child
       index. the queued operations borrow these objects until execute()
       returns. */
    m_unknown_batch.clear();

    for (usize index = 0; index < m_unknown_indices.count(); index++)
      m_unknown_batch.add(os::BatchOperation::lstat(m_unknown_paths[index],
                                                    m_unknown_statuses[index]));

    m_unknown_batch.execute(m_unknown_results,
                            os::batch_deduplication::Disabled);

    for (usize index = 0; index < m_unknown_indices.count(); index++) {
      let &kind = children[m_unknown_indices[index]].kind;

      if (m_unknown_results[index].error_number != 0) {
        os::set_last_system_error(m_unknown_results[index].error_number);
        report_soft_koshkit_error(m_ec, m_cxt,
                                  "'" + m_unknown_paths[index].text() +
                                      "': " + os::last_system_error_message());
        m_exit_status = 1;
        kind          = Path::EntryKind::Other;
        continue;
      }

      switch (os::file_type_letter(m_unknown_statuses[index].mode)) {
      case 'd': kind = Path::EntryKind::Directory; break;

      case '-': kind = Path::EntryKind::Regular; break;

      case 'l': kind = Path::EntryKind::Symlink; break;

      default: kind = Path::EntryKind::Other; break;
      }
    }

    m_unknown_batch.clear();
    m_unknown_paths.clear();
    m_unknown_statuses.clear();
    m_unknown_indices.clear();
  }

  const ExecContext          &m_ec;
  EvalContext                &m_cxt;
  const find_options         &m_options;
  ArrayList<find_action>     *m_actions;
  String                     &m_output;
  i32                        &m_exit_status;
  Allocator                   m_allocator;
  bool                        m_should_color{koshkit_should_color()};
  u64                         m_root_device_id{0};
  ArrayList<Path>             m_unknown_paths{heap_allocator()};
  ArrayList<os::file_status>  m_unknown_statuses{heap_allocator()};
  ArrayList<usize>            m_unknown_indices{heap_allocator()};
  ArrayList<os::batch_result> m_unknown_results{heap_allocator()};
  os::Batch                   m_unknown_batch{heap_allocator()};
};

fn
Find::execute(const ExecContext               &ec,
              EvalContext                     &cxt,
              const ArrayList<String>         &args,
              const ArrayList<SourceLocation> &arg_locations) const throws -> i32
{
  ArrayList<StringView>  roots{cxt.scratch_allocator()};
  ArrayList<StringView>  name_patterns{cxt.scratch_allocator()};
  ArrayList<bool>        name_pattern_ignore_case{cxt.scratch_allocator()};
  ArrayList<String>      matcher_name_storage{cxt.scratch_allocator()};
  ArrayList<StringView>  matcher_name_patterns{cxt.scratch_allocator()};
  ArrayList<Bitset>      matcher_name_masks{cxt.scratch_allocator()};
  find_options           options{};
  ArrayList<find_action> actions{cxt.scratch_allocator()};

  usize index = 1;

  while (index < args.count()) {
    let const start_argument = args[index].view();

    if (!start_argument.is_empty() && start_argument[0] == '-') {
      break;
    }

    roots.push(start_argument);
    index++;
  }

  for (; index < args.count(); index++) {
    let const predicate      = args[index].view();
    let const predicate_kind = FIND_PREDICATES.find(predicate);
    let const is_unaccepted_version =
        predicate_kind.has_value() &&
        *predicate_kind == find_predicate_kind::Version && !ec.is_multicall;

    if (!predicate_kind.has_value() || is_unaccepted_version) {
      KOSHKIT_REPORT_ERROR_AT(arg_locations[index],
                              "Unknown predicate '" +
                                  String{cxt.scratch_allocator(), predicate} +
                                  "'",
                              "Use `-name`, `-iname`, `-type`, `-maxdepth`, "
                              "`-mindepth`, `-xdev`, or `-print`");

      return 1;
    }

    switch (*predicate_kind) {
    case find_predicate_kind::Help:
      print_util_help(ec, args[0].view(), HELP_SYNOPSIS[0], HELP_DESCRIPTION,
                      FLAG_LIST);

      return 0;
    case find_predicate_kind::Version:   show_version(); return 0;
    case find_predicate_kind::Print:
    case find_predicate_kind::PrintNull: {
      actions.push(find_action{});
      actions.back().kind = *predicate_kind == find_predicate_kind::Print
                                ? find_action_kind::Print
                                : find_action_kind::PrintNull;
      break;
    }
    case find_predicate_kind::Execute: {
      usize end_index = index + 1;

      while (end_index < args.count()) {
        if (args[end_index].view() == ";") break;
        if (args[end_index].view() == "+") break;
        end_index++;
      }

      if (end_index >= args.count() || end_index == index + 1) {
        KOSHKIT_REPORT_ERROR_AT(
            arg_locations[index], "-exec expects a command ended by `;` or `+`",
            "Write `-exec command {} \\;` or `-exec command {} +`");

        return 1;
      }

      actions.push(find_action{});

      let &action = actions.back();

      for (usize part_index = index + 1; part_index < end_index; part_index++) {
        action.command.push(args[part_index].clone());
        action.command_locations.push(arg_locations[part_index]);
      }

      if (args[end_index].view() == "+") {
        if (action.command.back().view() != "{}") {
          KOSHKIT_REPORT_ERROR_AT(arg_locations[end_index],
                                  "-exec with `+` expects `{}` before it",
                                  "Put `{}` as the last command argument");

          return 1;
        }

        action.kind = find_action_kind::ExecuteBatch;
      } else {
        action.kind = find_action_kind::Execute;
      }

      index = end_index;
      break;
    }
    case find_predicate_kind::Name:
    case find_predicate_kind::Iname: {
      if (index + 1 >= args.count()) {
        KOSHKIT_REPORT_ERROR_AT(
            arg_locations[index],
            String{cxt.scratch_allocator(), predicate} + " expects a pattern",
            *predicate_kind == find_predicate_kind::Iname
                ? StringView{"Pass a glob after `-iname`, e.g. `-iname '*.c'`"}
                : StringView{"Pass a glob after `-name`, e.g. `-name '*.c'`"});

        return 1;
      }

      name_patterns.push(args[index + 1].view());

      let const is_case_insensitive =
          *predicate_kind == find_predicate_kind::Iname;

      name_pattern_ignore_case.push(is_case_insensitive);
      if (actions.is_empty()) {
        options.early_name_count++;
        options.has_case_insensitive_name_pattern |= is_case_insensitive;
      } else {
        actions.push(find_action{});
        actions.back().kind          = find_action_kind::Name;
        actions.back().pattern_index = name_patterns.count() - 1;
      }
      index++;
      break;
    }
    case find_predicate_kind::Type: {
      if (index + 1 >= args.count()) {
        KOSHKIT_REPORT_ERROR_AT(arg_locations[index],
                                "-type expects one of f, d, or l",
                                "Pass `f`, `d`, or `l` after `-type`");

        return 1;
      }

      let const type = args[index + 1].view();

      if (type.length != 1 ||
          (type[0] != 'f' && type[0] != 'd' && type[0] != 'l'))
      {
        KOSHKIT_REPORT_ERROR_AT(arg_locations[index + 1],
                                "-type expects one of f, d, or l",
                                "Pass `f`, `d`, or `l` after `-type`");

        return 1;
      }

      let const type_letter = type[0] == 'f' ? '-' : type[0];
      if (actions.is_empty()) {
        if (options.type_filter == 0)
          options.type_filter = type_letter;
        else if (options.type_filter != type_letter)
          options.type_filter = '!';
      } else {
        actions.push(find_action{});
        actions.back().kind        = find_action_kind::Type;
        actions.back().type_filter = type_letter;
      }
      index++;
      break;
    }
    case find_predicate_kind::MaximumDepth:
    case find_predicate_kind::MinimumDepth: {
      if (index + 1 >= args.count()) {
        KOSHKIT_REPORT_ERROR_AT(
            arg_locations[index],
            String{cxt.scratch_allocator(), predicate} + " expects a number",
            "Pass a whole number greater than or equal to zero");

        return 1;
      }

      bool      is_depth_out_of_range = false;
      let const parsed_depth = utils::parse_decimal_i64(args[index + 1].view(),
                                                        &is_depth_out_of_range);

      if (parsed_depth.is_error() || is_depth_out_of_range ||
          parsed_depth.value() < 0)
      {
        KOSHKIT_REPORT_ERROR_AT(
            arg_locations[index + 1],
            String{cxt.scratch_allocator(), predicate} +
                " expects a non-negative number, got '" + args[index + 1] + "'",
            "Depth must be a whole number greater than or equal to zero");

        return 1;
      }

      if (*predicate_kind == find_predicate_kind::MaximumDepth) {
        options.max_depth = parsed_depth.value();
      } else {
        options.min_depth = parsed_depth.value();
      }

      index++;
      break;
    }
    case find_predicate_kind::StayOnDevice:
      options.should_stay_on_device = true;
      break;
    }
  }

  if (!name_patterns.is_empty()) {
    matcher_name_storage.reserve(name_patterns.count());
    matcher_name_patterns.reserve(name_patterns.count());
    matcher_name_masks.reserve(name_patterns.count());

    for (usize pattern_index = 0; pattern_index < name_patterns.count();
         pattern_index++)
    {
      let decoded = utils::decode_shell_word(name_patterns[pattern_index],
                                             cxt.scratch_allocator());

      if (name_pattern_ignore_case[pattern_index]) {
        String folded{cxt.scratch_allocator()};

        folded.reserve(decoded.text.length());
        folded.assign_lowercase_ascii(decoded.text.view());
        matcher_name_storage.push(steal(folded));
      } else {
        matcher_name_storage.push(steal(decoded.text));
      }

      matcher_name_patterns.push(matcher_name_storage.back().view());
      matcher_name_masks.push(steal(decoded.glob_active));
    }

    options.name_patterns            = &matcher_name_patterns;
    options.name_pattern_ignore_case = &name_pattern_ignore_case;
    options.name_pattern_masks       = &matcher_name_masks;
    options.name_charset             = cxt.get_glob_charset();
  }

  if (roots.is_empty()) roots.push(StringView{"."});

  /* at this point: roots holds at least one path, and actions holds the
     print and exec actions in argument order. */
  let const allocator     = cxt.scratch_allocator();
  let       root_paths    = ArrayList<Path>{allocator};
  let       root_statuses = ArrayList<os::file_status>{allocator};
  let       batch         = os::Batch{allocator};

  root_paths.reserve(roots.count());
  root_statuses.reserve(roots.count());
  batch.reserve(roots.count());

  for (let const &root : roots) {
    root_paths.push(Path{root, allocator});
    root_statuses.push({});
  }

  for (usize root_index = 0; root_index < roots.count(); root_index++) {
    batch.add(os::BatchOperation::lstat(root_paths[root_index],
                                        root_statuses[root_index]));
  }

  let const results = batch.execute();

  let       output_arena     = BumpArena{};
  let const output_allocator = bump_allocator(output_arena);
  let       output           = String{output_allocator};
  i32       status           = 0;
  let const is_default_print =
      actions.is_empty() ||
      (actions.count() == 1 && actions[0].kind == find_action_kind::Print);
  let walker = FindWalker{
      ec,     cxt,    options,  is_default_print ? nullptr : &actions,
      output, status, allocator};

  for (usize root_index = 0; root_index < roots.count(); root_index++) {
    let const root = roots[root_index];

    if (results[root_index].error_number != 0) {
      os::set_last_system_error(results[root_index].error_number);
      report_soft_koshkit_error(ec, cxt,
                                "'" + String{allocator, root} +
                                    "': " + os::last_system_error_message());
      status = 1;
      continue;
    }

    walker.walk(root, root, 0,
                os::file_type_letter(root_statuses[root_index].mode));
    if (os::INTERRUPT_REQUESTED) {
      ec.print_to_stdout(output);

      return 130;
    }
  }

  walker.finish();
  ec.print_to_stdout(output);

  return status;
}

} /* namespace koshka::koshkit */
