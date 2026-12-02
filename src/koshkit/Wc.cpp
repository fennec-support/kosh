/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the wc utility. It streams each input, counts newlines,
 * whitespace-delimited words, UTF-8 characters, and bytes, aligns columns, and
 * computes totals.
 */

#include "../CLI.hpp"
#include "../CLIColors.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../util/Utils.hpp"

KOSHKIT_UTIL_DECL("[-lwcmL] [file ...]",
                  "Count the lines, words, characters, and bytes of each "
                  "file.");

FLAG(WC_LINES, Bool, 'l', "", "Print the newline count.");
FLAG(WC_WORDS, Bool, 'w', "", "Print the word count.");
FLAG(WC_BYTES, Bool, 'c', "", "Print the byte count.");
FLAG(WC_CHARACTERS, Bool, 'm', "", "Print the UTF-8 character count.");
FLAG(WC_LONGEST_LINE,
     Bool,
     'L',
     "max-line-length",
     "Print the character count of the longest line.");

REGISTER_KOSHKIT_UTIL_FLAGS(Wc);

namespace koshka::koshkit {

enum class wc_count_selection : u8
{
  None        = 0,
  Lines       = 1,
  Words       = 2,
  Bytes       = 4,
  Characters  = 8,
  LongestLine = 16,
};

constexpr fn
operator|(wc_count_selection left, wc_count_selection right) wontthrow
    -> wc_count_selection
{
  return static_cast<wc_count_selection>(static_cast<u8>(left) |
                                         static_cast<u8>(right));
}

constexpr fn
has_wc_count(wc_count_selection selection, wc_count_selection count) wontthrow
    -> bool
{
  return (static_cast<u8>(selection) & static_cast<u8>(count)) != 0;
}

struct word_byte_table
{
  u8 values[256];
};

/* in a UTF-8 locale, a lead byte starts a character as a printable byte does,
   and a continuation byte stays inside the character. */
static consteval fn
make_word_byte_table(bool is_utf8) -> word_byte_table
{
  word_byte_table table{};

  for (u32 byte = 0; byte < 256; byte++) {
    let const is_blank     = byte == ' ' || (byte >= '\t' && byte <= '\r');
    let const is_printable = byte > ' ' && byte < 0x7f;
    let const is_utf8_lead = is_utf8 && byte >= 0xc2 && byte <= 0xf4;

    table.values[byte] = is_printable || is_utf8_lead ? 1 : (is_blank ? 0 : 2);
  }

  return table;
}

inline constexpr word_byte_table BYTE_WORD_TABLE = make_word_byte_table(false);
inline constexpr word_byte_table UTF8_WORD_TABLE = make_word_byte_table(true);

struct WcCounts
{
  u64 line_count{0};
  u64 word_count{0};
  u64 character_count{0};
  u64 byte_count{0};
  u64 longest_line_character_count{0};

  fn
  add(const WcCounts &other) wontthrow -> void
  {
    if (other.longest_line_character_count > longest_line_character_count)
      longest_line_character_count = other.longest_line_character_count;

    line_count += other.line_count;
    word_count += other.word_count;
    character_count += other.character_count;
    byte_count += other.byte_count;
  }
};

struct wc_source_state
{
  WcCounts counts;
  i32      error_number{0};
  u64      line_character_count{0};
  bool     is_in_word{false};
};

static fn
count_newlines(StringView content) wontthrow -> u64
{
  u64   newline_count = 0;
  usize byte_position = 0;

  typedef char    byte_vector __attribute__((vector_size(16)));
  constexpr usize LANE_COUNT          = sizeof(byte_vector);
  constexpr usize MAXIMUM_ROUND_COUNT = 255;
  constexpr u64   PAIR_LOW_BYTES      = 0x00ff00ff00ff00ffULL;
  constexpr u64   PAIR_SUM_MULTIPLIER = 0x0001000100010001ULL;

  let const newlines = byte_vector{} + '\n';

  while (byte_position + LANE_COUNT <= content.length) {
    byte_vector lane_counts = {};

    /* each byte lane of lane_counts wraps modulo 256, so at most 255 rounds
       keep every lane count exact before the lane words are summed. */
    for (usize round_count = 0; round_count < MAXIMUM_ROUND_COUNT &&
                                byte_position + LANE_COUNT <= content.length;
         round_count++)
    {
      byte_vector bytes;

      __builtin_memcpy(&bytes, content.data + byte_position, sizeof(bytes));
      lane_counts -= static_cast<byte_vector>(bytes == newlines);
      byte_position += LANE_COUNT;
    }

    u64 lane_words[2];

    __builtin_memcpy(lane_words, &lane_counts, sizeof(lane_words));

    for (let const lane_word : lane_words) {
      let const pair_sums =
          (lane_word & PAIR_LOW_BYTES) + ((lane_word >> 8) & PAIR_LOW_BYTES);

      newline_count += (pair_sums * PAIR_SUM_MULTIPLIER) >> 48;
    }
  }

  for (; byte_position < content.length; byte_position++)
    newline_count += content[byte_position] == '\n';

  return newline_count;
}

static fn
count_words(wc_source_state       &state,
            StringView             content,
            const word_byte_table &table) wontthrow -> void
{
  u32 is_in_word = state.is_in_word ? 1 : 0;
  u64 word_count = 0;

  /* e.g. if the scan starts outside a word, entries [1, 2, 0, 1] give
     is_in_word [1, 1, 0, 1] and word_count [1, 1, 1, 2]. the final state
     carries into the next chunk. */
  for (usize byte_position = 0; byte_position < content.length; byte_position++)
  {
    let const entry = static_cast<u32>(
        table.values[static_cast<u8>(content.data[byte_position])]);
    let const does_start_word = entry & 1;

    word_count += does_start_word & (is_in_word ^ 1);
    is_in_word = (((is_in_word << 1) & entry) >> 1) | does_start_word;
  }

  state.counts.word_count += word_count;
  state.is_in_word = is_in_word != 0;
}

static fn
update_wc_source(wc_source_state       &state,
                 StringView             content,
                 wc_count_selection     selection,
                 const word_byte_table &word_table) wontthrow -> void
{
  if (has_wc_count(selection, wc_count_selection::Bytes))
    state.counts.byte_count += content.length;

  if (has_wc_count(selection, wc_count_selection::Characters)) {
    u64 character_count = 0;

    for (usize byte_position = 0; byte_position < content.length;
         byte_position++)
    {
      character_count +=
          (static_cast<u8>(content[byte_position]) & 0xC0) != 0x80;
    }

    state.counts.character_count += character_count;
  }

  if (has_wc_count(selection, wc_count_selection::Lines))
    state.counts.line_count += count_newlines(content);
  if (has_wc_count(selection, wc_count_selection::Words))
    count_words(state, content, word_table);

  if (has_wc_count(selection, wc_count_selection::LongestLine)) {
    for (usize byte_position = 0; byte_position < content.length;
         byte_position++)
    {
      let const byte = static_cast<u8>(content[byte_position]);

      if (byte == '\n') {
        state.line_character_count = 0;
        continue;
      }

      state.line_character_count += (byte & 0xC0) != 0x80;

      if (state.line_character_count >
          state.counts.longest_line_character_count)
      {
        state.counts.longest_line_character_count = state.line_character_count;
      }
    }
  }
}

static fn
decimal_digit_count(u64 value) wontthrow -> usize
{
  usize digit_count = 1;

  while (value >= 10) {
    value /= 10;
    digit_count++;
  }

  return digit_count;
}

/* every count shares one width: the digit count of the summed sizes when each
   readable input is a regular file, and 7 when any readable input is not. an
   unreadable input does not take part. */
static fn
get_wc_field_width(const ExecContext           &ec,
                   const ArrayList<StringView> &sources,
                   wc_count_selection           selection) wontthrow -> usize
{
  let const count_bits = static_cast<u8>(selection);

  if (sources.count() == 1 && (count_bits & (count_bits - 1)) == 0) {
    return 1;
  }

  u64 regular_byte_count = 0;
  let width              = usize{1};

  for (let const source : sources) {
    if (source == "-") {
      let const byte_count =
          os::regular_file_byte_count(ec.in_fd.value_or(KOSH_STDIN));

      if (byte_count.has_value())
        regular_byte_count += *byte_count;
      else
        width = 7;
    } else if (os::path_is_regular_file(source)) {
      regular_byte_count += os::path_file_size(source).value_or(0);
    } else if (os::path_exists(source)) {
      width = 7;
    }
  }

  let const digit_count = decimal_digit_count(regular_byte_count);

  return digit_count > width ? digit_count : width;
}

static fn
append_counts(String            &line,
              const WcCounts    &counts,
              StringView         name,
              usize              field_width,
              wc_count_selection selection) throws -> void
{
  bool has_field = false;

  let const do_emit_field = [&line, &has_field,
                             field_width](u64 value) throws -> void {
    if (has_field) line += ' ';

    let const digits = String::from(value, line.allocator());

    if (digits.count() < field_width)
      line.append_repeated(' ', field_width - digits.count());

    line += digits.view();
    has_field = true;
  };

  if (has_wc_count(selection, wc_count_selection::Lines))
    do_emit_field(counts.line_count);
  if (has_wc_count(selection, wc_count_selection::Words))
    do_emit_field(counts.word_count);
  if (has_wc_count(selection, wc_count_selection::Characters))
    do_emit_field(counts.character_count);
  if (has_wc_count(selection, wc_count_selection::Bytes))
    do_emit_field(counts.byte_count);
  if (has_wc_count(selection, wc_count_selection::LongestLine))
    do_emit_field(counts.longest_line_character_count);

  if (!name.is_empty()) {
    line += ' ';
    line += name;
  }

  line += '\n';
}

/* memory: scratch allocations for the source states, the read lists, the
           reader chunks, the rows, and the output text, all in the expansion
           scratch arena. they are freed when that arena is released.
   time:   O(sources) for the opens and size probes. O(total bytes) for the
           streamed counts, one pass per enabled count. a seekable regular
           file counted by bytes alone is sized, not read. */
fn
Wc::execute(const ExecContext               &ec,
            EvalContext                     &cxt,
            const ArrayList<String>         &args,
            const ArrayList<SourceLocation> &arg_locations) const throws
    -> i32
{
  KOSHKIT_PARSE_OPERANDS_OR_HELP(args, arg_locations);

  let const &word_table = cxt.get_glob_charset() == glob_charset::Utf8
                              ? UTF8_WORD_TABLE
                              : BYTE_WORD_TABLE;
  let const  requested_selection =
      (FLAG_WC_LINES.is_enabled() ? wc_count_selection::Lines
                                  : wc_count_selection::None) |
      (FLAG_WC_WORDS.is_enabled() ? wc_count_selection::Words
                                  : wc_count_selection::None) |
      (FLAG_WC_CHARACTERS.is_enabled() ? wc_count_selection::Characters
                                       : wc_count_selection::None) |
      (FLAG_WC_BYTES.is_enabled() ? wc_count_selection::Bytes
                                  : wc_count_selection::None) |
      (FLAG_WC_LONGEST_LINE.is_enabled() ? wc_count_selection::LongestLine
                                         : wc_count_selection::None);
  let const selection = requested_selection == wc_count_selection::None
                            ? wc_count_selection::Lines |
                                  wc_count_selection::Words |
                                  wc_count_selection::Bytes
                            : requested_selection;

  let const sources =
      source_list_from_operands(operands, cxt.scratch_allocator());
  let source_states = ArrayList<wc_source_state>{cxt.scratch_allocator()};

  source_states.reserve(sources.count());

  for (usize source_index = 0; source_index < sources.count(); source_index++)
    source_states.push({});

  let read_sources        = ArrayList<StringView>{cxt.scratch_allocator()};
  let read_source_indices = ArrayList<usize>{cxt.scratch_allocator()};

  if (selection == wc_count_selection::Bytes) {
    read_sources.reserve(sources.count());
    read_source_indices.reserve(sources.count());

    for (usize source_index = 0; source_index < sources.count(); source_index++)
    {
      if (os::INTERRUPT_REQUESTED) return 130;

      let const source = sources[source_index];

      if (source != "-" && os::path_is_regular_file(source)) {
        let const descriptor =
            os::open_file_descriptor(source, os::file_open_mode::Read);

        if (descriptor.has_value()) {
          let const file_byte_count =
              os::regular_descriptor_file_size(*descriptor);
          let const is_seekable = file_byte_count.has_value() &&
                                  os::descriptor_is_seekable(*descriptor);

          unused(os::close_fd(*descriptor));

          if (is_seekable) {
            source_states[source_index].counts.byte_count = *file_byte_count;
            continue;
          }
        }
      }

      read_sources.push(source);
      read_source_indices.push(source_index);
    }
  }

  let const &stream_sources =
      selection == wc_count_selection::Bytes ? read_sources : sources;

  if (!stream_sources.is_empty()) {
    let reader = SourceBatchReader{ec, stream_sources, cxt.scratch_allocator()};
    let chunks = ArrayList<SourceBatchReader::chunk>{cxt.scratch_allocator()};

    loop {
      let const read_result = reader.read_next(chunks);

      if (read_result == SourceBatchReader::ReadResult::Interrupted) return 130;
      if (read_result == SourceBatchReader::ReadResult::Complete) break;

      for (let const &chunk : chunks) {
        let const source_index = selection == wc_count_selection::Bytes
                                     ? read_source_indices[chunk.source_index]
                                     : chunk.source_index;
        let      &state        = source_states[source_index];

        if (chunk.error_number != 0) {
          state.error_number = chunk.error_number;
          continue;
        }

        update_wc_source(state, chunk.content, selection, word_table);
      }
    }
  }

  WcCounts totals;
  i32      status = 0;

  let const field_width = get_wc_field_width(ec, sources, selection);
  let       output      = String{cxt.scratch_allocator()};

  for (usize source_index = 0; source_index < sources.count(); source_index++) {
    let const &state = source_states[source_index];

    if (state.error_number != 0) {
      ec.print_to_stdout(output);
      output.clear();
      os::set_last_system_error(state.error_number);
      KOSHKIT_REPORT_PATH_ERROR("read", sources[source_index]);
      status = 1;

      if (!os::path_is_directory(sources[source_index])) continue;
    }

    totals.add(state.counts);

    let const name = operands.is_empty() ? StringView{} : sources[source_index];

    append_counts(output, state.counts, name, field_width, selection);
  }

  if (sources.count() > 1) {
    let total_line = String{cxt.scratch_allocator()};

    append_counts(total_line, totals, StringView{"total"}, field_width,
                  selection);
    let const total_text = total_line.view();

    append_report_text(output,
                       total_text.substring_of_length(0, total_text.length - 1),
                       colors::color::Bold, koshkit_should_color());
    output += '\n';
  }

  ec.print_to_stdout(output);

  return status;
}

} /* namespace koshka::koshkit */
