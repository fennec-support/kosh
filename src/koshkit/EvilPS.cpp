/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the evilps utility. It links every visible process to
 * its parent, samples processor counters over bounded sliding windows, selects
 * a root, and renders the descendants as an indented tree with optional
 * identifiers, owners, resource values, and command lines.
 */

#include "../CLI.hpp"
#include "../CLIColors.hpp"
#include "../CLILive.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../Toiletline.hpp"
#include "../base/Arena.hpp"
#include "../platform/Platform.hpp"
#include "../util/Utils.hpp"
#include "../util/UtilsOwnership.hpp"

KOSHKIT_UTIL_DECL("[-NUMBER] [-pnaAUcMw] [--sort key] [--live [seconds]] "
                  "[--cumulative [seconds]] [pid]",
                  "The evilps utility can show running processes as a tree.");

FLAG(EVILPS_PIDS,
     Bool,
     'p',
     "show-pids",
     "Show the identifier of each process.");
FLAG(EVILPS_NUMERIC_SORT,
     Bool,
     'n',
     "numeric-sort",
     "Sort the children by identifier.");
FLAG(EVILPS_ALL,
     Bool,
     'a',
     "all",
     "Show process identifiers, owners, CPU, memory, thread and page fault "
     "counts when available, and command lines.");
FLAG(EVILPS_ARGUMENTS, Bool, 'A', "arguments", "Show the command line.");
FLAG(EVILPS_OWNER, Bool, 'U', "show-owner", "Show the owner of each process.");
FLAG(EVILPS_CPU,
     Bool,
     'c',
     "cpu",
     "Show accumulated processor time, or rolling utilization when sampled.");
FLAG(EVILPS_MEMORY, Bool, 'M', "memory", "Show resident memory usage.");
FLAG(EVILPS_WIDE,
     Bool,
     'w',
     "wide",
     "Do not truncate command lines to the terminal width.");
FLAG(EVILPS_SORT,
     String,
     '\0',
     "sort",
     "Sort process trees by name, pid, cpu, or memory. Show descendants "
     "beneath the highest-ranked process.");
FLAG_OPTIONAL(EVILPS_LIVE,
              'l',
              "live",
              Live,
              "Sample and refresh the process tree every N seconds until "
              "interrupted. The default is 0.5 seconds.",
              koshka::koshkit::is_koshkit_sample_duration,
              "seconds");
FLAG_OPTIONAL(EVILPS_CUMULATIVE,
              'C',
              "cumulative",
              Live,
              "Average CPU use over an M-second window. The default is one "
              "second. With --live the window rolls and does not set the "
              "refresh rate. Without --live, compare snapshots across M "
              "seconds.",
              koshka::koshkit::is_koshkit_sample_duration,
              "seconds");

REGISTER_KOSHKIT_UTIL_FLAGS(EvilPS,
                            {.should_accept_negative_number_operand = true,
                             .should_allow_options_after_operands   = true});

namespace koshka::koshkit {

namespace {

constexpr usize MAXIMUM_TREE_DEPTH = 128;

enum class evilps_sort_key : u8
{
  Name,
  Pid,
  Cpu,
  Memory,
};

enum class evilps_resource_mode : u8
{
  Basic,
  ResourceStats,
};

enum class evilps_parent_display_mode : u8
{
  HideAncestors,
  FollowAncestors,
};

static constexpr StringView SORT_NAMES[] = {"name", "pid", "cpu", "memory"};

fn
resolve_sort_key(StringView value) throws -> Maybe<evilps_sort_key>
{
  Maybe<evilps_sort_key> match{};

  for (usize index = 0; index < sizeof(SORT_NAMES) / sizeof(SORT_NAMES[0]);
       index++)
  {
    if (!SORT_NAMES[index].starts_with(value)) continue;
    if (match.has_value()) return None;
    match = static_cast<evilps_sort_key>(index);
  }

  return match;
}

struct tree_node
{
  i64        pid{0};
  i64        parent_pid{0};
  u64        cpu_milliseconds{0};
  u64        cpu_percentage_hundredths{0};
  u64        resident_kib{0};
  u64        start_token{0};
  u32        owner_id{0};
  Maybe<u32> thread_count;
  Maybe<u64> page_fault_count;
  String     name{heap_allocator()};
  String     command_line{heap_allocator()};
  bool       has_cpu_percentage{false};
  bool       was_rendered{false};
  bool       is_search_visible{true};
};

struct LiveProcessCpuRow
{
  explicit LiveProcessCpuRow(Allocator allocator) : history(allocator) {}

  i64                 pid{0};
  u64                 start_token{0};
  RollingHistory<u64> history;
};

fn
set_cpu_percentage(tree_node               &node,
                   const LiveProcessCpuRow &row,
                   u64                      window_start_nanoseconds,
                   u64                      now_nanoseconds) wontthrow -> void
{
  if (row.history.timestamps.count() < 2) return;

  let const boundary = row.history.get_boundary(window_start_nanoseconds);
  let const baseline = row.history.interpolate(
      boundary, row.history.samples[boundary.before_index],
      row.history.samples[boundary.after_index]);

  if (!baseline.has_value()) return;

  let const current_milliseconds = row.history.get_newest();

  if (current_milliseconds < *baseline || now_nanoseconds <= boundary.timestamp)
  {
    return;
  }
  /* at this point: baseline is valid, current_milliseconds is not less than
     *baseline, and now_nanoseconds is after boundary.timestamp, so the divisor
     below is nonzero. */

  node.cpu_percentage_hundredths =
      static_cast<u64>(static_cast<u128>(current_milliseconds - *baseline) *
                       10000000000ULL / (now_nanoseconds - boundary.timestamp));
  node.has_cpu_percentage = true;
}

fn
update_cpu_history(ArrayList<tree_node>         &nodes,
                   ArrayList<LiveProcessCpuRow> &history,
                   u64                           now_nanoseconds,
                   u64                           window_nanoseconds) throws -> void
{
  let const window_start_nanoseconds =
      rolling_window_start(now_nanoseconds, window_nanoseconds);
  let const allocator = history.allocator();

  let const do_get_key = [](const auto &item) {
    return LiveProcessIdentity{item.pid, item.start_token};
  };

  let const do_get_value = [](const tree_node &node) -> const u64 & {
    return node.cpu_milliseconds;
  };

  let const do_is_reset = [](u64 before, u64 after) { return after < before; };

  let const do_make_row = [&](const tree_node &node) {
    LiveProcessCpuRow fresh{allocator};

    fresh.pid         = node.pid;
    fresh.start_token = node.start_token;

    return fresh;
  };

  let const do_updated = [&](tree_node &node, LiveProcessCpuRow &row) {
    set_cpu_percentage(node, row, window_start_nanoseconds, now_nanoseconds);
  };

  update_retained_rows(history, nodes, now_nanoseconds, window_nanoseconds,
                       allocator, do_get_key, do_get_value, do_is_reset,
                       do_make_row, do_updated);
}

struct evilps_render_options
{
  Maybe<evilps_sort_key>     sort_key{};
  report_sampling_mode       sampling{report_sampling_mode::Instant};
  usize                      line_width_limit{SIZE_MAX};
  bool                       should_clip_rows{false};
  bool                       should_color{false};
  evilps_parent_display_mode parent_mode{
      evilps_parent_display_mode::HideAncestors};
  usize      output_limit{SIZE_MAX};
  StringView search{};
};

fn
compare_nodes(const tree_node             &left,
              const tree_node             &right,
              const evilps_render_options &options) wontthrow -> bool
{
  if (options.sort_key.has_value()) {
    switch (*options.sort_key) {
    case evilps_sort_key::Cpu: {
      let const is_rolling = options.sampling == report_sampling_mode::Rolling;

      if (is_rolling && left.has_cpu_percentage != right.has_cpu_percentage) {
        return left.has_cpu_percentage;
      }

      let const left_cpu =
          is_rolling ? left.cpu_percentage_hundredths : left.cpu_milliseconds;
      let const right_cpu =
          is_rolling ? right.cpu_percentage_hundredths : right.cpu_milliseconds;

      if (left_cpu != right_cpu) return left_cpu > right_cpu;
      break;
    }
    case evilps_sort_key::Memory:
      if (left.resident_kib != right.resident_kib)
        return left.resident_kib > right.resident_kib;
      break;

    case evilps_sort_key::Pid:  return left.pid < right.pid;
    case evilps_sort_key::Name: break;
    }
  } else if (FLAG_EVILPS_NUMERIC_SORT.is_enabled()) {
    return left.pid < right.pid;
  }

  if (left.name.view() < right.name.view()) return true;

  if (right.name.view() < left.name.view()) return false;

  return left.pid < right.pid;
}

struct TreeNodeComparator
{
  const evilps_render_options *options;

  pure fn
  operator()(const tree_node &left, const tree_node &right) const wontthrow
      -> bool
  {
    return compare_nodes(left, right, *options);
  }
};

fn
sort_nodes(ArrayList<tree_node>         nodes,
           const evilps_render_options &options) throws
    -> SortedArrayList<tree_node, TreeNodeComparator>
{
  return steal(nodes).make_sorted(TreeNodeComparator{&options});
}

fn
append_cpu_value(String              &output,
                 const tree_node     &node,
                 Allocator            allocator,
                 report_sampling_mode sampling) throws -> void
{
  if (sampling == report_sampling_mode::Rolling) {
    if (!node.has_cpu_percentage) {
      output += "-";

      return;
    }

    output += String::from(node.cpu_percentage_hundredths / 100, allocator);
    output += ".";

    let const fraction =
        String::from(node.cpu_percentage_hundredths % 100, allocator);

    output.append_repeated('0', 2 - fraction.length());
    output += fraction.view();
    output += "%";

    return;
  }

  output += String::from(node.cpu_milliseconds / 1000, allocator);
  output += ".";

  let const milliseconds =
      String::from(node.cpu_milliseconds % 1000, allocator);

  output.append_repeated('0', 3 - milliseconds.length());
  output += milliseconds.view();
  output += "s";
}

fn
append_bounded_command(String    &output,
                       StringView command,
                       StringView separator,
                       usize      line_width_limit,
                       bool       should_color) throws -> void
{
  if (command.is_empty()) return;

  if (line_width_limit == 0 || line_width_limit == SIZE_MAX) {
    output += separator;
    append_report_text(output, command, colors::color::Dim, should_color);

    return;
  }

  let const line_start    = output.find_last_character('\n');
  let const current_line  = line_start.has_value()
                                ? output.view().substring(*line_start + 1)
                                : output.view();
  let const current_width = toiletline::get_display_width(current_line);

  if (current_width >= line_width_limit ||
      separator.length >= line_width_limit - current_width)
  {
    return;
  }

  let const available = line_width_limit - current_width - separator.length;

  output += separator;

  if (toiletline::get_display_width(command) <= available) {
    append_report_text(output, command, colors::color::Dim, should_color);

    return;
  }

  if (available <= 3) {
    usize     actual_cells = 0;
    let const kept_byte_count =
        toiletline::get_byte_offset_at_or_before_display_cell(
            command, available, actual_cells);

    append_report_text(output, command.substring_of_length(0, kept_byte_count),
                       colors::color::Dim, should_color);

    return;
  }

  usize     actual_cells = 0;
  let const kept_byte_count =
      toiletline::get_byte_offset_at_or_before_display_cell(
          command, available - 3, actual_cells);

  append_report_text(output, command.substring_of_length(0, kept_byte_count),
                     colors::color::Dim, should_color);
  append_report_text(output, "...", colors::color::Dim, should_color);
}

fn
append_label(String                      &output,
             const tree_node             &node,
             Allocator                    allocator,
             const evilps_render_options &options) throws -> void
{
  let const should_color = options.should_color;
  let const sort_key     = options.sort_key;
  let const is_detailed  = FLAG_EVILPS_ALL.is_enabled();

  append_report_text(
      output, node.name.view(),
      colors::ColorStyle{colors::color::BoldGreen, colors::color_variant::Soft},
      should_color);

  if (is_detailed || FLAG_EVILPS_PIDS.is_enabled()) {
    if (is_detailed)
      output += "  PID ";
    else
      output += '(';

    append_report_text(
        output, String::from(static_cast<u64>(node.pid), allocator).view(),
        colors::ColorStyle{colors::color::Cyan, colors::color_variant::Soft},
        should_color);
    if (!is_detailed) output += ')';
  }

  if (is_detailed || FLAG_EVILPS_OWNER.is_enabled()) {
    let const owner = utils::user_name_or_id(node.owner_id, allocator);

    if (is_detailed)
      output += "  USER ";
    else
      output += ',';

    append_report_text(
        output, owner.view(),
        colors::ColorStyle{colors::color::Yellow, colors::color_variant::Soft},
        should_color);
  }

  let const should_show_cpu =
      FLAG_EVILPS_ALL.is_enabled() || FLAG_EVILPS_CPU.is_enabled() ||
      (sort_key.has_value() && *sort_key == evilps_sort_key::Cpu);
  let const should_show_memory =
      FLAG_EVILPS_ALL.is_enabled() || FLAG_EVILPS_MEMORY.is_enabled() ||
      (sort_key.has_value() && *sort_key == evilps_sort_key::Memory);

  if (should_show_cpu || should_show_memory) {
    if (is_detailed)
      output += "  ";
    else
      output += " [";

    if (should_show_cpu) {
      append_report_text(output, "CPU",
                         colors::ColorStyle{colors::color::BoldCyan,
                                            colors::color_variant::Soft},
                         should_color);
      output += " ";
      append_cpu_value(output, node, allocator, options.sampling);
    }

    if (should_show_cpu && should_show_memory) {
      output += "  ";
    }

    if (should_show_memory) {
      append_report_text(output, "MEM",
                         colors::ColorStyle{colors::color::BoldCyan,
                                            colors::color_variant::Soft},
                         should_color);
      output += " ";
      output += format_human_size(node.resident_kib * 1024, allocator).view();
    }

    if (!is_detailed) output += ']';
  }

  if (is_detailed && node.thread_count.has_value()) {
    output += "  THR ";
    output += String::from(static_cast<u64>(*node.thread_count), allocator);
  }

  if (is_detailed && node.page_fault_count.has_value()) {
    output += "  FAULTS ";
    output += String::from(*node.page_fault_count, allocator);
  }

  if ((is_detailed || FLAG_EVILPS_ARGUMENTS.is_enabled()) &&
      !node.command_line.is_empty())
  {
    let separator = StringView{" "};

    if (is_detailed) separator = "  |  ";

    append_bounded_command(output, node.command_line.view(), separator,
                           options.line_width_limit, should_color);
  }

  if (options.should_clip_rows) {
    let const newline_position = output.find_last_character('\n');
    let const row_position =
        newline_position.has_value() ? *newline_position + 1 : 0;
    let const row                 = output.view().substring(row_position);
    let const column_count        = options.line_width_limit;
    usize     actual_column_count = 0;
    let const kept_byte_count =
        toiletline::get_byte_offset_at_or_before_display_cell(
            row, column_count, actual_column_count);

    if (kept_byte_count < row.length) {
      output.truncate(row_position + kept_byte_count);
      if (should_color) output += colors::color_to_sv(colors::color::Reset);
    }
  }

  output += "\n";
}

fn
render_process_relatives(String                      &output,
                         ArrayList<tree_node>        &nodes,
                         usize                        parent_position,
                         const String                &prefix,
                         usize                        depth,
                         Allocator                    allocator,
                         usize                       &rendered_count,
                         const evilps_render_options &options) throws
    -> void
{
  let const should_color = options.should_color;
  let const output_limit = options.output_limit;

  if (depth > MAXIMUM_TREE_DEPTH || rendered_count >= output_limit) {
    return;
  }

  /* memory: relative_positions and relative_prefix are allocated in allocator.
             each active call holds one prefix, and the call depth stops at
             MAXIMUM_TREE_DEPTH.
     time:   each call scans nodes up to twice, and each rendered node makes
             one call, so the total is O(n^2) for n nodes. */
  ArrayList<usize> relative_positions{allocator};
  let const        parent_pid        = nodes[parent_position].pid;
  let const        ancestor_pid      = nodes[parent_position].parent_pid;
  let              ancestor_position = Maybe<usize>{None};

  if (options.parent_mode == evilps_parent_display_mode::FollowAncestors &&
      ancestor_pid != parent_pid)
  {
    for (usize position = 0; position < nodes.count(); position++) {
      if (nodes[position].pid != ancestor_pid ||
          !nodes[position].is_search_visible || nodes[position].was_rendered)
      {
        continue;
      }

      relative_positions.push(position);
      ancestor_position = position;
      break;
    }
  }

  for (usize position = 0; position < nodes.count(); position++) {
    if (nodes[position].parent_pid != parent_pid) continue;

    if (!nodes[position].is_search_visible) continue;

    if (nodes[position].pid == parent_pid) continue;

    if (ancestor_position.has_value() && position == *ancestor_position) {
      continue;
    }

    if (nodes[position].was_rendered) continue;

    relative_positions.push(position);
  }

  for (usize index = 0; index < relative_positions.count(); index++) {
    if (rendered_count >= output_limit) break;

    let const position = relative_positions[index];

    if (nodes[position].was_rendered) continue;

    let const is_last   = index + 1 == relative_positions.count();
    let const connector = get_tree_connector(is_last);

    nodes[position].was_rendered = true;

    append_report_text(
        output, prefix.view(),
        colors::ColorStyle{colors::color::Cyan, colors::color_variant::Soft},
        should_color);
    append_report_text(
        output, connector.branch,
        colors::ColorStyle{colors::color::Cyan, colors::color_variant::Soft},
        should_color);
    append_label(output, nodes[position], allocator, options);
    rendered_count++;

    let relative_prefix = prefix.clone_to(allocator);

    relative_prefix += connector.continuation;
    render_process_relatives(output, nodes, position, relative_prefix,
                             depth + 1, allocator, rendered_count, options);
  }
}

fn
read_process_nodes(Allocator            allocator,
                   evilps_resource_mode resource_mode,
                   bool                 should_escape_text) throws
    -> ArrayList<tree_node>
{
  /* memory: name and command_line are copied into allocator for each process.
             the returned list owns the copies.
     time:   one os::enumerate_processes() call, which loads the process table,
             then O(p) copies for p processes. */
  let const processes = os::enumerate_processes(
      resource_mode == evilps_resource_mode::ResourceStats
          ? os::process_detail::ResourceStats
          : os::process_detail::Basic);
  ArrayList<tree_node> nodes{allocator};

  for (let const &process : processes) {
    tree_node node{};

    node.pid              = process.pid;
    node.parent_pid       = process.parent_pid;
    node.cpu_milliseconds = process.cpu_milliseconds;
    node.resident_kib     = process.resident_kib;
    node.start_token      = process.start_token;
    node.owner_id         = process.owner_id;
    node.thread_count     = process.thread_count;
    node.page_fault_count = process.page_fault_count;

    if (should_escape_text) {
      node.name = escape_terminal_text(allocator, process.name.view());
      node.command_line =
          escape_terminal_text(allocator, process.command_line.view());
    } else {
      node.name         = process.name.clone_to(allocator);
      node.command_line = process.command_line.clone_to(allocator);
    }
    nodes.push(steal(node));
  }

  return nodes;
}

fn
mark_search_visibility(ArrayList<tree_node> &nodes,
                       StringView            search) throws -> void
{
  /* memory: none. the match and ancestor flags are set in place on nodes.
     time:   one substring match per node. each visible node walks its
             ancestor chain, and each step scans all n nodes, so the worst
             case is O(n^3) for n nodes. */
  if (search.is_empty()) return;

  let const parsed_pid =
      utils::parse_integer_in_base(search, nullptr, int_base::decimal);
  let const is_exact_pid = !parsed_pid.is_error() && parsed_pid.value() > 0;

  for (let &node : nodes) {
    node.is_search_visible =
        is_exact_pid
            ? static_cast<u64>(node.pid) == static_cast<u64>(parsed_pid.value())
            : node.name.view().find_substring(search).has_value() ||
                  node.command_line.view().find_substring(search).has_value();
  }

  for (usize index = 0; index < nodes.count(); index++) {
    if (!nodes[index].is_search_visible) continue;

    let parent_pid = nodes[index].parent_pid;

    while (parent_pid > 0) {
      bool did_find_parent = false;

      for (let &candidate : nodes) {
        if (candidate.pid != parent_pid) continue;

        /* a visible ancestor ends the walk, so a parent_pid cycle cannot loop
           forever. */
        if (candidate.is_search_visible) break;

        candidate.is_search_visible = true;
        parent_pid                  = candidate.parent_pid;
        did_find_parent             = true;
        break;
      }

      if (!did_find_parent) break;
    }
  }
}

fn
render_process_snapshot(const ExecContext               &ec,
                        EvalContext                     &cxt,
                        Allocator                        allocator,
                        String                          &output,
                        ArrayList<tree_node>            &unordered_nodes,
                        const ArrayList<String>         &operands,
                        const ArrayList<SourceLocation> &operand_locations,
                        const evilps_render_options     &options) throws
    -> i32
{
  if (unordered_nodes.is_empty()) {
    report_soft_koshkit_error(ec, cxt, "The process listing is unavailable",
                              "This platform exposes no process table");

    return 1;
  }

  let const sort_key     = options.sort_key;
  let const search       = options.search;
  let const output_limit = options.output_limit;

  let hide_options = options;

  hide_options.parent_mode = evilps_parent_display_mode::HideAncestors;

  let follow_options = options;

  follow_options.parent_mode = evilps_parent_display_mode::FollowAncestors;

  let nodes = sort_nodes(steal(unordered_nodes), options);

  defer { unordered_nodes = steal(nodes).into_array_list(); };

  for (let &node : nodes) {
    node.was_rendered      = false;
    node.is_search_visible = true;
  }

  mark_search_visibility(nodes, search);

  i64 root_pid = 1;

  if (!operands.is_empty()) {
    let const parsed = utils::parse_integer_in_base(operands[0].view(), nullptr,
                                                    int_base::decimal);

    if (parsed.is_error()) {
      report_soft_koshkit_error(ec, cxt, operand_locations[0],
                                "Invalid process id '" + operands[0] + "'",
                                "Provide a decimal process id");

      return 1;
    }

    root_pid = static_cast<i64>(parsed.value());
  }

  usize root_position = nodes.count();

  for (usize position = 0; position < nodes.count(); position++) {
    if (nodes[position].pid != root_pid) continue;

    root_position = position;
    break;
  }

  usize     rendered_count   = 0;
  let const root_indentation = StringView{};

  if (root_position < nodes.count() &&
      (!sort_key.has_value() || !operands.is_empty()) &&
      (search.is_empty() || nodes[root_position].is_search_visible))
  {
    nodes[root_position].was_rendered = true;
    output += root_indentation;
    append_label(output, nodes[root_position], allocator, hide_options);
    rendered_count++;
    render_process_relatives(output, nodes, root_position,
                             String{allocator, root_indentation}, 0, allocator,
                             rendered_count, hide_options);

    return 0;
  }

  /* the root exists, so the search hides its whole tree. */
  if (!operands.is_empty() && root_position < nodes.count()) {
    return 0;
  }

  if (!operands.is_empty()) {
    report_soft_koshkit_error(ec, cxt, operand_locations[0],
                              "No process has the id " + operands[0],
                              "List the current identifiers with ps");

    return 1;
  }

  /* at this point: operands is empty, nodes is in the order from sort_nodes(),
     and no node has its was_rendered flag set. */
  for (usize position = 0; position < nodes.count(); position++) {
    if (rendered_count >= output_limit) break;

    if (nodes[position].was_rendered) continue;
    if (!nodes[position].is_search_visible) continue;

    if (sort_key.has_value()) {
      nodes[position].was_rendered = true;
      output += root_indentation;
      append_label(output, nodes[position], allocator, follow_options);
      rendered_count++;
      render_process_relatives(output, nodes, position,
                               String{allocator, root_indentation}, 0,
                               allocator, rendered_count, follow_options);
      continue;
    }

    bool has_visible_parent = false;

    for (let const &candidate : nodes) {
      if (candidate.pid != nodes[position].parent_pid) continue;

      if (candidate.pid == nodes[position].pid || !candidate.is_search_visible)
      {
        continue;
      }

      has_visible_parent = true;
      break;
    }

    if (has_visible_parent) continue;

    nodes[position].was_rendered = true;
    output += root_indentation;
    append_label(output, nodes[position], allocator, hide_options);
    rendered_count++;
    render_process_relatives(output, nodes, position,
                             String{allocator, root_indentation}, 0, allocator,
                             rendered_count, hide_options);
  }

  return 0;
}

struct EvilPSLiveState
{
  String                 input;
  String                 search;
  Maybe<evilps_sort_key> sort_key;
  bool                   should_sample_cpu;
  evilps_resource_mode   resource_mode;

  EvilPSLiveState(Allocator              allocator,
                  Maybe<evilps_sort_key> initial_sort_key,
                  bool                   should_sample_cpu_initially,
                  evilps_resource_mode   initial_resource_mode)
      : input(allocator), search(allocator), sort_key(initial_sort_key),
        should_sample_cpu(should_sample_cpu_initially),
        resource_mode(initial_resource_mode)
  {}

  fn
  handle_key(live_view_key key) throws -> live_view_key_action;
};

fn
EvilPSLiveState::handle_key(live_view_key key) throws
    -> live_view_key_action
{
  let const is_editing = !input.is_empty() && input[0] == '/';

  if (key.special == live_view_special_key::Escape) {
    if (!is_editing && search.is_empty()) {
      return live_view_key_action::Consumed;
    }

    input.clear();
    search.clear();

    return live_view_key_action::RedrawFromTop;
  }

  if (key.special != live_view_special_key::None) {
    return live_view_key_action::Unhandled;
  }

  let const byte = key.character;

  if (is_editing) {
    if (byte == 127 || byte == 8) {
      input.truncate(input.length() - 1);
      if (input.is_empty()) {
        search.clear();

        return live_view_key_action::RedrawFromTop;
      }
    } else if (byte == '\n' || byte == '\r') {
      search = String{search.allocator(), input.view().substring(1)};
      input.clear();

      return live_view_key_action::RedrawFromTop;
    } else if (static_cast<unsigned char>(byte) >= 32) {
      input += byte;
    } else {
      return live_view_key_action::Consumed;
    }

    return live_view_key_action::Redraw;
  }

  switch (byte) {
  case 'q':
  case 'Q': return live_view_key_action::Quit;
  case 's':
  case 'S':
    if (!sort_key.has_value()) {
      sort_key = evilps_sort_key::Name;
    } else {
      switch (*sort_key) {
      case evilps_sort_key::Name: sort_key = evilps_sort_key::Pid; break;

      case evilps_sort_key::Pid: sort_key = evilps_sort_key::Cpu; break;

      case evilps_sort_key::Cpu: sort_key = evilps_sort_key::Memory; break;

      case evilps_sort_key::Memory: sort_key = None; break;
      }
    }

    if (sort_key.has_value() && *sort_key == evilps_sort_key::Cpu) {
      should_sample_cpu = true;
      resource_mode     = evilps_resource_mode::ResourceStats;
    }

    if (sort_key.has_value() && *sort_key == evilps_sort_key::Memory) {
      resource_mode = evilps_resource_mode::ResourceStats;
    }

    return live_view_key_action::RedrawFromTop;
  case '/':
    input.clear();
    input += '/';
    search.clear();

    return live_view_key_action::RedrawFromTop;
  default: return live_view_key_action::Unhandled;
  }
}

} /* namespace */

fn
EvilPS::execute(const ExecContext               &ec,
                EvalContext                     &cxt,
                const ArrayList<String>         &args,
                const ArrayList<SourceLocation> &arg_locations) const throws -> i32
{
  let[operands, operand_locations, was_version_requested] = parse_util_operands(
      FLAG_LIST, args, cxt.scratch_allocator(), &arg_locations,
      KOSHKIT_PARSE_OPTIONS, ec.is_multicall);

  defer { reset_flags(FLAG_LIST); };

  KOSHKIT_SHOW_HELP_AND_RETURN(ec, args);
  KOSHKIT_SHOW_VERSION_AND_RETURN(was_version_requested);

  let const allocator    = cxt.scratch_allocator();
  usize     output_limit = SIZE_MAX;

  if (!operands.is_empty() && operands[0].length() > 1 && operands[0][0] == '-')
  {
    let const parsed = utils::parse_integer_in_base(
        operands[0].view().substring(1), nullptr, int_base::decimal);

    if (parsed.is_error() || parsed.value() <= 0 ||
        static_cast<u64>(parsed.value()) > SIZE_MAX)
    {
      KOSHKIT_REPORT_ERROR_AT(operand_locations[0], "Invalid process limit",
                              "The limit must be a positive integer");

      return 1;
    }

    output_limit = static_cast<usize>(parsed.value());
    operands.remove(0);
    operand_locations.remove(0);
  }

  if (operands.count() > 1) {
    KOSHKIT_REPORT_ERROR_AT(operand_locations[1], "Too many operands",
                            "Specify at most one process id");

    return 1;
  }

  Maybe<evilps_sort_key> sort_key{};

  if (FLAG_EVILPS_SORT.is_set()) {
    sort_key = resolve_sort_key(FLAG_EVILPS_SORT.value());
    if (!sort_key.has_value()) {
      KOSHKIT_REPORT_ERROR_AT(FLAG_EVILPS_SORT.value_location(),
                              "Invalid sort key",
                              "Use name, pid, cpu, or memory");

      return 1;
    }
  }

  bool should_sample_cpu =
      FLAG_EVILPS_ALL.is_enabled() || FLAG_EVILPS_CPU.is_enabled() ||
      (sort_key.has_value() && *sort_key == evilps_sort_key::Cpu);
  let const should_collect_resources =
      should_sample_cpu || FLAG_EVILPS_MEMORY.is_enabled() ||
      (sort_key.has_value() && *sort_key == evilps_sort_key::Memory);
  evilps_resource_mode resource_mode = should_collect_resources
                                           ? evilps_resource_mode::ResourceStats
                                           : evilps_resource_mode::Basic;
  let const            should_color  = koshkit_should_color();
  let const            should_escape_text =
      os::is_fd_a_tty(ec.out_fd.value_or(KOSH_STDOUT));

  let const report_options = LiveReportOptions::parse(
      ec, cxt, FLAG_EVILPS_LIVE, FLAG_EVILPS_CUMULATIVE, allocator);

  if (!report_options.has_value()) return 1;

  /* at this point: operands holds at most one operand, sort_key is None or a
     valid key, and report_options holds the parsed window. */

  let const window_nanoseconds = report_options->get_window_nanoseconds();
  let       line_width_limit   = SIZE_MAX;

  if (!FLAG_EVILPS_WIDE.is_enabled()) {
    if (let const dimensions =
            os::get_terminal_dimensions(ec.out_fd.value_or(KOSH_STDOUT));
        dimensions.has_value() && dimensions->columns > 8)
    {
      line_width_limit = dimensions->columns;
    }
  }

  if (report_options->is_live) {
    let const live_allocator = heap_allocator();
    let       history        = ArrayList<LiveProcessCpuRow>{live_allocator};
    let       nodes =
        read_process_nodes(live_allocator, resource_mode, should_escape_text);
    let const started_at_nanoseconds = os::monotonic_nanos();

    if (should_sample_cpu)
      update_cpu_history(nodes, history, started_at_nanoseconds,
                         window_nanoseconds);

    let state = EvilPSLiveState{live_allocator, sort_key, should_sample_cpu,
                                resource_mode};

    let const do_sample = [&](u64 now, Allocator) -> Maybe<i32> {
      nodes = read_process_nodes(live_allocator, state.resource_mode,
                                 should_escape_text);
      if (state.should_sample_cpu)
        update_cpu_history(nodes, history, now, window_nanoseconds);

      return None;
    };

    let const do_key = [&](live_view_key key) -> live_view_key_action {
      return state.handle_key(key);
    };

    let const do_render = [&](String                     &frame,
                              const live_view_dimensions &dimensions,
                              Allocator frame_allocator) -> Maybe<i32> {
      evilps_render_options render_options{};

      render_options.sort_key         = state.sort_key;
      render_options.sampling         = report_sampling_mode::Rolling;
      render_options.line_width_limit = line_width_limit;
      render_options.should_color     = should_color;
      render_options.output_limit     = output_limit;
      render_options.search           = state.search.view();
      if (!FLAG_EVILPS_WIDE.is_enabled() && dimensions.is_terminal &&
          dimensions.columns != 0)
      {
        render_options.line_width_limit = dimensions.columns;
        render_options.should_clip_rows = true;
      }

      let const should_style = dimensions.is_terminal && should_color;
      let       sort_name    = StringView{"tree"};

      if (state.sort_key.has_value()) {
        sort_name = SORT_NAMES[static_cast<usize>(*state.sort_key)];
      }

      append_report_text(frame, "SORT", colors::color::BoldCyan, should_style);
      frame += ' ';
      append_report_text(frame, sort_name, colors::color::BoldWhite,
                         should_style);

      if (!state.search.is_empty() || !state.input.is_empty()) {
        frame += " | ";
        append_report_text(frame, "SEARCH", colors::color::BoldYellow,
                           should_style);
        frame += ' ';

        if (!state.input.is_empty()) {
          append_report_text(frame, state.input.view(), colors::color::Yellow,
                             should_style);
        } else {
          frame += '/';
          append_report_text(frame, state.search.view(), colors::color::Yellow,
                             should_style);
        }
      }

      frame += "\n";

      let const status =
          render_process_snapshot(ec, cxt, frame_allocator, frame, nodes,
                                  operands, operand_locations, render_options);

      if (status != 0) return status;

      return None;
    };

    let options = report_options->make_view_options("evilps", should_color,
                                                    started_at_nanoseconds);

    options.extra_key_hints                       = "s sort|/ find";
    options.pinned_row_count                      = 1;
    options.should_render_first_frame_immediately = true;

    return run_live_view(ec, options, do_sample, do_render, do_key);
  }

  let nodes = read_process_nodes(allocator, resource_mode, should_escape_text);
  report_sampling_mode sampling = report_sampling_mode::Instant;

  if (report_options->is_cumulative) {
    let       history            = ArrayList<LiveProcessCpuRow>{allocator};
    let const before_nanoseconds = os::monotonic_nanos();

    if (should_sample_cpu)
      update_cpu_history(nodes, history, before_nanoseconds,
                         window_nanoseconds);
    os::sleep_for_seconds(report_options->window_seconds);
    if (take_interrupt_request()) return 130;
    nodes = read_process_nodes(allocator, resource_mode, should_escape_text);

    let const after_nanoseconds = os::monotonic_nanos();

    if (should_sample_cpu)
      update_cpu_history(nodes, history, after_nanoseconds, window_nanoseconds);
    sampling = report_sampling_mode::Rolling;
  }

  evilps_render_options render_options{};

  render_options.sort_key         = sort_key;
  render_options.sampling         = sampling;
  render_options.line_width_limit = line_width_limit;
  render_options.should_color     = should_color;
  render_options.output_limit     = output_limit;

  let       output = String{allocator};
  let const status =
      render_process_snapshot(ec, cxt, allocator, output, nodes, operands,
                              operand_locations, render_options);

  if (status == 0) ec.print_to_stdout(output);

  return status;
}

} /* namespace koshka::koshkit */
