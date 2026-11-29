/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the od utility. It applies byte ranges and address
 * bases, renders selected numeric or character formats from -t and the
 * single-letter shorthands in command line order, and folds repeated output
 * rows.
 */

#include "../CLI.hpp"
#include "../CLIColors.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../util/Utils.hpp"

constexpr u64 OD_WIDTH_LIMIT = 65536;

KOSHKIT_UTIL_DECL("[-bcdosvx] [-A base] [-j skip] [-N count] [-t type]... "
                  "[-w[count]] [file ...]",
                  "Write formatted file bytes.");

FLAG(OD_ADDRESS, String, 'A', "address-radix", "Use d, o, x, or n addresses.");
FLAG(OD_SKIP, String, 'j', "skip-bytes", "Skip this many input bytes.");
FLAG(OD_COUNT, String, 'N', "read-bytes", "Read at most this many bytes.");
FLAG(OD_TYPE, ManyStrings, 't', "format", "Add an output type.");
FLAG(OD_VERBOSE,
     Bool,
     'v',
     "output-duplicates",
     "Write every repeated group of input data.");
FLAG(OD_BYTES, Bool, 'b', "", "Write bytes in octal, as -t o1.");
FLAG(OD_CHARACTERS, Bool, 'c', "", "Write bytes as characters, as -t c.");
FLAG(
    OD_DECIMAL_WORDS, Bool, 'd', "", "Write unsigned decimal words, as -t u2.");
FLAG(OD_OCTAL_WORDS, Bool, 'o', "", "Write octal words, as -t o2.");
FLAG(OD_SIGNED_WORDS, Bool, 's', "", "Write signed decimal words, as -t d2.");
FLAG(OD_HEX_WORDS, Bool, 'x', "", "Write hexadecimal words, as -t x2.");

static pure fn
is_od_width(koshka::StringView value) wontthrow -> bool
{
  return !value.is_empty() &&
         (value[0] == '+' || (value[0] >= '0' && value[0] <= '9'));
}

FLAG_OPTIONAL(OD_WIDTH,
              'w',
              "width",
              "Write this many bytes per output line. The default is 32.",
              is_od_width,
              "count");

REGISTER_KOSHKIT_UTIL_FLAGS(Od);

namespace koshka::koshkit {

struct od_type_request
{
  usize          position;
  StringView     format;
  SourceLocation location;
};

static fn
append_od_padded(String  &output,
                 u64      magnitude,
                 bool     is_negative,
                 usize    width_columns,
                 char     padding,
                 int_base base) throws -> void
{
  let const digits =
      String::from_in_base(magnitude, is_negative, base, output.allocator());

  if (digits.length() < width_columns)
    output.append_repeated(padding, width_columns - digits.length());

  output += digits.view();
}

static fn
append_od_character(String &output, u8 byte) throws -> void
{
  switch (byte) {
  case '\0': output += " \\0"; return;
  case '\a': output += " \\a"; return;
  case '\b': output += " \\b"; return;
  case '\v': output += " \\v"; return;
  case '\t': output += " \\t"; return;
  case '\n': output += " \\n"; return;
  case '\f': output += " \\f"; return;
  case '\r': output += " \\r"; return;

  default: break;
  }

  if (byte >= 0x20 && byte <= 0x7e) {
    output += "  ";
    output += static_cast<char>(byte);

    return;
  }

  append_od_padded(output, byte, false, 3, '0', int_base::octal);
}

static fn
od_base(char radix) wontthrow -> int_base
{
  switch (radix) {
  case 'x': return int_base::hex;
  case 'd': return int_base::decimal;
  default:  return int_base::octal;
  }
}

struct od_format
{
  int_base base;
  usize    unit_byte_count;
  usize    width_columns;
  bool     is_character;
  bool     is_signed;
  usize    pad_columns{0};
};

static fn
parse_od_byte_count(StringView text, bool has_unit_suffix) throws
    -> Maybe<u64>
{
  let const is_hexadecimal =
      utils::detect_c_integer_base(text) == int_base::hex;
  u64 multiplier = 1;

  if (has_unit_suffix && !text.is_empty()) {
    switch (text[text.length - 1]) {
    case 'b':
      if (!is_hexadecimal) {
        multiplier = 512;
        text       = text.substring_of_length(0, text.length - 1);
      }
      break;

    case 'k':
      multiplier = 1024;
      text       = text.substring_of_length(0, text.length - 1);
      break;

    case 'm':
      multiplier = 1048576;
      text       = text.substring_of_length(0, text.length - 1);
      break;

    default: break;
    }
  }

  /* e.g. text = "0x10b" with has_unit_suffix: the b stays in the text */
  let const base = utils::detect_c_integer_base(text);

  /* -> base = hex and text = "10b", which parses to 267 */
  if (base == int_base::hex) text = text.substring(2);

  if (text.is_empty()) return {};

  let const parsed = utils::parse_integer_in_base_u64(text, base);

  if (parsed.is_error() || parsed.value() > UINT64_MAX / multiplier) {
    return {};
  }

  return parsed.value() * multiplier;
}

/* memory: output, type_requests, formats, and input_operands come from
           cxt.scratch_allocator(), a bump arena whose allocations are not
           freed one at a time. chunk is a 64 KiB stack array. output is
           printed and cleared once it holds at least 64 KiB.
   time:   O(skip_count + byte_limit) bytes read, capped at the end of input.
           each emitted row costs O(formats.count() * row_byte_count). */
fn
Od::execute(const ExecContext               &ec,
            EvalContext                     &cxt,
            const ArrayList<String>         &args,
            const ArrayList<SourceLocation> &arg_locations) const throws
    -> i32
{
  KOSHKIT_PARSE_OPERANDS_OR_HELP(args, arg_locations);

  char address_radix = 'o';

  if (FLAG_OD_ADDRESS.is_set()) {
    let const radix_value    = FLAG_OD_ADDRESS.value();
    let       is_valid_radix = false;

    if (radix_value.length == 1) {
      switch (radix_value[0]) {
      case 'd':
      case 'o':
      case 'x':
      case 'n': is_valid_radix = true; break;

      default: break;
      }
    }

    if (!is_valid_radix) {
      KOSHKIT_REPORT_ERROR_AT(FLAG_OD_ADDRESS.value_location(),
                              "The address radix must be d, o, x, or n");

      return 1;
    }

    address_radix = radix_value[0];
  }

  u64 skip_count = 0;

  if (FLAG_OD_SKIP.is_set()) {
    let const parsed = parse_od_byte_count(FLAG_OD_SKIP.value(), true);

    if (!parsed.has_value()) {
      KOSHKIT_REPORT_ERROR_AT(FLAG_OD_SKIP.value_location(),
                              "Invalid skip count '" + FLAG_OD_SKIP.value() +
                                  "'",
                              "Use decimal, leading-zero octal, or 0x "
                              "hexadecimal, with optional b, k, or m units");

      return 1;
    }

    skip_count = *parsed;
  }

  u64 byte_limit = UINT64_MAX;

  if (FLAG_OD_COUNT.is_set()) {
    let const parsed = parse_od_byte_count(FLAG_OD_COUNT.value(), false);

    if (!parsed.has_value()) {
      KOSHKIT_REPORT_ERROR_AT(FLAG_OD_COUNT.value_location(),
                              "Invalid byte count '" + FLAG_OD_COUNT.value() +
                                  "'",
                              "Use decimal, leading-zero octal, or 0x "
                              "hexadecimal bytes");

      return 1;
    }

    byte_limit = *parsed;
  }

  /* at this point: address_radix is one of o, d, x, or n, and skip_count
     and byte_limit hold parsed values or their defaults, 0 and UINT64_MAX. */
  let type_requests = ArrayList<od_type_request>{cxt.scratch_allocator()};

  for (usize type_index = 0; type_index < FLAG_OD_TYPE.count(); type_index++) {
    type_requests.push(od_type_request{FLAG_OD_TYPE.get_position(type_index),
                                       FLAG_OD_TYPE.get(type_index),
                                       FLAG_OD_TYPE.get_location(type_index)});
  }

  let const do_add_shorthand = [&](const FlagBool &flag,
                                   StringView      format) throws -> void {
    if (flag.is_enabled())
      type_requests.push(od_type_request{flag.position(), format, {}});
  };

  do_add_shorthand(FLAG_OD_BYTES, "o1");
  do_add_shorthand(FLAG_OD_CHARACTERS, "c");
  do_add_shorthand(FLAG_OD_DECIMAL_WORDS, "u2");
  do_add_shorthand(FLAG_OD_OCTAL_WORDS, "o2");
  do_add_shorthand(FLAG_OD_SIGNED_WORDS, "d2");
  do_add_shorthand(FLAG_OD_HEX_WORDS, "x2");
  type_requests.sort(
      [](const od_type_request &left, const od_type_request &right) {
        return left.position < right.position;
      });

  let       input_operands = ArrayList<String>{cxt.scratch_allocator()};
  let       operand_count  = operands.count();
  let const has_legacy_blocking_option =
      FLAG_OD_ADDRESS.is_set() || FLAG_OD_SKIP.is_set() ||
      FLAG_OD_COUNT.is_set() || !type_requests.is_empty() ||
      FLAG_OD_VERBOSE.is_enabled();
  let const has_legacy_plus_offset = !operands.is_empty() &&
                                     !operands.back().is_empty() &&
                                     operands.back()[0] == '+';
  let const has_legacy_numeric_second_operand =
      operands.count() == 2 && !operands.back().is_empty() &&
      operands.back()[0] >= '0' && operands.back()[0] <= '9';

  if (operand_count <= 2 && !has_legacy_blocking_option &&
      (has_legacy_plus_offset || has_legacy_numeric_second_operand))
  {
    let offset = operands.back().view();

    if (has_legacy_plus_offset) offset = offset.substring(1);

    u64 multiplier = 1;

    if (!offset.is_empty() && offset[offset.length - 1] == 'b') {
      multiplier = 512;
      offset     = offset.substring_of_length(0, offset.length - 1);
    }

    let const is_decimal =
        !offset.is_empty() && offset[offset.length - 1] == '.';
    if (is_decimal) offset = offset.substring_of_length(0, offset.length - 1);

    let const parsed = utils::parse_integer_in_base_u64(
        offset, is_decimal ? int_base::decimal : int_base::octal);

    if (parsed.is_error() || parsed.value() > UINT64_MAX / multiplier) {
      KOSHKIT_REPORT_ERROR_AT(
          operand_locations[operand_count - 1],
          "Invalid legacy offset '" + operands.back() + "'",
          "Use [+]OCTAL, [+]DECIMAL., or either form followed by b");

      return 1;
    }

    skip_count = parsed.value() * multiplier;
    operand_count--;
  }

  for (usize index = 0; index < operand_count; index++)
    input_operands.push(operands[index].clone());

  let const sources =
      source_list_from_operands(input_operands, cxt.scratch_allocator());
  i32       status       = 0;
  let       output       = String{cxt.scratch_allocator()};
  let const type_count   = type_requests.count();
  let const format_count = type_count == 0 ? 1 : type_count;
  let       formats      = ArrayList<od_format>{cxt.scratch_allocator()};

  formats.reserve(format_count);

  for (usize format_index = 0; format_index < format_count; format_index++) {
    let const format =
        type_count == 0 ? StringView{"o2"} : type_requests[format_index].format;

    if (format == "c") {
      formats.push(od_format{int_base::octal, 1, 3, true, false});
      continue;
    }

    let const format_location = type_count == 0
                                    ? SourceLocation{}
                                    : type_requests[format_index].location;

    if (format.is_empty() || format.length > 2) {
      KOSHKIT_REPORT_ERROR_AT(
          format_location, "Unsupported output type '" + format + "'",
          "Use c, d, o, u, or x with an optional width of 1, 2, 4, 8, C, S, "
          "I, or L");

      return 1;
    }

    let const radix           = format[0];
    usize     unit_byte_count = sizeof(int);

    if (format.length == 2) {
      switch (format[1]) {
      case '1': unit_byte_count = 1; break;

      case '2': unit_byte_count = 2; break;

      case '4': unit_byte_count = 4; break;

      case '8': unit_byte_count = 8; break;

      case 'C': unit_byte_count = sizeof(char); break;

      case 'S': unit_byte_count = sizeof(short); break;

      case 'I': unit_byte_count = sizeof(int); break;

      case 'L': unit_byte_count = sizeof(long); break;

      default:
        KOSHKIT_REPORT_ERROR_AT(format_location,
                                "Unsupported integer width in '" + format + "'",
                                "Use 1, 2, 4, 8, C, S, I, or L");

        return 1;
      }
    }

    int_base base          = int_base::decimal;
    usize    width_columns = unit_byte_count * 3;
    bool     is_signed     = false;

    switch (radix) {
    case 'x':
      base          = int_base::hex;
      width_columns = unit_byte_count * 2;
      break;

    case 'o':
      base          = int_base::octal;
      width_columns = (unit_byte_count * 8 + 2) / 3;
      break;

    case 'd':
      is_signed = true;
      switch (unit_byte_count) {
      case 1: width_columns = 4; break;

      case 2: width_columns = 6; break;

      case 4: width_columns = 11; break;

      case 8: width_columns = 20; break;

      default: break;
      }

      break;

    case 'u':
      switch (unit_byte_count) {
      case 1: width_columns = 3; break;

      case 2: width_columns = 5; break;

      case 4: width_columns = 10; break;

      case 8: width_columns = 20; break;

      default: break;
      }

      break;

    default: {
      KOSHKIT_REPORT_ERROR_AT(
          format_location, "Unsupported output type '" + format + "'",
          "Use c, d, o, u, or x with an optional width of 1, 2, 4, 8, C, S, "
          "I, or L");

      return 1;
    }
    }

    formats.push(
        od_format{base, unit_byte_count, width_columns, false, is_signed});
  }

  usize largest_unit_byte_count = 1;

  for (let const &format : formats) {
    if (format.unit_byte_count > largest_unit_byte_count)
      largest_unit_byte_count = format.unit_byte_count;
  }

  usize row_byte_count = 16;

  if (FLAG_OD_WIDTH.has_value()) {
    let const parsed = parse_strict_count(FLAG_OD_WIDTH.value());

    if (parsed.is_error() || parsed.value() == 0 ||
        parsed.value() > OD_WIDTH_LIMIT)
    {
      KOSHKIT_REPORT_ERROR_AT(FLAG_OD_WIDTH.value_location(),
                              "Invalid width '" + FLAG_OD_WIDTH.value() + "'",
                              "The width must be a byte count from 1 to 65536");

      return 1;
    }

    row_byte_count = static_cast<usize>(parsed.value());
  } else if (FLAG_OD_WIDTH.is_enabled()) {
    row_byte_count = 32;
  }

  if (row_byte_count % largest_unit_byte_count != 0) {
    report_soft_koshkit_warning(
        ec, cxt,
        "Invalid width " +
            String::from(row_byte_count, cxt.scratch_allocator()) + "; using " +
            String::from(largest_unit_byte_count, cxt.scratch_allocator()) +
            " instead");
    row_byte_count = largest_unit_byte_count;
  }

  /* at this point: every format has a unit_byte_count of 1, 2, 4, or 8, and
     row_byte_count splits into whole fields for each format. */
  usize row_width_columns = 0;

  for (let const &format : formats) {
    let const field_count      = row_byte_count / format.unit_byte_count;
    let const format_row_width = (format.width_columns + 1) * field_count;

    if (format_row_width > row_width_columns)
      row_width_columns = format_row_width;
  }

  for (let &format : formats) {
    let const field_count = row_byte_count / format.unit_byte_count;

    format.pad_columns = row_width_columns - format.width_columns * field_count;
  }

  let const address_base         = od_base(address_radix);
  let const should_print_address = address_radix != 'n';
  /* hexadecimal addresses pad to 6 digits and the others to 7. */
  let const              address_width           = address_radix == 'x' ? 6 : 7;
  let const              is_verbose              = FLAG_OD_VERBOSE.is_enabled();
  static constexpr usize OUTPUT_FLUSH_BYTE_COUNT = 64 * 1024;
  let                    row_storage = ArrayList<char>{cxt.scratch_allocator()};

  row_storage.reserve(row_byte_count * 2);

  let const row_bytes           = row_storage.begin();
  let const previous_row_bytes  = row_storage.begin() + row_byte_count;
  usize     previous_row_length = 0;
  bool      has_previous_row    = false;
  bool      did_suppress        = false;
  let const address_style =
      koshkit_should_color()
          ? colors::ColorStyle{colors::color::Cyan, colors::color_variant::Soft}
          : colors::ColorStyle{};

  let const do_append_address = [&](u64 address) throws -> void {
    output += colors::color_to_sv(address_style);
    append_od_padded(output, address, false, address_width, '0', address_base);
    if (address_style.value != colors::color::None)
      output += colors::color_to_sv(colors::color::Reset);
  };

  let const do_emit_row = [&](StringView row,
                              u64        row_offset) throws -> void {
    let const row_length = row.length;

    if (!is_verbose && has_previous_row &&
        row == StringView{previous_row_bytes, previous_row_length})
    {
      if (!did_suppress) output += "*\n";
      did_suppress = true;

      return;
    }

    memcpy(previous_row_bytes, row.data, row_length);
    previous_row_length = row_length;
    has_previous_row    = true;
    did_suppress        = false;

    for (usize format_index = 0; format_index < format_count; format_index++) {
      if (should_print_address) {
        if (format_index == 0)
          do_append_address(row_offset);
        else
          output += "       ";
      }

      let const &format      = formats[format_index];
      let const  field_count = row_byte_count / format.unit_byte_count;

      let const do_append_field_pad =
          [&](usize field_index) throws -> void {
        let const pad       = format.pad_columns;
        let const remaining = field_count - field_index;
        output.append_repeated(' ', pad * remaining / field_count -
                                        pad * (remaining - 1) / field_count);
      };

      if (format.is_character) {
        for (usize position = 0; position < row_length; position++) {
          do_append_field_pad(position);
          append_od_character(output, static_cast<u8>(row[position]));
        }
      } else {
        for (usize position = 0; position < row_length;
             position += format.unit_byte_count)
        {
          u64       value = 0;
          let const current_byte_count =
              row_length - position < format.unit_byte_count
                  ? row_length - position
                  : format.unit_byte_count;

          for (usize byte_index = 0; byte_index < current_byte_count;
               byte_index++)
            value |=
                static_cast<u64>(static_cast<u8>(row[position + byte_index]))
                << (byte_index * 8);

          bool is_negative = false;

          /* e.g. -t d1, row byte 0xf0: value = 240, sign_bit = 0x80 */
          if (format.is_signed) {
            let const bit_count = format.unit_byte_count * 8;
            let const sign_bit  = u64{1} << (bit_count - 1);

            if ((value & sign_bit) != 0) {
              is_negative = true;
              value       = format.unit_byte_count == sizeof(u64)
                                ? ~value + 1
                                : (u64{1} << bit_count) - value;
              /* -> is_negative = true, value = 256 - 240 = 16 */
            }
          }

          do_append_field_pad(position / format.unit_byte_count);
          append_od_padded(output, value, is_negative, format.width_columns,
                           format.base == int_base::decimal ? ' ' : '0',
                           format.base);
        }
      }

      output += '\n';
    }

    if (output.length() >= OUTPUT_FLUSH_BYTE_COUNT) {
      ec.print_to_stdout(output);
      output.clear();
    }
  };

  usize row_length    = 0;
  u64   skipped_count = 0;
  u64   dumped_count  = 0;
  char  chunk[65536];

  let const do_need_bytes = [&]() wontthrow -> bool {
    return skipped_count < skip_count || dumped_count < byte_limit;
  };

  for (let const source : sources) {
    if (!do_need_bytes()) break;

    let const input = open_named_or_stdin(ec, source);

    if (!input.has_value()) {
      KOSHKIT_REPORT_PATH_ERROR("read", source);
      status = 1;
      continue;
    }

    defer { close_input_descriptor(*input); };

    while (do_need_bytes()) {
      let const skip_remaining = skip_count - skipped_count;
      let const dump_remaining = byte_limit - dumped_count;
      usize     read_size      = sizeof(chunk);
      if (skip_remaining < read_size &&
          dump_remaining < read_size - skip_remaining)
      {
        read_size = static_cast<usize>(skip_remaining + dump_remaining);
      }
      let const read_count = os::read_fd(input->descriptor, chunk, read_size);

      if (!read_count.has_value()) {
        if (os::INTERRUPT_REQUESTED) return 130;
        KOSHKIT_REPORT_PATH_ERROR("read", source);
        status = 1;
        break;
      }

      if (*read_count == 0) break;

      usize position = 0;

      if (skipped_count < skip_count) {
        let const skipped_here =
            skip_count - skipped_count < *read_count
                ? static_cast<usize>(skip_count - skipped_count)
                : *read_count;

        skipped_count += skipped_here;
        position = skipped_here;
      }

      while (position < *read_count && dumped_count < byte_limit) {
        let available = *read_count - position;

        if (byte_limit - dumped_count < available)
          available = static_cast<usize>(byte_limit - dumped_count);

        let const taken = row_byte_count - row_length < available
                              ? row_byte_count - row_length
                              : available;

        memcpy(row_bytes + row_length, chunk + position, taken);
        row_length += taken;
        position += taken;
        dumped_count += taken;
        if (row_length == row_byte_count) {
          do_emit_row(StringView{row_bytes, row_length},
                      skip_count + dumped_count - row_length);
          row_length = 0;
        }
      }
    }
  }

  if (skipped_count < skip_count) {
    ec.print_to_stdout(output);
    report_soft_koshkit_error(ec, cxt,
                              "Cannot skip past end of combined input");

    return 1;
  }

  if (row_length > 0)
    do_emit_row(StringView{row_bytes, row_length},
                skip_count + dumped_count - row_length);
  if (should_print_address) {
    do_append_address(skip_count + dumped_count);
    output += '\n';
  }

  ec.print_to_stdout(output);

  return status;
}

} /* namespace koshka::koshkit */
