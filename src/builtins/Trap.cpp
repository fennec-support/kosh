/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements trap installation, removal, reusable listing,
 * signal-name normalization, and EXIT, DEBUG, ERR, and RETURN condition
 * handling.
 */

#include "../Builtin.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../base/Trace.hpp"
#include "../platform/Platform.hpp"
#include "../util/Utils.hpp"

FLAG_LIST_DECL();

HELP_SYNOPSIS_DECL("[-lp] [--] [action condition ...]");

HELP_DESCRIPTION_DECL("An action can be set for each given condition.");

FLAG(HELP, Bool, '\0', "help", "Display help.");
FLAG(TRAP_PRINT, Bool, 'p', "", "Print the set traps in a reusable form.");
FLAG(TRAP_LIST, Bool, 'l', "list", "Print the table of signals.");

REGISTER_BUILTIN_FLAGS(Trap);

namespace koshka {

namespace {

fn
normalize_condition(StringView raw, Allocator allocator) throws
    -> String
{
  let name = String{allocator};

  for (usize i = 0; i < raw.count(); i++)
    name.push(static_cast<char>(toupper(static_cast<unsigned char>(raw[i]))));

  if (name.starts_with("SIG") && name.count() > 3) {
    name = String{allocator, name.substring(3)};
  }

  if (name == "0") return String{allocator, "EXIT"};

  if (name.view().is_all_decimal_digits()) {
    let const parsed = name.view().to<i64>();

    if (!parsed.is_error() && parsed.value() <= INT32_MAX) {
      if (let const signal_name =
              os::signal_name_from_number(static_cast<i32>(parsed.value())))
        return *signal_name;
    }
  }

  return name;
}

fn
is_valid_trap_condition(StringView condition, mimic_mood mood) throws
    -> bool
{
  static constexpr PackedStringKey SPECIAL_CONDITION_KEYS[] = {
      SSK("EXIT"),
      SSK("DEBUG"),
      SSK("ERR"),
      SSK("RETURN"),
  };
  static constexpr StaticStringSet SPECIAL_CONDITIONS{SPECIAL_CONDITION_KEYS};

  if (SPECIAL_CONDITIONS.contains(condition))
    return mood != mimic_mood::Posix || condition == "EXIT";

  if (condition.is_all_decimal_digits()) return false;
  if (condition == "CHLD") return true;

  return os::signal_number_from_name(condition).has_value();
}

struct listed_trap
{
  i64        order;
  StringView condition;
  StringView action;
};

struct ListedTrapComparator
{
  pure fn
  operator()(const listed_trap &left, const listed_trap &right) const wontthrow
      -> bool
  {
    return left.order < right.order;
  }
};

enum class trap_condition_format : u8
{
  Plain,
  SignalPrefixed,
};

fn
trap_listing_order(StringView condition) throws -> i64
{
  static constexpr i64 SPECIAL_CONDITION_BASE = 1000;

  static constexpr static_string_entry<i64> ORDER_ENTRIES[] = {
      {SSK("EXIT"),   0                         },
      {SSK("DEBUG"),  SPECIAL_CONDITION_BASE    },
      {SSK("ERR"),    SPECIAL_CONDITION_BASE + 1},
      {SSK("RETURN"), SPECIAL_CONDITION_BASE + 2},
  };
  static constexpr StaticStringMap SPECIAL_ORDER{ORDER_ENTRIES};

  if (let const special = SPECIAL_ORDER.find(condition); special.has_value())
    return *special;

  if (let const number = os::signal_number_from_name(condition))
    return static_cast<i64>(*number);

  return SPECIAL_CONDITION_BASE + 3;
}

fn
format_listed_condition(StringView            condition,
                        Allocator             allocator,
                        trap_condition_format format) throws -> String
{
  if (format == trap_condition_format::SignalPrefixed &&
      os::signal_number_from_name(condition).has_value())
  {
    let prefixed = String{allocator, "SIG"};
    prefixed += condition;

    return prefixed;
  }

  return String{allocator, condition};
}

} /* namespace */

fn
Trap::execute(ExecContext &ec, EvalContext &cxt) const throws -> i32
{
  let const &args = ec.args();

  ASSERT(!args.is_empty());

  if (cxt.runtime_state().is_posix_mode() && args.count() > 1 &&
      args[1].count() > 1 && args[1].starts_with("-") && args[1] != "--")
  {
    let option = String{cxt.scratch_allocator()};

    option += args[1][1];

    let bad_option = make_error_for_arg(
        ec, 1, "'-" + option + "' is not a valid trap option",
        "Use `--` before an operand that begins with a dash");

    bad_option.set_command_status(2);
    throw bad_option;
  }

  usize operand_index        = 1;
  let   should_print_listing = false;
  let   should_list_signals  = false;

  while (operand_index < args.count()) {
    let const &word = args[operand_index];

    if (word == "--") {
      operand_index++;
      break;
    }

    if (cxt.runtime_state().is_posix_mode()) break;

    if (word.count() < 2 || !word.starts_with("-")) {
      break;
    }

    if (word == "--list") {
      should_list_signals = true;
      operand_index++;
      continue;
    }

    for (usize i = 1; i < word.count(); i++) {
      if (word[i] == 'l') {
        should_list_signals = true;
        continue;
      }

      if (word[i] == 'p') {
        should_print_listing = true;
        continue;
      }

      let option = String{cxt.scratch_allocator()};

      option += word[i];

      report_soft_builtin_error(
          ec, cxt, ec.arg_location_at(operand_index),
          "'-" + option + "' is not a valid trap option",
          "Use `--` before an operand that begins with a dash");

      return 2;
    }

    operand_index++;
  }

  if (should_list_signals) {
    ec.print_to_stdout(koshkit::format_signal_list());

    return 0;
  }

  let const do_read_condition =
      [&](usize index) throws -> Maybe<String> {
    let condition = normalize_condition(args[index], cxt.scratch_allocator());

    if (is_valid_trap_condition(condition.view(),
                                cxt.runtime_state().get_mood()))
    {
      return condition;
    }

    report_soft_builtin_error(ec, cxt, ec.arg_location_at(index),
                              args[index] + ": invalid signal specification",
                              "List the signals with `trap -l`");

    return None;
  };

  let const has_filter = should_print_listing && operand_index < args.count();

  if (operand_index >= args.count() || has_filter) {
    let const condition_format = cxt.runtime_state().is_bash_compatible()
                                     ? trap_condition_format::SignalPrefixed
                                     : trap_condition_format::Plain;

    let out = String{cxt.scratch_allocator()};

    let const do_append_listing =
        [&](StringView condition, StringView action) throws -> void {
      out += "trap -- ";
      append_shell_quoted_arg(out, action, true);
      out += ' ';
      out += format_listed_condition(condition, cxt.scratch_allocator(),
                                     condition_format);
      out += '\n';
    };

    if (has_filter) {
      let has_invalid_operand = false;

      for (usize i = operand_index; i < args.count(); i++) {
        let const condition = do_read_condition(i);

        if (!condition.has_value()) {
          has_invalid_operand = true;
          continue;
        }

        if (cxt.is_signal_ignored_at_startup(condition->view())) {
          do_append_listing(condition->view(), "");
          continue;
        }

        let const  trap      = cxt.trap_store().find(condition->view());
        let const &held_exit = cxt.trap_store().held_exit_action();

        if (trap.has_value()) {
          do_append_listing(condition->view(), trap->action_text.view());
        } else if (held_exit.has_value() && condition->view() == "EXIT") {
          do_append_listing(condition->view(), held_exit->view());
        }
      }

      ec.print_to_stdout(out);

      return has_invalid_operand ? 1 : 0;
    }

    let collected = ArrayList<listed_trap>{cxt.scratch_allocator()};

    cxt.trap_store().list(
        [&](StringView condition, const TrapDefinition &trap) {
          collected.push(listed_trap{trap_listing_order(condition), condition,
                                     trap.action_text.view()});
        });

    if (let const &held_exit = cxt.trap_store().held_exit_action();
        held_exit.has_value())
    {
      collected.push(
          listed_trap{trap_listing_order("EXIT"), "EXIT", held_exit->view()});
    }

    let const ignored_signals = cxt.runtime_state().is_bash_compatible()
                                    ? cxt.trap_store().startup_ignored_signals()
                                    : 0;
    let       ignored_names   = ArrayList<String>{cxt.scratch_allocator()};

    if (ignored_signals != 0) {
      /* collected holds StringView values into the ignored-signal String
         objects. short text lives inside its String, so an element that moves
         leaves the view dangling. reserve() keeps every element in place for
         the pushes below. */
      ignored_names.reserve(os::ENTRY_IGNORED_SIGNAL_LIMIT);

      for (i32 number = 1; number <= os::ENTRY_IGNORED_SIGNAL_LIMIT; number++) {
        if ((ignored_signals & (u64{1} << (number - 1))) == 0) continue;

        let const name = os::signal_name_from_number(number);

        if (!name.has_value()) continue;
        if (cxt.trap_store().find(name->view()).has_value()) continue;

        ignored_names.push_managed(name->view());
        collected.push(listed_trap{static_cast<i64>(number),
                                   ignored_names.back().view(), ""});
      }
    }

    /* e.g. INT, RETURN, EXIT, TERM have trap_listing_order() values 2, 1002,
       0, 15 on Linux, so the sorted order is EXIT, INT, TERM, RETURN. */
    let const listed = steal(collected).make_sorted(ListedTrapComparator{});

    for (usize i = 0; i < listed.count(); i++)
      do_append_listing(listed[i].condition, listed[i].action);

    ec.print_to_stdout(out);

    return 0;
  }

  ASSERT(operand_index < args.count());

  let const action_index = operand_index;

  if (action_index + 1 == args.count()) {
    let const condition = do_read_condition(action_index);

    if (!condition.has_value()) {
      return cxt.runtime_state().is_posix_mode() ? 1 : 2;
    }

    LOG(Info, "trap resetting condition '%s' to its default",
        condition->c_str());
    cxt.remove_trap(*condition);

    return 0;
  }

  let const &action = args[action_index];
  let const  is_numeric_reset =
      !utils::parse_decimal_u64(action.view()).is_error();
  let const is_reset = action == "-" || is_numeric_reset;

  i32 status = 0;

  for (usize i = action_index + !is_numeric_reset; i < args.count(); i++) {
    let const condition = do_read_condition(i);

    if (!condition.has_value()) {
      status = 1;
      continue;
    }

    LOG(Info, "trap %s action for signal '%s'",
        is_reset ? "resetting the" : "setting", condition->c_str());
    if (is_reset)
      cxt.remove_trap(*condition);
    else
      cxt.set_trap(*condition, action, ec.source_location());
  }

  return status;
}

} /* namespace koshka */
