/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements command classification across keywords, aliases,
 * functions, builtins, bundled utilities, and PATH entries. Its flags select
 * type words, executable paths, forced PATH lookup, or every resolution.
 */

#include "../Builtin.hpp"
#include "../CLI.hpp"
#include "../Eval.hpp"
#include "../Formatter.hpp"
#include "../Koshkit.hpp"
#include "../base/Path.hpp"
#include "../base/Trace.hpp"
#include "../util/Utils.hpp"

FLAG_LIST_DECL();

HELP_SYNOPSIS_DECL("name [name ...]");

HELP_DESCRIPTION_DECL(
    "This builtin reports how each name resolves as a command.");

FLAG(TYPE_WORD,
     Bool,
     't',
     "",
     "Print only the word naming the type, such as builtin or file.");
FLAG(TYPE_PATH,
     Bool,
     'p',
     "",
     "Print the disk path, or nothing when the name is not a file.");
FLAG(TYPE_FORCE_PATH,
     Bool,
     'P',
     "",
     "Search the PATH and print the disk path even for a name that is also a "
     "builtin.");
FLAG(TYPE_ALL,
     Bool,
     'a',
     "",
     "Print every location for each name, including its keyword, alias, "
     "function, or builtin entry and every matching file on PATH.");
FLAG(TYPE_VERBOSE,
     Bool,
     'V',
     "",
     "Print all information the shell holds for each name, including the file "
     "and line where a function was defined, its body, and a builtin "
     "description.");
FLAG(HELP, Bool, '\0', "help", "Display help.");

REGISTER_BUILTIN_FLAGS(Type);

namespace koshka {

fn
Type::execute(ExecContext &ec, EvalContext &cxt) const throws -> i32
{
  let const args = PARSE_BUILTIN_ARGS(ec);

  if (FLAG_HELP.is_enabled()) SHOW_BUILTIN_HELP_AND_RETURN(ec);

  ASSERT(!args.is_empty());

  let const should_print_word = FLAG_TYPE_WORD.is_enabled();
  let const should_print_path = FLAG_TYPE_PATH.is_enabled();
  let const should_force_path = FLAG_TYPE_FORCE_PATH.is_enabled();

  let const should_print_verbose = FLAG_TYPE_VERBOSE.is_enabled() &&
                                   !should_print_word && !should_print_path &&
                                   !should_force_path;

  let const is_bash_function_report = cxt.runtime_state().is_bash_compatible();
  let const is_posix_report =
      cxt.runtime_state().get_mood() == mimic_mood::Posix;

  let  out           = String{cxt.scratch_allocator()};
  let  missing_names = ArrayList<String>{cxt.scratch_allocator()};
  bool did_find_all  = true;

  let const do_report_missing = [&](const String &name) throws {
    if (is_posix_report) {
      out += name;
      out += ": not found\n";

      return;
    }

    missing_names.push_managed(name);
  };

  for (usize i = 1; i < args.count(); i++) {
    let const &name = args[i];

    LOG(Debug, "type classifying '%s' in resolution order", name.c_str());

    if (should_force_path) {
      let const paths = cxt.program_resolver().search(
          name,
          FLAG_TYPE_ALL.is_enabled() ? ProgramResolver::SearchMode::All
                                     : ProgramResolver::SearchMode::First,
          FLAG_TYPE_ALL.is_enabled() ? ProgramResolver::Requirement::Runnable
                                     : ProgramResolver::Requirement::Execution,
          FLAG_TYPE_ALL.is_enabled() ? ProgramResolver::CachePolicy::Bypass
                                     : ProgramResolver::CachePolicy::ReadOnly);

      if (paths.count() != 0) {
        for (let const &path : paths) {
          if (should_print_word)
            out += "file";
          else
            out += path.text();
          out += "\n";
        }
      } else {
        did_find_all = false;
      }

      continue;
    }

    let const            should_print_all = FLAG_TYPE_ALL.is_enabled();
    bool                 has_any          = false;
    Maybe<String>        alias_value;
    Maybe<builtin::Kind> builtin_kind;
    bool                 is_bundled_utility = false;

    let const do_describe_resolution = [&](StringView type_word) throws {
      let const is_function = type_word == "function";

      out += name;
      if (type_word == "alias") {
        out += " is an alias for ";
        out += *alias_value;
      } else if (type_word == "keyword") {
        out += " is a shell keyword";
      } else if (!is_function) {
        out += " is a shell builtin";
      } else {
        out +=
            is_bash_function_report ? " is a function" : " is a shell function";

        if (should_print_verbose) {
          if (let const *info = cxt.function_definition_info_of(name.view());
              info != nullptr)
          {
            let const source_name = source_name_at(info->source_name_index);

            if (source_name.has_value() && !source_name->is_empty()) {
              out += " defined in ";
              out += *source_name;
            }

            let const shown_line =
                info->definition_line > info->enclosing_line_count
                    ? info->definition_line - info->enclosing_line_count
                    : info->definition_line;

            if (shown_line != 0) {
              out += " on line ";
              out += String::from(shown_line, cxt.scratch_allocator());
            }
          }
        }
      }

      out += "\n";

      if (is_function) {
        if (!should_print_verbose && !is_bash_function_report) {
          return;
        }

        if (let const *source = cxt.function_store().find_source(name.view());
            source != nullptr && !source->is_empty())
        {
          if (is_bash_function_report)
            out += format_bash_function_source(source->view());
          else
            out += *source;
          out += "\n";
        }

        return;
      }

      if (!should_print_verbose) return;

      if (builtin_kind.has_value()) {
        if (let const description = builtin_help_description(*builtin_kind);
            !description.is_empty())
        {
          out += description;
          out += "\n";
        }
      } else if (is_bundled_utility) {
        out += "The ";
        out += name;
        out += " utility is bundled with the shell.\n";
      }
    };

    let const do_print_shell_match = [&](StringView word) throws {
      has_any = true;
      if (should_print_word) {
        out += word;
        out += '\n';
      } else if (!should_print_path) {
        do_describe_resolution(word);
      }
    };

    if (name_is_keyword_in_mood(name.view(), cxt.runtime_state().get_mood())) {
      do_print_shell_match("keyword");
      if (!should_print_all) continue;
    }
    alias_value = cxt.scope_store().get_alias(name.view());
    if (alias_value.has_value()) {
      do_print_shell_match("alias");
      if (!should_print_all) continue;
    }
    if (cxt.function_store().has_functions() &&
        cxt.function_store().find_function(name).has_value())
    {
      do_print_shell_match("function");
      if (!should_print_all) continue;
    }
    builtin_kind = cxt.find_enabled_builtin(name.view());
    if (builtin_kind.has_value()) {
      do_print_shell_match("builtin");
      if (!should_print_all) continue;
    } else if (cxt.is_koshkit_utility_reachable(name.view()) &&
               (should_print_all ||
                cxt.program_resolver().get_status(
                    name, ProgramResolver::StatusLookup::Authoritative) ==
                    ProgramResolver::Status::Missing))
    {
      is_bundled_utility = true;
      do_print_shell_match("builtin");
      if (!should_print_all) continue;
    }

    let const do_print_path = [&](const Path &path) throws {
      if (should_print_word) {
        out += "file\n";
      } else if (should_print_path) {
        out += path.text();
        out += "\n";
      } else {
        out += name;
        out += " is ";
        out += path.text();
        out += "\n";
      }
    };

    if (should_print_all) {
      for (let const &path :
           cxt.program_resolver().search(name, ProgramResolver::SearchMode::All,
                                         ProgramResolver::Requirement::Runnable,
                                         ProgramResolver::CachePolicy::Bypass))
      {
        has_any = true;
        do_print_path(path);
      }

      if (!has_any) {
        if (!should_print_word && !should_print_path) {
          do_report_missing(name);
        }
        did_find_all = false;
      }

      continue;
    }

    if (let const paths = cxt.program_resolver().search(
            name, ProgramResolver::SearchMode::First,
            ProgramResolver::Requirement::Execution,
            ProgramResolver::CachePolicy::ReadOnly);
        paths.count() != 0)
    {
      do_print_path(paths[0]);
    } else {
      if (!should_print_word && !should_print_path) {
        do_report_missing(name);
      }
      did_find_all = false;
    }
  }

  ec.print_to_stdout(out);

  for (let const &name : missing_names)
    report_soft_builtin_error(ec, cxt,
                              "The command '" + name + "' was not found");

  if (did_find_all) return 0;

  return is_posix_report ? 127 : 1;
}

} /* namespace koshka */
