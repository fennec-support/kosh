/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the who utility. It queries platform login records and
 * renders selected session, boot, process, run-level, terminal-state, and
 * idle-time fields.
 */

#include "../CLI.hpp"
#include "../CLIColors.hpp"
#include "../CLILive.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../util/Utils.hpp"

KOSHKIT_UTIL_DECL("[-abdHlmpqrstTu] [am i]",
                  "Write records for logged-in users.");

FLAG(WHO_ALL, Bool, 'a', "all", "Write all available records.");
FLAG(WHO_BOOT, Bool, 'b', "boot", "Write the last system boot record.");
FLAG(WHO_DEAD, Bool, 'd', "dead", "Write dead process records.");
FLAG(WHO_HEADING, Bool, 'H', "heading", "Write column headings.");
FLAG(WHO_LOGIN, Bool, 'l', "login", "Write login process records.");
FLAG(WHO_CURRENT, Bool, 'm', "current", "Write the current terminal record.");
FLAG(WHO_PROCESS, Bool, 'p', "process", "Write active process records.");
FLAG(WHO_QUICK,
     Bool,
     'q',
     "quick",
     "Write the logged-in users and their count.");
FLAG(WHO_RUNLEVEL, Bool, 'r', "runlevel", "Write the current run level.");
FLAG(WHO_SHORT, Bool, 's', "short", "Write users, lines, and login times.");
FLAG(WHO_TIME, Bool, 't', "time", "Write the last system clock change.");
FLAG(WHO_STATE, Bool, 'T', "terminal-state", "Write terminal write states.");
FLAG(WHO_IDLE, Bool, 'u', "idle", "Write idle times.");

REGISTER_KOSHKIT_UTIL_FLAGS(Who);

namespace koshka::koshkit {

/* memory: sessions from os::logged_in_users() are heap allocated and freed
           when the branch that lists them ends. output is in the expansion
           scratch arena.
   time:   one pass over the utmp records, O(records), then O(sessions) to
           write one line for each session. */
fn
Who::execute(const ExecContext               &ec,
             EvalContext                     &cxt,
             const ArrayList<String>         &args,
             const ArrayList<SourceLocation> &arg_locations) const throws -> i32
{
  KOSHKIT_PARSE_OPERANDS_OR_HELP(args, arg_locations);

  if (!operands.is_empty()) {
    if (operands[0].view() != "am") {
      KOSHKIT_REPORT_ERROR_AT(operand_locations[0],
                              "Unexpected operand '" + operands[0] + "'",
                              "The only operand form is `am i`");

      return 2;
    }

    if (operands.count() == 1) {
      KOSHKIT_REPORT_ERROR_AT(operand_locations[0], "Expected 'i' after 'am'");

      return 2;
    }

    if (operands[1].view() != "i") {
      KOSHKIT_REPORT_ERROR_AT(operand_locations[1], "Expected 'i' after 'am'");

      return 2;
    }

    if (operands.count() > 2) {
      KOSHKIT_REPORT_ERROR_AT(operand_locations[2],
                              "Unexpected operand '" + operands[2] + "'",
                              "The only operand form is `am i`");

      return 2;
    }
  }

  /* at this point: operands is empty or holds exactly am and i. */
  let const is_current = FLAG_WHO_CURRENT.is_enabled() || !operands.is_empty();

  Maybe<String> terminal;
  if (is_current) {
    terminal = os::terminal_name(ec.in_fd.value_or(KOSH_STDIN));
    if (!terminal.has_value()) return 1;
  }

  using Kind                  = os::session_record_kind;
  let const is_all            = FLAG_WHO_ALL.is_enabled();
  let const is_quick          = FLAG_WHO_QUICK.is_enabled();
  let const should_show_state = is_all || FLAG_WHO_STATE.is_enabled();
  let const should_show_idle  = is_all || FLAG_WHO_IDLE.is_enabled();
  u32       mask              = 0;
  let const do_select         = [&](Kind kind, bool selected) {
    if (selected || is_all) mask |= 1u << static_cast<u8>(kind);
  };
  do_select(Kind::Boot, FLAG_WHO_BOOT.is_enabled());
  do_select(Kind::Dead, FLAG_WHO_DEAD.is_enabled());
  do_select(Kind::Login, FLAG_WHO_LOGIN.is_enabled());
  do_select(Kind::Init, FLAG_WHO_PROCESS.is_enabled());
  do_select(Kind::RunLevel, FLAG_WHO_RUNLEVEL.is_enabled());
  do_select(Kind::TimeChange, FLAG_WHO_TIME.is_enabled());
  do_select(Kind::User, mask == 0 || should_show_state || should_show_idle ||
                            FLAG_WHO_SHORT.is_enabled());
  if (is_quick) mask = 1u << static_cast<u8>(Kind::User);

  let const sessions = os::logged_in_users(
      mask, !is_quick && (should_show_state || should_show_idle));
  let       output = String{cxt.scratch_allocator()};
  let const should_escape_text =
      os::is_fd_a_tty(ec.out_fd.value_or(KOSH_STDOUT));
  let const do_show = [&](StringView text) -> String {
    return should_escape_text
               ? escape_terminal_text(cxt.scratch_allocator(), text)
               : String{cxt.scratch_allocator(), text};
  };

  usize user_count = 0;
  if (!is_quick && FLAG_WHO_HEADING.is_enabled()) {
    let heading = String{cxt.scratch_allocator(), "NAME"};
    if (should_show_state) heading += " STATE";
    heading += " LINE TIME";
    if (should_show_idle) heading += " IDLE";
    append_report_text(output, heading.view(),
                       colors::ColorStyle{colors::color::BoldCyan,
                                          colors::color_variant::Soft},
                       koshkit_should_color());
    output += '\n';
  }

  for (let const &session : sessions) {
    if (terminal.has_value() && session.terminal != *terminal &&
        (!terminal->view().starts_with("/dev/") ||
         terminal->view().substring(5) != session.terminal.view()))
    {
      continue;
    }
    if (is_quick) {
      output += do_show(session.user.view()).view();
      output += ' ';
      ++user_count;
      continue;
    }
    switch (session.kind) {
    case Kind::User:  output += do_show(session.user.view()).view(); break;
    case Kind::Boot:  output += "system boot"; break;
    case Kind::Dead:  output += "dead"; break;
    case Kind::Login: output += "LOGIN"; break;
    case Kind::Init:  output += "init"; break;
    case Kind::RunLevel:
      output += "run-level";
      if ((session.pid & 0xff) >= ' ' && (session.pid & 0xff) <= '~') {
        output += ' ';
        output += static_cast<char>(session.pid & 0xff);
      }
      break;
    case Kind::TimeChange: output += "clock change"; break;
    }
    if (should_show_state && session.kind == Kind::User) {
      output += ' ';
      output += session.message_status;
    }
    if (!session.terminal.is_empty()) {
      output += ' ';
      output += do_show(session.terminal.view()).view();
    }
    if (session.login_time != 0) {
      output += ' ';
      output += os::format_local_time("%b %e %H:%M", session.login_time);
    }

    if (should_show_idle && session.kind == Kind::User) {
      if (!session.idle_seconds.has_value())
        output += " ?";
      else if (*session.idle_seconds < 60)
        output += " .";
      else if (*session.idle_seconds >= 86400)
        output += " old";
      else {
        utils::append_formatted(
            output, " %02u",
            static_cast<unsigned>(*session.idle_seconds / 3600),
            cxt.scratch_allocator());
        utils::append_formatted(
            output, ":%02u",
            static_cast<unsigned>(*session.idle_seconds / 60 % 60),
            cxt.scratch_allocator());
      }
    }
    if (session.kind == Kind::Init || session.kind == Kind::Login ||
        session.kind == Kind::Dead)
    {
      output += ' ';
      output += String::from(session.pid, cxt.scratch_allocator());
    }
    output += '\n';
  }

  if (is_quick) {
    if (user_count != 0) output += '\n';
    output += "# users = ";
    output += String::from(user_count, cxt.scratch_allocator());
    output += '\n';
  }
  ec.print_to_stdout(output);

  return 0;
}

} /* namespace koshka::koshkit */
