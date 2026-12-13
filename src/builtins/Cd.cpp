/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the cd builtin, which changes the working directory.
 */

#include "../Builtin.hpp"
#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Toiletline.hpp"
#include "../base/Path.hpp"
#include "../base/Trace.hpp"
#include "../platform/Platform.hpp"
#include "../util/Utils.hpp"

FLAG_LIST_DECL();

HELP_SYNOPSIS_DECL("[-L|-P] [dir]");

HELP_DESCRIPTION_DECL("The working directory can be changed.");

FLAG(LOGICAL,
     Bool,
     'L',
     "",
     "Resolve '..' against the path as typed, keeping symbolic links. This is "
     "the default unless set -o physical is on.");
FLAG(PHYSICAL,
     Bool,
     'P',
     "",
     "Resolve symbolic links first, so '..' leaves the directory a link "
     "points to.");
FLAG(HELP, Bool, '\0', "help", "Display help.");

REGISTER_BUILTIN_FLAGS(Cd);

namespace koshka {

static fn
cdpath_search_applies(const String &operand) throws -> bool
{
  if (operand.is_empty() || os::path_is_absolute(operand.view()) ||
      os::path_is_drive_relative(operand.view()))
  {
    return false;
  }

  if (operand == "." || operand == "..") {
    return false;
  }

  if (operand.length() >= 2 && operand[0] == '.' &&
      os::is_directory_separator(operand[1]))
  {
    return false;
  }

  if (operand.length() >= 3 && operand[0] == '.' && operand[1] == '.' &&
      os::is_directory_separator(operand[2]))
  {
    return false;
  }

  return true;
}

fn
Cd::execute(ExecContext &ec, EvalContext &cxt) const throws -> i32
{
  ASSERT(!ec.args().is_empty());

  if (cxt.runtime_state().option_is_enabled(shell_option_id::Restricted))
    throw ErrorWithLocation{
        ec.source_location(),
        "Changing the directory is forbidden in a restricted shell"};

  let is_physical =
      !cxt.runtime_state().is_posix_mode() &&
      cxt.runtime_state().option_is_enabled(shell_option_id::Physical);
  usize operand_index = 1;

  while (operand_index < ec.args().count()) {
    let const option = ec.args()[operand_index].view();

    if (option == "--") {
      operand_index++;
      break;
    }

    if (option.length < 2 || option[0] != '-') {
      break;
    }

    let is_options = true;

    for (usize k = 1; k < option.length; k++)
      if (option[k] != 'L' && option[k] != 'P') {
        is_options = false;
        break;
      }

    if (!is_options) break;

    is_physical = option[option.length - 1] == 'P';
    operand_index++;
  }

  let const operand_count = ec.args().count() - operand_index;

  if (operand_count > 1) {
    let too_many = ErrorWithLocationAndDetails{
        ec.source_location(), "Only a single directory operand is accepted",
        "Quote a path that contains spaces"};

    too_many.set_command_status(2);
    throw too_many;
  }

  let arg_path = String{cxt.scratch_allocator()};

  let const is_to_previous =
      operand_count == 1 && ec.args()[operand_index] == "-";

  if (is_to_previous) {
    let const old_directory = cxt.get_variable_value("OLDPWD");

    if (!old_directory.has_value() || old_directory->is_empty()) {
      throw ErrorWithLocationAndDetails{
          ec.source_location(),
          "Unable to return to the previous directory because OLDPWD is not "
          "set",
          "Change directory at least once before `cd -`"};
    }

    arg_path.append(old_directory->view());
  } else if (operand_count > 0) {
    if (ec.args()[operand_index].is_empty() &&
        cxt.runtime_state().is_bash_compatible())
    {
      report_soft_builtin_error(ec, cxt, ec.arg_location_at(operand_index),
                                "Null directory");

      return 1;
    }

    arg_path.append(ec.args()[operand_index]);
  } else {
    let const home_directory = os::get_home_directory();

    if (!home_directory.has_value())
      throw ErrorWithLocationAndDetails{
          ec.source_location(), "Unable to determine the home directory",
          "Set `HOME` to a valid path"};
    arg_path.append(home_directory->text());
  }

  /* at this point: arg_path holds the OLDPWD value, the operand, or the
     home directory. an empty operand is kept only in a shell that is not
     bash compatible. */
  LOG(Info, "cd changing directory to '%s'", arg_path.c_str());

  let target                      = Path{arg_path};
  let old_directory               = Path{};
  let is_logical_target_available = true;

  let const do_logical_absolute = [&](const Path &path) throws -> Path {
    if (path.is_absolute() || os::path_is_drive_relative(path.view())) {
      return path.to_absolute_without_normalizing();
    }
    if (old_directory.is_empty())
      old_directory = logical_working_directory(cxt);
    let resolved = old_directory.clone();
    resolved.append(path.view());
    return resolved;
  };

  /* e.g. raw_target = /a/b/../c/./d, with /a/b a directory
     -> a: /a, b: /a/b, ..: /a, c: /a/c, .: skipped, d: /a/c/d */
  let const do_resolve_logical_target = [](const Path &raw_target,
                                           bool       &did_fail_before_dotdot) {
    let   logical_candidate  = Path{raw_target.view().substring_of_length(
        0, os::path_root_length(raw_target.view()))};
    usize component_position = os::path_root_length(raw_target.view());

    while (component_position < raw_target.count()) {
      while (component_position < raw_target.count() &&
             os::is_directory_separator(raw_target.text()[component_position]))
      {
        component_position++;
      }

      if (component_position >= raw_target.count()) break;

      let const component_start = component_position;

      while (component_position < raw_target.count() &&
             !os::is_directory_separator(raw_target.text()[component_position]))
      {
        component_position++;
      }

      let const component = raw_target.view().substring_of_length(
          component_start, component_position - component_start);

      if (component == StringView{"."}) continue;
      if (component == StringView{".."}) {
        if (!logical_candidate.is_directory()) {
          did_fail_before_dotdot = true;

          return raw_target.clone();
        }
        logical_candidate.append(component);
        logical_candidate = logical_candidate.normalized();
        continue;
      }

      logical_candidate.append(component);
    }

    return logical_candidate;
  };

  let should_print_target = is_to_previous;

  if (!is_to_previous && operand_count > 0 && cdpath_search_applies(arg_path)) {
    if (let const cdpath = cxt.get_variable_value("CDPATH")) {
      let const entries = cdpath->view();
      usize     start   = 0;

      while (start <= entries.length) {
        usize end = start;

        while (end < entries.length && entries.data[end] != os::PATH_DELIMITER)
        {
          end++;
        }

        let const entry     = entries.substring_of_length(start, end - start);
        let       candidate = Path{arg_path};

        if (!entry.is_empty()) candidate = Path{entry}.append(arg_path.view());

        let resolved               = candidate;
        let is_candidate_available = true;

        if (is_physical) {
          if (resolved.is_relative()) {
            let current_directory = Path::current_directory();

            if (current_directory.is_empty()) break;
            resolved = current_directory.append(resolved.view());
          }

          if (let canonical = os::canonical_path(resolved)) {
            resolved = canonical.take();
          } else {
            is_candidate_available = false;
          }
        } else {
          resolved = do_logical_absolute(resolved);

          let did_fail_before_dotdot = false;

          resolved =
              do_resolve_logical_target(resolved, did_fail_before_dotdot);
          is_candidate_available = !did_fail_before_dotdot;
        }

        if (is_candidate_available && resolved.is_directory()) {
          LOG(Info, "cd resolved '%s' through CDPATH entry '%.*s'",
              arg_path.c_str(), static_cast<int>(entry.length), entry.data);
          target              = steal(resolved);
          should_print_target = !entry.is_empty();
          break;
        }

        if (end >= entries.length) break;
        start = end + 1;
      }
    }
  }

  if (!is_to_previous && operand_count > 0 &&
      cxt.is_shopt_enabled(shopt_option_id::CdableVars) &&
      !target.is_directory())
  {
    if (let const directory_variable = cxt.get_variable_value(arg_path)) {
      arg_path.clear();
      arg_path.append(directory_variable->view());
      target              = Path{arg_path};
      should_print_target = true;
    }
  }

  let is_physical_target_available = true;

  if (is_physical) {
    if (target.is_relative()) {
      target = target.to_absolute_without_normalizing();
      if (!target.is_absolute()) {
        /* a relative operand can still be entered when the current
           directory is past the system limit. */
        if (operand_count > 0 && !is_to_previous &&
            Path{arg_path}.is_directory())
        {
          is_physical_target_available = false;
        } else {
          throw ErrorWithLocation{
              ec.source_location(),
              StringView{"Unable to resolve '"} + arg_path +
                  "' because the current directory is unavailable"};
        }
      }
    }

    if (is_physical_target_available) {
      if (let resolved = os::canonical_path(target)) {
        target = resolved.take();
      } else {
        is_physical_target_available = false;
      }
    }
  } else {
    let raw_logical_target = do_logical_absolute(target);

    if (!raw_logical_target.is_absolute())
      throw ErrorWithLocation{
          ec.source_location(),
          StringView{"Unable to resolve '"} + arg_path +
              "' because the current directory is unavailable"};

    let did_fail_before_dotdot = false;
    let logical_candidate =
        do_resolve_logical_target(raw_logical_target, did_fail_before_dotdot);

    is_logical_target_available =
        !did_fail_before_dotdot && logical_candidate.is_directory();
    target = is_logical_target_available ? logical_candidate.normalized()
             : did_fail_before_dotdot    ? steal(raw_logical_target)
                                         : steal(logical_candidate);
  }

  let const is_target_available =
      is_logical_target_available && is_physical_target_available;
  let const is_target_directory = is_target_available && target.is_directory();

  if (is_target_directory || (is_target_available && target.exists())) {
    if (!is_target_directory)
      throw ErrorWithLocation{ec.arg_location_at(operand_index),
                              StringView{"The path '"} + arg_path +
                                  "' is not a directory"};

    if (old_directory.is_empty())
      old_directory = logical_working_directory(cxt);
    if (Path::set_current_directory(target).is_error()) {
      throw ErrorWithLocation{
          ec.source_location(),
          StringView{"Unable to change to the directory '"} + arg_path +
              "': " + os::last_system_error_message()};
    }

    cxt.program_resolver().working_directory_changed();
    if (!old_directory.is_empty())
      cxt.set_shell_variable("OLDPWD", old_directory.text());
    cxt.set_shell_variable("PWD", target.text());
    if (cxt.execution_store().shell_is_interactive())
      record_directory_access(target.view(), cxt.scratch_allocator());
    if (should_print_target) {
      ec.print_to_stdout(target.text() + "\n");
    }

    return 0;
  }

  /* a path past the system limit cannot be opened or resolved, and a
     relative operand still can. */
  if (!is_to_previous && operand_count > 0) {
    let relative_target = Path{arg_path};

    if (old_directory.is_empty())
      old_directory = logical_working_directory(cxt);

    if (relative_target.is_relative() && relative_target.is_directory() &&
        !Path::set_current_directory(relative_target).is_error())
    {
      LOG(Debug, "cd entered '%s' through its relative operand",
          arg_path.c_str());
      cxt.program_resolver().working_directory_changed();

      let physical_directory = Path::current_directory();

      if (physical_directory.is_empty()) {
        physical_directory = Path{old_directory.view()};
        physical_directory.append(arg_path.view());
        physical_directory = physical_directory.normalized();
      }

      if (!old_directory.is_empty())
        cxt.set_shell_variable("OLDPWD", old_directory.text());
      cxt.set_shell_variable("PWD", physical_directory.text());

      return 0;
    }
  }

  if (!is_to_previous && operand_count > 0 && toiletline::is_active() &&
      cxt.runtime_state().option_is_enabled(shell_option_id::CdIsZ))
  {
    if (let const frecent =
            find_frecent_directory(arg_path.view(), cxt.scratch_allocator()))
    {
      LOG(Info, "cd going to the z match '%s'", frecent->c_str());

      let const status = run_cd_to_directory(cxt, ec, frecent->text());

      if (status == 0) ec.print_to_stdout(frecent->text() + "\n");

      return status;
    }
  }

  let operand_location = ec.arg_location_at(operand_index);
  let raw_operand      = arg_path.view();

  if (operand_index < ec.arg_locations().count()) {
    if (let const source = cxt.source_store().current_source();
        source != nullptr)
      if (let source_text = operand_location.get_source_text(source->view()))
        raw_operand = *source_text;
  }

  let const unavailable = utils::locate_first_unavailable_path_component(
      target, arg_path.view(), raw_operand, operand_location,
      cxt.scratch_allocator());

  if (!unavailable.has_value() || is_to_previous || operand_count == 0) {
    throw ErrorWithLocationAndDetails{
        ec.source_location(),
        StringView{"The directory '"} + arg_path + "' does not exist",
        "Check the spelling or create it with `mkdir -p`"};
  }

  if (unavailable->is_not_directory) {
    throw ErrorWithLocation{unavailable->location,
                            StringView{"The path '"} +
                                unavailable->reported_prefix +
                                "' is not a directory"};
  }

  /* at this point: unavailable holds the first unavailable component of
     target, and it is not a non-directory. an operand is given and it is
     not "-". */
  let details = String{cxt.scratch_allocator(),
                       "Check the spelling or create it with `mkdir -p`"};

  if (unavailable->has_single_raw_component) {
    if (let const suggested_name = utils::suggest_directory_entry(
            unavailable->prefix.parent(), unavailable->prefix.filename()))
    {
      let suggested_path = String{cxt.scratch_allocator()};

      suggested_path.append(
          unavailable->typed_prefix.view().substring_of_length(
              0, unavailable->typed_component_start));
      suggested_path.append(suggested_name->view());
      let quoted_path = String{cxt.scratch_allocator()};

      append_shell_quoted_arg(quoted_path, suggested_path.view());
      details = "Did you mean `" + quoted_path + "`?";
    }
  }

  throw ErrorWithLocationAndDetails{unavailable->location,
                                    StringView{"The directory '"} +
                                        unavailable->reported_prefix +
                                        "' does not exist",
                                    details};
}

} /* namespace koshka */
