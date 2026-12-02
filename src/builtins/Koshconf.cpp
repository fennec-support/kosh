/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the koshconf builtin, the only interface to the
 * settings Koshka owns. It creates preset files, shows, changes, and persists
 * single options, lists the registry, and loads a binary KOSHCONF form.
 */

#include "../Koshconf.hpp"

#include "../BakedScripts.hpp"
#include "../Builtin.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Options.hpp"
#include "../base/StaticStringMap.hpp"
#include "../base/Trace.hpp"
#include "../util/Utils.hpp"

FLAG_LIST_DECL();

HELP_SYNOPSIS_DECL("create <bash|sh|kosh> [--force]",
                   "set <option> <value> [--persist]",
                   "get <option>",
                   "list [-a|--all]",
                   "load <base64>",
                   "save [--persist]");

HELP_DESCRIPTION_DECL(
    "Koshka settings and their binary KOSHCONF form can be read and written. "
    "The save form can print the current settings for a child kosh, and with "
    "--persist it also writes them to the user configuration file.");

FLAG(HELP, Bool, '\0', "help", "Display help.");
FLAG(ALL,
     Bool,
     'a',
     "all",
     "When list is used, also show the posix.legacy and bash.legacy spelling "
     "of each option.");
FLAG(PERSIST,
     Bool,
     '\0',
     "persist",
     "When set is used, also write the option to the user configuration file. "
     "When save is used, write the settings that differ from the defaults of "
     "the current mood to that file.");
FLAG(FORCE,
     Bool,
     '\0',
     "force",
     "When create is used, replace an existing configuration file.");

REGISTER_BUILTIN_FLAGS(Koshconf);

namespace koshka {

namespace {

enum class koshconf_command : u8
{
  Create,
  Set,
  Get,
  List,
  Load,
  Save,
};

constexpr static_string_entry<koshconf_command> KOSHCONF_COMMAND_ENTRIES[] = {
    {SSK("create"), koshconf_command::Create},
    {SSK("set"),    koshconf_command::Set   },
    {SSK("get"),    koshconf_command::Get   },
    {SSK("list"),   koshconf_command::List  },
    {SSK("load"),   koshconf_command::Load  },
    {SSK("save"),   koshconf_command::Save  },
};
constexpr StaticStringMap KOSHCONF_COMMANDS{KOSHCONF_COMMAND_ENTRIES};

constexpr static_string_entry<mimic_mood> KOSHCONF_PRESET_ENTRIES[] = {
    {SSK("kosh"), mimic_mood::Default},
    {SSK("bash"), mimic_mood::Bash   },
    {SSK("sh"),   mimic_mood::Posix  },
};
constexpr StaticStringMap KOSHCONF_PRESETS{KOSHCONF_PRESET_ENTRIES};

constexpr StringView LIST_HEADING{"# name=value"};

struct koshconf_operands
{
  const ArrayList<String>         &values;
  const ArrayList<SourceLocation> &locations;
};

fn
report_usage(const ExecContext &ec,
             EvalContext       &cxt,
             SourceLocation     location,
             StringView         message) throws -> i32
{
  report_soft_builtin_error(ec, cxt, location, message,
                            "Run `koshconf --help` for the forms");

  return 2;
}

fn
report_caught_error(const ExecContext &ec,
                    EvalContext       &cxt,
                    SourceLocation     location,
                    const Error       &error) throws -> void
{
  if (error.detail_message().is_empty()) {
    report_soft_builtin_error(ec, cxt, location, error.message().view());

    return;
  }

  report_soft_builtin_error(ec, cxt, location, error.message().view(),
                            error.detail_message());
}

fn
find_named_option(const ExecContext       &ec,
                  EvalContext             &cxt,
                  const koshconf_operands &operands,
                  usize                    index) throws -> const OptionDescriptor *
{
  let const *option = find_option_by_koshconf_name(operands.values[index]);

  if (option != nullptr) return option;

  let const *bash_option = find_option_by_set_name(operands.values[index]);

  if (bash_option == nullptr)
    bash_option = find_option_by_shopt_name(operands.values[index]);

  if (bash_option != nullptr && !bash_option->koshconf_name.is_empty()) {
    report_soft_builtin_error(
        ec, cxt, operands.locations[index],
        StringView{"Unknown option '"} + operands.values[index] + "'",
        StringView{"'"} + operands.values[index] + "' is the Bash name of '" +
            bash_option->koshconf_name + "'");

    return nullptr;
  }

  let const suggestion =
      suggest_koshconf_option_name(operands.values[index].view());

  report_soft_builtin_error(
      ec, cxt, operands.locations[index],
      StringView{"Unknown option '"} + operands.values[index] + "'",
      suggestion.has_value()
          ? StringView{"Did you mean '"} + *suggestion + "'?"
          : String{heap_allocator(),
                   "Run `koshconf list` for the option spellings"});

  return nullptr;
}

fn
require_user_path(const ExecContext &ec, EvalContext &cxt) throws
    -> Maybe<Path>
{
  let path = get_user_koshconf_path();

  if (path.has_value()) return path;

  let const xdg = os::get_environment_variable("XDG_CONFIG_HOME");
  let const has_absolute_xdg =
      xdg.has_value() && !xdg->is_empty() && Path{xdg->view()}.is_absolute();

  if (has_absolute_xdg || os::get_home_directory().has_value()) {
    report_soft_builtin_error(
        ec, cxt,
        "The user configuration file cannot be located because the shell "
        "runs as the superuser, which loads no user configuration file");

    return path;
  }

  let const xdg_state =
      !xdg.has_value() ? String{heap_allocator(), "XDG_CONFIG_HOME is unset"}
      : xdg->is_empty()
          ? String{heap_allocator(), "XDG_CONFIG_HOME is empty"}
          : "XDG_CONFIG_HOME holds the relative path '" + *xdg + "'";

  report_soft_builtin_error(ec, cxt,
                            "The user configuration file cannot be located "
                            "because " +
                                xdg_state + " and HOME is unset");

  return path;
}

fn
report_written_file(const ExecContext &ec,
                    const EvalContext &cxt,
                    StringView         written,
                    const Path        &path) throws -> void
{
  if (!cxt.execution_store().shell_is_interactive()) return;

  let line = String{cxt.scratch_allocator(), written};

  if (!line.is_empty()) line.push(' ');

  line += abbreviate_home_directory(path.text().view(), cxt.scratch_allocator())
              .view();
  line.push('\n');
  ec.print_to_stderr(line.view());
}

fn
create_system_templates(const ExecContext &ec,
                        EvalContext       &cxt,
                        StringView         settings) throws -> bool
{
  let const path = find_system_koshconf_path();

  if (!path.has_value()) {
    report_soft_builtin_warning(ec, cxt,
                                "Unable to create system templates: "
                                "the system configuration directory "
                                "could not be located");
    return false;
  }

  let const install = [&](const Path &target, StringView text) -> bool {
    try {
      if (os::create_system_template(target, text))
        report_written_file(ec, cxt, StringView{}, target);
      return true;
    } catch (const Error &error) {
      report_soft_builtin_warning(ec, cxt,
                                  "Unable to create system template '" +
                                      target.text() + "': " + error.message());
      return false;
    }
  };

  let const conf_ok = install(*path, settings);
  let       script  = path->parent_or_current();
  script.append("rc.kosh");
  // The user rc sources personal startup files. A system-wide script also runs
  // for the superuser and must never source those files.
  let const rc_ok = install(script, "#!/usr/bin/env kosh\n"
                                    "# System-wide Koshka startup commands.\n");
  return conf_ok && rc_ok;
}

fn
run_create(const ExecContext       &ec,
           EvalContext             &cxt,
           const koshconf_operands &operands) throws -> i32
{
  if (operands.values.count() != 3)
    return report_usage(ec, cxt, ec.source_location(),
                        "The create form takes one preset name");

  let const preset = KOSHCONF_PRESETS.find(operands.values[2]);

  if (!preset.has_value())
    return report_usage(ec, cxt, operands.locations[2],
                        StringView{"Unknown preset '"} + operands.values[2] +
                            "', expected 'bash', 'sh', or 'kosh'");

  let const settings = make_koshconf_preset(*preset);
#if K_PLATFORM_ISNT K_WIN32
  if (os::get_effective_user_id() == 0)
    return create_system_templates(ec, cxt, settings.view()) ? 0 : 1;
#endif
  let const path = require_user_path(ec, cxt);

  if (!path.has_value()) return 1;
  bool written;
  try {
    written =
        write_koshconf_file(*path, settings.view(), FLAG_FORCE.is_enabled());
  } catch (const Error &error) {
    report_caught_error(ec, cxt, ec.source_location(), error);

    return 1;
  }

  if (!written) {
    report_soft_builtin_error(ec, cxt, ec.source_location(),
                              "The configuration file '" + path->text() +
                                  "' already exists",
                              "Pass --force to replace it");
    return 1;
  }

  report_written_file(ec, cxt, StringView{"preset="} + mood_name(*preset),
                      *path);

  let const script = get_user_script_path("rc.kosh");

  if (script.has_value() && !script->exists()) {
    try {
      if (write_koshconf_file(*script, RC, false))
        report_written_file(ec, cxt, StringView{}, *script);
    } catch (const Error &error) {
      report_caught_error(ec, cxt, ec.source_location(), error);
      return 1;
    }
  }

  unused(create_system_templates(ec, cxt, settings.view()));

  return 0;
}

fn
run_set(const ExecContext       &ec,
        EvalContext             &cxt,
        const koshconf_operands &operands) throws -> i32
{
  if (operands.values.count() != 4)
    return report_usage(ec, cxt, ec.source_location(),
                        "The set form takes an option name and a value");

  let const *option = find_named_option(ec, cxt, operands, 2);
  if (option == nullptr) return 1;

  let const value = operands.values[3].view();

  let const should_persist = FLAG_PERSIST.is_enabled();

  if (should_persist && !option->is_configurable()) {
    report_soft_builtin_error(
        ec, cxt, operands.locations[2],
        StringView{"The '"} + option->koshconf_name +
            "' option cannot be written with --persist",
        "Read-only, invocation-only, and session-dependent options are not "
        "written to the file");

    return 1;
  }

  if (let const problem = find_koshconf_value_problem(*option, value);
      problem.has_value())
  {
    report_soft_builtin_error(ec, cxt, operands.locations[3], problem->view());

    return 1;
  }

  let persisted_value = String{heap_allocator()};

  if (should_persist) {
    persisted_value = option->type == option_type::String
                          ? String{heap_allocator(), value}
                          : format_option_number(
                                *option, *parse_option_number(*option, value));
    try {
      unused(format_koshconf_line(*option, persisted_value.view()));
    } catch (const Error &error) {
      report_soft_builtin_error(ec, cxt, operands.locations[3],
                                error.message().view());

      return 1;
    }
  }

  let path = Maybe<Path>{None};

  if (should_persist) {
    path = require_user_path(ec, cxt);

    if (!path.has_value()) return 1;
  }

  /* the session changes first, and a file write that fails puts the previous
     value back, so the session and the file change together. */
  let const previous_text = read_option_text(cxt, *option);

  try {
    write_option_text(cxt, *option, value, option_origin::Koshconf);
  } catch (const Error &error) {
    report_caught_error(ec, cxt, operands.locations[3], error);

    return 1;
  }

  if (!should_persist) return 0;

  try {
    persist_koshconf_setting(*path, *option, persisted_value.view());
  } catch (const Error &error) {
    write_option_text(cxt, *option, previous_text.view(),
                      option_origin::Koshconf);
    report_caught_error(ec, cxt, ec.source_location(), error);

    return 1;
  }

  report_written_file(
      ec, cxt, format_koshconf_line(*option, persisted_value.view()), *path);

  return 0;
}

fn
run_get(const ExecContext       &ec,
        EvalContext             &cxt,
        const koshconf_operands &operands) throws -> i32
{
  if (operands.values.count() != 3)
    return report_usage(ec, cxt, ec.source_location(),
                        "The get form takes one option name");

  let const *option = find_named_option(ec, cxt, operands, 2);

  if (option == nullptr) return 1;

  /* at this point: the operand count is three, and option points to a
     registry entry. */
  let line = read_option_text(cxt, *option);

  line += '\n';
  ec.print_to_stdout(line);

  return 0;
}

fn
run_list(const ExecContext       &ec,
         EvalContext             &cxt,
         const koshconf_operands &operands) throws -> i32
{
  if (operands.values.count() != 2)
    return report_usage(ec, cxt, operands.locations[2],
                        "The list form takes no operand");

  let listed   = ArrayList<const OptionDescriptor *>{cxt.scratch_allocator()};
  let set_only = ArrayList<const OptionDescriptor *>{cxt.scratch_allocator()};

  for (let const &option : get_option_registry()) {
    if (option.is_set_alias)
      set_only.push(&option);
    else
      listed.push(&option);
  }

  let const sorted = steal(listed).make_sorted(
      [](const OptionDescriptor *left, const OptionDescriptor *right) {
        return StringView{left->koshconf_name} <
               StringView{right->koshconf_name};
      });

  let out = String{cxt.scratch_allocator()};

  out += LIST_HEADING;
  out += '\n';

  for (let const *option_pointer : sorted) {
    let const &option = *option_pointer;
    let const  line   = format_koshconf_display_line(
        option, read_option_text(cxt, option).view());

    out += line.view();
    out += '\n';
    if (!FLAG_ALL.is_enabled()) continue;

    let const alias = get_legacy_koshconf_alias(option);

    if (!alias.has_value()) continue;

    out += alias->view();
    out += line.view().substring(option.koshconf_name.length);
    out += '\n';
  }

  if (FLAG_ALL.is_enabled()) {
    for (let const *option_pointer : set_only) {
      let const set_only_alias = get_legacy_koshconf_alias(*option_pointer);

      if (!set_only_alias.has_value()) continue;

      out += set_only_alias->view();
      out += '=';
      out += read_option_text(cxt, *option_pointer).view();
      out += '\n';
    }
  }

  ec.print_to_stdout(out);

  return 0;
}

fn
run_load(const ExecContext       &ec,
         EvalContext             &cxt,
         const koshconf_operands &operands) throws -> i32
{
  if (operands.values.count() != 3)
    return report_usage(ec, cxt, ec.source_location(),
                        "The load form takes one encoded value");

  let reading = koshconf_reading{};

  if (let const problem =
          read_koshconf_blob(operands.values[2].view(), reading);
      problem.has_value())
  {
    report_soft_builtin_error(ec, cxt, operands.locations[2],
                              "The value is not a valid KOSHCONF encoding: " +
                                  *problem);

    return 1;
  }

  /* at this point: the operand count is three, and reading holds the
     settings and warnings decoded from the KOSHCONF value. */
  apply_koshconf_settings(cxt, reading, option_origin::Koshconf);

  for (let const &warning : reading.warnings) {
    ec.print_to_stderr(warning.view());
    ec.print_to_stderr("\n");
  }

  return 0;
}

fn
run_save(const ExecContext       &ec,
         EvalContext             &cxt,
         const koshconf_operands &operands) throws -> i32
{
  if (operands.values.count() != 2)
    return report_usage(ec, cxt, operands.locations[2],
                        "The save form takes no operand");

  if (!FLAG_PERSIST.is_enabled()) {
    let blob = encode_koshconf_blob(cxt);

    blob += '\n';
    ec.print_to_stdout(blob);

    return 0;
  }

  let const path = require_user_path(ec, cxt);

  if (!path.has_value()) return 1;

  /* at this point: no operand follows save, --persist is set, and path
     holds the user configuration file. */
  try {
    persist_koshconf_snapshot(*path, cxt);
  } catch (const Error &error) {
    report_caught_error(ec, cxt, ec.source_location(), error);

    return 1;
  }

  report_written_file(ec, cxt, StringView{}, *path);

  return 0;
}

} /* namespace */

fn
Koshconf::execute(ExecContext &ec, EvalContext &cxt) const throws -> i32
{
  let operand_locations = ArrayList<SourceLocation>{cxt.scratch_allocator()};
  let const args        = PARSE_BUILTIN_ARGS_WITH_OPTIONS(
      ec, operand_locations, .should_accept_negative_number_operand = true,
      .should_allow_options_after_operands = true);

  if (FLAG_HELP.is_enabled()) SHOW_BUILTIN_HELP_AND_RETURN(ec);

  if (args.count() < 2)
    return report_usage(ec, cxt, ec.source_location(),
                        "A subcommand is required");

  let const command = KOSHCONF_COMMANDS.find(args[1]);

  if (!command.has_value()) {
    let suggestion = utils::NameSuggestion{args[1].view()};

    for (let const &entry : KOSHCONF_COMMAND_ENTRIES)
      suggestion.consider(entry.key.to_string(heap_allocator()).view());

    let const close_match = suggestion.take_suggestion();

    report_soft_builtin_error(
        ec, cxt, operand_locations[1],
        StringView{"Unknown subcommand '"} + args[1] +
            "', expected 'create', 'set', 'get', 'list', 'load', or 'save'",
        close_match.has_value()
            ? StringView{"Did you mean '"} + *close_match + "'?"
            : String{heap_allocator(), "Run `koshconf --help` for the forms"});

    return 2;
  }

  if (FLAG_ALL.is_enabled() && *command != koshconf_command::List) {
    return report_usage(ec, cxt, ec.source_location(),
                        "Only the list form accepts --all");
  }

  if (FLAG_PERSIST.is_enabled() &&
      (*command != koshconf_command::Set && *command != koshconf_command::Save))
  {
    return report_usage(ec, cxt, ec.source_location(),
                        "Only the set and save forms accept --persist");
  }

  if (FLAG_FORCE.is_enabled() && *command != koshconf_command::Create) {
    return report_usage(ec, cxt, ec.source_location(),
                        "Only the create form accepts --force");
  }

  let const is_mutation =
      *command == koshconf_command::Create ||
      *command == koshconf_command::Set || *command == koshconf_command::Load ||
      (*command == koshconf_command::Save && FLAG_PERSIST.is_enabled());

  if (is_mutation &&
      cxt.runtime_state().option_is_enabled(shell_option_id::Restricted))
  {
    report_soft_builtin_error(
        ec, cxt,
        "Changing settings with koshconf is forbidden in a restricted shell");

    return 1;
  }

  /* at this point: command is a known form, its flags are valid, and a
     mutating form runs only when the restricted option is off. */
  LOG(Debug, "koshconf running the '%s' form", args[1].c_str());

  let const operands = koshconf_operands{args, operand_locations};

  switch (*command) {
  case koshconf_command::Create: return run_create(ec, cxt, operands);
  case koshconf_command::Set:    return run_set(ec, cxt, operands);
  case koshconf_command::Get:    return run_get(ec, cxt, operands);
  case koshconf_command::List:   return run_list(ec, cxt, operands);
  case koshconf_command::Load:   return run_load(ec, cxt, operands);
  case koshconf_command::Save:   return run_save(ec, cxt, operands);
  }

  unreachable("Unhandled koshconf form");
}

} /* namespace koshka */
