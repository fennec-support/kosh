/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the tabs utility. It parses regular or explicit
 * increasing tab stops and emits terminal control sequences that clear and
 * install those stops.
 */

#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../util/Utils.hpp"

KOSHKIT_UTIL_DECL("[tabstop-list]", "Set terminal tab stops.");

REGISTER_KOSHKIT_UTIL_FLAGS(Tabs, {.should_accept_unknown_flag_operand = true});

namespace koshka::koshkit {

fn
Tabs::execute(const ExecContext               &ec,
              EvalContext                     &cxt,
              const ArrayList<String>         &args,
              const ArrayList<SourceLocation> &arg_locations) const throws -> i32
{
  KOSHKIT_PARSE_OPERANDS_OR_HELP(args, arg_locations);

  if (operands.count() > 1) {
    KOSHKIT_REPORT_ERROR_AT(
        operand_locations[1], "Extra operand '" + operands[1] + "'",
        "Provide one tab interval, stop list, or template name");

    return 1;
  }

  static constexpr static_string_entry<StringView> TEMPLATE_ENTRIES[] = {
      {SSK("-a"),  "1,10,16,36,72"                                   },
      {SSK("-a2"), "1,10,16,40,72"                                   },
      {SSK("-c"),  "1,8,12,16,20,55"                                 },
      {SSK("-c2"), "1,6,10,14,49"                                    },
      {SSK("-c3"), "1,6,10,14,18,22,26,30,34,38,42,46,50,54,58,62,67"},
      {SSK("-f"),  "1,7,11,15,19,23"                                 },
      {SSK("-p"),  "1,5,9,13,17,21,25,29,33,37,41,45,49,53,57,61"    },
      {SSK("-s"),  "1,10,55"                                         },
      {SSK("-u"),  "1,12,20,44"                                      },
  };
  static constexpr StaticStringMap TEMPLATES{TEMPLATE_ENTRIES};
  let stops = ArrayList<u64>{cxt.scratch_allocator()};
  let specification =
      operands.count() == 1 ? operands[0].view() : StringView{"-8"};

  if (let const canned = TEMPLATES.find(specification); canned.has_value())
    specification = *canned;
  if (specification.length > 1 && specification[0] == '-' &&
      specification[1] >= '0' && specification[1] <= '9')
  {
    let const parsed = utils::parse_decimal_u64(specification.substring(1));

    if (parsed.is_error() || parsed.value() == 0 || parsed.value() > 160) {
      KOSHKIT_REPORT_ERROR_AT(
          operand_locations[0], "Invalid tab interval '" + operands[0] + "'",
          "Use - followed by a decimal interval from 1 through 160");

      return 1;
    }

    for (u64 stop = parsed.value() + 1; stop <= 160; stop += parsed.value())
      stops.push(stop);
  } else {
    usize position      = 0;
    u64   previous_stop = 0;

    /* e.g. specification = "1,+5,+7", previous_stop = 0 at the start
            item "1": stop 1, pushed; previous_stop 1
            item "+5": stop 5 + 1 = 6, pushed; previous_stop 6
            item "+7": stop 7 + 6 = 13, pushed; stops = [1, 6, 13] */
    while (position <= specification.length) {
      let const remaining = specification.substring(position);
      let const item_length =
          remaining.find_character(',').value_or(remaining.length);
      let       item        = remaining.substring_of_length(0, item_length);
      let const is_relative = !item.is_empty() && item[0] == '+';

      if (is_relative) item = item.substring(1);

      let const parsed = utils::parse_decimal_u64(item);

      if (parsed.is_error() || parsed.value() == 0) {
        KOSHKIT_REPORT_ERROR_AT(
            operand_locations[0], "Invalid tab stop in '" + operands[0] + "'",
            "Use a template name or comma-separated positive decimal columns"
            ", with + for relative stops");

        return 1;
      }

      let       stop            = parsed.value();
      let const is_out_of_range = is_relative
                                      ? stop > 160 - previous_stop
                                      : stop <= previous_stop || stop > 160;

      if (is_out_of_range) {
        KOSHKIT_REPORT_ERROR_AT(
            operand_locations[0],
            "Tab stops do not increase within column 160 in '" + operands[0] +
                "'",
            "List each stop after the previous stop and no later than column "
            "160");

        return 1;
      }

      if (is_relative) stop += previous_stop;

      stops.push(stop);
      previous_stop = stop;
      if (item_length == remaining.length) break;
      position += item_length + 1;
    }
  }

  /* at this point: stops holds increasing columns in 1 through 160. */
  let output = String{cxt.scratch_allocator(), "\r\033[3g"};
  u64 column = 1;

  for (let const stop : stops) {
    output.append_repeated(' ', static_cast<usize>(stop - column));
    output += "\033H";
    column = stop;
  }

  output += '\r';
  ec.print_to_stdout(output);

  return 0;
}

} /* namespace koshka::koshkit */
