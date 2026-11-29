/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the bc utility. It parses statements, variables,
 * functions, control flow, input and output bases, decimal arithmetic, and the
 * optional math library.
 */

#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../Lexer.hpp"
#include "../base/StaticStringMap.hpp"
#include "../util/Utils.hpp"

KOSHKIT_UTIL_DECL("[-lq] [file ...]",
                  "The bc utility can evaluate decimal arithmetic statements.");

FLAG(BC_MATH_LIBRARY, Bool, 'l', "mathlib", "Enable common math functions.");
FLAG(BC_QUIET, Bool, 'q', "quiet", "Suppress an interactive banner.");

REGISTER_KOSHKIT_UTIL_FLAGS(Bc);

namespace koshka::koshkit {

enum class bc_output_mode : u8
{
  Silent,
  Print,
};

static pure fn
bc_digit_value(char byte) wontthrow -> u32
{
  if (byte >= '0' && byte <= '9') {
    return static_cast<u32>(byte - '0');
  }

  if (byte >= 'A' && byte <= 'F') {
    return static_cast<u32>(byte - 'A' + 10);
  }

  return ~u32{0};
}

static pure fn
bc_find_matching_closer(StringView text,
                        usize      position,
                        char       opener,
                        char       closer) wontthrow -> Maybe<usize>
{
  usize depth = 1;

  while (position < text.length && depth != 0) {
    if (text[position] == opener)
      depth++;
    else if (text[position] == closer)
      depth--;
    position++;
  }

  if (depth != 0) return None;

  return position;
}

/* memory: result uses allocator and is returned to the caller.
   time:   O(text.length). result is no longer than text. */
/* the text of an evaluator message without the prefix that bc adds to its
   variable and function words. */
static fn
strip_bc_prefix(StringView text, Allocator allocator) throws -> String
{
  let const prefix   = StringView{"__bc_"};
  let       result   = String{allocator};
  usize     position = 0;

  while (position < text.length) {
    if (text.substring(position).starts_with(prefix)) {
      position += prefix.length;
      continue;
    }
    result.push(text[position]);
    position++;
  }

  return result;
}

static pure fn
bc_is_stopping_error(const Error &error) wontthrow -> bool
{
  let const message = error.message().view();

  return message == "Division by zero" ||
         message == "Statements and function calls are nested too deeply" ||
         message == "Function calls are nested too deeply";
}

static fn
report_bc_error(const ExecContext &ec,
                EvalContext       &cxt,
                const Error       &error) throws -> void
{
  let const message =
      strip_bc_prefix(error.message().view(), cxt.scratch_allocator());

  if (error.detail_message().is_empty()) {
    report_soft_koshkit_error(ec, cxt, message.view());
    return;
  }

  let const note =
      strip_bc_prefix(error.detail_message(), cxt.scratch_allocator());

  report_soft_koshkit_error(ec, cxt, message.view(), note.view());
}

static fn
bc_strip_comments(StringView program, Allocator allocator) throws
    -> String
{
  let  stripped      = String{allocator};
  bool is_in_comment = false;
  bool is_in_string  = false;

  for (usize position = 0; position < program.length; position++) {
    if (is_in_comment) {
      if (program[position] == '*' && position + 1 < program.length &&
          program[position + 1] == '/')
      {
        is_in_comment = false;
        position++;
      } else if (program[position] == '\n') {
        stripped.push('\n');
      } else {
        stripped.push(' ');
      }

      continue;
    }

    if (!is_in_string && program[position] == '/' &&
        position + 1 < program.length && program[position + 1] == '*')
    {
      is_in_comment = true;
      stripped.push(' ');
      position++;
      continue;
    }

    if (!is_in_string && program[position] == '\\' &&
        position + 1 < program.length && program[position + 1] == '\n')
    {
      position++;
      continue;
    }

    if (!is_in_string && program[position] == '\\' &&
        position + 2 < program.length && program[position + 1] == '\r' &&
        program[position + 2] == '\n')
    {
      position += 2;
      continue;
    }

    if (program[position] == '"') is_in_string = !is_in_string;
    stripped.push(program[position]);
  }

  return stripped;
}

static fn
bc_radix_number(StringView number,
                u32        input_base,
                Allocator  allocator) throws -> String
{
  if (input_base == 10) return String{allocator, number};

  /* e.g. number = "A.F", input_base = 16 gives integer = "A" and
     fraction = "F". translated becomes "(16#A+(16#F*1.0/(16**1)))". */
  let const point = number.find_character('.');
  let const integer =
      point.has_value() ? number.substring_of_length(0, *point) : number;
  let const fraction =
      point.has_value() ? number.substring(*point + 1) : StringView{};
  let translated = String{allocator, "("};

  if (integer.is_empty()) {
    translated += '0';
  } else {
    translated += String::from(input_base, allocator);
    translated += '#';
    translated += integer;
  }

  if (!fraction.is_empty()) {
    translated += "+(";
    translated += String::from(input_base, allocator);
    translated += '#';
    translated += fraction;
    translated += '*';
    translated += "1.";
    translated.append_repeated('0', fraction.length);
    translated += "/(";
    translated += String::from(input_base, allocator);
    translated += "**";
    translated += String::from(fraction.length, allocator);
    translated += "))";
  }

  translated += ')';

  return translated;
}

struct BcCallValue
{
  usize  start;
  usize  end;
  String value;
};

static fn
bc_translate_expression(StringView   expression,
                        u32          input_base,
                        u32          output_base,
                        u32          scale,
                        bool         has_math_library,
                        EvalContext &cxt,
                        Allocator    allocator,
                        const ArrayList<BcCallValue> *calls = nullptr) throws -> String
{
  static constexpr static_string_entry<StringView> MATH_ENTRIES[] = {
      {SSK("a"), "atan"},
      {SSK("c"), "cos" },
      {SSK("e"), "exp" },
      {SSK("l"), "ln"  },
      {SSK("s"), "sin" },
  };
  static constexpr StaticStringMap MATH_FUNCTIONS{MATH_ENTRIES};
  static constexpr PackedStringKey SCALED_FUNCTION_ENTRIES[] = {
      SSK("atan"), SSK("cos"), SSK("exp"), SSK("ln"), SSK("sin"), SSK("sqrt"),
  };
  static constexpr StaticStringSet SCALED_FUNCTIONS{SCALED_FUNCTION_ENTRIES};

  enum class bc_state_variable : u8
  {
    InputBase,
    OutputBase,
    Scale,
  };
  static constexpr static_string_entry<bc_state_variable> STATE_ENTRIES[] = {
      {SSK("ibase"), bc_state_variable::InputBase },
      {SSK("obase"), bc_state_variable::OutputBase},
      {SSK("scale"), bc_state_variable::Scale     },
  };
  static constexpr StaticStringMap STATE_VARIABLES{STATE_ENTRIES};

  static constexpr PackedStringKey NATIVE_FUNCTION_ENTRIES[] = {
      SSK("length"),
      SSK("scale"),
      SSK("sqrt"),
  };
  static constexpr StaticStringSet NATIVE_FUNCTIONS{NATIVE_FUNCTION_ENTRIES};

  let   translated = String{allocator};
  usize position   = 0;
  usize call_index = 0;

  while (position < expression.length) {
    if (calls != nullptr && call_index < calls->count() &&
        (*calls)[call_index].start == position)
    {
      let const &call = (*calls)[call_index++];
      translated += '(';
      translated += call.value.view();
      translated += ')';
      position = call.end;
      continue;
    }

    let const byte = expression[position];

    if (byte == '^') {
      translated += "**";
      position++;
      continue;
    }

    let const do_append_variable = [&](StringView name) throws {
      let variable_name = String{allocator, "__bc_"};

      variable_name += name;
      translated += variable_name.view();
      if (!cxt.variable_store()
               .shell_variables()
               .find(variable_name.view())
               .has_value() &&
          !cxt.variable_store()
               .indexed_arrays()
               .find(variable_name.view())
               .has_value())
      {
        cxt.set_shell_variable(variable_name.view(), "0");
      }
    };

    if ((byte >= '0' && byte <= '9') || (byte >= 'A' && byte <= 'F') ||
        (byte == '.' && position + 1 < expression.length &&
         expression[position + 1] >= '0' && expression[position + 1] <= '9'))
    {
      let const number_start = position;

      while (position < expression.length &&
             ((expression[position] >= '0' && expression[position] <= '9') ||
              (expression[position] >= 'A' && expression[position] <= 'F') ||
              expression[position] == '.'))
      {
        position++;
      }

      let const radix_number = bc_radix_number(
          expression.substring_of_length(number_start, position - number_start),
          input_base, allocator);

      if (input_base == 10)
        translated += radix_number.view();
      else
        translated +=
            cxt.evaluate_calculator_arithmetic_text(radix_number.view());
      continue;
    }

    if (lexer::is_variable_name_start(byte)) {
      let const name_start = position;

      while (position < expression.length &&
             lexer::is_variable_name(expression[position]))
      {
        position++;
      }

      let const name =
          expression.substring_of_length(name_start, position - name_start);
      usize next_position = position;

      while (next_position < expression.length &&
             (expression[next_position] == ' ' ||
              expression[next_position] == '\t'))
      {
        next_position++;
      }

      let const is_function =
          next_position < expression.length && expression[next_position] == '(';
      let const state_variable =
          is_function ? Maybe<bc_state_variable>{} : STATE_VARIABLES.find(name);

      if (state_variable.has_value()) {
        switch (*state_variable) {
        case bc_state_variable::InputBase:
          translated += String::from(input_base, allocator);
          break;

        case bc_state_variable::OutputBase:
          translated += String::from(output_base, allocator);
          break;

        case bc_state_variable::Scale:
          translated += String::from(scale, allocator);
          break;
        }
      } else if (is_function && NATIVE_FUNCTIONS.contains(name)) {
        translated += name;
      } else if (let const math_function = MATH_FUNCTIONS.find(name);
                 is_function && has_math_library && math_function.has_value())
      {
        translated += *math_function;
      } else {
        do_append_variable(name);
      }

      continue;
    }

    /* a lone dot is another spelling of last. */
    if (byte == '.') {
      do_append_variable("last");
      position++;
      continue;
    }

    translated.push(byte);
    position++;
  }

  let scaled = String{allocator};

  /* a function inside the argument of another takes the scale as well. */
  let const do_append_scaled = [&](auto     &&do_self,
                                   StringView text) throws -> void {
    if (os::is_stack_nearly_exhausted())
      throw Error{"Function calls are nested too deeply"};

    usize text_position = 0;

    while (text_position < text.length) {
      usize name_end = text_position;

      while (name_end < text.length && lexer::is_variable_name(text[name_end]))
      {
        name_end++;
      }

      if (name_end == text_position) {
        scaled.push(text[text_position++]);
        continue;
      }

      let const function_name =
          text.substring_of_length(text_position, name_end - text_position);

      if (name_end < text.length && text[name_end] == '(' &&
          SCALED_FUNCTIONS.contains(function_name))
      {
        let const inner_end =
            bc_find_matching_closer(text, name_end + 1, '(', ')');

        if (inner_end.has_value()) {
          scaled += function_name;
          scaled += '(';
          do_self(do_self, text.substring_of_length(name_end + 1,
                                                    *inner_end - name_end - 2));
          scaled += ',';
          scaled += String::from(scale, allocator);
          scaled += ')';
          text_position = *inner_end;
          continue;
        }
      }

      scaled += function_name;
      text_position = name_end;
    }
  };

  do_append_scaled(do_append_scaled, translated.view());

  return scaled;
}

static pure fn
bc_is_assignment(StringView statement) wontthrow -> bool
{
  usize position = 0;

  while (position < statement.length &&
         (statement[position] == ' ' || statement[position] == '\t'))
  {
    position++;
  }

  if (position == statement.length ||
      !lexer::is_variable_name_start(statement[position]))
  {
    return false;
  }

  while (position < statement.length &&
         lexer::is_variable_name(statement[position]))
  {
    position++;
  }

  if (position < statement.length && statement[position] == '[') {
    let const index_end =
        bc_find_matching_closer(statement, position + 1, '[', ']');

    if (!index_end.has_value()) return false;
    position = *index_end;
  }

  while (position < statement.length &&
         (statement[position] == ' ' || statement[position] == '\t'))
  {
    position++;
  }

  if (position >= statement.length) return false;
  /* at this point: a variable name and its balanced index, if any, precede
     position, and statement[position] is not a blank. */
  if (statement[position] == '=')
    return position + 1 == statement.length || statement[position + 1] != '=';

  return position + 1 < statement.length &&
         (statement[position] == '+' || statement[position] == '-' ||
          statement[position] == '*' || statement[position] == '/' ||
          statement[position] == '%' || statement[position] == '^') &&
         statement[position + 1] == '=';
}

static pure fn
bc_register_value(StringView statement, StringView name) wontthrow
    -> Maybe<StringView>
{
  usize position = 0;

  while (position < statement.length &&
         (statement[position] == ' ' || statement[position] == '\t'))
  {
    position++;
  }

  if (!statement.substring(position).starts_with(name)) return {};
  position += name.length;

  while (position < statement.length &&
         (statement[position] == ' ' || statement[position] == '\t'))
  {
    position++;
  }

  if (position >= statement.length || statement[position] != '=') {
    return {};
  }

  if (position + 1 < statement.length && statement[position + 1] == '=') {
    return {};
  }

  position++;

  return statement.substring(position).trim_blanks();
}

static fn
bc_parse_register(StringView   value,
                  u32          input_base,
                  u32          output_base,
                  EvalContext &cxt,
                  Allocator    allocator) throws -> Maybe<u32>
{
  if (value.length == 1) {
    let const digit = bc_digit_value(value[0]);

    if (digit != ~u32{0}) return digit;
  }

  let const translated = bc_translate_expression(value, input_base, output_base,
                                                 0, false, cxt, allocator);
  String    result{allocator};

  try {
    result = cxt.evaluate_calculator_arithmetic_text(translated.view());
  } catch (const Error &error) {
    if (bc_is_stopping_error(error)) throw;
    return {};
  }
  let const parsed = utils::parse_decimal_u64(result.view());

  if (parsed.is_error() || parsed.value() > ~u32{0}) {
    return {};
  }

  return static_cast<u32>(parsed.value());
}

static fn
bc_base_digit(u32 digit) wontthrow -> char
{
  return digit < 10 ? static_cast<char>('0' + digit)
                    : static_cast<char>('A' + digit - 10);
}

/* memory: one String per step in allocator, freed when the arena is released
           to a mark that precedes them.
   time:   two calculator evaluations per output digit of the integer part.
           the fraction loop evaluates once per digit. its digit count is
           ceil(fraction_digits * ln(10) / ln(output_base)). */
static fn
bc_format_in_base(StringView   decimal,
                  u32          output_base,
                  EvalContext &cxt,
                  Allocator    allocator) throws -> String
{
  if (output_base == 10) return String{allocator, decimal};

  bool is_negative = !decimal.is_empty() && decimal[0] == '-';

  if (is_negative) decimal = decimal.substring(1);

  let const point   = decimal.find_character('.');
  let       integer = String{allocator, point.has_value()
                                            ? decimal.substring_of_length(0, *point)
                                            : decimal};

  if (integer.is_empty()) integer += '0';

  let reversed = String{allocator};

  /* e.g. decimal = "10", output_base = 2
       integer "10": remainder "0", integer becomes "5"
       integer "5":  remainder "1", integer becomes "2"
       integer "2":  remainder "0", integer becomes "1"
       integer "1":  remainder "1", integer becomes "0"
       reversed "0101" is written back to front, giving "1010". */
  while (integer.view() != "0") {
    let expression = String{allocator, "("};

    expression += integer.view();
    expression += ")%";
    expression += String::from(output_base, allocator);

    let const remainder =
        cxt.evaluate_calculator_arithmetic_text(expression.view());
    let const digit = utils::parse_decimal_u64(remainder.view());

    if (digit.is_error() || digit.value() >= output_base) {
      throw std::bad_alloc{};
    }

    reversed.push(bc_base_digit(static_cast<u32>(digit.value())));
    expression = String{allocator, "("};
    expression += integer.view();
    expression += ")/";
    expression += String::from(output_base, allocator);
    integer = cxt.evaluate_calculator_arithmetic_text(expression.view());
  }

  let formatted = String{allocator};

  if (is_negative) formatted += '-';
  if (reversed.is_empty()) {
    formatted += '0';
  } else {
    for (usize position = reversed.count(); position > 0; position--)
      formatted += reversed[position - 1];
  }

  if (!point.has_value()) return formatted;

  let const fraction_digits = decimal.length - *point - 1;

  if (fraction_digits == 0) return formatted;
  /* at this point: decimal has no leading '-' and at least one digit after
     its '.', and formatted holds the sign and the integer digits. */

  let const output_digit_count =
      static_cast<usize>(ceil(static_cast<double>(fraction_digits) * log(10.0) /
                              log(static_cast<double>(output_base))));
  let fraction = String{allocator, "0."};

  fraction += decimal.substring(*point + 1);
  formatted += '.';

  for (usize position = 0; position < output_digit_count; position++) {
    let expression = String{allocator, "("};

    expression += fraction.view();
    expression += ")*";
    expression += String::from(output_base, allocator);

    let const product =
        cxt.evaluate_calculator_arithmetic_text(expression.view());
    let const product_point = product.find_character('.');
    let const whole         = product_point.has_value()
                                  ? product.substring_of_length(0, *product_point)
                                  : product.view();
    let const digit         = utils::parse_decimal_u64(whole);

    if (digit.is_error() || digit.value() >= output_base) {
      throw std::bad_alloc{};
    }

    formatted += bc_base_digit(static_cast<u32>(digit.value()));
    fraction = String{allocator, "0"};
    if (product_point.has_value())
      fraction += product.substring(*product_point);
  }

  return formatted;
}

struct BcFunctionParameter
{
  explicit BcFunctionParameter(Allocator allocator) : name(allocator) {}

  String name;
  bool   is_array{false};
};

struct BcFunction
{
  explicit BcFunction(Allocator allocator)
      : name(allocator), parameters(allocator), body(allocator)
  {}

  String                         name;
  ArrayList<BcFunctionParameter> parameters;
  String                         body;
};

struct BcFunctionArgument
{
  explicit BcFunctionArgument(Allocator allocator)
      : scalar(allocator), array(allocator)
  {}

  String            scalar;
  ArrayList<String> array;
};

struct BcRuntime
{
  explicit BcRuntime(Allocator allocator)
      : functions(allocator), return_value(allocator)
  {}

  u32                   scale{0};
  u32                   input_base{10};
  u32                   output_base{10};
  i32                   status{0};
  bool                  has_math_library{false};
  usize                 statement_depth{0};
  ArrayList<BcFunction> functions;
  String                return_value;
};

enum class bc_flow : u8
{
  Normal,
  Break,
  Return,
  Quit,
};

static constexpr static_string_entry<bc_flow> BC_CONTROL_FLOW_ENTRIES[] = {
    {SSK("break"), bc_flow::Break},
    {SSK("quit"),  bc_flow::Quit },
};
static constexpr StaticStringMap BC_CONTROL_FLOW{BC_CONTROL_FLOW_ENTRIES};

static fn
bc_run_program(StringView         program,
               const ExecContext &ec,
               EvalContext       &cxt,
               BcRuntime         &runtime) throws -> bc_flow;

static fn
bc_translate_program_expression(StringView         expression,
                                const ExecContext &ec,
                                EvalContext       &cxt,
                                BcRuntime         &runtime,
                                Allocator          allocator) throws -> String;

static fn
bc_group_nested_assignment(StringView expression,
                           Allocator  allocator) throws -> String
{
  usize depth      = 0;
  usize name_start = 0;
  /* e.g. expression = "3 + x += 2": name_start is 4 and name_end is 5. the
     '+' at index 6 follows the space at index 5, so the result is
     "3 + " + "(" + "x += 2" + ")", which is "3 + (x += 2)". */
  usize name_end = 0;

  for (usize position = 0; position < expression.length; position++) {
    if (expression[position] == '(' || expression[position] == '[') {
      depth++;
      continue;
    }

    if ((expression[position] == ')' || expression[position] == ']') &&
        depth != 0)
    {
      depth--;
      continue;
    }

    if (depth == 0 && lexer::is_variable_name_start(expression[position])) {
      name_start = position;

      while (position < expression.length &&
             lexer::is_variable_name(expression[position]))
      {
        position++;
      }

      name_end = position;
      position--;
      continue;
    }

    if (depth != 0 || position + 1 >= expression.length ||
        expression[position + 1] != '=' ||
        (expression[position] != '+' && expression[position] != '-' &&
         expression[position] != '*' && expression[position] != '/' &&
         expression[position] != '%' && expression[position] != '^'))
    {
      continue;
    }

    usize previous = position;

    while (previous > 0 && (expression[previous - 1] == ' ' ||
                            expression[previous - 1] == '\t'))
    {
      previous--;
    }

    if (previous != name_end) continue;

    usize prefix_end = name_start;

    while (prefix_end > 0 && (expression[prefix_end - 1] == ' ' ||
                              expression[prefix_end - 1] == '\t'))
    {
      prefix_end--;
    }

    if (prefix_end == 0) continue;
    /* at this point: the variable name spans name_start to name_end, the
       operator at position follows it after blanks, and a non-blank byte
       precedes name_start. */

    let grouped =
        String{allocator, expression.substring_of_length(0, name_start)};

    grouped += '(';
    grouped += expression.substring(name_start);
    grouped += ')';

    return grouped;
  }

  return String{allocator, expression};
}

static fn
bc_evaluate_text(StringView         expression,
                 EvalContext       &cxt,
                 BcRuntime         &runtime,
                 const ExecContext &ec) throws -> String
{
  let const allocator = cxt.scratch_allocator();
  let const grouped   = bc_group_nested_assignment(expression, allocator);
  let const translated =
      bc_translate_program_expression(grouped.view(), ec, cxt, runtime, allocator);

  return cxt.evaluate_bc_arithmetic_text(translated.view(), runtime.scale);
}

static fn
bc_print_result(String             result,
                const ExecContext &ec,
                EvalContext       &cxt,
                BcRuntime         &runtime,
                bool               is_print_statement = false) throws -> void
{
  let const allocator = cxt.scratch_allocator();
  bool      is_zero   = true;

  if (!is_print_statement) cxt.set_shell_variable("__bc_last", result.view());

  for (usize position = 0; position < result.count(); position++) {
    if (result[position] != '0' && result[position] != '.' &&
        result[position] != '-')
    {
      is_zero = false;
      break;
    }
  }

  if (is_zero) result = String{allocator, "0"};
  result =
      bc_format_in_base(result.view(), runtime.output_base, cxt, allocator);
  if (result.length() > 1 && result[0] == '0' && result[1] == '.') {
    result = String{allocator, result.view().substring(1)};
  } else if (result.length() > 2 && result[0] == '-' && result[1] == '0' &&
             result[2] == '.')
  {
    let formatted = String{allocator, "-"};

    formatted += result.view().substring(2);
    result = steal(formatted);
  }

  constexpr usize OUTPUT_LINE_LENGTH = 68;
  let             output             = String{allocator};
  usize           position           = 0;

  /* e.g. result.length() is 150. the loop writes bytes 0 through 67, then
     bytes 68 through 135, each followed by a backslash and a newline. at
     position 136, 150 - 136 is 14, which is not greater than 68, so the
     remaining 14 bytes are written. */
  while (result.length() - position > OUTPUT_LINE_LENGTH) {
    output += result.view().substring_of_length(position, OUTPUT_LINE_LENGTH);
    output += "\\\n";
    position += OUTPUT_LINE_LENGTH;
  }

  output += result.view().substring(position);
  if (!is_print_statement) output += '\n';
  ec.print_to_stdout(output);
}

static fn
bc_find_function(BcRuntime &runtime, StringView name) wontthrow -> BcFunction *
{
  for (let &function : runtime.functions) {
    if (function.name.view() == name) return &function;
  }

  return nullptr;
}

static fn
bc_define_function(StringView statement,
                   BcRuntime &runtime,
                   Allocator  allocator) throws -> bool
{
  if (!statement.starts_with("define") ||
      (statement.length > 6 && statement[6] != ' ' && statement[6] != '\t'))
  {
    return false;
  }

  usize position = 6;

  while (position < statement.length &&
         (statement[position] == ' ' || statement[position] == '\t'))
  {
    position++;
  }

  if (position >= statement.length ||
      !lexer::is_variable_name_start(statement[position]))
  {
    return false;
  }

  let const name_start = position;

  while (position < statement.length &&
         lexer::is_variable_name(statement[position]))
  {
    position++;
  }

  let const name =
      statement.substring_of_length(name_start, position - name_start);

  while (position < statement.length &&
         (statement[position] == ' ' || statement[position] == '\t'))
  {
    position++;
  }

  if (position >= statement.length || statement[position] != '(') {
    return false;
  }

  let const parameter_start = ++position;
  let const parameter_end =
      bc_find_matching_closer(statement, parameter_start, '(', ')');

  if (!parameter_end.has_value()) return false;
  position = *parameter_end;

  let const parameters = statement.substring_of_length(
      parameter_start, position - parameter_start - 1);

  while (position < statement.length &&
         (statement[position] == ' ' || statement[position] == '\t' ||
          statement[position] == '\n'))
  {
    position++;
  }

  if (position >= statement.length || statement[position] != '{') {
    return false;
  }

  let const body_start = ++position;
  let const body_end = bc_find_matching_closer(statement, body_start, '{', '}');

  if (!body_end.has_value() ||
      !statement.substring(*body_end).trim_blanks().is_empty())
  {
    return false;
  }

  position = *body_end;

  /* at this point: statement has the form "define name(parameters) {body}",
     the braces are balanced, and only blanks follow the closing brace. */
  BcFunction function{allocator};

  function.name = String{allocator, name};
  function.body = String{allocator, statement.substring_of_length(
                                        body_start, position - body_start - 1)};

  usize part_start = 0;

  for (usize part_end = 0; part_end <= parameters.length; part_end++) {
    if (part_end != parameters.length && parameters[part_end] != ',') {
      continue;
    }

    let parameter =
        parameters.substring_of_length(part_start, part_end - part_start)
            .trim_blanks();

    part_start = part_end + 1;

    if (parameter.is_empty()) continue;

    BcFunctionParameter parsed{allocator};

    if (parameter.length >= 2 && parameter[parameter.length - 2] == '[' &&
        parameter[parameter.length - 1] == ']')
    {
      parsed.is_array = true;
      parameter =
          parameter.substring_of_length(0, parameter.length - 2).trim_blanks();
    }

    if (parameter.is_empty()) return false;
    parsed.name = String{allocator, parameter};
    function.parameters.push(steal(parsed));
  }

  if (let *existing = bc_find_function(runtime, name); existing != nullptr)
    *existing = steal(function);
  else
    runtime.functions.push(steal(function));

  return true;
}

static fn
bc_declare_auto(StringView   statement,
                EvalContext &cxt,
                Allocator    allocator) throws -> bool
{
  if (!statement.starts_with("auto") ||
      (statement.length > 4 && statement[4] != ' ' && statement[4] != '\t'))
  {
    return false;
  }

  let const declarations = statement.substring(4);
  usize     part_start   = 0;

  for (usize part_end = 0; part_end <= declarations.length; part_end++) {
    if (part_end != declarations.length && declarations[part_end] != ',') {
      continue;
    }

    let name =
        declarations.substring_of_length(part_start, part_end - part_start)
            .trim_blanks();

    part_start = part_end + 1;

    if (name.is_empty()) continue;

    bool is_array = false;

    if (name.length >= 2 && name[name.length - 2] == '[' &&
        name[name.length - 1] == ']')
    {
      is_array = true;
      name     = name.substring_of_length(0, name.length - 2).trim_blanks();
    }

    let translated = String{allocator, "__bc_"};

    translated += name;
    cxt.declare_local(translated.view(), true);
    if (is_array)
      cxt.set_indexed_array(translated.view(),
                            ArrayList<String>{heap_allocator()});
    else
      cxt.set_shell_variable(translated.view(), "0");
  }

  return true;
}

static fn
bc_evaluate_function_call(StringView         statement,
                          const ExecContext &ec,
                          EvalContext       &cxt,
                          BcRuntime         &runtime) throws -> Maybe<String>
{
  usize position = 0;

  if (statement.is_empty() ||
      !lexer::is_variable_name_start(statement[position]))
  {
    return {};
  }

  let const name_start = position;

  while (position < statement.length &&
         lexer::is_variable_name(statement[position]))
  {
    position++;
  }

  let const name =
      statement.substring_of_length(name_start, position - name_start);
  let *function = bc_find_function(runtime, name);

  if (function == nullptr) return {};

  while (position < statement.length &&
         (statement[position] == ' ' || statement[position] == '\t'))
  {
    position++;
  }

  if (position >= statement.length || statement[position] != '(') {
    return {};
  }

  let const arguments_start = ++position;
  let const arguments_end =
      bc_find_matching_closer(statement, arguments_start, '(', ')');

  if (!arguments_end.has_value() ||
      !statement.substring(*arguments_end).trim_blanks().is_empty())
  {
    return {};
  }

  position = *arguments_end;

  let const arguments_text = statement.substring_of_length(
      arguments_start, position - arguments_start - 1);
  let   arguments  = ArrayList<StringView>{cxt.scratch_allocator()};
  usize part_start = 0;
  usize depth      = 0;

  for (usize part_end = 0; part_end <= arguments_text.length; part_end++) {
    if (part_end != arguments_text.length) {
      if (arguments_text[part_end] == '(' || arguments_text[part_end] == '[') {
        depth++;
      } else if ((arguments_text[part_end] == ')' ||
                  arguments_text[part_end] == ']') &&
                 depth != 0)
      {
        depth--;
      }
    }

    if (part_end != arguments_text.length &&
        (arguments_text[part_end] != ',' || depth != 0))
    {
      continue;
    }

    let const argument =
        arguments_text.substring_of_length(part_start, part_end - part_start)
            .trim_blanks();

    part_start = part_end + 1;

    if (!argument.is_empty()) arguments.push(argument);
  }

  if (arguments.count() != function->parameters.count()) {
    throw ErrorWithDetails{"Wrong number of arguments for '" + name + "'",
                           "The function requires " +
                               String::from(function->parameters.count(),
                                            cxt.scratch_allocator()) +
                               " arguments"};
  }

  /* at this point: function points to the BcFunction for name, and
     arguments holds one non-empty StringView per parameter. */
  let prepared = ArrayList<BcFunctionArgument>{cxt.scratch_allocator()};

  for (usize index = 0; index < function->parameters.count(); index++) {
    BcFunctionArgument argument{cxt.scratch_allocator()};
    let const          source = arguments[index];

    if (function->parameters[index].is_array) {
      let source_name = source;

      if (source_name.length >= 2 &&
          source_name[source_name.length - 2] == '[' &&
          source_name[source_name.length - 1] == ']')
      {
        source_name = source_name.substring_of_length(0, source_name.length - 2)
                          .trim_blanks();
      }

      let translated = String{cxt.scratch_allocator(), "__bc_"};

      translated += source_name;
      if (let const array =
              cxt.variable_store().indexed_arrays().find(translated.view());
          array.has_value())
        argument.array = array->clone();
    } else {
      argument.scalar = bc_evaluate_text(source, cxt, runtime, ec);
      function        = bc_find_function(runtime, name);
    }

    prepared.push(steal(argument));
  }

  cxt.enter_function_scope();
  defer { cxt.leave_function_scope(); };

  for (usize index = 0; index < function->parameters.count(); index++) {
    let translated = String{cxt.scratch_allocator(), "__bc_"};

    translated += function->parameters[index].name.view();
    cxt.declare_local(translated.view(), true);
    if (function->parameters[index].is_array)
      cxt.set_indexed_array(translated.view(), steal(prepared[index].array));
    else
      cxt.set_shell_variable(translated.view(), prepared[index].scalar.view());
  }

  let saved_return = runtime.return_value.clone();

  runtime.return_value.clear();

  let const body   = function->body.clone();
  let const flow   = bc_run_program(body.view(), ec, cxt, runtime);
  let       result = flow == bc_flow::Return ? runtime.return_value.clone()
                                             : String{cxt.scratch_allocator(), "0"};

  runtime.return_value = steal(saved_return);

  return result;
}

static fn
bc_translate_program_expression(StringView         expression,
                                const ExecContext &ec,
                                EvalContext       &cxt,
                                BcRuntime         &runtime,
                                Allocator          allocator) throws -> String
{
  let   calls = ArrayList<BcCallValue>{allocator};
  usize position = 0;

  while (!runtime.functions.is_empty() && position < expression.length) {
    if (!lexer::is_variable_name_start(expression[position])) {
      position++;
      continue;
    }

    let const name_start = position;

    while (position < expression.length &&
           lexer::is_variable_name(expression[position]))
    {
      position++;
    }

    let const name =
        expression.substring_of_length(name_start, position - name_start);
    usize opening_position = position;

    while (opening_position < expression.length &&
           (expression[opening_position] == ' ' ||
            expression[opening_position] == '\t'))
    {
      opening_position++;
    }

    if (bc_find_function(runtime, name) == nullptr ||
        opening_position >= expression.length ||
        expression[opening_position] != '(')
    {
      continue;
    }

    let const matched_call_end =
        bc_find_matching_closer(expression, opening_position + 1, '(', ')');

    if (!matched_call_end.has_value()) {
      continue;
    }

    let const call_end = *matched_call_end;

    /* at this point: name is a defined function, and call_end is one past
       the ')' that matches the '(' at opening_position. */

    let result = bc_evaluate_function_call(
        expression.substring_of_length(name_start, call_end - name_start), ec,
        cxt, runtime);

    if (result.has_value()) {
      calls.push({name_start, call_end, steal(*result)});
      position = call_end;
    }
  }

  return bc_translate_expression(expression, runtime.input_base, runtime.output_base,
                                 runtime.scale, runtime.has_math_library, cxt,
                                 allocator, &calls);
}

static fn
bc_try_function_call(StringView         statement,
                     const ExecContext &ec,
                     EvalContext       &cxt,
                     BcRuntime         &runtime,
                     bc_output_mode     output_mode) throws -> bool
{
  Maybe<String> result{};

  try {
    result = bc_evaluate_function_call(statement, ec, cxt, runtime);
  } catch (const Error &error) {
    if (bc_is_stopping_error(error)) throw;
    report_bc_error(ec, cxt, error);
    runtime.status = 1;
    return true;
  }

  if (!result.has_value()) return false;
  if (output_mode == bc_output_mode::Print)
    bc_print_result(steal(*result), ec, cxt, runtime);

  return true;
}

static fn
bc_execute_simple(StringView         statement,
                  const ExecContext &ec,
                  EvalContext       &cxt,
                  BcRuntime         &runtime,
                  bc_output_mode     output_mode) throws -> void
{
  let const allocator = cxt.scratch_allocator();

  if (statement.length >= 2 && statement[0] == '"' &&
      statement[statement.length - 1] == '"')
  {
    if (output_mode == bc_output_mode::Print)
      ec.print_to_stdout(
          statement.substring_of_length(1, statement.length - 2));

    return;
  }

  if (bc_try_function_call(statement, ec, cxt, runtime, output_mode)) return;

  if (let const value = bc_register_value(statement, "ibase");
      value.has_value())
  {
    let const parsed = bc_parse_register(*value, runtime.input_base,
                                         runtime.output_base, cxt, allocator);

    if (!parsed.has_value() || *parsed < 2 || *parsed > 16) {
      report_soft_koshkit_error(
          ec, cxt, "Invalid ibase",
          "The ibase must evaluate to an integer from 2 through 16");
      runtime.status = 1;
    } else {
      runtime.input_base = *parsed;
    }

    return;
  }

  if (let const value = bc_register_value(statement, "obase");
      value.has_value())
  {
    let const parsed = bc_parse_register(*value, runtime.input_base,
                                         runtime.output_base, cxt, allocator);

    if (!parsed.has_value() || *parsed < 2 || *parsed > 16) {
      report_soft_koshkit_error(
          ec, cxt, "Invalid obase",
          "The obase must evaluate to an integer from 2 through 16");
      runtime.status = 1;
    } else {
      runtime.output_base = *parsed;
    }

    return;
  }

  if (let const value = bc_register_value(statement, "scale");
      value.has_value())
  {
    let const parsed = bc_parse_register(*value, runtime.input_base,
                                         runtime.output_base, cxt, allocator);

    if (!parsed.has_value() || *parsed > 100000) {
      report_soft_koshkit_error(
          ec, cxt, "Invalid scale",
          "The scale must evaluate to an integer from 0 through 100000");
      runtime.status = 1;
    } else {
      runtime.scale = *parsed;
    }

    return;
  }

  /* at this point: statement is not a quoted string, a function call, or an
     ibase, obase, or scale assignment. */

  try {
    let result = bc_evaluate_text(statement, cxt, runtime, ec);

    if (output_mode != bc_output_mode::Print || bc_is_assignment(statement)) {
      return;
    }

    bc_print_result(steal(result), ec, cxt, runtime);
  } catch (const Error &error) {
    if (bc_is_stopping_error(error)) throw;
    report_bc_error(ec, cxt, error);
    runtime.status = 1;
  }
}

static fn
bc_condition_is_true(StringView         condition,
                     const ExecContext &ec,
                     EvalContext       &cxt,
                     BcRuntime         &runtime) throws -> bool
{
  let const allocator = cxt.scratch_allocator();
  let const translated =
      bc_translate_program_expression(condition, ec, cxt, runtime, allocator);
  let expression = String{allocator, "("};

  expression += translated.view();
  expression += ")!=0";

  return cxt.evaluate_bc_arithmetic_text(expression.view(), runtime.scale) !=
         "0";
}

static fn
bc_control_parts(StringView  statement,
                 StringView  keyword,
                 StringView &header,
                 StringView &body) wontthrow -> bool
{
  if (!statement.starts_with(keyword)) return false;

  usize position = keyword.length;

  while (position < statement.length &&
         (statement[position] == ' ' || statement[position] == '\t'))
  {
    position++;
  }

  if (position >= statement.length || statement[position] != '(') {
    return false;
  }

  let const header_start = ++position;
  let const header_end =
      bc_find_matching_closer(statement, header_start, '(', ')');

  if (!header_end.has_value()) return false;
  position = *header_end;
  header =
      statement.substring_of_length(header_start, position - header_start - 1);
  body = statement.substring(position).trim_blanks();

  /* at this point: the parentheses after keyword are balanced, header is
     the text between them, and body is the trimmed text after them. */
  return !body.is_empty();
}

static pure fn
bc_is_keyword_at(StringView text, usize position, StringView keyword) wontthrow
    -> bool
{
  if (!text.substring(position).starts_with(keyword)) return false;
  if (position != 0 && lexer::is_variable_name(text[position - 1])) {
    return false;
  }

  let const end = position + keyword.length;

  return end == text.length || !lexer::is_variable_name(text[end]);
}

/* finds the else of the if whose body starts text. a nested if in the body
   claims the first else that follows it. */
static pure fn
bc_find_else(StringView text) wontthrow -> Maybe<usize>
{
  usize depth        = 0;
  usize nested_count = 0;
  bool  is_in_string = false;

  for (usize position = 0; position < text.length; position++) {
    let const byte = text[position];

    if (byte == '"') is_in_string = !is_in_string;
    if (is_in_string) continue;

    if (byte == '(' || byte == '{') {
      depth++;
    } else if ((byte == ')' || byte == '}') && depth != 0) {
      depth--;
    } else if (depth == 0 && bc_is_keyword_at(text, position, "if")) {
      nested_count++;
    } else if (depth == 0 && bc_is_keyword_at(text, position, "else")) {
      if (nested_count == 0) return position;
      nested_count--;
    }
  }

  return None;
}

static fn
bc_print_string(StringView         text,
                const ExecContext &ec,
                Allocator          allocator) throws -> void
{
  let output = String{allocator};

  for (usize position = 0; position < text.length; position++) {
    if (text[position] != '\\' || position + 1 == text.length) {
      output += text[position];
      continue;
    }

    switch (text[++position]) {
    case 'a':  output += '\a'; break;
    case 'b':  output += '\b'; break;
    case 'f':  output += '\f'; break;
    case 'n':  output += '\n'; break;
    case 'q':  output += '"'; break;
    case 'r':  output += '\r'; break;
    case 't':  output += '\t'; break;
    case '\\': output += '\\'; break;
    default:   output += '\\'; output += text[position];
    }
  }

  ec.print_to_stdout(output);
}

/* the items of print are separated by commas at the top level. */
static fn
bc_execute_print(StringView         items,
                 const ExecContext &ec,
                 EvalContext       &cxt,
                 BcRuntime         &runtime) throws -> void
{
  usize depth        = 0;
  usize item_start   = 0;
  bool  is_in_string = false;

  for (usize position = 0; position <= items.length; position++) {
    if (position != items.length) {
      let const byte = items[position];

      if (byte == '"') is_in_string = !is_in_string;
      if (!is_in_string && (byte == '(' || byte == '[')) {
        depth++;
      }

      if (!is_in_string && (byte == ')' || byte == ']') && depth != 0) {
        depth--;
      }

      if (is_in_string || depth != 0 || byte != ',') {
        continue;
      }
    }

    let const item =
        items.substring_of_length(item_start, position - item_start)
            .trim_blanks();

    item_start = position + 1;

    if (item.length >= 2 && item[0] == '"' && item[item.length - 1] == '"') {
      bc_print_string(item.substring_of_length(1, item.length - 2), ec,
                      cxt.scratch_allocator());
      continue;
    }

    try {
      bc_print_result(bc_evaluate_text(item, cxt, runtime, ec), ec, cxt,
                      runtime, true);
    } catch (const Error &error) {
      if (bc_is_stopping_error(error)) throw;
      report_bc_error(ec, cxt, error);
      runtime.status = 1;

      return;
    }
  }
}

static fn
bc_execute_statement(StringView         statement,
                     const ExecContext &ec,
                     EvalContext       &cxt,
                     BcRuntime         &runtime) throws -> bc_flow
{
  static constexpr usize MAX_STATEMENT_DEPTH = 2048;

  runtime.statement_depth++;
  defer { runtime.statement_depth--; };

  if (runtime.statement_depth > MAX_STATEMENT_DEPTH ||
      os::is_stack_nearly_exhausted())
  {
    throw Error{"Statements and function calls are nested too deeply"};
  }

  statement = statement.trim_blanks();
  if (statement.is_empty()) return bc_flow::Normal;
  if (let const flow = BC_CONTROL_FLOW.find(statement); flow.has_value())
    return *flow;
  if (bc_define_function(statement, runtime, cxt.scratch_allocator()))
    return bc_flow::Normal;
  if (bc_declare_auto(statement, cxt, cxt.scratch_allocator()))
    return bc_flow::Normal;
  if (statement.starts_with("return") &&
      (statement.length == 6 || statement[6] == ' ' || statement[6] == '\t' ||
       statement[6] == '('))
  {
    let value = statement.substring(6).trim_blanks();

    if (value.length >= 2 && value[0] == '(' && value[value.length - 1] == ')')
    {
      usize depth    = 0;
      usize position = 0;

      for (; position < value.length - 1; position++) {
        if (value[position] == '(')
          depth++;
        else if (value[position] == ')')
          depth--;

        if (depth == 0) break;
      }

      if (position == value.length - 1) {
        value = value.substring_of_length(1, value.length - 2).trim_blanks();
      }
    }

    runtime.return_value = value.is_empty()
                               ? String{cxt.scratch_allocator(), "0"}
                               : bc_evaluate_text(value, cxt, runtime, ec);

    return bc_flow::Return;
  }

  if (statement.length >= 2 && statement[0] == '{' &&
      statement[statement.length - 1] == '}')
  {
    return bc_run_program(
        statement.substring_of_length(1, statement.length - 2), ec, cxt,
        runtime);
  }

  StringView header;
  StringView body;

  if (statement.length > 5 && bc_is_keyword_at(statement, 0, "print")) {
    bc_execute_print(statement.substring(5), ec, cxt, runtime);

    return bc_flow::Normal;
  }

  if (bc_control_parts(statement, "if", header, body)) {
    let const else_position = bc_find_else(body);
    let const true_branch   = else_position.has_value()
                                  ? body.substring_of_length(0, *else_position)
                                  : body;

    if (bc_condition_is_true(header, ec, cxt, runtime)) {
      return bc_execute_statement(true_branch, ec, cxt, runtime);
    }

    if (!else_position.has_value()) return bc_flow::Normal;

    return bc_execute_statement(body.substring(*else_position + 4), ec, cxt,
                                runtime);
  }

  if (bc_control_parts(statement, "while", header, body)) {
    while (bc_condition_is_true(header, ec, cxt, runtime)) {
      let const flow = bc_execute_statement(body, ec, cxt, runtime);

      if (flow == bc_flow::Break) break;
      if (flow != bc_flow::Normal) return flow;
      if (os::INTERRUPT_REQUESTED) return bc_flow::Quit;
    }

    return bc_flow::Normal;
  }

  if (bc_control_parts(statement, "for", header, body)) {
    StringView parts[3];
    usize      part_count = 0;
    usize      part_start = 0;
    usize      depth      = 0;

    for (usize position = 0; position <= header.length; position++) {
      if (position != header.length) {
        if (header[position] == '(') {
          depth++;
        } else if (header[position] == ')' && depth != 0) {
          depth--;
        }
      }

      if (position != header.length && (header[position] != ';' || depth != 0))
      {
        continue;
      }

      if (part_count == 3) {
        part_count++;
        break;
      }
      parts[part_count++] =
          header.substring_of_length(part_start, position - part_start)
              .trim_blanks();
      part_start = position + 1;
    }

    if (part_count != 3) {
      report_soft_koshkit_error(
          ec, cxt, "Invalid for statement",
          "The for statement requires three clauses separated by semicolons");
      runtime.status = 1;
      return bc_flow::Normal;
    }
    /* at this point: parts holds the three trimmed clauses of header, and
       parts[1] is empty when the condition is omitted. */
    if (!parts[0].is_empty())
      bc_execute_simple(parts[0], ec, cxt, runtime, bc_output_mode::Silent);

    while (parts[1].is_empty() ||
           bc_condition_is_true(parts[1], ec, cxt, runtime))
    {
      let const flow = bc_execute_statement(body, ec, cxt, runtime);

      if (flow == bc_flow::Break) break;
      if (flow != bc_flow::Normal) return flow;
      if (!parts[2].is_empty())
        bc_execute_simple(parts[2], ec, cxt, runtime, bc_output_mode::Silent);
      if (os::INTERRUPT_REQUESTED) return bc_flow::Quit;
    }

    return bc_flow::Normal;
  }

  bc_execute_simple(statement, ec, cxt, runtime, bc_output_mode::Print);

  return bc_flow::Normal;
}

/* memory: none allocated here. statements are StringView slices, and
           bc_execute_statement() allocates in the scratch arena.
   time:   O(program.length) to split statements, plus the execution of each
           statement. A braced body of while or for is split again on every
           iteration. */
static fn
bc_run_program(StringView         program,
               const ExecContext &ec,
               EvalContext       &cxt,
               BcRuntime         &runtime) throws -> bc_flow
{
  usize statement_start   = 0;
  usize parenthesis_depth = 0;
  usize brace_depth       = 0;
  bool  is_in_string      = false;

  for (usize position = 0; position <= program.length; position++) {
    if (position != program.length) {
      let const byte = program[position];

      if (byte == '"') is_in_string = !is_in_string;
      if (!is_in_string) {
        if (byte == '(') {
          parenthesis_depth++;
        } else if (byte == ')' && parenthesis_depth != 0) {
          parenthesis_depth--;
        } else if (byte == '{') {
          brace_depth++;
        } else if (byte == '}' && brace_depth != 0) {
          brace_depth--;
        }
      }

      if (is_in_string || parenthesis_depth != 0 || brace_depth != 0 ||
          (byte != ';' && byte != '\n'))
      {
        continue;
      }

      /* an else on a later line continues the statement. */
      if (byte == '\n') {
        usize next_position = position;

        while (next_position < program.length &&
               (program[next_position] == ' ' ||
                program[next_position] == '\t' ||
                program[next_position] == '\n'))
        {
          next_position++;
        }

        if (bc_is_keyword_at(program, next_position, "else")) continue;
      }
    }

    let const statement =
        program.substring_of_length(statement_start, position - statement_start)
            .trim_blanks();

    statement_start = position + 1;

    let const flow = bc_execute_statement(statement, ec, cxt, runtime);

    if (flow != bc_flow::Normal) return flow;
  }

  return bc_flow::Normal;
}

fn
Bc::execute(const ExecContext               &ec,
            EvalContext                     &cxt,
            const ArrayList<String>         &args,
            const ArrayList<SourceLocation> &arg_locations) const throws
    -> i32
{
  KOSHKIT_PARSE_OPERANDS_OR_HELP(args, arg_locations);

  let sources =
      source_list_from_operands(operands, cxt.scratch_allocator());
  if (!sources.find(StringView{"-"}).has_value()) sources.push(StringView{"-"});
  String program{cxt.scratch_allocator()};

  let const visit = visit_ordered_sources(
      ec, sources, cxt.scratch_allocator(),
      [&](usize source_index, const Maybe<String> &content) throws {
        if (!content.has_value()) {
          KOSHKIT_REPORT_PATH_ERROR("read", sources[source_index]);

          return false;
        }

        program += content->view();
        program += '\n';

        return true;
      });

  if (visit == source_visit_result::Interrupted) return 130;
  if (visit == source_visit_result::Stopped) return 1;

  /* at this point: every source was read, and program holds the text of
     each one followed by a newline. */
  program = bc_strip_comments(program.view(), cxt.scratch_allocator());

  BcRuntime runtime{cxt.scratch_allocator()};

  runtime.has_math_library = FLAG_BC_MATH_LIBRARY.is_enabled();
  if (runtime.has_math_library) runtime.scale = 20;
  bc_flow flow;
  try {
    flow = bc_run_program(program.view(), ec, cxt, runtime);
  } catch (const Error &error) {
    if (!bc_is_stopping_error(error)) throw;
    report_bc_error(ec, cxt, error);
    return 1;
  }

  if (os::INTERRUPT_REQUESTED) return 130;
  if (flow == bc_flow::Break || flow == bc_flow::Return) {
    report_soft_koshkit_error(ec, cxt,
                              "Break or return outside a loop or function",
                              "The program stops at this statement");
    runtime.status = 1;
  }

  return runtime.status;
}

} /* namespace koshka::koshkit */
