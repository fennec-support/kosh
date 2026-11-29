/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the diff utility in koshkit. It computes bounded-memory
 * line edit scripts and renders normal or unified file differences without a
 * host diff executable.
 */

#include "../CLI.hpp"
#include "../CLIColors.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../util/Utils.hpp"

KOSHKIT_UTIL_DECL("[-quwa] [--color[=when]] [-L label] file1 file2",
                  "The diff utility can compare two files line by line.");

FLAG(DIFF_BRIEF, Bool, 'q', "brief", "Report only whether the files differ.");
FLAG(DIFF_UNIFIED, Bool, 'u', "unified", "Write unified differences.");
FLAG(DIFF_IGNORE_SPACE,
     Bool,
     'w',
     "ignore-all-space",
     "Ignore whitespace differences.");
FLAG(DIFF_TEXT, Bool, 'a', "text", "Treat every file as text.");
FLAG(DIFF_LABEL, ManyStrings, 'L', "label", "Use this file label.");
FLAG_OPTIONAL(DIFF_COLOR,
              '\0',
              "color",
              "Color the differences. The default is auto.",
              koshka::koshkit::is_koshkit_color_when,
              "auto|always|never");

REGISTER_KOSHKIT_UTIL_FLAGS(Diff);

namespace koshka::koshkit {

enum class diff_edit : u8
{
  Equal,
  Delete,
  Insert,
};

enum class diff_whitespace_mode : u8
{
  Preserve,
  Ignore,
};

struct diff_edit_result
{
  ArrayList<diff_edit> edits;
  bool                 was_interrupted;
};

struct DiffLines
{
  StringView     contents;
  ArrayList<u32> end_positions;

  pure fn
  count() const wontthrow -> usize
  {
    return end_positions.count();
  }

  pure fn
  get(usize index) const wontthrow -> StringView
  {
    let const start = index == 0 ? 0 : end_positions[index - 1];
    let const end   = end_positions[index];

    return contents.substring_of_length(start, end - start);
  }
};

static fn
split_diff_lines(StringView contents, Allocator allocator) throws
    -> DiffLines
{
  if (contents.length > UINT32_MAX) throw std::bad_alloc{};

  let   end_positions = ArrayList<u32>{allocator};
  usize scan_position = 0;

  while (scan_position < contents.length) {
    if (os::INTERRUPT_REQUESTED) break;

    let const newline = contents.substring(scan_position).find_character('\n');

    if (!newline.has_value()) break;

    scan_position += *newline + 1;
    end_positions.push(static_cast<u32>(scan_position));
  }

  if (!contents.is_empty() && contents[contents.length - 1] != '\n') {
    end_positions.push(static_cast<u32>(contents.length));
  }

  return {contents, steal(end_positions)};
}

static fn
diff_lines_equal(StringView           left,
                 StringView           right,
                 diff_whitespace_mode whitespace_mode) wontthrow -> bool
{
  if (whitespace_mode == diff_whitespace_mode::Preserve) return left == right;

  usize left_position  = 0;
  usize right_position = 0;

  loop {
    while (left_position < left.length &&
           is_ascii_whitespace(left[left_position]))
    {
      left_position++;
    }

    while (right_position < right.length &&
           is_ascii_whitespace(right[right_position]))
    {
      right_position++;
    }

    if (left_position == left.length || right_position == right.length) {
      return left_position == left.length && right_position == right.length;
    }

    if (left[left_position] != right[right_position]) return false;

    left_position++;
    right_position++;
  }
}

static fn
append_replacement_edits(ArrayList<diff_edit> &edits,
                         usize                 equal_prefix_count,
                         usize                 left_middle_count,
                         usize                 right_middle_count) throws -> bool
{
  for (usize index = 0; index < equal_prefix_count; index++) {
    if (os::INTERRUPT_REQUESTED) return false;
    edits.push(diff_edit::Equal);
  }

  for (usize index = 0; index < left_middle_count; index++) {
    if (os::INTERRUPT_REQUESTED) return false;
    edits.push(diff_edit::Delete);
  }

  for (usize index = 0; index < right_middle_count; index++) {
    if (os::INTERRUPT_REQUESTED) return false;
    edits.push(diff_edit::Insert);
  }

  return true;
}

/* memory: trace holds at most MAXIMUM_TRACE_ELEMENT_COUNT u32 values, and
           edits holds at most left_lines.count() + right_lines.count()
           entries, both in allocator.
   time:   O((n + m) * d) for n = left_middle_count, m = right_middle_count,
           and edit distance d. */
static fn
make_diff_edits(const DiffLines     &left_lines,
                const DiffLines     &right_lines,
                Allocator            allocator,
                diff_whitespace_mode whitespace_mode) throws
    -> diff_edit_result
{
  let   edits              = ArrayList<diff_edit>{allocator};
  usize equal_prefix_count = 0;

  while (equal_prefix_count < left_lines.count() &&
         equal_prefix_count < right_lines.count() &&
         diff_lines_equal(left_lines.get(equal_prefix_count),
                          right_lines.get(equal_prefix_count), whitespace_mode))
  {
    if (os::INTERRUPT_REQUESTED) return {steal(edits), true};
    equal_prefix_count++;
  }

  let const left_middle_count  = left_lines.count() - equal_prefix_count;
  let const right_middle_count = right_lines.count() - equal_prefix_count;

  if (left_middle_count == 0 || right_middle_count == 0) {
    if (!append_replacement_edits(edits, equal_prefix_count, left_middle_count,
                                  right_middle_count))
      return {steal(edits), true};

    return {steal(edits), false};
  }

  /* at this point: both middle ranges hold at least one line. */
  constexpr usize MAXIMUM_TRACE_ELEMENT_COUNT = 262144;
  let             trace                       = ArrayList<u32>{allocator};
  let const       maximum_distance = left_middle_count + right_middle_count;
  usize           found_distance   = maximum_distance + 1;

  /* e.g. left middle = [x, y], right middle = [y]. trace is [0] after distance
     0 and [0, 0, 2] after distance 1, so found_distance is 1. the backtrack
     from (left 2, right 1) pushes Equal then Delete, and the final reversal
     gives [Delete, Equal]. */
  for (usize distance = 0; distance <= maximum_distance; distance++) {
    if (os::INTERRUPT_REQUESTED) return {steal(edits), true};
    if (trace.count() > MAXIMUM_TRACE_ELEMENT_COUNT - (distance + 1)) {
      if (!append_replacement_edits(edits, equal_prefix_count,
                                    left_middle_count, right_middle_count))
        return {steal(edits), true};

      return {steal(edits), false};
    }

    let const signed_distance = static_cast<i64>(distance);
    let const previous_row = distance == 0 ? 0 : (distance - 1) * distance / 2;

    for (usize step = 0; step <= distance; step++) {
      let const diagonal      = -signed_distance + static_cast<i64>(step) * 2;
      usize     left_position = 0;

      if (distance != 0) {
        if (step == 0)
          left_position = trace[previous_row];
        else if (step == distance)
          left_position =
              static_cast<usize>(trace[previous_row + step - 1]) + 1;
        else
          left_position =
              trace[previous_row + step - 1] < trace[previous_row + step]
                  ? trace[previous_row + step]
                  : static_cast<usize>(trace[previous_row + step - 1]) + 1;
      }

      let const right_signed = static_cast<i64>(left_position) - diagonal;

      ASSERT(right_signed >= 0);

      usize right_position = static_cast<usize>(right_signed);

      while (
          left_position < left_middle_count &&
          right_position < right_middle_count &&
          diff_lines_equal(left_lines.get(equal_prefix_count + left_position),
                           right_lines.get(equal_prefix_count + right_position),
                           whitespace_mode))
      {
        if (os::INTERRUPT_REQUESTED) return {steal(edits), true};
        left_position++;
        right_position++;
      }

      ASSERT(left_position <= UINT32_MAX);
      trace.push(static_cast<u32>(left_position));
      if (left_position == left_middle_count &&
          right_position == right_middle_count)
      {
        found_distance = distance;
        break;
      }
    }

    if (found_distance != maximum_distance + 1) break;
  }

  ASSERT(found_distance <= maximum_distance);

  usize left_position  = left_middle_count;
  usize right_position = right_middle_count;

  for (usize distance = found_distance; distance > 0; distance--) {
    if (os::INTERRUPT_REQUESTED) return {steal(edits), true};

    let const diagonal =
        static_cast<i64>(left_position) - static_cast<i64>(right_position);
    let const signed_distance = static_cast<i64>(distance);

    ASSERT(diagonal >= -signed_distance && diagonal <= signed_distance);

    let const step = static_cast<usize>((diagonal + signed_distance) / 2);
    let const previous_row = (distance - 1) * distance / 2;
    let const is_insertion =
        step == 0 || (step < distance && trace[previous_row + step - 1] <
                                             trace[previous_row + step]);
    let const previous_diagonal = diagonal + (is_insertion ? 1 : -1);
    let const previous_step =
        static_cast<usize>((previous_diagonal + signed_distance - 1) / 2);
    let const previous_left =
        static_cast<usize>(trace[previous_row + previous_step]);
    let const previous_right_signed =
        static_cast<i64>(previous_left) - previous_diagonal;

    ASSERT(previous_right_signed >= 0);

    let const previous_right = static_cast<usize>(previous_right_signed);

    while (left_position > previous_left && right_position > previous_right) {
      if (os::INTERRUPT_REQUESTED) return {steal(edits), true};
      edits.push(diff_edit::Equal);
      left_position--;
      right_position--;
    }

    if (is_insertion) {
      edits.push(diff_edit::Insert);
      right_position--;
    } else {
      edits.push(diff_edit::Delete);
      left_position--;
    }
  }

  while (left_position > 0 && right_position > 0) {
    if (os::INTERRUPT_REQUESTED) return {steal(edits), true};
    edits.push(diff_edit::Equal);
    left_position--;
    right_position--;
  }

  ASSERT(left_position == 0 && right_position == 0);

  for (usize index = 0; index < equal_prefix_count; index++) {
    if (os::INTERRUPT_REQUESTED) return {steal(edits), true};
    edits.push(diff_edit::Equal);
  }

  for (usize index = 0; index < edits.count() / 2; index++) {
    if (os::INTERRUPT_REQUESTED) return {steal(edits), true};

    let const opposite = edits.count() - index - 1;
    let const saved    = edits[index];

    edits[index]    = edits[opposite];
    edits[opposite] = saved;
  }

  return {steal(edits), false};
}

static fn
append_diff_number(String &output, usize value) throws -> void
{
  output += String::from(static_cast<u64>(value), output.allocator());
}

static fn
flush_diff_output(const ExecContext &ec, String &output) throws -> void
{
  constexpr usize OUTPUT_BUFFER_BYTE_COUNT = 64 * 1024;

  if (output.count() < OUTPUT_BUFFER_BYTE_COUNT) return;

  ec.print_to_stdout(output);
  output.clear();
}

struct diff_palette
{
  colors::ColorStyle removed;
  colors::ColorStyle added;
  colors::ColorStyle hunk;
  colors::ColorStyle header;
};

static fn
append_diff_line(const ExecContext &ec,
                 String            &output,
                 colors::ColorStyle style,
                 StringView         prefix,
                 StringView         line) throws -> void
{
  let const has_newline = !line.is_empty() && line[line.length - 1] == '\n';

  if (style.value == colors::color::None) {
    output += prefix;
    output += line;
  } else {
    output += colors::color_to_sv(style);
    output += prefix;
    output += has_newline ? line.substring_of_length(0, line.length - 1) : line;
    output += colors::color_to_sv(colors::color::Reset);
    if (has_newline) output += '\n';
  }

  if (!has_newline) {
    output += '\n';
    output += "\\ No newline at end of file\n";
  }

  flush_diff_output(ec, output);
}

static fn
append_normal_range(String &output,
                    usize   start,
                    usize   line_count) throws -> void
{
  append_diff_number(output, start + 1);
  if (line_count > 1) {
    output += ',';
    append_diff_number(output, start + line_count);
  }
}

static fn
append_normal_diff(const ExecContext          &ec,
                   String                     &output,
                   const DiffLines            &left_lines,
                   const DiffLines            &right_lines,
                   const ArrayList<diff_edit> &edits,
                   const diff_palette         &palette) throws -> bool
{
  usize edit_position  = 0;
  usize left_position  = 0;
  usize right_position = 0;

  while (edit_position < edits.count()) {
    if (os::INTERRUPT_REQUESTED) return false;

    while (edit_position < edits.count() &&
           edits[edit_position] == diff_edit::Equal)
    {
      edit_position++;
      left_position++;
      right_position++;
    }

    if (edit_position == edits.count()) break;

    let const block_start = edit_position;
    let const left_start  = left_position;
    let const right_start = right_position;

    while (edit_position < edits.count() &&
           edits[edit_position] != diff_edit::Equal)
    {
      if (edits[edit_position] == diff_edit::Delete)
        left_position++;
      else
        right_position++;
      edit_position++;
    }

    let const left_count  = left_position - left_start;
    let const right_count = right_position - right_start;

    output += colors::color_to_sv(palette.hunk);
    if (left_count == 0)
      append_diff_number(output, left_start);
    else
      append_normal_range(output, left_start, left_count);
    output += left_count == 0 ? 'a' : right_count == 0 ? 'd' : 'c';
    if (right_count == 0)
      append_diff_number(output, right_start);
    else
      append_normal_range(output, right_start, right_count);
    if (palette.hunk.value != colors::color::None)
      output += colors::color_to_sv(colors::color::Reset);
    output += '\n';
    flush_diff_output(ec, output);

    usize block_left = left_start;

    for (usize index = block_start; index < edit_position; index++) {
      if (os::INTERRUPT_REQUESTED) return false;
      if (edits[index] == diff_edit::Delete)
        append_diff_line(ec, output, palette.removed, "< ",
                         left_lines.get(block_left++));
    }

    if (left_count != 0 && right_count != 0) {
      output += "---\n";
    }

    usize block_right = right_start;

    for (usize index = block_start; index < edit_position; index++) {
      if (os::INTERRUPT_REQUESTED) return false;
      if (edits[index] == diff_edit::Insert)
        append_diff_line(ec, output, palette.added, "> ",
                         right_lines.get(block_right++));
    }
  }

  return true;
}

static fn
append_unified_range(String &output,
                     usize   start,
                     usize   line_count) throws -> void
{
  append_diff_number(output, line_count == 0 ? start : start + 1);
  if (line_count != 1) {
    output += ',';
    append_diff_number(output, line_count);
  }
}

static fn
make_diff_header_name(StringView        operand,
                      Maybe<StringView> label,
                      Allocator         allocator) throws -> String
{
  if (label.has_value()) return String{allocator, *label};

  let result = String{allocator, operand};

  if (operand != "-")
    if (let const modification_time = os::path_modification_time(operand)) {
      result += '\t';
      result += os::format_local_time("%Y-%m-%d %H:%M:%S", *modification_time);
    }

  return result;
}

static fn
advance_diff_position(diff_edit edit,
                      usize    &left_position,
                      usize    &right_position) wontthrow -> void
{
  if (edit != diff_edit::Insert) left_position++;
  if (edit != diff_edit::Delete) right_position++;
}

static fn
append_unified_diff(const ExecContext          &ec,
                    String                     &output,
                    StringView                  left_label,
                    StringView                  right_label,
                    const DiffLines            &left_lines,
                    const DiffLines            &right_lines,
                    const ArrayList<diff_edit> &edits,
                    const diff_palette         &palette) throws -> bool
{
  output += colors::color_to_sv(palette.header);
  output += "--- ";
  output += left_label;
  if (palette.header.value != colors::color::None)
    output += colors::color_to_sv(colors::color::Reset);
  output += '\n';
  output += colors::color_to_sv(palette.header);
  output += "+++ ";
  output += right_label;
  if (palette.header.value != colors::color::None)
    output += colors::color_to_sv(colors::color::Reset);
  output += '\n';
  flush_diff_output(ec, output);

  usize next_search    = 0;
  usize current_edit   = 0;
  usize left_position  = 0;
  usize right_position = 0;

  while (next_search < edits.count()) {
    if (os::INTERRUPT_REQUESTED) return false;

    while (next_search < edits.count() &&
           edits[next_search] == diff_edit::Equal)
    {
      next_search++;
    }

    if (next_search == edits.count()) break;

    let const first_change = next_search;
    usize     last_change  = first_change;

    for (usize index = first_change + 1; index < edits.count(); index++) {
      if (os::INTERRUPT_REQUESTED) return false;
      if (edits[index] == diff_edit::Equal) continue;
      if (index - last_change > 7) break;
      last_change = index;
    }

    let const hunk_start = first_change > 3 ? first_change - 3 : 0;
    let const hunk_end =
        last_change + 4 < edits.count() ? last_change + 4 : edits.count();

    while (current_edit < hunk_start) {
      advance_diff_position(edits[current_edit], left_position, right_position);
      current_edit++;
    }

    let const left_start  = left_position;
    let const right_start = right_position;
    usize     left_count  = 0;
    usize     right_count = 0;

    for (usize index = hunk_start; index < hunk_end; index++) {
      if (os::INTERRUPT_REQUESTED) return false;
      if (edits[index] != diff_edit::Insert) left_count++;
      if (edits[index] != diff_edit::Delete) right_count++;
    }

    output += colors::color_to_sv(palette.hunk);
    output += "@@ -";
    append_unified_range(output, left_start, left_count);
    output += " +";
    append_unified_range(output, right_start, right_count);
    output += " @@";
    if (palette.hunk.value != colors::color::None)
      output += colors::color_to_sv(colors::color::Reset);
    output += '\n';
    flush_diff_output(ec, output);

    while (current_edit < hunk_end) {
      if (os::INTERRUPT_REQUESTED) return false;
      switch (edits[current_edit]) {
      case diff_edit::Equal:
        append_diff_line(ec, output, {}, " ", left_lines.get(left_position));
        break;

      case diff_edit::Delete:
        append_diff_line(ec, output, palette.removed, "-",
                         left_lines.get(left_position));
        break;

      case diff_edit::Insert:
        append_diff_line(ec, output, palette.added, "+",
                         right_lines.get(right_position));
        break;
      }

      advance_diff_position(edits[current_edit], left_position, right_position);
      current_edit++;
    }

    next_search = hunk_end;
  }

  return true;
}

fn
Diff::execute(const ExecContext               &ec,
              EvalContext                     &cxt,
              const ArrayList<String>         &args,
              const ArrayList<SourceLocation> &arg_locations) const throws -> i32
{
  KOSHKIT_PARSE_OPERANDS_OR_HELP(args, arg_locations);

  if (operands.count() != 2 || FLAG_DIFF_LABEL.count() > 2) {
    return report_usage_error(ec, cxt, args[0].view());
  }

  if (operands[0] == "-" && operands[1] == "-") {
    return 0;
  }

  let const sources =
      source_list_from_operands(operands, cxt.scratch_allocator());
  let left_contents  = String{heap_allocator()};
  let right_contents = String{heap_allocator()};
  let reader         = SourceBatchReader{ec, sources, cxt.scratch_allocator()};
  let chunks = ArrayList<SourceBatchReader::chunk>{cxt.scratch_allocator()};
  i32 right_error_number = 0;

  let const do_report_read_error =
      [&](usize source_index, i32 error_number) throws -> void {
    os::set_last_system_error(error_number);
    KOSHKIT_REPORT_PATH_ERROR("read", operands[source_index]);
  };

  loop {
    let const read_result = reader.read_next(chunks);

    if (read_result == SourceBatchReader::ReadResult::Complete) break;
    if (read_result == SourceBatchReader::ReadResult::Interrupted) return 130;

    for (let const &chunk : chunks) {
      if (chunk.error_number != 0) {
        if (chunk.source_index == 0) {
          do_report_read_error(chunk.source_index, chunk.error_number);

          return 2;
        }

        right_error_number = chunk.error_number;
        continue;
      }

      let &contents = chunk.source_index == 0 ? left_contents : right_contents;

      contents.append(chunk.content);
    }
  }

  if (right_error_number != 0) {
    do_report_read_error(1, right_error_number);

    return 2;
  }

  if (left_contents.view() == right_contents.view()) return 0;

  let const left_name  = FLAG_DIFF_LABEL.count() >= 1 ? FLAG_DIFF_LABEL.get(0)
                                                      : operands[0].view();
  let const right_name = FLAG_DIFF_LABEL.count() == 2 ? FLAG_DIFF_LABEL.get(1)
                                                      : operands[1].view();
  let const do_report_brief = [&]() throws -> i32 {
    ec.print_to_stdout("Files " + String{cxt.scratch_allocator(), left_name} +
                       " and " + right_name + " differ\n");

    return 1;
  };

  if (FLAG_DIFF_BRIEF.is_enabled() && !FLAG_DIFF_IGNORE_SPACE.is_enabled()) {
    return do_report_brief();
  }

  if (!FLAG_DIFF_TEXT.is_enabled() &&
      (left_contents.view().find_character('\0').has_value() ||
       right_contents.view().find_character('\0').has_value()))
  {
    if (FLAG_DIFF_BRIEF.is_enabled()) return do_report_brief();

    ec.print_to_stdout("Binary files " +
                       String{cxt.scratch_allocator(), left_name} + " and " +
                       right_name + " differ\n");

    return 1;
  }

  let const left_lines =
      split_diff_lines(left_contents.view(), cxt.scratch_allocator());

  if (os::INTERRUPT_REQUESTED) return 130;

  let const right_lines =
      split_diff_lines(right_contents.view(), cxt.scratch_allocator());

  if (os::INTERRUPT_REQUESTED) return 130;

  if (FLAG_DIFF_BRIEF.is_enabled()) {
    if (left_lines.count() != right_lines.count()) return do_report_brief();

    for (usize index = 0; index < left_lines.count(); index++) {
      if (os::INTERRUPT_REQUESTED) return 130;
      if (!diff_lines_equal(left_lines.get(index), right_lines.get(index),
                            diff_whitespace_mode::Ignore))
        return do_report_brief();
    }

    return 0;
  }

  let const result = make_diff_edits(
      left_lines, right_lines, cxt.scratch_allocator(),
      FLAG_DIFF_IGNORE_SPACE.is_enabled() ? diff_whitespace_mode::Ignore
                                          : diff_whitespace_mode::Preserve);

  if (result.was_interrupted) return 130;

  bool has_difference = false;

  for (let const edit : result.edits) {
    if (os::INTERRUPT_REQUESTED) return 130;
    if (edit != diff_edit::Equal) {
      has_difference = true;
      break;
    }
  }

  if (!has_difference) return 0;

  /* at this point: left_lines and right_lines view left_contents and
     right_contents, which live until the function returns, and result.edits
     holds at least one Delete or Insert. */
  let output  = String{cxt.scratch_allocator()};
  let palette = diff_palette{};

  if (resolve_koshkit_color_flag(FLAG_DIFF_COLOR.is_enabled(),
                                 FLAG_DIFF_COLOR.has_value(),
                                 FLAG_DIFF_COLOR.value()))
  {
    palette = diff_palette{
        colors::ColorStyle{colors::color::Red,   colors::color_variant::Soft},
        colors::ColorStyle{colors::color::Green, colors::color_variant::Soft},
        colors::ColorStyle{colors::color::Cyan,  colors::color_variant::Soft},
        colors::color::Bold
    };
  }

  if (FLAG_DIFF_UNIFIED.is_enabled()) {
    let const left_name = make_diff_header_name(
        operands[0].view(),
        FLAG_DIFF_LABEL.count() >= 1 ? Maybe<StringView>{FLAG_DIFF_LABEL.get(0)}
                                     : None,
        cxt.scratch_allocator());
    let const right_name = make_diff_header_name(
        operands[1].view(),
        FLAG_DIFF_LABEL.count() == 2 ? Maybe<StringView>{FLAG_DIFF_LABEL.get(1)}
                                     : None,
        cxt.scratch_allocator());

    if (!append_unified_diff(ec, output, left_name, right_name, left_lines,
                             right_lines, result.edits, palette))
      return 130;
  } else {
    if (!append_normal_diff(ec, output, left_lines, right_lines, result.edits,
                            palette))
      return 130;
  }

  ec.print_to_stdout(output);

  return 1;
}

} /* namespace koshka::koshkit */
