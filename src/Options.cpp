/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file defines the option registry, its name, letter, and id lookups, and
 * the compact shopt indexes. It loads and stores each option through the
 * runtime state that owns its value.
 */

#include "Options.hpp"

#include "Completion.hpp"
#include "Errors.hpp"
#include "Eval.hpp"
#include "base/StaticStringMap.hpp"
#include "base/Trace.hpp"
#include "platform/Platform.hpp"

namespace koshka {

namespace {

constexpr OptionText BOOLEAN_VALUE_NAMES[] = {"off", "on"};
constexpr OptionText MOOD_VALUE_NAMES[] = {"kosh", "sh", "bash", "bash-posix"};
constexpr OptionText TAB_SELECTOR_VALUE_NAMES[]  = {"interactive", "external",
                                                    "plain"};
constexpr OptionText WARNING_LEVEL_VALUE_NAMES[] = {"0", "1", "2", "3"};
constexpr OptionText EDITOR_MODE_VALUE_NAMES[]   = {"emacs", "vi"};
constexpr OptionText SPACE_AFTER_COMPLETION_VALUE_NAMES[] = {
    "off", "on", "on-excluding-trailing-slash"};

static_assert(static_cast<u8>(mimic_mood::Default) == 0);
static_assert(static_cast<u8>(mimic_mood::Posix) == 1);
static_assert(static_cast<u8>(mimic_mood::Bash) == 2);
static_assert(static_cast<u8>(mimic_mood::BashPosix) == 3);
static_assert(static_cast<u8>(tab_selector_mode::Interactive) == 0);
static_assert(static_cast<u8>(tab_selector_mode::External) == 1);
static_assert(static_cast<u8>(tab_selector_mode::Plain) == 2);

template <usize Count>
consteval fn
enum_values(const OptionText (&names)[Count]) wontthrow -> option_enum_values
{
  return option_enum_values{names, static_cast<u8>(Count)};
}

struct entry_shape
{
  OptionText set_name{};
  OptionText shopt_name{};
  OptionText variable_name{};
  OptionText help{};
  char       letter{'\0'};
};

consteval fn
make_entry(u16             id,
           OptionText      koshconf_name,
           option_type     type,
           option_class    category,
           option_storage  storage,
           shell_option_id shell_option,
           entry_shape     shape,
           u8              default_value,
           u8              bash_default_value) wontthrow -> OptionDescriptor
{
  OptionDescriptor entry{};

  entry.koshconf_name       = koshconf_name;
  entry.set_name            = shape.set_name;
  entry.shopt_name          = shape.shopt_name;
  entry.variable_name       = shape.variable_name;
  entry.help                = shape.help;
  entry.enum_values         = type == option_type::Boolean
                                  ? enum_values(BOOLEAN_VALUE_NAMES)
                                  : option_enum_values{};
  entry.id                  = id;
  entry.type                = type;
  entry.category            = category;
  entry.storage             = storage;
  entry.shell_option        = shell_option;
  entry.letter              = shape.letter;
  entry.default_value       = default_value;
  entry.bash_default_value  = bash_default_value;
  entry.posix_default_value = bash_default_value;
  entry.strict_value        = default_value;
  entry.is_listed_by_set    = !shape.set_name.is_empty();

  return entry;
}

consteval fn
flag(u16             id,
     OptionText      koshconf_name,
     option_class    category,
     shell_option_id shell_option,
     entry_shape     shape,
     bool            is_on) wontthrow -> OptionDescriptor
{
  return make_entry(id, koshconf_name, option_type::Boolean, category,
                    option_storage::ShellOption, shell_option, shape, is_on,
                    is_on);
}

consteval fn
posix_flag(u16             id,
           OptionText      koshconf_name,
           option_class    category,
           shell_option_id shell_option,
           entry_shape     shape,
           bool            is_on) wontthrow -> OptionDescriptor
{
  let entry = flag(id, koshconf_name, category, shell_option, shape, is_on);

  entry.is_posix_set_option = true;

  return entry;
}

consteval fn
shopt_flag(u16          id,
           OptionText   koshconf_name,
           option_class category,
           OptionText   shopt_name,
           OptionText   help,
           bool         is_on_in_kosh,
           bool         is_on_in_bash) wontthrow -> OptionDescriptor
{
  return make_entry(id, koshconf_name, option_type::Boolean, category,
                    option_storage::Shopt, shell_option_id::Count,
                    entry_shape{{}, shopt_name, {}, help}, is_on_in_kosh,
                    is_on_in_bash);
}

/* A Bash shopt option that Koshka accepts and ignores. Its only koshconf
   name is the bash.legacy. spelling. */
consteval fn
ignored_shopt_flag(u16          id,
                   OptionText   koshconf_name,
                   option_class category,
                   OptionText   shopt_name,
                   bool         is_on) wontthrow -> OptionDescriptor
{
  return shopt_flag(id, koshconf_name, category, shopt_name,
                    "Accept the Bash option without changing behavior.", is_on,
                    is_on);
}

consteval fn
set_alias(OptionText      set_name,
          shell_option_id shell_option,
          OptionText      help,
          bool            is_on) wontthrow -> OptionDescriptor
{
  let entry =
      make_entry(0, {}, option_type::Boolean, option_class::Interactive,
                 option_storage::EditorMode, shell_option,
                 entry_shape{.set_name = set_name, .help = help}, is_on, is_on);

  entry.is_set_alias = true;

  return entry;
}

consteval fn
posix_alias(OptionDescriptor entry) wontthrow -> OptionDescriptor
{
  entry.is_posix_set_option = true;

  return entry;
}

consteval fn
set_only(OptionDescriptor entry) wontthrow -> OptionDescriptor
{
  entry.id            = 0;
  entry.koshconf_name = {};
  entry.is_set_alias  = true;

  return entry;
}

consteval fn
invocation_only(OptionDescriptor entry) wontthrow -> OptionDescriptor
{
  entry.is_invocation_only = true;

  return entry;
}

consteval fn
kept_out_of_koshconf(OptionDescriptor entry) wontthrow -> OptionDescriptor
{
  entry.is_kept_out_of_koshconf = true;

  return entry;
}

consteval fn
with_posix_default(OptionDescriptor entry, u8 value)
    wontthrow -> OptionDescriptor
{
  entry.posix_default_value = value;

  return entry;
}

consteval fn
with_default_text(OptionDescriptor entry, OptionText default_text) wontthrow
    -> OptionDescriptor
{
  entry.default_text = default_text;

  return entry;
}

consteval fn
special(OptionDescriptor entry, option_storage storage) wontthrow
    -> OptionDescriptor
{
  entry.storage = storage;

  return entry;
}

consteval fn
with_enum(OptionDescriptor entry, option_enum_values values) wontthrow
    -> OptionDescriptor
{
  entry.enum_values = values;

  return entry;
}

consteval fn
fixed_in_kosh(OptionDescriptor entry, u8 strict_value) wontthrow
    -> OptionDescriptor
{
  entry.strict_value          = strict_value;
  entry.is_fixed_in_kosh_mood = true;

  return entry;
}

consteval fn
read_only(OptionDescriptor entry) wontthrow -> OptionDescriptor
{
  entry.is_read_only = true;

  return entry;
}

consteval fn
unlisted(OptionDescriptor entry) wontthrow -> OptionDescriptor
{
  entry.is_listed_by_set = false;

  return entry;
}

consteval fn
session_dependent(OptionDescriptor entry) wontthrow -> OptionDescriptor
{
  entry.is_session_dependent = true;

  return entry;
}

consteval fn
bash_default_follows_session(OptionDescriptor entry)
    wontthrow -> OptionDescriptor
{
  entry.is_bash_default_session_dependent = true;

  return entry;
}

constexpr let INTERACTIVE     = option_class::Interactive;
constexpr let SEMANTIC        = option_class::Semantic;
constexpr let NO_SHELL_OPTION = shell_option_id::Count;

constexpr OptionDescriptor OPTION_REGISTRY[] = {
    with_enum(make_entry(1,
                         "mood",
                         option_type::Enum,
                         SEMANTIC,
                         option_storage::Mood,
                         NO_SHELL_OPTION,
                         entry_shape{.help   = "Choose the grammar and the "
                                               "startup files: kosh, sh, "
                                               "bash, or bash-posix.",
                                     .letter = 'M'},
                         0,
                         2),
              enum_values(MOOD_VALUE_NAMES)),
    with_enum(make_entry(2,
                         "completion.menu_style",
                         option_type::Enum,
                         INTERACTIVE,
                         option_storage::TabSelector,
                         NO_SHELL_OPTION,
                         entry_shape{.help = "Show completion candidates in "
                                             "the interactive menu, an "
                                             "external selector, or a plain "
                                             "list."},
                         0,
                         0),
              enum_values(TAB_SELECTOR_VALUE_NAMES)),
    flag(3,
         "editor.hints.show_command_synopsis",
         INTERACTIVE,
         shell_option_id::InteractiveHints,
         entry_shape{{},
                     {},
                     {},
                     "Show the synopsis or flag description of the "
                     "command under the cursor below the input."},
         true),
    flag(4,
         "editor.hints.show_live_diagnostics",
         INTERACTIVE,
         shell_option_id::InteractiveDiagnostics,
         entry_shape{{},
                     {},
                     {},
                     "Show the syntax problem or analysis finding of "
                     "the line below the input."},
         true),
    flag(5,
         "editor.auto_close_brackets_and_quotes",
         INTERACTIVE,
         shell_option_id::AutoPair,
         entry_shape{{},
                     {},
                     {},
                     "Insert the closer after a typed bracket, brace, "
                     "or quote."},
         false),
    flag(7,
         "editor.request_extended_key_reports",
         INTERACTIVE,
         shell_option_id::ExtendedKeys,
         entry_shape{{},
                     {},
                     {},
                     "Ask the terminal to report modified keys such as "
                     "Ctrl-Shift-Z separately while a line is read."},
         true),
    flag(8,
         "editor.history.arrow_keys_search_by_typed_prefix",
         INTERACTIVE,
         shell_option_id::HistoryPrefixSearch,
         entry_shape{{},
                     {},
                     {},
                     "Recall only history entries that begin with the "
                     "typed text on Up and Down."},
         true),
    kept_out_of_koshconf(make_entry(
        9,
        "editor.history.file_path",
        option_type::String,
        INTERACTIVE,
        option_storage::Variable,
        NO_SHELL_OPTION,
        entry_shape{{},
                    {},
                    "KOSH_HISTORY_FILE",
                    "Store command history in this file. KOSH_HISTORY_FILE "
                    "supplies the value."},
        0,
        0)),
    with_default_text(
        make_entry(10,
                   "editor.history.max_entries",
                   option_type::String,
                   INTERACTIVE,
                   option_storage::Variable,
                   NO_SHELL_OPTION,
                   entry_shape{{},
                               {},
                               "KOSH_HISTORY_SIZE",
                               "Keep at most this many history entries. "
                               "KOSH_HISTORY_SIZE supplies the value, and 0 "
                               "keeps none."},
                   0,
                   0),
        "4096"),
    with_enum(
        make_entry(11,
                   "completion.add_space_after_completed_word",
                   option_type::Enum,
                   INTERACTIVE,
                   option_storage::SpaceAfterCompletion,
                   shell_option_id::SpaceAfterCompletion,
                   entry_shape{.help = "Insert a space after an accepted "
                                       "completion: off for never, on for "
                                       "always, or on-excluding-trailing-slash "
                                       "for all but a directory."},
                   0,
                   0),
        enum_values(SPACE_AFTER_COMPLETION_VALUE_NAMES)),
    with_enum(make_entry(12,
                         "optimizer.warning_level",
                         option_type::Enum,
                         INTERACTIVE,
                         option_storage::WarningLevel,
                         NO_SHELL_OPTION,
                         entry_shape{.help = "Set the diagnostic level from 0 "
                                             "to 3: 0 keeps the mood's "
                                             "default, and 1, 2, and 3 act "
                                             "as -W, -WW, and -WWW.",
                                     .letter = 'W'},
                         0,
                         0),
              enum_values(WARNING_LEVEL_VALUE_NAMES)),
    special(
        flag(13,
             "optimizer.show_annoying_tier",
             INTERACTIVE,
             NO_SHELL_OPTION,
             entry_shape{{}, {}, {}, "Report the annoying diagnostic tier."},
             true),
        option_storage::AnnoyingDiagnostics),
    special(flag(14,
                 "optimizer.analyze_before_running",
                 SEMANTIC,
                 NO_SHELL_OPTION,
                 entry_shape{{}, {}, {}, "Analyze each chunk before it runs."},
                 true),
            option_storage::Analysis),
    flag(15,
         "interpreter.resolve_koshkit_applets_as_commands",
         SEMANTIC,
         shell_option_id::Koshkit,
         entry_shape{{},
                     {},
                     {},
                     "Let the bash and sh moods run a bundled koshkit "
                     "utility by its plain name when PATH has no program "
                     "of that name. The kosh mood always does, regardless "
                     "of this value."},
         false),
    fixed_in_kosh(
        make_entry(16,
                   "interpreter.arithmetic_uses_big_numbers",
                   option_type::Boolean,
                   SEMANTIC,
                   option_storage::ShellOption,
                   shell_option_id::ExtendedArithmetic,
                   entry_shape{{},
                               {},
                               {},
                               "Use arbitrary-precision integers and finite "
                               "decimal values."},
                   1,
                   0),
        1),
    flag(
        17,
        "interpreter.mimic_shebang",
        SEMANTIC,
        shell_option_id::Mimicry,
        entry_shape{
            {}, {}, {}, "Mimic the shell selected by a script's shebang.", 'I'},
        false),
    unlisted(flag(
        18,
        "debug.print_syntax_tree",
        SEMANTIC,
        shell_option_id::ShowAst,
        entry_shape{{}, {}, {}, "Print the AST before each command runs.", 'A'},
        false)),
    unlisted(flag(19,
                  "debug.print_lexed_word_escapes",
                  SEMANTIC,
                  shell_option_id::ShowLexedWords,
                  entry_shape{{},
                              {},
                              {},
                              "Print the escape bitmap after each "
                              "parse.",
                              'R'},
                  false)),
    unlisted(flag(20,
                  "debug.report_nonzero_exit_codes",
                  SEMANTIC,
                  shell_option_id::ShowExitCode,
                  entry_shape{{},
                              {},
                              {},
                              "Show diagnostics for every non-zero "
                              "exit code."},
                  false)),
    unlisted(flag(21,
                  "debug.report_every_exit_code",
                  SEMANTIC,
                  shell_option_id::ShowAllExitCodes,
                  entry_shape{{},
                              {},
                              {},
                              "Show diagnostics for every exit code, "
                              "including a successful zero.",
                              'N'},
                  false)),
    unlisted(flag(22,
                  "debug.print_evaluation_statistics",
                  SEMANTIC,
                  shell_option_id::ShowStats,
                  entry_shape{{},
                              {},
                              {},
                              "Print evaluation statistics after each "
                              "run.",
                              'S'},
                  false)),
    unlisted(flag(
        23,
        "debug.print_memory_report_at_exit",
        SEMANTIC,
        shell_option_id::ShowMemory,
        entry_shape{{}, {}, {}, "Print a detailed memory report at exit.", 'G'},
        false)),
    flag(24,
         "completion.on_tab",
         INTERACTIVE,
         shell_option_id::TabCompletion,
         entry_shape{{},
                     {},
                     {},
                     "Complete the word under the cursor on Tab. Turning "
                     "this off also turns off the ghost suggestion and the "
                     "syntax colors."},
         true),
    flag(25,
         "editor.highlight_syntax_and_show_ghost_text",
         INTERACTIVE,
         shell_option_id::SyntaxHighlighting,
         entry_shape{{},
                     {},
                     {},
                     "Color the input by syntax and suggest the rest of the "
                     "word in ghost text. Both also need "
                     "completion.on_tab on."},
         true),
    special(flag(26,
                 "optimizer.show_source_traces",
                 INTERACTIVE,
                 NO_SHELL_OPTION,
                 entry_shape{{},
                             {},
                             {},
                             "Show the backtrace of sourced files and "
                             "function calls below an error or warning."},
                 true),
            option_storage::SourceTraces),
    make_entry(27,
               "init_moods",
               option_type::String,
               SEMANTIC,
               option_storage::InitMoods,
               NO_SHELL_OPTION,
               entry_shape{{},
                           {},
                           {},
                           "Source the startup files of each listed mood, "
                           "comma separated, when the shell is interactive "
                           "or a login shell. Empty selects the session "
                           "mood."},
               0,
               0),

    posix_flag(64,
               "posix.interpreter.export_every_assigned_variable",
               SEMANTIC,
               shell_option_id::Allexport,
               entry_shape{"allexport",
                           {},
                           {},
                           "Mark every assigned variable for the environment.",
                           'a'},
               false),
    posix_flag(65,
               "posix.editor.jobs_report_status_immediately",
               INTERACTIVE,
               shell_option_id::Notify,
               entry_shape{"notify",
                           {},
                           {},
                           "Report a background job's completion immediately "
                           "when it finishes.",
                           'b'},
               false),
    posix_flag(
        66,
        "posix.interpreter.exit_on_command_failure",
        SEMANTIC,
        shell_option_id::Errexit,
        entry_shape{
            "errexit", {}, {}, "Exit on the first command that fails.", 'e'},
        false),
    posix_flag(
        67,
        "posix.interpreter.glob_disabled",
        SEMANTIC,
        shell_option_id::Noglob,
        entry_shape{"noglob", {}, {}, "Disable pathname expansion.", 'f'},
        false),
    flag(69,
         "bash.interpreter.assignments_anywhere_in_command",
         SEMANTIC,
         shell_option_id::Keyword,
         entry_shape{"keyword",
                     {},
                     {},
                     "Place assignment arguments anywhere in a command "
                     "into its environment.",
                     'k'},
         false),
    session_dependent(posix_flag(
        70,
        "posix.interpreter.job_control",
        INTERACTIVE,
        shell_option_id::Monitor,
        entry_shape{"monitor",
                    {},
                    {},
                    "Run background jobs in their own process group with "
                    "notifications.",
                    'm'},
        false)),
    invocation_only(
        posix_flag(71,
                   "posix.interpreter.parse_without_executing",
                   SEMANTIC,
                   shell_option_id::Noexec,
                   entry_shape{"noexec",
                               {},
                               {},
                               "Read and parse commands but do not run "
                               "them.",
                               'n'},
                   false)),
    invocation_only(flag(72,
                         "bash.interpreter.exit_after_one_command",
                         SEMANTIC,
                         shell_option_id::Onecmd,
                         entry_shape{"onecmd",
                                     {},
                                     {},
                                     "Exit after reading and executing one "
                                     "top-level command.",
                                     't'},
                         false)),
    invocation_only(flag(73,
                         "bash.interpreter.privileged_mode",
                         SEMANTIC,
                         shell_option_id::Privileged,
                         entry_shape{"privileged",
                                     {},
                                     {},
                                     "Retain elevated ids and suppress "
                                     "environment startup files.",
                                     'p'},
                         false)),
    fixed_in_kosh(
        posix_flag(
            74,
            "posix.interpreter.unset_variable_is_error",
            SEMANTIC,
            shell_option_id::Nounset,
            entry_shape{
                "nounset", {}, {}, "Treat an unset variable as an error.", 'u'},
            false),
        1),
    posix_flag(75,
               "posix.debug.trace_input_lines",
               SEMANTIC,
               shell_option_id::Verbose,
               entry_shape{"verbose",
                           {},
                           {},
                           "Write input to standard error as it is read.",
                           'v'},
               false),
    posix_flag(76,
               "posix.debug.trace_expanded_commands",
               SEMANTIC,
               shell_option_id::Xtrace,
               entry_shape{"xtrace",
                           {},
                           {},
                           "Print each command after expansion before it runs.",
                           'x'},
               false),
    flag(77,
         "bash.interpreter.brace_expansion",
         SEMANTIC,
         shell_option_id::Braceexpand,
         entry_shape{"braceexpand", {}, {}, "Enable brace expansion.", 'B'},
         true),
    posix_flag(78,
               "posix.interpreter.redirect_refuses_to_overwrite_files",
               SEMANTIC,
               shell_option_id::Noclobber,
               entry_shape{"noclobber",
                           {},
                           {},
                           "Refuse to overwrite an existing file through '>'.",
                           'C'},
               false),
    flag(79,
         "bash.interpreter.trap_err_inherited_by_functions",
         SEMANTIC,
         shell_option_id::Errtrace,
         entry_shape{"errtrace",
                     {},
                     {},
                     "Let shell functions, command substitutions, and "
                     "subshells inherit the ERR trap.",
                     'E'},
         false),
    session_dependent(flag(
        80,
        "bash.editor.history.bang_expansion",
        INTERACTIVE,
        shell_option_id::Histexpand,
        entry_shape{"histexpand",
                    {},
                    {},
                    "Expand history references introduced by an exclamation "
                    "mark.",
                    'H'},
        false)),
    flag(81,
         "bash.interpreter.cd_resolves_symlinks",
         SEMANTIC,
         shell_option_id::Physical,
         entry_shape{"physical",
                     {},
                     {},
                     "Resolve symbolic links while changing directories.",
                     'P'},
         false),
    flag(82,
         "bash.interpreter.trap_debug_and_return_inherited_by_functions",
         SEMANTIC,
         shell_option_id::Functrace,
         entry_shape{"functrace",
                     {},
                     {},
                     "Let shell functions, command substitutions, and "
                     "subshells inherit the DEBUG and RETURN traps.",
                     'T'},
         false),
    fixed_in_kosh(
        posix_flag(83,
                   "posix.interpreter.pipeline_fails_on_any_stage",
                   SEMANTIC,
                   shell_option_id::Pipefail,
                   entry_shape{"pipefail",
                               {},
                               {},
                               "Report a pipeline's status as the rightmost "
                               "stage that failed."},
                   false),
        1),
    session_dependent(flag(
        84,
        "bash.editor.history.records_commands",
        INTERACTIVE,
        shell_option_id::History,
        entry_shape{"history", {}, {}, "Store commands in the history list."},
        false)),
    posix_flag(85,
               "posix.editor.ctrl_d_does_not_exit",
               INTERACTIVE,
               shell_option_id::Ignoreeof,
               entry_shape{"ignoreeof",
                           {},
                           {},
                           "Require repeated end-of-file input before an "
                           "interactive shell exits."},
               false),
    with_enum(make_entry(87,
                         "editor.base_mode",
                         option_type::Enum,
                         INTERACTIVE,
                         option_storage::EditorMode,
                         NO_SHELL_OPTION,
                         entry_shape{.help = "Edit the command line with "
                                             "emacs or vi key bindings."},
                         0,
                         0),
              enum_values(EDITOR_MODE_VALUE_NAMES)),
    session_dependent(special(
        flag(89,
             "bash.interpreter.posixly_correct",
             SEMANTIC,
             NO_SHELL_OPTION,
             entry_shape{"posix", {}, {}, "Switch to the bash-posix mood."},
             false),
        option_storage::Posix)),

    shopt_flag(128,
               "bash.editor.cd_by_typing_directory_name",
               INTERACTIVE,
               "autocd",
               "Change to a directory typed as a command name.",
               true,
               true),
    ignored_shopt_flag(129,
                       "bash.legacy.assoc_expand_once",
                       SEMANTIC,
                       "assoc_expand_once",
                       false),
    shopt_flag(130,
               "bash.interpreter.cd_to_variable_value",
               SEMANTIC,
               "cdable_vars",
               "Treat a cd operand that is not a directory as a variable "
               "that holds a directory path.",
               false,
               false),
    ignored_shopt_flag(
        131, "bash.legacy.cdspell", INTERACTIVE, "cdspell", false),
    shopt_flag(132,
               "bash.interpreter.verify_remembered_command_paths",
               SEMANTIC,
               "checkhash",
               "Check that a remembered command path still exists before "
               "running it.",
               false,
               false),
    ignored_shopt_flag(
        133, "bash.legacy.checkjobs", INTERACTIVE, "checkjobs", false),
    ignored_shopt_flag(
        134, "bash.legacy.checkwinsize", INTERACTIVE, "checkwinsize", true),
    ignored_shopt_flag(135,
                       "bash.legacy.complete_fullquote",
                       INTERACTIVE,
                       "complete_fullquote",
                       true),
    ignored_shopt_flag(
        136, "bash.legacy.direxpand", INTERACTIVE, "direxpand", false),
    ignored_shopt_flag(
        137, "bash.legacy.dirspell", INTERACTIVE, "dirspell", false),
    shopt_flag(138,
               "bash.interpreter.glob_includes_dotfiles",
               SEMANTIC,
               "dotglob",
               "Let a glob match filenames that begin with a dot.",
               false,
               false),
    ignored_shopt_flag(
        139, "bash.legacy.execfail", SEMANTIC, "execfail", false),
    bash_default_follows_session(
        with_posix_default(shopt_flag(140,
                                      "bash.interpreter.aliases_expand",
                                      SEMANTIC,
                                      "expand_aliases",
                                      "Expand aliases in commands.",
                                      true,
                                      false),
                           1)),
    shopt_flag(141,
               "bash.debug.debugger_support",
               SEMANTIC,
               "extdebug",
               "Enable the behavior Bash provides for debuggers.",
               false,
               false),
    shopt_flag(142,
               "bash.interpreter.glob_extended_patterns",
               SEMANTIC,
               "extglob",
               "Accept the extended patterns ?(), *(), +(), @(), and !().",
               true,
               false),
    ignored_shopt_flag(143, "bash.legacy.extquote", SEMANTIC, "extquote", true),
    fixed_in_kosh(make_entry(144,
                             "bash.interpreter.glob_no_match_is_error",
                             option_type::Boolean,
                             SEMANTIC,
                             option_storage::Failglob,
                             shell_option_id::Failglob,
                             entry_shape{{},
                                         "failglob",
                                         {},
                                         "Fail a command whose glob matches "
                                         "nothing."},
                             1,
                             0),
                  1),
    ignored_shopt_flag(
        145, "bash.legacy.force_fignore", INTERACTIVE, "force_fignore", true),
    ignored_shopt_flag(
        146, "bash.legacy.globasciiranges", SEMANTIC, "globasciiranges", true),
    shopt_flag(147,
               "bash.interpreter.glob_never_matches_dot_and_dotdot",
               SEMANTIC,
               "globskipdots",
               "Never let a glob match . or ..",
               true,
               true),
    shopt_flag(148,
               "bash.interpreter.glob_double_star_recurses",
               SEMANTIC,
               "globstar",
               "Let ** in a glob match directories at any depth.",
               false,
               false),
    ignored_shopt_flag(
        149, "bash.legacy.gnu_errfmt", INTERACTIVE, "gnu_errfmt", false),
    ignored_shopt_flag(
        150, "bash.legacy.histreedit", INTERACTIVE, "histreedit", false),
    ignored_shopt_flag(
        151, "bash.legacy.histverify", INTERACTIVE, "histverify", false),
    ignored_shopt_flag(
        152, "bash.legacy.hostcomplete", INTERACTIVE, "hostcomplete", true),
    ignored_shopt_flag(
        153, "bash.legacy.huponexit", INTERACTIVE, "huponexit", false),
    shopt_flag(154,
               "bash.interpreter.command_substitution_inherits_exit_on_failure",
               SEMANTIC,
               "inherit_errexit",
               "Let a command substitution inherit set -e.",
               false,
               false),
    make_entry(155,
               "bash.editor.interactive_comments",
               option_type::Boolean,
               INTERACTIVE,
               option_storage::Shopt,
               NO_SHELL_OPTION,
               entry_shape{"interactive-comments",
                           "interactive_comments",
                           {},
                           "Allow comments in interactive shell input."},
               1,
               1),
    shopt_flag(156,
               "bash.interpreter.pipeline_last_stage_runs_in_shell",
               SEMANTIC,
               "lastpipe",
               "Run the last stage of a pipeline in the current shell.",
               false,
               false),
    shopt_flag(157,
               "bash.interpreter.local_inherits_outer_value",
               SEMANTIC,
               "localvar_inherit",
               "Give a new local variable the value of the variable it "
               "shadows.",
               false,
               false),
    shopt_flag(158,
               "bash.interpreter.local_unset_hides_outer",
               SEMANTIC,
               "localvar_unset",
               "Keep a local variable unset by unset from exposing the "
               "outer one.",
               false,
               false),
    invocation_only(read_only(make_entry(
        159,
        "bash.interpreter.login_shell",
        option_type::Boolean,
        INTERACTIVE,
        option_storage::Login,
        NO_SHELL_OPTION,
        entry_shape{{},
                    "login_shell",
                    {},
                    "Whether the shell started as a login shell, fixed at "
                    "startup."},
        0,
        0))),
    ignored_shopt_flag(
        160, "bash.legacy.mailwarn", INTERACTIVE, "mailwarn", false),
    ignored_shopt_flag(161,
                       "bash.legacy.no_empty_cmd_completion",
                       INTERACTIVE,
                       "no_empty_cmd_completion",
                       false),
    shopt_flag(162,
               "bash.interpreter.glob_ignores_case",
               SEMANTIC,
               "nocaseglob",
               "Match globs without regard to case.",
               false,
               false),
    shopt_flag(163,
               "bash.interpreter.match_ignores_case",
               SEMANTIC,
               "nocasematch",
               "Match case, [[, and pattern operators without regard to "
               "case.",
               false,
               false),
    fixed_in_kosh(
        shopt_flag(164,
                   "bash.interpreter.glob_no_match_expands_to_nothing",
                   SEMANTIC,
                   "nullglob",
                   "Remove a glob that matches nothing. With this "
                   "option off, the unmatched glob remains unchanged.",
                   false,
                   false),
        0),
    shopt_flag(165,
               "bash.interpreter.pattern_substitution_ampersand_is_match",
               SEMANTIC,
               "patsub_replacement",
               "Replace an unquoted & in ${name/pattern/string} with the "
               "match.",
               true,
               true),
    shopt_flag(166,
               "bash.completion.programmable",
               INTERACTIVE,
               "progcomp",
               "Use the completion specifications defined by complete.",
               true,
               true),
    shopt_flag(167,
               "bash.completion.programmable_follows_aliases",
               INTERACTIVE,
               "progcomp_alias",
               "Complete an alias with the specification of the command "
               "it expands to.",
               false,
               false),
    ignored_shopt_flag(
        168, "bash.legacy.promptvars", INTERACTIVE, "promptvars", true),
    invocation_only(read_only(special(
        shopt_flag(169,
                   "bash.interpreter.restricted_shell",
                   SEMANTIC,
                   "restricted_shell",
                   "Whether the shell started restricted, fixed at startup.",
                   false,
                   false),
        option_storage::RestrictedShell))),
    shopt_flag(170,
               "bash.interpreter.shift_reports_overflow",
               SEMANTIC,
               "shift_verbose",
               "Report a shift count larger than the positional "
               "parameters.",
               false,
               false),
    shopt_flag(171,
               "bash.interpreter.source_searches_path",
               SEMANTIC,
               "sourcepath",
               "Search PATH for a source operand without a slash.",
               true,
               true),
    ignored_shopt_flag(
        172, "bash.legacy.varredir_close", SEMANTIC, "varredir_close", false),
    shopt_flag(173,
               "bash.interpreter.echo_interprets_backslash_escapes",
               SEMANTIC,
               "xpg_echo",
               "Let echo expand backslash escapes by default.",
               false,
               false),
    flag(174,
         "compatibility.dev_null",
         SEMANTIC,
         shell_option_id::DevNullCompatibility,
         entry_shape{
             {}, {}, {}, "On Windows, open /dev/null as the NUL device."},
         true),
    flag(175,
         "compatibility.slash_tmp",
         SEMANTIC,
         shell_option_id::SlashTmpCompatibility,
         entry_shape{
             {},
             {},
             {},
             "On Windows, resolve /tmp and every path under it in "
             "the TEMP directory."},
         true),
    ignored_shopt_flag(
        176, "bash.legacy.histappend", INTERACTIVE, "histappend", true),
    ignored_shopt_flag(
        177, "bash.legacy.cmdhist", INTERACTIVE, "cmdhist", true),
    ignored_shopt_flag(
        178, "bash.legacy.lithist", INTERACTIVE, "lithist", false),
    with_default_text(make_entry(179,
                                 "editor.wrap_width",
                                 option_type::String,
                                 INTERACTIVE,
                                 option_storage::WrapWidth,
                                 NO_SHELL_OPTION,
                                 entry_shape{
                                     {},
                                     {},
                                     {},
                                     "Wrap lines at this many columns in vi gq "
                                     "and M-x fill-paragraph."},
                                 0,
                                 0),
                      "80"),
    ignored_shopt_flag(
        180, "bash.legacy.compat31", SEMANTIC, "compat31", false),
    ignored_shopt_flag(
        181, "bash.legacy.compat32", SEMANTIC, "compat32", false),
    ignored_shopt_flag(
        182, "bash.legacy.compat40", SEMANTIC, "compat40", false),
    ignored_shopt_flag(
        183, "bash.legacy.compat41", SEMANTIC, "compat41", false),
    ignored_shopt_flag(
        184, "bash.legacy.compat42", SEMANTIC, "compat42", false),
    ignored_shopt_flag(
        185, "bash.legacy.compat43", SEMANTIC, "compat43", false),
    ignored_shopt_flag(
        186, "bash.legacy.compat44", SEMANTIC, "compat44", false),
    ignored_shopt_flag(187,
                       "bash.legacy.noexpand_translation",
                       SEMANTIC,
                       "noexpand_translation",
                       false),
    ignored_shopt_flag(188,
                       "bash.legacy.bash_source_fullpath",
                       SEMANTIC,
                       "bash_source_fullpath",
                       false),
    flag(189,
         "interpreter.cd_is_z",
         SEMANTIC,
         shell_option_id::CdIsZ,
         entry_shape{
             {},
             {},
             {},
             "Let cd at the line editor prompt change to the best z match "
             "when its operand is not a reachable directory."},
         false),
    flag(190,
         "editor.prompt_in_koshconf_env",
         SEMANTIC,
         shell_option_id::PromptInKoshconfEnv,
         entry_shape{{}, {}, {}, "Include and accept PS1 and RPS1 in KOSHCONF."},
         false),
    flag(191,
         "editor.capture_mouse",
         INTERACTIVE,
         shell_option_id::MouseIsActive,
         entry_shape{{}, {}, {}, "Use clicks and drags to edit the prompt."},
         false),

    set_only(posix_flag(68,
                        "posix.interpreter.remember_command_paths",
                        SEMANTIC,
                        shell_option_id::Hashall,
                        entry_shape{"hashall",
                                    {},
                                    {},
                                    "Report command path hashing as enabled. "
                                    "The setting does not change command path "
                                    "caching.",
                                    'h'},
                        true)),
    set_only(posix_flag(86,
                        "posix.editor.history.skips_function_definitions",
                        INTERACTIVE,
                        shell_option_id::Nolog,
                        entry_shape{"nolog",
                                    {},
                                    {},
                                    "Accept the Bash option, which Bash itself "
                                    "ignores, without changing execution."},
                        false)),
    set_alias("emacs",
              shell_option_id::Emacs,
              "Use emacs-style command-line editing.",
              false),
    posix_alias(set_alias("vi",
                          shell_option_id::Vi,
                          "Use vi-style command-line editing.",
                          false)),
};

constexpr char SHELL_FLAG_LETTER_ORDER[] = "abefhkmntpuvxBCEHPTARNWISG";

consteval fn
registry_text_is_before(OptionText left, OptionText right) wontthrow -> bool
{
  let const shared_length =
      left.length < right.length ? left.length : right.length;

  for (usize position = 0; position < shared_length; position++)
    if (left.data[position] != right.data[position])
      return left.data[position] < right.data[position];

  return left.length < right.length;
}

consteval fn
shopt_storage_count() wontthrow -> usize
{
  usize result = 0;

  for (let const &entry : OPTION_REGISTRY)
    if (entry.storage == option_storage::Shopt) result++;

  return result;
}

template <usize Count>
struct shopt_key_table
{
  PackedStringKey keys[Count]{};
};

consteval fn
make_shopt_keys() wontthrow -> shopt_key_table<shopt_storage_count()>
{
  shopt_key_table<shopt_storage_count()> result{};
  usize                                  position = 0;

  for (let const &entry : OPTION_REGISTRY)
    if (entry.storage == option_storage::Shopt)
      result.keys[position++] =
          PackedStringKey::from_literal(entry.shopt_name.data);

  return result;
}

constexpr auto            SHOPT_KEYS = make_shopt_keys();
constexpr StaticStringSet SHOPT_STORAGE{SHOPT_KEYS.keys};
static_assert(shopt_storage_count() <= 64);

template <usize Count>
struct name_entry_table
{
  static_string_entry<u8, LongPackedStringKey> entries[Count]{};
};

enum class name_kind : u8
{
  Koshconf,
  Set,
  Shopt,
};

consteval fn
name_of(const OptionDescriptor &entry, name_kind kind) wontthrow -> OptionText
{
  switch (kind) {
  case name_kind::Koshconf: return entry.koshconf_name;
  case name_kind::Set:      return entry.set_name;
  case name_kind::Shopt:    return entry.shopt_name;
  }

  return {};
}

consteval fn
name_count(name_kind kind) wontthrow -> usize
{
  usize result = 0;

  for (let const &entry : OPTION_REGISTRY)
    if (!name_of(entry, kind).is_empty()) result++;

  return result;
}

template <name_kind Kind>
consteval fn
make_name_entries() wontthrow -> name_entry_table<name_count(Kind)>
{
  name_entry_table<name_count(Kind)> result{};
  usize                              position = 0;

  for (usize index = 0; index < countof(OPTION_REGISTRY); index++) {
    let const name = name_of(OPTION_REGISTRY[index], Kind);

    if (!name.is_empty())
      result.entries[position++] = {
          LongPackedStringKey::from_literal(name.data), static_cast<u8>(index)};
  }

  return result;
}

constexpr auto KOSHCONF_NAME_ENTRIES = make_name_entries<name_kind::Koshconf>();
constexpr auto SET_NAME_ENTRIES      = make_name_entries<name_kind::Set>();
constexpr auto SHOPT_NAME_ENTRIES    = make_name_entries<name_kind::Shopt>();
constexpr StaticStringMap OPTIONS_BY_KOSHCONF_NAME{
    KOSHCONF_NAME_ENTRIES.entries};
constexpr StaticStringMap OPTIONS_BY_SET_NAME{SET_NAME_ENTRIES.entries};
constexpr StaticStringMap OPTIONS_BY_SHOPT_NAME{SHOPT_NAME_ENTRIES.entries};

template <usize Count>
consteval fn
names_are_unique(const static_string_entry<u8, LongPackedStringKey> (
    &entries)[Count]) wontthrow -> bool
{
  for (usize left = 0; left < Count; left++)
    for (usize right = left + 1; right < Count; right++)
      if (entries[left].key == entries[right].key) return false;

  return true;
}

consteval fn
registry_is_valid() wontthrow -> bool
{
  if (countof(OPTION_REGISTRY) > 0xff) return false;

  for (usize left = 0; left < countof(OPTION_REGISTRY); left++) {
    let const &entry = OPTION_REGISTRY[left];
    let const  is_after_alias =
        left > 0 && OPTION_REGISTRY[left - 1].is_set_alias;

    if (entry.is_set_alias) {
      let const is_valid_alias = entry.id == 0 &&
                                 entry.koshconf_name.is_empty() &&
                                 !entry.set_name.is_empty();

      if (!is_valid_alias) return false;

      continue;
    }

    if (is_after_alias) return false;
    if (entry.koshconf_name.is_empty() || entry.id == 0) {
      return false;
    }

    for (let const name :
         {entry.koshconf_name, entry.set_name, entry.shopt_name})
      if (name.length > LongPackedStringKey::BYTE_CAPACITY) return false;

    if (entry.type != option_type::String && entry.enum_values.name_count == 0)
    {
      return false;
    }

    if (entry.default_value >= 0xff) return false;
    if (entry.storage == option_storage::Variable &&
        entry.variable_name.is_empty())
    {
      return false;
    }

    if (entry.storage == option_storage::ShellOption &&
        entry.shell_option == shell_option_id::Count)
    {
      return false;
    }

    if (left > 0 && OPTION_REGISTRY[left - 1].id >= entry.id) {
      return false;
    }

    for (usize right = left + 1; right < countof(OPTION_REGISTRY); right++) {
      if (entry.letter != '\0' && entry.letter == OPTION_REGISTRY[right].letter)
      {
        return false;
      }
    }

    if (entry.letter != '\0') {
      bool is_ordered = false;

      for (let const ordered : SHELL_FLAG_LETTER_ORDER)
        if (ordered == entry.letter) is_ordered = true;

      if (!is_ordered && entry.letter != 'M') {
        return false;
      }
    }
  }

  return names_are_unique(KOSHCONF_NAME_ENTRIES.entries) &&
         names_are_unique(SET_NAME_ENTRIES.entries) &&
         names_are_unique(SHOPT_NAME_ENTRIES.entries);
}

static_assert(registry_is_valid());

template <usize Count>
struct listing_table
{
  OptionDescriptor entries[Count]{};
};

consteval fn
make_set_listing() wontthrow -> listing_table<name_count(name_kind::Set)>
{
  listing_table<name_count(name_kind::Set)> result{};
  usize                                     entry_count = 0;

  for (let const &entry : OPTION_REGISTRY)
    if (!entry.set_name.is_empty()) result.entries[entry_count++] = entry;

  for (usize position = 1; position < entry_count; position++) {
    let const moved = result.entries[position];
    usize     slot  = position;

    while (slot > 0 && registry_text_is_before(
                           moved.set_name, result.entries[slot - 1].set_name))
    {
      result.entries[slot] = result.entries[slot - 1];
      slot--;
    }

    result.entries[slot] = moved;
  }

  return result;
}

constexpr auto SET_LISTING = make_set_listing();

struct letter_table
{
  u8 positions[256];
};

consteval fn
make_letter_table() wontthrow -> letter_table
{
  letter_table result{};

  for (usize position = 0; position < countof(result.positions); position++)
    result.positions[position] = 0xff;

  for (usize position = 0; position < countof(OPTION_REGISTRY); position++) {
    let const letter = OPTION_REGISTRY[position].letter;

    if (letter != '\0')
      result.positions[static_cast<u8>(letter)] = static_cast<u8>(position);
  }

  return result;
}

constexpr auto OPTIONS_BY_LETTER = make_letter_table();

consteval fn
make_id_table() wontthrow -> letter_table
{
  letter_table result{};

  for (usize position = 0; position < countof(result.positions); position++)
    result.positions[position] = 0xff;

  for (usize position = 0; position < countof(OPTION_REGISTRY); position++) {
    if (OPTION_REGISTRY[position].is_set_alias) continue;
    result.positions[OPTION_REGISTRY[position].id] = static_cast<u8>(position);
  }

  return result;
}

constexpr auto OPTIONS_BY_ID = make_id_table();

consteval fn
ids_fit_table() wontthrow -> bool
{
  for (let const &entry : OPTION_REGISTRY)
    if (entry.id > 0xff) return false;

  return true;
}

static_assert(ids_fit_table());

fn
display_name(const OptionDescriptor &option, option_origin origin) wontthrow
    -> StringView
{
  if (origin == option_origin::Set && !option.set_name.is_empty()) {
    return option.set_name;
  }

  if (origin == option_origin::Shopt && !option.shopt_name.is_empty()) {
    return option.shopt_name;
  }

  return option.koshconf_name;
}

fn
read_boolean(const EvalContext      &cxt,
             const OptionDescriptor &option) throws -> bool
{
  let const &state = cxt.runtime_state();

  if (option.shell_option == shell_option_id::Ignoreeof) {
    return cxt.get_variable_value("IGNOREEOF").has_value();
  }

  switch (option.storage) {
  case option_storage::ShellOption:
  case option_storage::EditorMode:
    return state.option_is_enabled(option.shell_option);
  case option_storage::Shopt: {
    let const index = shopt_option_index(option.shopt_name);

    ASSERT(index.has_value());

    return cxt.is_shopt_index_enabled(*index);
  }
  case option_storage::Failglob: return state.failglob();
  case option_storage::Posix:    return state.is_posix_option_on();
  case option_storage::AnnoyingDiagnostics:
    return state.is_annoying_diagnostics_enabled();
  case option_storage::Analysis: return !state.is_diagnostics_disabled();
  case option_storage::SourceTraces:
    return cxt.diagnostics_store().source_traces_enabled();
  case option_storage::Login: return cxt.startup_store().is_login_shell();
  case option_storage::RestrictedShell:
    return cxt.startup_store().is_restricted_shell();
  case option_storage::InitMoods:
  case option_storage::WrapWidth:
  case option_storage::Mood:
  case option_storage::TabSelector:
  case option_storage::WarningLevel:
  case option_storage::SpaceAfterCompletion:
  case option_storage::Variable:             break;
  }

  unreachable("A non-boolean option was read as a boolean");
}

fn
write_shell_option(EvalContext            &cxt,
                   const OptionDescriptor &option,
                   bool                    is_enabled) throws -> void
{
  if (option.shell_option == shell_option_id::Privileged && !is_enabled &&
      os::is_running_secure() && !os::drop_elevated_identity())
  {
    throw Error{"Unable to drop elevated ids: " +
                os::last_system_error_message()};
  }

  if (option.shell_option == shell_option_id::Ignoreeof) {
    let const value = cxt.get_variable_value("IGNOREEOF");

    if (is_enabled) {
      cxt.set_shell_variable("IGNOREEOF", "10");
    } else if (value.has_value()) {
      cxt.disable_ignoreeof();
    }

    cxt.runtime_control_store().option_mutations().note(option.shell_option);

    return;
  }

  cxt.runtime_control_store().option_mutations().note(option.shell_option);
  cxt.runtime_state().set_option(option.shell_option, is_enabled);
  switch (option.shell_option) {
  case shell_option_id::Nounset:
    cxt.runtime_state().set_error_unset_set_explicitly(is_enabled);
    break;

  case shell_option_id::Pipefail:
    cxt.runtime_state().set_pipefail_set_explicitly(is_enabled);
    break;

  case shell_option_id::ExtendedArithmetic:
    cxt.runtime_state().set_extended_arithmetic_set_explicitly(is_enabled);
    break;

  default: break;
  }
}

fn
write_boolean(EvalContext            &cxt,
              const OptionDescriptor &option,
              bool                    is_enabled) throws -> void
{
  let &state = cxt.runtime_state();

  switch (option.storage) {
  case option_storage::ShellOption:
    write_shell_option(cxt, option, is_enabled);

    return;
  case option_storage::Shopt: {
    let const index = shopt_option_index(option.shopt_name);

    ASSERT(index.has_value());
    cxt.set_shopt_index(*index, is_enabled);

    return;
  }
  case option_storage::Failglob:
    cxt.runtime_control_store().option_mutations().note(
        shell_option_id::Failglob);
    state.set_failglob(is_enabled);
    state.set_failglob_set_explicitly(is_enabled);

    return;
  case option_storage::Posix: cxt.set_posix_mode_via_option(is_enabled); return;
  case option_storage::EditorMode:
    state.set_option(option.shell_option, is_enabled);
    if (is_enabled) {
      state.set_option(option.shell_option == shell_option_id::Vi
                           ? shell_option_id::Emacs
                           : shell_option_id::Vi,
                       false);
    }

    return;
  case option_storage::AnnoyingDiagnostics:
    cxt.runtime_control_store().note_annoying_diagnostics_option_mutation();
    state.set_annoying_diagnostics_enabled(is_enabled);

    return;
  case option_storage::Analysis:
    cxt.runtime_control_store().note_diagnostics_option_mutation();
    state.set_diagnostics_disabled(!is_enabled);

    return;
  case option_storage::SourceTraces:
    cxt.diagnostics_store().set_source_traces_enabled(is_enabled);

    return;
  case option_storage::Login:
  case option_storage::RestrictedShell:
  case option_storage::InitMoods:
  case option_storage::WrapWidth:
  case option_storage::Mood:
  case option_storage::TabSelector:
  case option_storage::WarningLevel:
  case option_storage::SpaceAfterCompletion:
  case option_storage::Variable:             break;
  }

  unreachable("A non-boolean option was written as a boolean");
}

} /* namespace */

pure fn
get_option_registry() wontthrow -> OptionRegistryView
{
  return OptionRegistryView{OPTION_REGISTRY, countof(OPTION_REGISTRY)};
}

pure fn
get_set_listing_order() wontthrow -> OptionRegistryView
{
  return OptionRegistryView{SET_LISTING.entries, countof(SET_LISTING.entries)};
}

pure fn
get_shell_flag_letter_order() wontthrow -> StringView
{
  return StringView{SHELL_FLAG_LETTER_ORDER,
                    countof(SHELL_FLAG_LETTER_ORDER) - 1};
}

pure fn
find_option_by_id(u16 id) wontthrow -> const OptionDescriptor *
{
  if (id > 0xff) return nullptr;

  let const position = OPTIONS_BY_ID.positions[id];

  return position == 0xff ? nullptr : &OPTION_REGISTRY[position];
}

fn
find_option_by_set_name(StringView name) wontthrow -> const OptionDescriptor *
{
  let const position = OPTIONS_BY_SET_NAME.find(name);

  return position.has_value() ? &OPTION_REGISTRY[*position] : nullptr;
}

fn
find_option_by_shopt_name(StringView name) wontthrow -> const OptionDescriptor *
{
  /* Bash 5.3 spells assoc_expand_once as array_expand_once. */
  if (name == "array_expand_once") name = "assoc_expand_once";

  let const position = OPTIONS_BY_SHOPT_NAME.find(name);

  return position.has_value() ? &OPTION_REGISTRY[*position] : nullptr;
}

constexpr StringView POSIX_ALIAS_PREFIX{"posix.legacy."};
constexpr StringView BASH_ALIAS_PREFIX{"bash.legacy."};

/* memory: the String in the returned Maybe comes from heap_allocator() and is
           owned by the caller.
   time:   O(length of the set or shopt name) for the appends. no loop. */
fn
get_legacy_koshconf_alias(const OptionDescriptor &option) throws
    -> Maybe<String>
{
  if (option.is_set_alias && option.storage == option_storage::EditorMode) {
    return None;
  }

  /* an option whose koshconf name is already a legacy spelling has no second
     spelling. */
  let const koshconf_name = StringView{option.koshconf_name};

  if (koshconf_name.starts_with(BASH_ALIAS_PREFIX) ||
      koshconf_name.starts_with(POSIX_ALIAS_PREFIX))
  {
    return None;
  }

  let alias = String{heap_allocator()};

  if (!option.set_name.is_empty()) {
    alias +=
        option.is_posix_set_option ? POSIX_ALIAS_PREFIX : BASH_ALIAS_PREFIX;
    alias += option.set_name;

    return alias;
  }

  if (option.shopt_name.is_empty()) return None;

  /* at this point: option.set_name is empty, option.shopt_name is non-empty,
     and alias is an empty heap String that is returned to the caller. */
  alias += BASH_ALIAS_PREFIX;
  alias += option.shopt_name;

  return alias;
}

/* memory: none. the returned pointer refers to OPTION_REGISTRY.
   time:   O(log n) per lookup, a binary search over the koshconf name table.
           a bash.legacy. or posix.legacy. name adds up to two more searches,
           and an editor mode alias scans OPTION_REGISTRY linearly. */
fn
find_option_by_koshconf_name(StringView name) wontthrow
    -> const OptionDescriptor *
{
  if (name == "prompt_in_koshconf_env") name = "editor.prompt_in_koshconf_env";

  let const position = OPTIONS_BY_KOSHCONF_NAME.find(name);

  if (position.has_value()) return &OPTION_REGISTRY[*position];

  let const is_posix_alias = name.starts_with(POSIX_ALIAS_PREFIX);

  if (!is_posix_alias && !name.starts_with(BASH_ALIAS_PREFIX)) {
    return nullptr;
  }

  let const spelling = name.substring(
      is_posix_alias ? POSIX_ALIAS_PREFIX.count() : BASH_ALIAS_PREFIX.count());
  let const *found = find_option_by_set_name(spelling);

  if (found != nullptr && found->is_posix_set_option != is_posix_alias) {
    return nullptr;
  }

  if (found == nullptr && !is_posix_alias) {
    found = find_option_by_shopt_name(spelling);
  }

  if (found == nullptr) return nullptr;

  /* at this point: found points into OPTION_REGISTRY, and spelling is the
     name after the legacy prefix. */
  if (found->is_set_alias) {
    if (found->storage != option_storage::EditorMode) return nullptr;

    for (let const &entry : OPTION_REGISTRY) {
      if (!entry.is_set_alias && entry.storage == found->storage) {
        return &entry;
      }
    }

    return nullptr;
  }

  return found;
}

pure fn
find_option_by_letter(char letter) wontthrow -> const OptionDescriptor *
{
  let const position = OPTIONS_BY_LETTER.positions[static_cast<u8>(letter)];

  return position == 0xff ? nullptr : &OPTION_REGISTRY[position];
}

pure fn
shopt_option_index(StringView name) wontthrow -> Maybe<u8>
{
  let const index = SHOPT_STORAGE.find_index(name);

  if (!index.has_value()) return None;

  return Maybe<u8>{static_cast<u8>(*index)};
}

consteval fn
compact_shopt_option_index(PackedStringKey key) wontthrow -> u8
{
  for (usize index = 0; index < countof(SHOPT_KEYS.keys); index++)
    if (SHOPT_STORAGE.keys[index] == key) return static_cast<u8>(index);

  return 0xff;
}

pure fn
shopt_option_index(shopt_option_id option) wontthrow -> u8
{
  switch (option) {
  case shopt_option_id::Autocd:
    return compact_shopt_option_index(SSK("autocd"));
  case shopt_option_id::CdableVars:
    return compact_shopt_option_index(SSK("cdable_vars"));
  case shopt_option_id::Checkhash:
    return compact_shopt_option_index(SSK("checkhash"));
  case shopt_option_id::Dotglob:
    return compact_shopt_option_index(SSK("dotglob"));
  case shopt_option_id::ExpandAliases:
    return compact_shopt_option_index(SSK("expand_aliases"));
  case shopt_option_id::Extdebug:
    return compact_shopt_option_index(SSK("extdebug"));
  case shopt_option_id::Extglob:
    return compact_shopt_option_index(SSK("extglob"));
  case shopt_option_id::Globskipdots:
    return compact_shopt_option_index(SSK("globskipdots"));
  case shopt_option_id::Globstar:
    return compact_shopt_option_index(SSK("globstar"));
  case shopt_option_id::InheritErrexit:
    return compact_shopt_option_index(SSK("inherit_errexit"));
  case shopt_option_id::Lastpipe:
    return compact_shopt_option_index(SSK("lastpipe"));
  case shopt_option_id::LocalvarInherit:
    return compact_shopt_option_index(SSK("localvar_inherit"));
  case shopt_option_id::LocalvarUnset:
    return compact_shopt_option_index(SSK("localvar_unset"));
  case shopt_option_id::Nocaseglob:
    return compact_shopt_option_index(SSK("nocaseglob"));
  case shopt_option_id::Nocasematch:
    return compact_shopt_option_index(SSK("nocasematch"));
  case shopt_option_id::Nullglob:
    return compact_shopt_option_index(SSK("nullglob"));
  case shopt_option_id::PatsubReplacement:
    return compact_shopt_option_index(SSK("patsub_replacement"));
  case shopt_option_id::Progcomp:
    return compact_shopt_option_index(SSK("progcomp"));
  case shopt_option_id::ProgcompAlias:
    return compact_shopt_option_index(SSK("progcomp_alias"));
  case shopt_option_id::ShiftVerbose:
    return compact_shopt_option_index(SSK("shift_verbose"));
  case shopt_option_id::Sourcepath:
    return compact_shopt_option_index(SSK("sourcepath"));
  case shopt_option_id::XpgEcho:
    return compact_shopt_option_index(SSK("xpg_echo"));
  }

  return 0xff;
}

consteval fn
make_default_on_shopt_mask() wontthrow -> u64
{
  u64 mask = 0;

  for (let const &entry : OPTION_REGISTRY) {
    if (entry.storage != option_storage::Shopt) continue;
    if (entry.bash_default_value == 0) continue;

    let const key = PackedStringKey::from_literal(entry.shopt_name.data);

    mask |= u64{1} << compact_shopt_option_index(key);
  }

  return mask;
}

pure fn
shopt_default_is_on(u8 index) wontthrow -> bool
{
  static constexpr u64 DEFAULT_ON_MASK = make_default_on_shopt_mask();

  return index < 64 && (DEFAULT_ON_MASK & (u64{1} << index)) != 0;
}

fn
option_is_available(const EvalContext      &cxt,
                    const OptionDescriptor &option) wontthrow -> bool
{
  return option.shell_option != shell_option_id::Physical ||
         !cxt.runtime_state().is_posix_mode();
}

fn
read_option_number(const EvalContext      &cxt,
                   const OptionDescriptor &option) throws -> u32
{
  let const &state = cxt.runtime_state();

  switch (option.storage) {
  case option_storage::Mood: return static_cast<u32>(state.get_mood());
  case option_storage::TabSelector:
    return static_cast<u32>(state.get_tab_selector());
  case option_storage::WarningLevel: return state.get_warning_level();
  case option_storage::WrapWidth:    return state.get_wrap_width();
  case option_storage::Variable:
  case option_storage::InitMoods:    return 0;
  case option_storage::EditorMode:
    if (option.is_set_alias) return read_boolean(cxt, option) ? 1 : 0;

    return state.option_is_enabled(shell_option_id::Vi) ? 1 : 0;
  case option_storage::SpaceAfterCompletion:
    if (!state.option_is_enabled(shell_option_id::SpaceAfterCompletion)) {
      return 0;
    }

    return state.option_is_enabled(
               shell_option_id::SpaceAfterDirectoryCompletion)
               ? 1
               : 2;
  default: return read_boolean(cxt, option) ? 1 : 0;
  }
}

/* memory: a heap String returned to the caller, who owns it.
   time:   O(length of the enum value text) for an enum index, otherwise
           O(digits in value) for the decimal text. */
fn
format_option_number(const OptionDescriptor &option, u32 value) throws
    -> String
{
  if (value < option.enum_values.name_count)
    return String{heap_allocator(),
                  StringView{option.enum_values.names[value]}};

  return String::from(static_cast<i64>(value), heap_allocator());
}

fn
read_option_text(const EvalContext      &cxt,
                 const OptionDescriptor &option) throws -> String
{
  if (option.storage == option_storage::Variable) {
    let value = cxt.get_variable_value(option.variable_name);

    return value.has_value() ? steal(*value) : String{heap_allocator()};
  }

  if (option.storage == option_storage::InitMoods)
    return String{heap_allocator(), cxt.startup_store().get_init_moods()};

  /* at this point: option.storage is neither Variable nor InitMoods, so
     the value comes from read_option_number(). */
  return format_option_number(option, read_option_number(cxt, option));
}

fn
parse_option_number(const OptionDescriptor &option,
                    StringView              text) throws -> Maybe<u32>
{
  if (option.type == option_type::Boolean) {
    static constexpr static_string_entry<u8> BOOLEAN_SPELLINGS[] = {
        {SSK("on"),    1},
        {SSK("off"),   0},
        {SSK("true"),  1},
        {SSK("false"), 0},
        {SSK("1"),     1},
        {SSK("0"),     0},
    };
    static constexpr StaticStringMap BOOLEANS{BOOLEAN_SPELLINGS};
    let const                        parsed = BOOLEANS.find(text);

    if (!parsed.has_value()) return None;

    return Maybe<u32>{*parsed};
  }

  for (u8 value = 0; value < option.enum_values.name_count; value++)
    if (text == StringView{option.enum_values.names[value]})
      return Maybe<u32>{value};

  if (option.storage == option_storage::Mood) {
    let const mood = parse_mood_name(text);

    if (mood.has_value()) return Maybe<u32>{static_cast<u32>(*mood)};
  }

  if (option.storage == option_storage::WrapWidth && !text.is_empty()) {
    constexpr u32 WRAP_WIDTH_LIMIT = UINT16_MAX;
    u32           column_count     = 0;

    for (usize position = 0; position < text.count(); position++) {
      if (text[position] < '0' || text[position] > '9') {
        return None;
      }

      column_count = column_count * 10 + static_cast<u32>(text[position] - '0');
      if (column_count > WRAP_WIDTH_LIMIT) return None;
    }

    return Maybe<u32>{column_count};
  }

  return None;
}

/* memory: a heap String returned to the caller, who owns it.
   time:   O(total length of the value strings). */
fn
describe_option_values(const OptionDescriptor &option) throws -> String
{
  if (option.type == option_type::Boolean)
    return String{heap_allocator(),
                  "'on', 'off', 'true', 'false', '1', or '0'"};

  if (option.storage == option_storage::WrapWidth)
    return String{heap_allocator(), "a decimal integer from 0 to 65535"};

  let description = String{heap_allocator()};

  for (u8 value = 0; value < option.enum_values.name_count; value++) {
    let const is_last = value + 1 == option.enum_values.name_count;

    if (value > 0 && is_last) {
      description += option.enum_values.name_count == 2 ? " or " : ", or ";
    } else if (value > 0) {
      description += ", ";
    }

    description += '\'';
    description += option.enum_values.names[value];
    description += '\'';
  }

  return description;
}

fn
write_option_number(EvalContext            &cxt,
                    const OptionDescriptor &option,
                    u32                     value,
                    option_origin           origin) throws -> void
{
  if (option.is_read_only)
    throw Error{StringView{"Unable to change '"} +
                display_name(option, origin) +
                "' because it is fixed at shell startup"};

  let const is_held_by_kosh_mood =
      option.is_fixed_in_kosh_mood && origin != option_origin::Startup &&
      cxt.runtime_state().get_mood() == mimic_mood::Default &&
      value != option.strict_value;

  if (is_held_by_kosh_mood) {
    throw ErrorWithDetails{
        StringView{"The kosh mood keeps '"} + display_name(option, origin) +
            "' " + format_option_number(option, option.strict_value),
        "Switch to the bash mood with `koshconf set mood bash` to change "
        "it"};
  }

  /* at this point: option is writable, and the kosh mood does not
     reject value. */
  LOG(Info, "setting option '%.*s' to %u",
      static_cast<int>(option.koshconf_name.length), option.koshconf_name.data,
      value);

  let &state = cxt.runtime_state();

  switch (option.storage) {
  case option_storage::Mood:
    cxt.select_mood(static_cast<mimic_mood>(value));
    if (origin != option_origin::Startup) {
      cxt.runtime_control_store().note_warning_option_mutation();
      state.set_warning_level(0);
      cxt.runtime_control_store().note_explicit_mood();
    }

    return;
  case option_storage::TabSelector:
    state.set_tab_selector(static_cast<tab_selector_mode>(value));

    return;
  case option_storage::WarningLevel:
    cxt.runtime_control_store().note_warning_option_mutation();
    state.set_warning_level(static_cast<u8>(value));

    return;
  case option_storage::WrapWidth:
    state.set_wrap_width(static_cast<u16>(value));

    return;
  case option_storage::Variable:
  case option_storage::InitMoods:
    unreachable("A string option was written as a number");
  case option_storage::EditorMode:
    if (option.is_set_alias) break;

    if (value != 0) {
      state.set_option(shell_option_id::Vi, true);
      state.set_option(shell_option_id::Emacs, false);
    } else if (state.option_is_enabled(shell_option_id::Vi)) {
      state.set_option(shell_option_id::Vi, false);
      state.set_option(shell_option_id::Emacs, true);
    }

    return;
  case option_storage::SpaceAfterCompletion:
    state.set_option(shell_option_id::SpaceAfterCompletion, value != 0);
    state.set_option(shell_option_id::SpaceAfterDirectoryCompletion,
                     value == 1);

    return;
  default: break;
  }

  write_boolean(cxt, option, value != 0);
}

fn
write_option_text(EvalContext            &cxt,
                  const OptionDescriptor &option,
                  StringView              text,
                  option_origin           origin) throws -> void
{
  if (option.storage == option_storage::Variable) {
    cxt.set_shell_variable(option.variable_name, text);

    return;
  }

  if (option.storage == option_storage::InitMoods) {
    cxt.startup_store().set_init_moods(text);

    return;
  }

  let const value = parse_option_number(option, text);

  if (!value.has_value())
    throw Error{StringView{"Invalid value '"} + text + "' for '" +
                display_name(option, origin) + "', expected " +
                describe_option_values(option)};
  /* at this point: value holds a number that parse_option_number accepts
     for option. */
  write_option_number(cxt, option, *value, origin);
}

fn
step_warning_level(EvalContext &cxt, bool should_raise) throws -> void
{
  cxt.runtime_control_store().note_warning_option_mutation();
  cxt.runtime_state().set_warnings_enabled(should_raise);
}

} /* namespace koshka */
