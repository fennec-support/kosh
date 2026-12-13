/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements command lookup and execution that bypasses shell
 * functions. It supports terse and verbose classification, default-PATH
 * lookup, restricted-shell checks, and direct dispatch of aliases, builtins,
 * bundled utilities, and programs.
 */

#include "../Builtin.hpp"
#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../base/Path.hpp"
#include "../base/Trace.hpp"
#include "../platform/Platform.hpp"
#include "../util/Utils.hpp"

FLAG_LIST_DECL();

HELP_SYNOPSIS_DECL("[-v] [-V] name [argument ...]");

HELP_DESCRIPTION_DECL(
    "A command can be run without calling a function with the same name.");

FLAG(SHOW, Bool, 'v', "", "Print the resolution of the name in a terse form.");
FLAG(
    SHOW_VERBOSE, Bool, 'V', "", "Print the resolution of the name verbosely.");
FLAG(COMMAND_DEFAULT_PATH,
     Bool,
     'p',
     "",
     "Resolve against a default PATH that finds the standard utilities.");
FLAG(HELP, Bool, '\0', "help", "Display help.");

REGISTER_BUILTIN_FLAGS(CommandBuiltin);

namespace koshka {

fn
CommandBuiltin::execute(ExecContext &ec, EvalContext &cxt) const throws
    -> i32
{
  let const args = PARSE_BUILTIN_ARGS(ec);

  if (FLAG_HELP.is_enabled()) SHOW_BUILTIN_HELP_AND_RETURN(ec);

  ASSERT(!args.is_empty());

  if (FLAG_COMMAND_DEFAULT_PATH.is_enabled() &&
      cxt.runtime_state().option_is_enabled(shell_option_id::Restricted))
  {
    throw ErrorWithLocation{ec.source_location(),
                            "`command -p` is forbidden in a restricted shell"};
  }

  if (args.count() < 2) return 0;
  if (!FLAG_SHOW.is_enabled() && !FLAG_SHOW_VERBOSE.is_enabled()) {
    cxt.guard_restricted_path(args[1].view(), ec.arg_location_at(1),
                              restricted_path_use::Command);
  }

  let              default_resolver = Maybe<ProgramResolver>{};
  ProgramResolver *resolver         = &cxt.program_resolver();

  /* at this point: args[1] is the command word, and guard_restricted_path()
     has passed for it unless -v or -V is set. */
  if (FLAG_COMMAND_DEFAULT_PATH.is_enabled()) {
    default_resolver = ProgramResolver{
        String{heap_allocator(), utils::DEFAULT_COMMAND_SEARCH_PATH}
    };
    resolver = &*default_resolver;
  }

  if (FLAG_SHOW.is_enabled() || FLAG_SHOW_VERBOSE.is_enabled()) {
    let const is_verbose   = FLAG_SHOW_VERBOSE.is_enabled();
    bool      did_find_any = false;

    for (usize argument_index = 1; argument_index < args.count();
         argument_index++)
    {
      let const &name = args[argument_index];

      LOG(Debug, "command resolving '%s' past shell functions", name.c_str());

      if (os::has_directory_separator(name.view())) {
        let const paths =
            resolver->search(name, ProgramResolver::SearchMode::First,
                             ProgramResolver::Requirement::Runnable,
                             ProgramResolver::CachePolicy::Bypass);

        if (!paths.is_empty()) {
          ec.print_to_stdout(is_verbose ? name + " is " + name + "\n"
                                        : name + "\n");
          did_find_any = true;
        } else if (is_verbose) {
          ec.print_to_stdout(name + ": not found\n");
        }

        continue;
      }

      if (name_is_keyword_in_mood(name.view(), cxt.runtime_state().get_mood()))
      {
        ec.print_to_stdout(is_verbose ? name + " is a shell keyword\n"
                                      : name + "\n");
        did_find_any = true;
        continue;
      }

      if (let const alias = cxt.scope_store().get_alias(name.view());
          alias.has_value())
      {
        if (is_verbose) {
          ec.print_to_stdout(name + " is aliased to `" + *alias + "'\n");
        } else {
          let quoted_value = String{cxt.scratch_allocator()};

          append_shell_quoted_arg(quoted_value, alias->view(), true);
          ec.print_to_stdout("alias " + name + "=" + quoted_value + "\n");
        }
        did_find_any = true;
        continue;
      }

      if (cxt.function_store().has_functions() &&
          cxt.function_store().find_function(name.view()).has_value())
      {
        if (!is_verbose) {
          ec.print_to_stdout(name + "\n");
        } else {
          ec.print_to_stdout(name + " is a function\n");

          let const *function_source =
              cxt.function_store().find_source(name.view());

          if (function_source != nullptr && !function_source->is_empty()) {
            ec.print_to_stdout(function_source->view());
            if (function_source->back() != '\n') ec.print_to_stdout("\n");
          }
        }

        did_find_any = true;
        continue;
      }

      if (cxt.find_enabled_builtin(name.view()).has_value()) {
        ec.print_to_stdout(is_verbose ? name + " is a shell builtin\n"
                                      : name + "\n");
        did_find_any = true;
        continue;
      }

      if (let const paths =
              resolver->search(name, ProgramResolver::SearchMode::First,
                               ProgramResolver::Requirement::Regular,
                               ProgramResolver::CachePolicy::ReadOnly);
          !paths.is_empty())
      {
        let resolved_text = String{cxt.scratch_allocator()};

        if (is_verbose) {
          resolved_text += name;
          resolved_text += " is ";
        }

        resolved_text += paths[0].text();
        resolved_text += "\n";
        ec.print_to_stdout(resolved_text);
        did_find_any = true;
        continue;
      }

      if (cxt.is_koshkit_utility_reachable(name.view())) {
        ec.print_to_stdout(is_verbose ? name + " is a built-in utility\n"
                                      : name + "\n");
        did_find_any = true;
        continue;
      }

      if (cxt.runtime_state().get_mood() == mimic_mood::Posix) {
        if (is_verbose) ec.print_to_stdout(name + ": not found\n");
        continue;
      }

      if (is_verbose) {
        report_soft_builtin_error(ec, cxt,
                                  "The command '" + name + "' was not found");
      }
    }

    if (did_find_any) return 0;

    return cxt.runtime_state().get_mood() == mimic_mood::Posix ? 127 : 1;
  }

  let operand_args          = ArrayList<String>{heap_allocator()};
  let operand_arg_locations = ArrayList<SourceLocation>{heap_allocator()};

  for (usize i = 1; i < args.count(); i++) {
    operand_args.push_managed(args[i]);
    operand_arg_locations.push(ec.arg_location_at(i));
  }

  Maybe<ExecContext> sub;

  try {
    sub = ExecContext::make_from(
        ec.source_location(), cxt.source_store().current_source_view(),
        steal(operand_args), cxt,
        cxt.is_shopt_enabled(shopt_option_id::Checkhash), *resolver,
        steal(operand_arg_locations));
  } catch (const CommandResolutionErrorWithLocation &resolution_error) {
    if (resolution_error.command_status() == 127) {
      let const handled = utils::run_command_not_found_handler(
          cxt, operand_args, ec.source_location(), ec.handler_assignments);

      if (handled.has_value()) return *handled;
    }

    LOG(Debug, "command handled a resolution error: %s",
        resolution_error.message().c_str());
    show_message(resolution_error.to_string(
        cxt.source_store().current_source_view(), &cxt));

    return static_cast<i32>(resolution_error.command_status());
  }

  sub->is_called_through_command = true;
  sub->handler_assignments       = ec.handler_assignments;

  return utils::execute_context(steal(*sub), cxt, execution_mode::Foreground);
}

} /* namespace koshka */
