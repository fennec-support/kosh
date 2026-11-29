/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the printf builtin, which writes its arguments under
 * the control of a format string.
 */

#include "../Builtin.hpp"
#include "../Eval.hpp"
#include "../base/Trace.hpp"
#include "../util/Utils.hpp"

FLAG_LIST_DECL();

HELP_SYNOPSIS_DECL("[-v var] format [argument ...]");

HELP_DESCRIPTION_DECL(
    "This builtin writes its arguments under the control of a format string.");

FLAG(HELP, Bool, '\0', "help", "Display help.");

REGISTER_BUILTIN_FLAGS(Printf);

namespace koshka {

namespace {

struct printf_number
{
  i64  value;
  bool is_valid;
  bool is_hex;
  bool is_out_of_range;
};

fn
decode_utf8_code_point(const String &arg, usize start) throws -> i64
{
  constexpr u32 INVALID_CODEPOINT = UINT32_MAX;
  let const decoded = utils::decode_utf8(arg.view(), start, INVALID_CODEPOINT);

  return decoded.value == INVALID_CODEPOINT
             ? static_cast<unsigned char>(arg[start])
             : decoded.value;
}

fn
parse_printf_number(const String &arg,
                    bool          is_unsigned_conversion = false) throws
    -> printf_number
{
  if (!arg.is_empty() && (arg[0] == '\'' || arg[0] == '"')) {
    return {arg.count() > 1 ? decode_utf8_code_point(arg, 1) : 0, true, false,
            false};
  }

  usize i = 0;

  while (i < arg.count() && (arg[i] == ' ' || arg[i] == '\t')) {
    i++;
  }

  let const number_start = i;

  if (i < arg.count() && (arg[i] == '+' || arg[i] == '-')) {
    i++;
  }

  let const base = utils::detect_c_integer_base(arg.view().substring(i));
  let const is_hexadecimal = base == int_base::hex;
  let const is_octal       = base == int_base::octal;
  usize     digit_start    = i;

  if (is_hexadecimal) {
    i += 2;
    digit_start = i;

    while (i < arg.count() && utils::hex_digit_value(arg[i]).has_value()) {
      i++;
    }
  } else if (is_octal) {
    while (i < arg.count() && arg[i] >= '0' && arg[i] <= '7') {
      i++;
    }
  } else {
    while (i < arg.count() && arg[i] >= '0' && arg[i] <= '9') {
      i++;
    }
  }

  let const number_end = i;

  let const number_text =
      arg.view().substring_of_length(number_start, number_end - number_start);
  let       is_out_of_range = false;
  let const parsed =
      is_hexadecimal ? utils::parse_integer_in_base(
                           number_text, &is_out_of_range, int_base::hex)
      : is_octal ? utils::parse_integer_in_base(number_text, &is_out_of_range,
                                                int_base::octal)
                 : utils::parse_decimal_i64(number_text, &is_out_of_range);
  let const has_digits = number_end > digit_start;
  let       value      = parsed.is_error() ? i64{0} : parsed.value();

  if (is_out_of_range && is_unsigned_conversion && arg[number_start] != '-') {
    let const digits =
        arg.view().substring_of_length(digit_start, number_end - digit_start);
    let const unsigned_value =
        is_hexadecimal ? utils::parse_integer_in_base_u64(digits, int_base::hex)
        : is_octal ? utils::parse_integer_in_base_u64(digits, int_base::octal)
                   : utils::parse_decimal_u64(digits);

    if (!unsigned_value.is_error()) {
      value           = static_cast<i64>(unsigned_value.value());
      is_out_of_range = false;
    } else {
      value = static_cast<i64>(UINT64_MAX);
    }
  }

  return {value, has_digits && number_end == arg.count(), is_hexadecimal,
          is_out_of_range};
}

fn
parse_printf_integer(const String &arg) throws -> i64
{
  return parse_printf_number(arg).value;
}

struct printf_float
{
  double value;
  bool   is_valid;
};

fn
parse_printf_float(const String &arg) throws -> printf_float
{
  if (!arg.is_empty() && (arg[0] == '\'' || arg[0] == '"')) {
    return {arg.count() > 1
                ? static_cast<double>(decode_utf8_code_point(arg, 1))
                : 0.0,
            true};
  }

  let const *const start = arg.c_str();
  char            *end   = nullptr;
  let const        value = strtod(start, &end);

  return {value, end != start && end == start + arg.count()};
}

constexpr StringView NUMERIC_LOCALE_VARIABLE_NAMES[] = {"LC_ALL", "LC_NUMERIC",
                                                        "LANG"};

struct numeric_locale_environment
{
  u64        epoch;
  bool       is_filled;
  u8         value_byte_counts[countof(NUMERIC_LOCALE_VARIABLE_NAMES)];
  char       values[countof(NUMERIC_LOCALE_VARIABLE_NAMES)][128];
  StringView inherited_name;
};

struct printf_numeric_locale
{
  StringView name;
  bool       is_resolved{false};
};

fn
get_numeric_locale_environment() throws
    -> const numeric_locale_environment &
{
  static thread_local numeric_locale_environment environment{};

  let const epoch = os::get_environment_epoch();

  if (!environment.is_filled || environment.epoch != epoch) {
    environment.inherited_name = {};

    for (usize name_index = countof(NUMERIC_LOCALE_VARIABLE_NAMES);
         name_index-- > 0;)
    {
      let const value = os::get_environment_variable(
          NUMERIC_LOCALE_VARIABLE_NAMES[name_index]);
      let text = StringView{};

      if (value.has_value()) {
        text = value->count() < sizeof(environment.values[0]) ? value->view()
                                                              : StringView{"C"};
      }

      environment.value_byte_counts[name_index] = static_cast<u8>(text.length);
      if (!text.is_empty()) {
        memcpy(environment.values[name_index], text.data, text.length);
        environment.inherited_name =
            StringView{environment.values[name_index], text.length};
      }
    }

    environment.epoch     = epoch;
    environment.is_filled = true;
  }

  return environment;
}

fn
find_numeric_locale_name(const EvalContext &cxt) throws -> StringView
{
  let const &environment = get_numeric_locale_environment();
  let const &store       = cxt.variable_store();

  if (!store.is_locale_scalar_possible()) return environment.inherited_name;

  for (usize name_index = 0;
       name_index < countof(NUMERIC_LOCALE_VARIABLE_NAMES); name_index++)
  {
    let const name = NUMERIC_LOCALE_VARIABLE_NAMES[name_index];

    if (let const stored = store.shell_variables().find(name);
        stored.has_value())
    {
      if (!stored.value()->is_empty()) return stored.value()->view();

      continue;
    }

    if (cxt.scope_store().has_current_local(name)) continue;

    if (environment.value_byte_counts[name_index] != 0) {
      return StringView{environment.values[name_index],
                        environment.value_byte_counts[name_index]};
    }
  }

  return {};
}

fn
get_numeric_locale_name(printf_numeric_locale &numeric_locale,
                        const EvalContext     &cxt) throws -> StringView
{
  if (!numeric_locale.is_resolved) {
    numeric_locale.name        = find_numeric_locale_name(cxt);
    numeric_locale.is_resolved = true;
  }

  return numeric_locale.name;
}

fn
complete_numeric_format(String    &spec,
                        bool       is_grouped,
                        StringView conversion,
                        Allocator  allocator) throws -> void
{
  if (is_grouped) {
    let grouped = String{allocator, "%'"};

    grouped.append(spec.view().substring(1));
    spec = steal(grouped);
  }

  spec.append(conversion);
}

fn
append_escape(String       &out,
              const String &fmt,
              usize        &i,
              bool          should_use_bash_escapes) throws -> void
{
  ASSERT(i < fmt.length());

  let const e = fmt[i];

  if (e >= '0' && e <= '7') {
    let const scanned = utils::scan_escape_digits(fmt.view(), i + 1, 8, 2,
                                                  static_cast<u32>(e - '0'));

    i += scanned.digit_count;
    out += static_cast<char>(scanned.value);

    return;
  }

  if (e == 'x') {
    let const scanned = utils::scan_escape_digits(fmt.view(), i + 1, 16, 2);

    if (scanned.digit_count != 0) {
      i += scanned.digit_count;
      out += static_cast<char>(scanned.value);

      return;
    }
  }

  if (utils::append_unicode_escape(out, fmt.view(), i)) return;

  if (should_use_bash_escapes && (e == '"' || e == '\'' || e == '?')) {
    out += e;

    return;
  }

  utils::append_simple_escape(out, e, should_use_bash_escapes);
}

fn
append_b_argument(String       &out,
                  const String &arg,
                  bool          should_use_bash_escapes) throws -> bool
{
  for (usize i = 0; i < arg.length(); i++) {
    if (arg[i] != '\\' || i + 1 >= arg.length()) {
      out += arg[i];
      continue;
    }

    let const e = arg[i + 1];

    if (e == 'c') return true;
    if (e == 'x') {
      let const scanned = utils::scan_escape_digits(arg.view(), i + 2, 16, 2);

      if (scanned.digit_count != 0) {
        out += static_cast<char>(scanned.value);
        i += 1 + scanned.digit_count;
        continue;
      }
    }

    if (should_use_bash_escapes && (e == 'u' || e == 'U') &&
        i + 2 < arg.length() && utils::hex_digit_value(arg[i + 2]).has_value())
    {
      usize escape_end = i + 1;

      append_escape(out, arg, escape_end, should_use_bash_escapes);
      i = escape_end;
      continue;
    }

    if (e == '0' || (e >= '1' && e <= '7')) {
      usize digit_index = i + 1;

      if (arg[digit_index] == '0') digit_index++;

      let const scanned =
          utils::scan_escape_digits(arg.view(), digit_index, 8, 3);

      out += static_cast<char>(scanned.value);
      i = digit_index + scanned.digit_count - 1;
      continue;
    }

    i++;
    utils::append_simple_escape(out, e, should_use_bash_escapes);
  }

  return false;
}

fn
is_q_safe_byte(char c) throws -> bool
{
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
         (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' ||
         c == '/' || c == ':' || c == '%' || c == '+' || c == '@' || c == '=';
}

fn
append_q_argument(String       &out,
                  const String &arg,
                  bool          is_utf8_locale,
                  bool          is_posix_mode) throws -> void
{
  /* the sh mood has no $'...' form, so a byte that a backslash cannot carry
     goes inside single quotes. */
  if (is_posix_mode && !arg.is_empty()) {
    bool has_control_byte = false;

    for (usize i = 0; i < arg.count(); i++) {
      let const byte = static_cast<unsigned char>(arg[i]);

      if (byte < 0x20 || byte == 0x7f) {
        has_control_byte = true;
      }
    }

    if (has_control_byte) {
      append_shell_quoted_arg(out, arg.view(), true);

      return;
    }
  } else if (utils::append_ansi_c_quote_if_needed(out, arg.view(),
                                                  is_utf8_locale))
  {
    return;
  }

  for (usize i = 0; i < arg.count(); i++) {
    let const c = arg[i];

    if (!is_q_safe_byte(c) && static_cast<unsigned char>(c) < 0x80) {
      out += '\\';
    }

    out += c;
  }
}

fn
report_invalid_number(ExecContext  &ec,
                      EvalContext  &cxt,
                      const String &arg,
                      bool          is_hex,
                      i32          &exit_status,
                      Allocator     allocator) throws -> void
{
  let message = arg.clone_to(allocator);

  message += is_hex ? ": invalid hex number" : ": invalid number";
  report_soft_builtin_error(ec, cxt, message.view());
  exit_status = 1;
}

fn
report_out_of_range(ExecContext  &ec,
                    EvalContext  &cxt,
                    const String &arg,
                    i32          &exit_status,
                    Allocator     allocator) throws -> void
{
  let message = arg.clone_to(allocator);

  message += ": Numerical result out of range";
  report_soft_builtin_error(ec, cxt, message.view());
  exit_status = 1;
}

static constexpr u64 PRINTF_FIELD_MAX = u64{1} << 24;

/* Returns whether every width and precision in spec is at most
   PRINTF_FIELD_MAX. */
static pure fn
is_printf_field_in_range(StringView spec) wontthrow -> bool
{
  u64 value = 0;

  for (usize position = 0; position < spec.length; position++) {
    let const byte = spec[position];

    if (byte < '0' || byte > '9') {
      value = 0;
      continue;
    }

    value = value * 10 + static_cast<u64>(byte - '0');
    if (value > PRINTF_FIELD_MAX) return false;
  }

  return true;
}

fn
append_conversion(String                &out,
                  String                &spec,
                  char                   conv,
                  bool                   has_grouping_flag,
                  const String          &arg,
                  bool                   is_missing_argument,
                  printf_numeric_locale &numeric_locale,
                  ExecContext           &ec,
                  EvalContext           &cxt,
                  i32                   &exit_status,
                  Allocator              allocator) throws -> void
{
  if (!is_printf_field_in_range(spec.view())) {
    let message = String{allocator, "The field width or precision in `"};

    message += spec.view();
    message += "` exceeds ";
    message += String::from(PRINTF_FIELD_MAX, allocator).view();
    report_soft_builtin_error(ec, cxt, message.view());
    exit_status = 1;

    return;
  }

  let const do_append_formatted = [&](const char *format,
                                      auto        value) throws {
    utils::append_formatted(out, format, value, allocator);
  };

  switch (conv) {
  case 'q': {
    let quoted = String{allocator};

    append_q_argument(quoted, arg,
                      cxt.get_glob_charset_for(arg) == glob_charset::Utf8,
                      cxt.runtime_state().is_posix_mode());
    append_conversion(out, spec, 's', false, quoted, false, numeric_locale, ec,
                      cxt, exit_status, allocator);
  } break;

  case 's': {
    if (spec == "%") {
      let const value   = arg.view();
      let const printed = value.find_character('\0').value_or(value.length);

      out.append(value.substring_of_length(0, printed));
    } else {
      spec.push('s');
      do_append_formatted(spec.c_str(), arg.c_str());
    }
  } break;

  case 'c': {
    if (spec == "%") {
      out += arg.is_empty() ? '\0' : arg[0];
    } else {
      spec.push('c');
      do_append_formatted(spec.c_str(), arg.is_empty() ? '\0' : arg[0]);
    }
  } break;

  case 'd':
  case 'i': {
    let const number = parse_printf_number(arg);

    if (!number.is_valid && !is_missing_argument) {
      report_invalid_number(ec, cxt, arg, number.is_hex, exit_status,
                            allocator);
    } else if (number.is_out_of_range && !is_missing_argument) {
      report_out_of_range(ec, cxt, arg, exit_status, allocator);
    }

    let const scope = os::NumericLocaleScope{
        has_grouping_flag ? get_numeric_locale_name(numeric_locale, cxt)
                          : StringView{},
        true};

    complete_numeric_format(spec, scope.is_active(), "lld", allocator);
    do_append_formatted(spec.c_str(), static_cast<long long>(number.value));
  } break;

  case 'x':
  case 'X':
  case 'o':
  case 'u': {
    let const number = parse_printf_number(arg, true);

    if (!number.is_valid && !is_missing_argument) {
      report_invalid_number(ec, cxt, arg, number.is_hex, exit_status,
                            allocator);
    } else if (number.is_out_of_range && !is_missing_argument) {
      report_out_of_range(ec, cxt, arg, exit_status, allocator);
    }

    let const should_group = has_grouping_flag && conv == 'u';
    let const scope        = os::NumericLocaleScope{
        should_group ? get_numeric_locale_name(numeric_locale, cxt)
                            : StringView{},
        true};
    const char conversion[] = {'l', 'l', conv};

    complete_numeric_format(spec, scope.is_active(),
                            StringView{conversion, sizeof(conversion)},
                            allocator);
    do_append_formatted(spec.c_str(),
                        static_cast<unsigned long long>(number.value));
  } break;

  case 'a':
  case 'A': {
    if (!arg.is_empty() && (arg[0] == '\'' || arg[0] == '"')) {
      spec.push('L');
      spec.push(conv);
      do_append_formatted(spec.c_str(), static_cast<long double>(
                                            parse_printf_float(arg).value));
      break;
    }

    char     *end   = nullptr;
    let const value = strtold(arg.c_str(), &end);

    if (end != arg.c_str() + arg.count() && !is_missing_argument) {
      report_invalid_number(ec, cxt, arg, false, exit_status, allocator);
    }

    spec.push('L');
    spec.push(conv);
    do_append_formatted(spec.c_str(), value);
  } break;

  case 'f':
  case 'F':
  case 'e':
  case 'E':
  case 'g':
  case 'G': {
    let is_valid = true;

    {
      let const should_group = has_grouping_flag && conv != 'e' && conv != 'E';
      let const scope        = os::NumericLocaleScope{
          get_numeric_locale_name(numeric_locale, cxt), should_group};
      let const number = parse_printf_float(arg);

      is_valid = number.is_valid;
      complete_numeric_format(spec, should_group && scope.is_active(),
                              StringView{&conv, 1}, allocator);
      do_append_formatted(spec.c_str(), number.value);
    }

    if (!is_valid && !is_missing_argument) {
      report_invalid_number(ec, cxt, arg, false, exit_status, allocator);
    }
  } break;

  default:
    out += spec;
    out += conv;
    break;
  }
}

} /* namespace */

fn
Printf::execute(ExecContext &ec, EvalContext &cxt) const throws -> i32
{
  ASSERT(!ec.args().is_empty());

  constexpr i32 USAGE_STATUS = 2;

  let const do_report_missing_format = [&]() throws -> i32 {
    report_soft_builtin_error(
        ec, cxt, "A format operand is required",
        "The usage is printf [-v var] format [arguments]");

    return USAGE_STATUS;
  };

  if (ec.args().count() < 2) return do_report_missing_format();

  LOG(All, "printf formatting %zu arguments", ec.args().count() - 1);

  usize         format_index = 1;
  Maybe<String> store_variable;
  let const    &first_arg = ec.args()[1];

  if (cxt.runtime_state().bash_additions_enabled() &&
      first_arg.view().starts_with("-v"))
  {
    let const is_attached = first_arg.count() > 2;

    if (!is_attached && ec.args().count() < 3) {
      report_soft_builtin_error(ec, cxt, ec.arg_location_at(1),
                                "The option -v requires a variable name");

      return USAGE_STATUS;
    }

    let const target_position = is_attached ? usize{1} : usize{2};
    let const target =
        is_attached ? first_arg.view().substring(2) : ec.args()[2].view();

    if (!name_is_valid_assignment_target(target)) {
      report_invalid_identifier(ec, cxt, ec.arg_location_at(target_position),
                                target);

      return USAGE_STATUS;
    }

    store_variable = String{cxt.scratch_allocator(), target};
    format_index   = target_position + 1;
  } else if (!cxt.runtime_state().bash_additions_enabled() &&
             first_arg.count() > 1 && first_arg[0] == '-' && first_arg != "--")
  {
    report_soft_builtin_error(ec, cxt, ec.arg_location_at(1),
                              "'" + first_arg + "' is not a valid option");

    return USAGE_STATUS;
  }

  if (format_index < ec.args().count() && ec.args()[format_index] == "--") {
    format_index++;
  }

  if (format_index >= ec.args().count()) return do_report_missing_format();

  /* at this point: format_index is a valid index into args, and
     store_variable holds an assignment target when -v was given. */

  let const &args          = ec.args();
  let const &fmt           = args[format_index];
  let const  operand_base  = format_index + 1;
  let const  operand_count = args.count() - operand_base;
  let const  empty_operand = String{cxt.scratch_allocator()};

  let const do_operand_at = [&](usize index) wontthrow -> const String & {
    return index < operand_count ? args[operand_base + index] : empty_operand;
  };

  let   out                       = String{cxt.scratch_allocator()};
  i32   exit_status               = 0;
  usize operand_index             = 0;
  bool  has_consumed_a_conversion = false;
  bool  should_stop               = false;

  let const do_consume_star = [&](String &spec,
                                  bool    is_precision) throws {
    char      number_text[24];
    let const value = parse_printf_integer(do_operand_at(operand_index));

    /* a negative precision counts as omitted. */
    if (is_precision && value < 0) {
      spec.pop_back();
    } else {
      spec.append(
          utils::int_to_text_into(value, number_text, sizeof(number_text)));
    }

    operand_index++;
    has_consumed_a_conversion = true;
  };

  let const should_use_bash_escapes = !cxt.runtime_state().is_posix_mode();
  printf_numeric_locale numeric_locale;

  do {
    has_consumed_a_conversion = false;

    for (usize i = 0; i < fmt.length(); i++) {
      if (fmt[i] == '\\' && i + 1 < fmt.length()) {
        i++;
        append_escape(out, fmt, i, should_use_bash_escapes);
        continue;
      }

      if (fmt[i] != '%') {
        out += fmt[i];
        continue;
      }

      String spec{cxt.scratch_allocator(), "%"};

      i++;

      let const conversion_start = i;

      bool has_grouping_flag = false;

      while (i < fmt.length() && strchr("-+ 0#'", fmt[i]) != nullptr) {
        if (fmt[i] == '\'') {
          has_grouping_flag = true;
          i++;
          continue;
        }

        spec.push(fmt[i++]);
      }

      let const do_push_field_size = [&](bool is_precision) throws {
        if (i < fmt.length() && fmt[i] == '*') {
          do_consume_star(spec, is_precision);
          i++;

          return;
        }

        while (i < fmt.length() && fmt[i] >= '0' && fmt[i] <= '9') {
          spec.push(fmt[i++]);
        }
      };

      do_push_field_size(false);
      if (i < fmt.length() && fmt[i] == '.') {
        spec.push(fmt[i++]);
        do_push_field_size(true);
      }

      /* length modifiers are accepted and ignored, since every
         number is converted at full width. */
      while (i < fmt.length() && strchr("hlLjzt", fmt[i]) != nullptr) {
        i++;
      }

      if (cxt.runtime_state().bash_additions_enabled() && i < fmt.length() &&
          fmt[i] == '(')
      {
        usize close = i + 1;

        while (close < fmt.length() && fmt[close] != ')') {
          close++;
        }

        if (close + 1 < fmt.length() && fmt[close + 1] == 'T') {
          let const date_format =
              fmt.view().substring_of_length(i + 1, close - i - 1);
          let const has_operand = operand_index < operand_count;
          let       epoch       = has_operand
                                      ? parse_printf_integer(do_operand_at(operand_index))
                                      : -1;

          if (epoch == -1) {
            epoch = os::current_unix_seconds();
          } else if (epoch == -2) {
            epoch = cxt.dynamic_runtime_store().shell_start_time();
          }

          /* an epoch without a broken-down time prints as the epoch origin. */
          let result =
              os::format_time(date_format, epoch, os::time_zone::Local);
          let const formatted = result.has_value()
                                    ? result.take()
                                    : os::format_local_time(date_format, 0);

          if (spec == "%")
            out += formatted;
          else
            append_conversion(out, spec, 's', false, formatted, false,
                              numeric_locale, ec, cxt, exit_status,
                              cxt.scratch_allocator());
          operand_index++;
          has_consumed_a_conversion = true;
          i                         = close + 1;
          continue;
        }
      }

      if (i >= fmt.length()) {
        out += spec;
        break;
      }

      let const conv = fmt[i];

      if (conv == '%' && i == conversion_start) {
        out += '%';
        continue;
      }

      if (conv == '%') {
        report_soft_builtin_error(ec, cxt, "`%': invalid format character");
        exit_status = 1;
        should_stop = true;
        break;
      }

      if (conv == '(') {
        out += spec;
        out += '(';
        continue;
      }

      let const  is_missing_argument = operand_index >= operand_count;
      let const &arg                 = do_operand_at(operand_index);

      if (conv == 'b') {
        if (spec == "%") {
          should_stop = append_b_argument(out, arg, should_use_bash_escapes);
        } else if (!is_printf_field_in_range(spec.view())) {
          append_conversion(out, spec, conv, false, arg, is_missing_argument,
                            numeric_locale, ec, cxt, exit_status,
                            cxt.scratch_allocator());
        } else {
          let decoded = String{cxt.scratch_allocator()};
          should_stop =
              append_b_argument(decoded, arg, should_use_bash_escapes);

          usize width           = 0;
          usize precision       = 0;
          bool  has_precision   = false;
          bool  is_left_aligned = false;
          for (usize position = 0; position < spec.length(); ++position) {
            let const byte = spec[position];
            if (byte == '-') is_left_aligned = true;
            if (byte == '.') has_precision = true;
            if (byte < '0' || byte > '9') continue;
            let &field = has_precision ? precision : width;
            field      = field * 10 + static_cast<usize>(byte - '0');
          }
          let const length  = has_precision && precision < decoded.length()
                                  ? precision
                                  : decoded.length();
          let const padding = width > length ? width - length : 0;
          if (!is_left_aligned) out.append_repeated(' ', padding);
          out.append(decoded.view().substring_of_length(0, length));
          if (is_left_aligned) out.append_repeated(' ', padding);
        }
        operand_index++;
        has_consumed_a_conversion = true;
        if (should_stop) break;
        continue;
      }

      append_conversion(out, spec, conv, has_grouping_flag, arg,
                        is_missing_argument, numeric_locale, ec, cxt,
                        exit_status, cxt.scratch_allocator());
      operand_index++;
      has_consumed_a_conversion = true;
    }
  } while (!should_stop && operand_index < operand_count &&
           has_consumed_a_conversion);

  if (store_variable.has_value()) {
    let const target       = store_variable->view();
    let const open_bracket = target.find_character('[');

    if (open_bracket.has_value() && *open_bracket > 0 &&
        target.length >= *open_bracket + 2 && target[target.length - 1] == ']')
    {
      let const array_name = target.substring_of_length(0, *open_bracket);
      let const subscript  = target.substring_of_length(
          *open_bracket + 1, target.length - *open_bracket - 2);

      if ((subscript == "*" || subscript == "@") &&
          !cxt.variable_store().associative_arrays().has(array_name))
      {
        report_soft_builtin_error(ec, cxt,
                                  "'" + *store_variable +
                                      "' does not select one array element");

        return 1;
      }

      let const data_scope = cxt.guard_expanded_subscript(subscript);
      cxt.assign_array_element(array_name, subscript, out.view(),
                               assignment_update_mode::Replace);

      return exit_status;
    }

    cxt.set_shell_variable(target, out.view());

    return exit_status;
  }

  ec.print_to_stdout(out);

  return exit_status;
}

} /* namespace koshka */
