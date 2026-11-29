/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the readonly builtin, which marks each given variable
 * read-only.
 */

#include "../Builtin.hpp"
#include "../CLI.hpp"
#include "../Eval.hpp"
#include "../base/Trace.hpp"

FLAG_LIST_DECL();

HELP_SYNOPSIS_DECL("[-aAf] [-p] [name[=value] ...]");

HELP_DESCRIPTION_DECL("Each variable operand can be marked read-only.");

FLAG(HELP, Bool, '\0', "help", "Display help.");
FLAG(READONLY_PRINT,
     Bool,
     'p',
     "",
     "List the read-only variables in a reusable form.");
FLAG(READONLY_INDEXED, Bool, 'a', "", "Treat each name as an indexed array.");
FLAG(READONLY_ASSOCIATIVE,
     Bool,
     'A',
     "",
     "Treat each name as an associative array.");
FLAG(READONLY_FUNCTION, Bool, 'f', "", "Treat each name as a function.");

REGISTER_BUILTIN_FLAGS(Readonly);

namespace koshka {

fn
Readonly::execute(ExecContext &ec, EvalContext &cxt) const throws -> i32
{
  let operand_locations = ArrayList<SourceLocation>{cxt.scratch_allocator()};
  let const args = PARSE_BUILTIN_ARGS_WITH_LOCATIONS(ec, operand_locations);

  if (FLAG_HELP.is_enabled()) SHOW_BUILTIN_HELP_AND_RETURN(ec);

  ASSERT(!args.is_empty());

  if (FLAG_READONLY_FUNCTION.is_enabled()) {
    if (args.count() == 1) {
      let out = String{cxt.scratch_allocator()};

      for (let const &name : cxt.function_store().sorted_readonly_names()) {
        if (const String *source =
                cxt.function_store().find_source(name.view());
            source != nullptr && !source->is_empty())
        {
          out.append(source->view());
          out += "\n";
        }

        out += "declare -fr ";
        out.append(name.view());
        out += "\n";
      }

      ec.print_to_stdout(out);

      return 0;
    }

    let has_function_error = false;

    for (usize i = 1; i < args.count(); i++) {
      let const name = args[i].view();

      if (!cxt.function_store().find_function(name).has_value()) {
        report_soft_builtin_error(
            ec, cxt, get_operand_location(ec, operand_locations, i),
            StringView{"'"} + name + "' is not a function");
        has_function_error = true;
        continue;
      }

      cxt.mark_function_readonly(name);
    }

    return has_function_error ? 1 : 0;
  }

  if (args.count() == 1 && !ec.has_stripped_array_operands) {
    let const is_declare_form = cxt.runtime_state().is_bash_compatible();
    let       out             = String{cxt.scratch_allocator()};

    for (let const &name : cxt.readonly_names()) {
      let const is_array =
          cxt.variable_store().indexed_arrays().find(name).has_value() ||
          cxt.is_associative_array(name);

      /* an array has no readonly form, so it is printed as declare -p
         prints it. */
      if (is_array && append_variable_declaration(cxt, name, out)) {
        continue;
      }

      out += is_declare_form ? "declare -r " : "readonly ";
      out += name;
      if (let const value = cxt.get_variable_value(name)) {
        out += '=';
        if (is_declare_form) {
          append_declare_value(out, value->view(),
                               cxt.get_glob_charset_for(*value) ==
                                   glob_charset::Utf8);
        } else {
          append_shell_quoted_arg(out, value->view(), true);
        }
      }

      out += "\n";
    }

    ec.print_to_stdout(out);

    return 0;
  }

  let has_error = false;

  for (usize i = 1; i < args.count(); i++) {
    let const &arg   = args[i];
    let const  parts = NameValueArg::from(arg);

    if (!name_is_valid_identifier(parts.get_name())) {
      report_invalid_identifier(
          ec, cxt, get_operand_location(ec, operand_locations, i), arg);
      has_error = true;
      continue;
    }

    LOG(All, "readonly marking '%.*s' against later assignment",
        static_cast<int>(parts.get_name().length), parts.get_name().data);

    let           name = parts.get_name();
    Maybe<String> resolved;
    if (cxt.variable_store().attributes().is_nameref(name)) {
      resolved = cxt.resolve_nameref_base_for_write(name);
      name     = resolved->view();
    }

    if (FLAG_READONLY_ASSOCIATIVE.is_enabled() ||
        FLAG_READONLY_INDEXED.is_enabled())
    {
      let const is_associative = FLAG_READONLY_ASSOCIATIVE.is_enabled();
      if (cxt.is_array_variable(name) &&
          is_associative != cxt.is_associative_array(name))
      {
        report_soft_builtin_error(
            ec, cxt, get_operand_location(ec, operand_locations, i),
            "Unable to change the array type of '" + name + "'");
        has_error = true;
        continue;
      }
      if (!cxt.is_array_variable(name)) {
        let const scalar = cxt.get_variable_value(name);
        if (is_associative) {
          cxt.declare_associative_array(name);
        } else {
          let values = ArrayList<String>{heap_allocator()};
          if (scalar.has_value()) values.push_managed(scalar->view());
          cxt.set_indexed_array(name, steal(values));
        }
        if (!scalar.has_value() && !parts.get_value().has_value()) {
          cxt.variable_store().attributes().mark_declared(name);
        }
      }
      if (parts.get_value().has_value())
        cxt.assign_array_element(name, "0", *parts.get_value(),
                                 assignment_update_mode::Replace);
    } else if (parts.get_value().has_value()) {
      cxt.set_shell_variable(parts.get_name(), *parts.get_value());
    }
    cxt.variable_store().attributes().mark_readonly(name);
  }

  return has_error ? 1 : 0;
}

} /* namespace koshka */
