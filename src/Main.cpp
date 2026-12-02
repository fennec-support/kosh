/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements shell process startup. It parses invocation options,
 * selects startup files and scripts, and owns noninteractive execution and
 * the interactive loop.
 */

#include "CLI.hpp"
#include "CLIColors.hpp"
#include "Completion.hpp"
#include "Diagnostics.hpp"
#include "Errors.hpp"
#include "Eval.hpp"
#include "EvalVariablesInternal.hpp"
#include "Expressions.hpp"
#include "Formatter.hpp"
#include "Koshconf.hpp"
#include "Koshkit.hpp"
#include "LanguageServer.hpp"
#include "Lexer.hpp"
#include "Parser.hpp"
#include "Toiletline.hpp"
#include "base/Arena.hpp"
#include "base/Common.hpp"
#include "base/Debug.hpp"
#include "base/PackedStringKey.hpp"
#include "base/Path.hpp"
#include "base/StaticStringMap.hpp"
#include "base/Trace.hpp"
#include "platform/Platform.hpp"
#include "util/Utils.hpp"

FLAG_LIST_DECL();

/* clang-format off */
HELP_SYNOPSIS_DECL("[-OPTIONS] [--] <file> [argument ...]",
                   "[-OPTIONS] -c <script1> [-c <script2> ...] [argument ...]",
                   "[-OPTIONS] (--lint [--format] | --format) "
                   "[--apply] [file ...]",
                   "[-OPTIONS] --as-language-server");
/* clang-format on */

FLAG(
    VERSION, Bool, '\0', "version", "Display the program version and notices.");
FLAG(SHORT_VERSION,
     Bool,
     'V',
     "short-version",
     "Display the version in short form.");
FLAG(HELP, Bool, '\0', "help", "Display help.");

FLAG(INTERACTIVE,
     Bool,
     'i',
     "interactive",
     Posix,
     "Specify that the shell is interactive.");
FLAG(STDIN, Bool, 's', "stdin", Posix, "Execute command from stdin and exit.");
FLAG(COMMAND,
     OperandValue,
     'c',
     "command",
     Posix,
     "Execute the first operand as a command string and exit. Started as "
     "kosh, another -c right after the string adds the next string. The "
     "next operand sets $0, and the rest set the positional parameters.");
FLAG(ERROR_EXIT, Bool, 'e', "error-exit", Posix, "Exit on the first error.");
FLAG(DISABLE_EXPANSION, Bool, 'f', "no-glob", Posix, "Disable path expansion.");
FLAG(ONE_COMMAND,
     Bool,
     't',
     "one-command",
     Posix,
     "Exit after executing one command.");
FLAG(VERBOSE,
     Bool,
     'v',
     "verbose",
     Posix,
     "Write input to standard error as it is read.");
FLAG(EXPAND_VERBOSE,
     Bool,
     'x',
     "xtrace",
     Posix,
     "Write expanded input to standard error as it is read.");
FLAG(EXPORT_ALL,
     Bool,
     'a',
     "export-all",
     Posix,
     "Mark every assigned variable for the environment.");
FLAG(NO_CLOBBER,
     Bool,
     'C',
     "no-clobber",
     Posix,
     "Refuse to overwrite an existing file through '>'.");
FLAG(NO_EXEC,
     Bool,
     'n',
     "no-exec",
     Posix,
     "Parse and analyze the script but do not run it.");
FLAG(NOUNSET,
     Bool,
     'u',
     "no-unset",
     Posix,
     "Treat an unset variable as an error.");
FLAG(LOGIN,
     Bool,
     'l',
     "login",
     Posix,
     "Act as a login shell and source the profiles.");
FLAG(IGNORED1, Bool, 'h', "\0", Posix, "Ignore this option for compatibility.");
FLAG(IGNORED2, Bool, 'm', "\0", Posix, "Ignore this option for compatibility.");
FLAG(SET_OPTION,
     ManyStrings,
     'o',
     "\0",
     Posix,
     "Turn on the set option NAME, or turn it off as +o NAME. A letter after "
     "a plus, such as +e, turns its option off. A last -o or +o without NAME "
     "lists the options.");

FLAG(RCFILE,
     String,
     '\0',
     "rcfile",
     Bash,
     "Source FILE as the interactive rc in place of the mood default.");
FLAG(INIT_FILE,
     String,
     '\0',
     "init-file",
     Bash,
     "Alias for --rcfile, with the last occurrence taking precedence.");
FLAG(NORC,
     Bool,
     '\0',
     "norc",
     Bash,
     "Do not source the interactive rc file or a custom rc file.");
FLAG(RESTRICTED,
     Bool,
     'r',
     "restricted",
     Bash,
     "Start a restricted shell after the startup files finish.");
FLAG(PRIVILEGED,
     Bool,
     'p',
     "privileged",
     Bash,
     "Skip BASH_ENV, KOSHCONF, and the settings files. A secure execution "
     "still drops its elevated ids.");
FLAG(SHOPT_OPTION,
     ManyStrings,
     'O',
     "\0",
     Bash,
     "Turn on the shopt option NAME, or turn it off as +O NAME. A last -O or "
     "+O without NAME lists the options.");
FLAG(CLEAN,
     Bool,
     'Q',
     "no-init-files",
     Kosh,
     "Start clean, reading no startup file and setting a minimal PATH.");
FLAG(NO_CONFIG,
     Bool,
     '\0',
     "no-config",
     Kosh,
     "Read no kosh.conf file and ignore KOSHCONF. PATH and shell startup files "
     "remain enabled.");
FLAG(POSIX_COMPAT,
     Bool,
     '\0',
     "posix",
     Bash,
     "Run in bash POSIX mode, equivalent to --mood bash-posix.");

FLAG(MOOD,
     String,
     'M',
     "mood",
     Compat,
     "Select the runtime mood. 'kosh' enables strict analysis, 'bash' enables "
     "the extensions without strict analysis, 'sh' behaves like dash, and "
     "'bash-posix' uses the Bash POSIX identity selected by --posix.");
FLAG(INIT_MOODS,
     ManyStrings,
     'L',
     "init-moods",
     Compat,
     "Source startup files for each listed mood in order. Separate moods with "
     "commas or repeat the flag. An interactive or login shell uses init_moods "
     "by default, followed by --mood.");
FLAG(MIMICRY,
     Bool,
     'I',
     "enable-mimicry",
     Compat,
     "Mimic the shell specified by a script's shebang. A known shell shebang "
     "runs in process in the matching mode.");
FLAG(DUMB,
     Bool,
     '\0',
     "dumb",
     Compat,
     "Make the shell extremely dumb. Equivalent to --mood sh --no-completion "
     "--no-diagnostics --tab-selector plain.");

FLAG(LINT,
     Bool,
     '\0',
     "lint",
     Auxiliary,
     "Analyze shell input without running it. Every diagnostic tier uses its "
     "normal severity.");
FLAG(FORMAT,
     Bool,
     '\0',
     "format",
     Auxiliary,
     "Format shell input without running it. Read one file or standard input.");
FLAG(APPLY,
     Bool,
     '\0',
     "apply",
     Auxiliary,
     "Apply lint fixes or formatted output to the given files.");
FLAG(LANGUAGE_SERVER,
     Bool,
     '\0',
     "as-language-server",
     Auxiliary,
     "Run the shell language server over standard input and standard output.");
FLAG(WARNINGS,
     RepeatedBool,
     'W',
     "",
     Kosh,
     "In the default mood, demote annoying, lenient, then strict diagnostics "
     "as W is repeated. In other moods, enable those tiers in reverse order.");
FLAG(LIST_CHECKS,
     Bool,
     '\0',
     "list-diagnostics",
     Kosh,
     "List the shellcheck-style checks reported by analysis, then exit.");
FLAG(SUPPRESS_DIAGNOSTICS,
     Bool,
     '\0',
     "no-diagnostics",
     Kosh,
     "Skip the analysis stage. No warnings or pre-run diagnostics are "
     "reported.");
FLAG(SUPPRESS_ANNOYING_DIAGNOSTICS,
     Bool,
     '\0',
     "no-annoying-diagnostics",
     Kosh,
     "Suppress the annoying diagnostic tier while retaining strict and "
     "lenient analysis.");
FLAG(SUPPRESS_INIT_DIAGNOSTICS,
     Bool,
     '\0',
     "no-init-diagnostics",
     Kosh,
     "Suppress diagnostics only while the startup files source, then restore "
     "them for the prompt.");
FLAG(OPTIMIZER_DIAGNOSTICS,
     Bool,
     '\0',
     "show-optimizer-diagnostics",
     Kosh,
     "Trace the optimizer prepass and report every folded and eliminated node "
     "as an analysis diagnostic.");
FLAG(NO_TRACES,
     Bool,
     '\0',
     "no-traces",
     Kosh,
     "Suppress source backtraces for errors and warnings.");
FLAG(NO_COMPLETION,
     Bool,
     'T',
     "no-completion",
     Kosh,
     "Disable interactive tab completion, ghost-text, and syntax coloring.");
FLAG(NO_SYNTAX_HIGHLIGHTING,
     Bool,
     '\0',
     "no-syntax-highlighting",
     Kosh,
     "Disable the syntax coloring and the ghost suggestion, leaving tab "
     "completion working.");
FLAG(TAB_SELECTOR,
     String,
     '\0',
     "tab-selector",
     Kosh,
     "Select how several completion candidates are presented, 'interactive' "
     "draws the shell's own menu, 'external' launches the configured selector "
     "program, and 'plain' lists the candidates. --dumb selects 'plain'.");
FLAG(ENABLE_KOSHKIT,
     Bool,
     '\0',
     "enable-koshkit",
     Kosh,
     "Resolve the bundled koshkit utilities such as ls and mkdir directly "
     "as commands, the same as koshconf set "
     "interpreter.resolve_koshkit_applets_as_commands on.");
FLAG(EXTENDED_ARITHMETIC,
     Bool,
     '\0',
     "enable-extended-arithmetic",
     Kosh,
     "Use arbitrary-precision integers and finite decimal values, the same as "
     "koshconf set interpreter.arithmetic_uses_big_numbers on.");

FLAG(AST,
     Bool,
     'A',
     "show-ast",
     Debug,
     "Print syntax trees before execution and during formatting or linting.");
FLAG(EXIT_CODE,
     Bool,
     '\0',
     "show-exit-code",
     Debug,
     "Show diagnostics for every non-zero exit code.");
FLAG(ALL_EXIT_CODES,
     Bool,
     'N',
     "show-all-exit-codes",
     Debug,
     "Show diagnostics for every exit code, including zero.");
FLAG(ESCAPE_MAP,
     Bool,
     'R',
     "show-lexed-words",
     Debug,
     "Print escape bitmap after each parsed command.");
FLAG(STATS,
     Bool,
     '\0',
     "show-stats",
     Debug,
     "Print evaluation counts, arena use, input and output, and resource usage "
     "after each command.");
FLAG(MEMORY,
     Bool,
     '\0',
     "show-memory",
     Debug,
     "Print a memory report at exit, the arena bytes and the heap in use.");
#if !defined NDEBUG
FLAG(LOG,
     String,
     'X',
     "debug-logging",
     Debug,
     "Enable internal logging at the given level, one of 'info', 'debug', or "
     "'all'. An unknown spelling is an error.");
FLAG(
    DEBUG_OUTPUT_FILE,
    String,
    '\0',
    "debug-logging-file",
    Debug,
    "Append the debug log to the given file, created when missing. The default "
    "is stderr.");
FLAG(DEBUG_COMPLETE_AT,
     String,
     '\0',
     "debug-complete-at",
     Debug,
     "Print the completion candidates for the given line, then exit. The "
     "completion test driver.");
FLAG(DEBUG_HIGHLIGHT_AT,
     String,
     '\0',
     "debug-highlight-at",
     Debug,
     "Print the highlight spans for the given line, then exit. The highlighter "
     "test driver.");
FLAG(DEBUG_GHOST_AT,
     String,
     '\0',
     "debug-ghost-at",
     Debug,
     "Print the ghost completion result and operation counts, then exit.");
FLAG(DEBUG_BRACKETS_AT,
     String,
     '\0',
     "debug-brackets-at",
     Debug,
     "Print the bracket pair matched at each caret offset of the given line, "
     "then exit. The bracket matching test driver.");
FLAG(DEBUG_HINT_AT,
     String,
     '\0',
     "debug-hint-at",
     Debug,
     "Print the inline hint row for the given line with the caret at its end, "
     "then exit. The hint row test driver.");
FLAG(DEBUG_HIGHLIGHT_RESTARTS_AT,
     String,
     '\0',
     "debug-highlight-restarts-at",
     Debug,
     "Highlight the given text from each of its restart points and compare "
     "the spans with a scan from the start, then exit.");
#endif

#include "MainOperations.hpp"

namespace koshka {

/* e.g. "-bash" -> "bash", "/bin/sh" -> "sh", "kosh.exe" -> "kosh". */
static fn
invocation_stem(StringView program_path) throws -> String
{
  let const is_login_name = !program_path.is_empty() && program_path[0] == '-';
  let       basename      = String{heap_allocator(),
                        Path::invocation_filename(program_path, is_login_name)};
  let const stem_length   = os::normalize_program_name(basename).stem_length;

  return String{heap_allocator(),
                basename.view().substring_of_length(0, stem_length)};
}

static pure fn
mood_of_invocation_stem(StringView stem) wontthrow -> mimic_mood
{
  if (stem == "sh" || stem == "dash") return mimic_mood::Posix;
  if (stem == "bash" || stem == "rbash") return mimic_mood::Bash;

  return mimic_mood::Default;
}

struct invocation_identity
{
  String     program_path;
  String     executable_path;
  mimic_mood session_mood;
  bool       is_login_shell;
  bool       is_restricted_shell;
  bool       was_mood_named_on_command_line;
};

static fn
make_invocation_identity(String program_path) throws
    -> invocation_identity
{
  let const is_login_name =
      !program_path.view().is_empty() && program_path.view()[0] == '-';
  let const  program_stem     = invocation_stem(program_path.view());
  StringView program_basename = program_stem.view();

  let executable_path = program_path.clone();

  if (is_login_name && program_path.view().length > 1) {
    executable_path =
        String{executable_path.allocator(), program_path.view().substring(1)};
  }

  if (!executable_path.is_empty() && executable_path.view() != "<unknown>" &&
      !os::has_directory_separator(executable_path.view()))
  {
    let       inherited_path = os::get_environment_variable("PATH");
    let const found_paths    = inherited_path.has_value()
                                   ? ProgramResolver{steal(inherited_path)}.search(
                                      executable_path.view())
                                   : ArrayList<Path>{heap_allocator()};

    if (found_paths.count() > 0) {
      executable_path = String{found_paths[0].text()};
    } else if (let running_path = os::current_executable_path();
               running_path.has_value())
    {
      executable_path = steal(*running_path);
    }
  }

  if (!executable_path.is_empty() &&
      !Path{executable_path.view()}.is_absolute())
  {
    executable_path = String{
        executable_path.allocator(),
        Path{executable_path.view()}.to_absolute_without_normalizing().view()};
  }

  const mimic_mood invocation_mood = mood_of_invocation_stem(program_basename);
  let const        is_restricted_shell =
      FLAG_RESTRICTED.is_enabled() || program_basename == "rbash";

  LOG(Info, "invocation basename is '%.*s'",
      static_cast<int>(program_basename.length), program_basename.data);

  let session_mood = resolve_session_mood(invocation_mood);
  LOG(Info, "selecting the %.*s mood",
      static_cast<int>(mood_name(session_mood).length),
      mood_name(session_mood).data);

  let const is_login_shell = FLAG_LOGIN.is_enabled() || is_login_name;
  LOG(Info, "the shell %s a login shell", is_login_shell ? "is" : "is not");

  let const was_mood_named_on_command_line =
      FLAG_MOOD.is_set() || FLAG_DUMB.is_enabled() ||
      FLAG_POSIX_COMPAT.is_enabled() || invocation_mood != mimic_mood::Default;

  return invocation_identity{
      steal(program_path), steal(executable_path),
      session_mood,        is_login_shell,
      is_restricted_shell, was_mood_named_on_command_line};
}

struct CommandLine
{
  int                     argc;
  char                  **argv;
  ArrayList<String>       flag_tokens{heap_allocator()};
  ArrayList<const char *> spliced_argv{heap_allocator()};
  ArrayList<String>       operands{heap_allocator()};
  bool                    is_login_invocation = false;
  bool                    is_rescue_mode      = false;

  fn
  get_parse_argc() const wontthrow -> int
  {
    return spliced_argv.is_empty() ? argc
                                   : static_cast<int>(spliced_argv.count());
  }

  fn
  get_parse_argv() const wontthrow -> const char *const *
  {
    return spliced_argv.is_empty() ? argv : spliced_argv.begin();
  }
};

static constexpr flag_parse_options INVOCATION_PARSE_OPTIONS{
    .plus_letters       = "aCefhmnptuvxoO",
    .next_value_letters = "oO",
    .listing_letters    = "oO"};

/* memory: each kept option word is copied into line.flag_tokens, which owns
           the copies. spliced_argv points into flag_tokens and argv.
   time:   one pass over the bytes of KOSH_FLAGS, with one flag lookup per
           option letter. */
static fn
splice_environment_flags(CommandLine &line) throws -> void
{
  if (os::is_running_secure()) {
    os::unset_environment_variable("KOSH_FLAGS");

    return;
  }

  if (Maybe<String> kosh_flags = os::get_environment_variable("KOSH_FLAGS");
      kosh_flags.has_value() && !kosh_flags->is_empty())
  {
    static constexpr PackedStringKey IGNORED_KOSH_FLAG_KEYS[] = {
        SSK("--apply"),
        SSK("--format"),
        SSK("--as-language-server"),
        SSK("--command"),
        SSK("--stdin"),
        SSK("--rcfile"),
        SSK("--init-file"),
        SSK("--debug-logging-file"),
        SSK("--debug-complete-at"),
        SSK("--debug-highlight-at"),
        SSK("--debug-ghost-at"),
        SSK("--debug-brackets-at"),
        SSK("--debug-hint-at"),
        SSK("--debug-highlight-restarts-at")};
    static constexpr StaticStringSet IGNORED_KOSH_FLAGS{IGNORED_KOSH_FLAG_KEYS};
    let const                        view              = kosh_flags->view();
    usize                            value_count       = 0;
    bool                             should_keep_value = false;

    /* KOSH_FLAGS can set options but cannot choose what runs. Option words
       and their values are kept, and -c, -s, --, and operands are dropped. */
    /* e.g. KOSH_FLAGS = "-ec echo --rcfile x -o nounset"
       "-ec": kept as "-e"; c drops itself.
       "echo": an operand, so it is dropped.
       "--rcfile": ignored, so it and its value "x" are dropped.
       "-o": kept, and its value "nounset" is kept after it.
       flag_tokens: ["-e", "-o", "nounset"] */
    view.for_each_ascii_whitespace_word([&](StringView token) throws {
      if (value_count > 0) {
        value_count--;
        if (should_keep_value) line.flag_tokens.push_managed(token);

        return;
      }

      if (token.starts_with("--")) {
        let const equals = token.find_character('=');
        let const name =
            token.substring_of_length(2, equals.value_or(token.length) - 2);

        if (name.is_empty()) return;

        let const found_flag = find_long_flag(FLAG_LIST, name);

        let const is_ignored = IGNORED_KOSH_FLAGS.contains(
            token.substring_of_length(0, equals.value_or(token.length)));

        if (!equals.has_value() && found_flag != nullptr &&
            takes_separate_value(*found_flag))
        {
          value_count = 1;
        }

        should_keep_value = !is_ignored;
        if (!is_ignored) line.flag_tokens.push_managed(token);

        return;
      }

      if (token.length < 2 || (token[0] != '-' && token[0] != '+')) {
        return;
      }

      /* the loop drops the c and s letters, and after c= it also drops the
         rest of the word. The other letters stay. */
      let kept          = String{heap_allocator()};
      should_keep_value = true;

      kept.push(token[0]);
      for (usize i = 1; i < token.length; i++) {
        let const flag = find_short_flag(FLAG_LIST, token[i]);

        if (flag == &FLAG_COMMAND && i + 1 < token.length &&
            token[i + 1] == '=')
        {
          break;
        }

        if (flag == &FLAG_COMMAND || flag == &FLAG_STDIN) continue;
        kept.push(token[i]);

        if (flag == nullptr || !takes_separate_value(*flag)) continue;

        if (INVOCATION_PARSE_OPTIONS.next_value_letters.find_character(token[i])
                .has_value())
        {
          value_count++;
          continue;
        }

        if (i + 1 == token.length) value_count++;
        kept.append(token.substring(i + 1));

        break;
      }

      if (kept.count() > 1) line.flag_tokens.push_managed(kept.view());
    });
  }

  /* at this point: the process is not running secure, and flag_tokens holds
     the kept KOSH_FLAGS words, if any. */
  if (!line.flag_tokens.is_empty() && line.argc > 0) {
    line.spliced_argv.reserve(static_cast<usize>(line.argc) +
                              line.flag_tokens.count());
    line.spliced_argv.push(line.argv[0]);

    for (let const &token : line.flag_tokens)
      line.spliced_argv.push(token.c_str());

    for (int i = 1; i < line.argc; i++)
      line.spliced_argv.push(line.argv[i]);
  }
}

/* a shell started as sh, dash, bash, or rbash parses its command line as
   POSIX and Bash do. */
static fn
is_posix_shell_invocation(StringView program_path) throws -> bool
{
  return mood_of_invocation_stem(invocation_stem(program_path).view()) !=
         mimic_mood::Default;
}

static fn
parse_invocation_flags(int argc, const char *const *argv) throws
    -> ArrayList<String>
{
  let options = INVOCATION_PARSE_OPTIONS;

  options.should_extend_operand_values =
      argc < 1 || !is_posix_shell_invocation(StringView{argv[0]});

  return parse_flags(FLAG_LIST, argc, argv, 0, nullptr, nullptr, StringView{},
                     options);
}

static fn
enter_rescue_mode(CommandLine &line) throws -> void
{
  show_warning("Entering rescue");
  line.is_rescue_mode = true;
  reset_flags(FLAG_LIST);
  try {
    line.operands = parse_invocation_flags(line.argc, line.argv);
  } catch (...) {
    reset_flags(FLAG_LIST);
    line.operands = ArrayList<String>{heap_allocator()};
    if (line.argc > 0) line.operands.push_managed(line.argv[0]);

    if (has_flag_word(line.get_parse_argc(), line.get_parse_argv(), 'r',
                      "restricted"))
    {
      LOG(Info, "keeping the rescue shell restricted");
      FLAG_RESTRICTED.enable();
    }
  }
}

static fn
parse_command_line(CommandLine &line) throws -> Maybe<int>
{
  splice_environment_flags(line);
  line.is_login_invocation = line.argc > 0 && line.argv[0][0] == '-';

  let const parse_argc = line.get_parse_argc();
  let const parse_argv = line.get_parse_argv();

  try {
    line.operands = parse_invocation_flags(parse_argc, parse_argv);
  } catch (const ErrorWithLocation &e) {
    let const source            = join_command_line(parse_argc, parse_argv);
    let       highlight_context = EvalContext{
        startup_options{},
        String{heap_allocator(), parse_argv[0]}
    };

    show_message(e.to_string(source, &highlight_context));
    if (!line.is_login_invocation) {
      return 2;
    }

    enter_rescue_mode(line);
  } catch (const Error &e) {
    show_message(e.to_string());
    if (!line.is_login_invocation) {
      return 2;
    }

    enter_rescue_mode(line);
  }

  /* at this point: line.operands holds the parsed flag operands, and
     line.is_rescue_mode is set only when a login invocation's flags failed
     to parse. */
  return None;
}

static fn
is_debug_driver_run() wontthrow -> bool
{
#if !defined NDEBUG

  return FLAG_DEBUG_COMPLETE_AT.is_set() || FLAG_DEBUG_HIGHLIGHT_AT.is_set() ||
         FLAG_DEBUG_GHOST_AT.is_set() || FLAG_DEBUG_BRACKETS_AT.is_set() ||
         FLAG_DEBUG_HINT_AT.is_set() ||
         FLAG_DEBUG_HIGHLIGHT_RESTARTS_AT.is_set();
#else

  return false;
#endif
}

struct input_plan
{
  bool should_read_stdin       = false;
  bool should_execute_commands = false;
  bool should_read_files       = false;
  bool should_use_line_editor  = false;
  bool is_interactive          = false;
  /* an interactive shell over stdin or a script operand takes one complete
     command at a time. */
  bool should_read_commands_singly = false;
};

static fn
show_unknown_flag_value(StringView flag_prefix,
                        StringView value,
                        StringView message) throws -> void
{
  String    source         = String{heap_allocator(), flag_prefix};
  let const value_position = source.count();

  source += value;
  show_message(ErrorWithLocation{
      SourceLocation{value_position, value.length},
      message
  }
                   .to_string(source.view()));
}

static fn
parse_init_moods(ArrayList<mimic_mood> &moods) throws -> Maybe<int>
{
  for (usize i = 0; i < FLAG_INIT_MOODS.count(); i++) {
    let const unknown_name = parse_mood_list(FLAG_INIT_MOODS.get(i), moods);

    if (unknown_name.has_value()) {
      show_unknown_flag_value(
          "--init-moods ", *unknown_name,
          "Unknown --init-moods value, expected one of 'kosh', 'bash', 'sh', "
          "or 'bash-posix'");

      return 2;
    }
  }

  return None;
}

struct invocation_option
{
  const OptionDescriptor *option;
  option_origin           origin;
  bool                    is_on;
};

static fn
find_letter_flag(char letter) wontthrow -> FlagBool *
{
  switch (letter) {
  case 'a': return &FLAG_EXPORT_ALL;
  case 'C': return &FLAG_NO_CLOBBER;
  case 'e': return &FLAG_ERROR_EXIT;
  case 'f': return &FLAG_DISABLE_EXPANSION;
  case 'n': return &FLAG_NO_EXEC;
  case 'p': return &FLAG_PRIVILEGED;
  case 't': return &FLAG_ONE_COMMAND;
  case 'u': return &FLAG_NOUNSET;
  case 'v': return &FLAG_VERBOSE;
  case 'x': return &FLAG_EXPAND_VERBOSE;
  default:  return nullptr;
  }
}

static fn
resolve_invocation_options(ArrayList<invocation_option> &options) throws
    -> Maybe<int>
{
  for (usize i = 0; i < FLAG_SET_OPTION.count(); i++) {
    let const  name   = FLAG_SET_OPTION.get(i);
    let const  is_on  = !FLAG_SET_OPTION.was_given_after_plus(i);
    let const *option = find_option_by_set_name(name);

    if (option == nullptr) {
      show_unknown_flag_value(is_on ? "-o " : "+o ", name,
                              "Unknown -o option name");

      return 2;
    }

    let const position = FLAG_SET_OPTION.get_position(i);

    if (let *letter_flag = find_letter_flag(option->letter);
        letter_flag != nullptr)
    {
      if (position > letter_flag->position()) {
        if (is_on)
          letter_flag->enable();
        else
          letter_flag->disable();
        letter_flag->set_position(static_cast<u32>(position));
      }

      continue;
    }

    if (option->storage == option_storage::Posix) {
      if (position > FLAG_POSIX_COMPAT.position()) {
        if (is_on)
          FLAG_POSIX_COMPAT.enable();
        else
          FLAG_POSIX_COMPAT.disable();
        FLAG_POSIX_COMPAT.set_position(static_cast<u32>(position));
      }

      continue;
    }

    options.push(invocation_option{option, option_origin::Set, is_on});
  }

  for (usize i = 0; i < FLAG_SHOPT_OPTION.count(); i++) {
    let const  name   = FLAG_SHOPT_OPTION.get(i);
    let const  is_on  = !FLAG_SHOPT_OPTION.was_given_after_plus(i);
    let const *option = find_option_by_shopt_name(name);

    if (option == nullptr) {
      show_unknown_flag_value(is_on ? "-O " : "+O ", name,
                              "Unknown -O option name");

      return 2;
    }

    if (option->is_read_only) continue;

    options.push(invocation_option{option, option_origin::Shopt, is_on});
  }

  return None;
}

/* locates a flag in the parsed command line. A short flag also matches inside
   a group such as `-si`. */
static fn
find_flag_location(const CommandLine &line,
                   StringView         long_flag,
                   char               short_flag) wontthrow -> Maybe<SourceLocation>
{
  let const parse_argc = line.get_parse_argc();
  let const parse_argv = line.get_parse_argv();
  usize     offset     = 0;

  for (int a = 0; a < parse_argc; a++) {
    let const token          = StringView{parse_argv[a], strlen(parse_argv[a])};
    let const length         = shell_quoted_arg_length(token);
    let const is_short_group = short_flag != '\0' && token.length >= 2 &&
                               token[0] == '-' && token[1] != '-' &&
                               token.find_character(short_flag).has_value();

    if (a > 0 && (token == long_flag || is_short_group)) {
      return SourceLocation{offset, length};
    }

    offset += length + 1;
  }

  return None;
}

/* the diagnostic points at the flag in the invocation when the flag is
   present, and stands alone otherwise. */
static fn
show_flag_diagnostic(const CommandLine &line,
                     StringView         long_flag,
                     char               short_flag,
                     bool               is_warning,
                     StringView         message) throws -> void
{
  let const location = find_flag_location(line, long_flag, short_flag);

  if (!location.has_value()) {
    show_message(is_warning ? Warning{message}.to_string()
                            : Error{message}.to_string());

    return;
  }

  let const source =
      join_command_line(line.get_parse_argc(), line.get_parse_argv());
  let context = EvalContext{
      startup_options{},
      String{heap_allocator(), line.get_parse_argv()[0]}
  };

  show_message(is_warning ? WarningWithLocation{*location, message}.to_string(
                                source.view(), &context)
                          : ErrorWithLocation{*location, message}.to_string(
                                source.view(), &context));
}

static fn
validate_invocation(const CommandLine       &line,
                    const ArrayList<String> &operands,
                    ArrayList<mimic_mood>   &init_moods) throws
    -> Maybe<int>
{
  if (FLAG_MOOD.is_set() && !parse_mood_name(FLAG_MOOD.value())) {
    show_unknown_flag_value("--mood ", FLAG_MOOD.value(),
                            "Unknown --mood value '" + FLAG_MOOD.value() +
                                "', expected one of 'kosh', 'bash', 'sh', or "
                                "'bash-posix'");

    return 2;
  }

  if (FLAG_TAB_SELECTOR.is_set() &&
      !parse_tab_selector_name(FLAG_TAB_SELECTOR.value()))
  {
    show_unknown_flag_value(
        "--tab-selector ", FLAG_TAB_SELECTOR.value(),
        "Unknown --tab-selector value, expected one of 'interactive', "
        "'external', or 'plain'");

    return 2;
  }

  if (FLAG_LANGUAGE_SERVER.is_enabled() &&
      (FLAG_STDIN.is_enabled() || FLAG_INTERACTIVE.is_enabled() ||
       FLAG_LINT.is_enabled() || FLAG_FORMAT.is_enabled() ||
       FLAG_APPLY.is_enabled() || FLAG_COMMAND.is_enabled() ||
       !operands.is_empty()))
  {
    show_flag_diagnostic(line, "--as-language-server", '\0', false,
                         "The '--as-language-server' option does not accept "
                         "'-s', '-i', '--lint', '--format', '--apply', '-c', "
                         "or file operands");

    return 2;
  }

  if (FLAG_APPLY.is_enabled() && !FLAG_LINT.is_enabled() &&
      !FLAG_FORMAT.is_enabled())
  {
    show_flag_diagnostic(line, "--apply", '\0', false,
                         "The '--apply' option requires '--lint' or "
                         "'--format'");

    return 2;
  }

  if (FLAG_APPLY.is_enabled() &&
      (FLAG_STDIN.is_enabled() || FLAG_INTERACTIVE.is_enabled() ||
       FLAG_COMMAND.is_enabled()))
  {
    show_flag_diagnostic(line, "--apply", '\0', false,
                         "The '--apply' option does not accept '-s', '-i', "
                         "or '-c'");

    return 2;
  }

  if (FLAG_APPLY.is_enabled()) {
    if (operands.is_empty()) {
      show_flag_diagnostic(line, "--apply", '\0', false,
                           "The '--apply' option requires file operands");

      return 2;
    }

    for (let const &operand : operands) {
      if (operand != "-") continue;
      show_flag_diagnostic(line, "-", '\0', false,
                           "The '--apply' option does not accept '-'");

      return 2;
    }
  }

  if (FLAG_FORMAT.is_enabled() && !FLAG_APPLY.is_enabled() &&
      operands.count() > 1)
  {
    show_flag_diagnostic(line, "--format", '\0', false,
                         "The '--format' option accepts one file without "
                         "'--apply'");

    return 2;
  }

  /* at this point: a set --mood and --tab-selector value is a known choice,
     the --as-language-server, --apply, and --format combinations are valid,
     and only the --init-moods values remain to parse. */
  return parse_init_moods(init_moods);
}

static fn
select_input_source(const CommandLine       &line,
                    const ArrayList<String> &operands) throws
    -> input_plan
{
  let plan = input_plan{};

  if (FLAG_LANGUAGE_SERVER.is_enabled() || FLAG_FORMAT.is_enabled()) {
    return plan;
  }

  let const is_stdin_command_string = FLAG_STDIN.is_enabled() &&
                                      FLAG_COMMAND.is_enabled() &&
                                      !FLAG_LINT.is_enabled();

  if (FLAG_STDIN.is_enabled() && !is_stdin_command_string) {
    if (FLAG_COMMAND.is_enabled()) {
      show_flag_diagnostic(line, "--stdin", 's', true,
                           "Incompatible options or arguments were specified "
                           "along with the '-s' option, so the shell falls "
                           "back to '-s'");
    }

    if (FLAG_LINT.is_enabled() && !operands.is_empty()) {
      show_flag_diagnostic(line, "--stdin", 's', true,
                           "The '-s' option was given along with file "
                           "operands, so '--lint' takes standard input and "
                           "analyzes no file");
    }

    if (FLAG_INTERACTIVE.is_enabled() && os::is_stdin_a_tty()) {
      plan.should_use_line_editor = true;
    } else {
      plan.should_read_stdin = true;
    }
  } else if (FLAG_LINT.is_enabled() &&
             (FLAG_COMMAND.is_enabled() || !operands.is_empty()))
  {
    plan.should_execute_commands = FLAG_COMMAND.is_enabled();
    plan.should_read_files       = !operands.is_empty();
  } else if (FLAG_LINT.is_enabled()) {
    plan.should_read_stdin = true;
  } else if (FLAG_COMMAND.is_enabled()) {
    plan.should_execute_commands = true;
  } else if (!operands.is_empty()) {
    plan.should_read_files = true;
  } else if (os::is_stdin_a_tty()) {
    plan.should_use_line_editor = true;
  } else {
    plan.should_read_stdin = true;
  }

  plan.is_interactive =
      !FLAG_LINT.is_enabled() &&
      (FLAG_INTERACTIVE.is_enabled() || plan.should_use_line_editor);

  return plan;
}

static fn
resolve_input_plan(const CommandLine       &line,
                   const ArrayList<String> &operands) throws
    -> input_plan
{
  if (FLAG_LINT.is_enabled() && FLAG_STDIN.is_enabled() &&
      FLAG_INTERACTIVE.is_enabled())
  {
    show_flag_diagnostic(line, "--interactive", 'i', true,
                         "Both '-s' and '-i' options were specified, so the "
                         "shell falls back to '-s'");
    FLAG_INTERACTIVE.toggle();
  }

  let plan = select_input_source(line, operands);

  if (is_debug_driver_run()) {
    plan.should_use_line_editor = false;
    plan.is_interactive         = false;
    plan.should_read_files      = false;
    if (!plan.should_execute_commands) plan.should_read_stdin = true;
  }

  plan.should_read_commands_singly =
      plan.is_interactive && (plan.should_read_stdin || plan.should_read_files);

  LOG(Info, "the %s input source is %s",
      plan.is_interactive ? "interactive" : "non-interactive",
      plan.should_read_stdin         ? "standard input"
      : plan.should_execute_commands ? "the -c command strings"
      : plan.should_read_files       ? "the given script file"
                                     : "the line editor");

  return plan;
}

/* memory: the returned String holds the whole operand file. the caller owns it.
   time:   O(file bytes) for the read through Path::read_entire_file(). */
static fn
prefetch_script_shebang(invocation_identity     &identity,
                        const input_plan        &input,
                        const ArrayList<String> &operands) throws
    -> Maybe<String>
{
  Maybe<String> contents = None;

  if (!input.should_read_files || FLAG_LINT.is_enabled() ||
      operands.is_empty() || operands[0] == "-" ||
      identity.was_mood_named_on_command_line)
  {
    return contents;
  }

  /* at this point: operands[0] is a script operand other than '-', no mood is
     given on the command line, and linting is off. */
  contents = Path{operands[0].view()}.read_entire_file();
  if (contents.has_value()) {
    let const shebang_mood = detect_mimic_shell_from_source(contents->view());

    LOG(Info, "the script operand '%s' %s a shell to mimic",
        operands[0].c_str(),
        shebang_mood.has_value() ? "selects" : "does not select");
    identity.session_mood = shebang_mood.value_or(identity.session_mood);
  }

  return contents;
}

static fn
make_startup_options(const input_plan &input) wontthrow -> startup_options
{
  startup_options options{};

  options.should_disable_path_expansion = FLAG_DISABLE_EXPANSION.is_enabled();
  options.should_echo                   = FLAG_VERBOSE.is_enabled();
  options.should_echo_expanded          = FLAG_EXPAND_VERBOSE.is_enabled();
  options.is_interactive                = input.is_interactive;
  options.should_error_exit             = FLAG_ERROR_EXIT.is_enabled();

  return options;
}

struct InheritedShell
{
  decltype(os::take_subshell_bootstrap()) bootstrap;
  root_evaluation_mode                    evaluation_mode;
  String                                  source_origin{heap_allocator()};
  ArrayList<String>                       source_windows{heap_allocator()};
  Maybe<os::InheritedSubshellState>       state             = None;
  bool                                    has_invalid_state = false;
  bool should_suppress_root_source_trace                    = false;
  bool should_use_command_string_status                     = false;

  fn
  take_evaluation_mode() wontthrow -> root_evaluation_mode
  {
    let const mode  = evaluation_mode;
    evaluation_mode = root_evaluation_mode::Normal;

    return mode;
  }
};

static fn
take_inherited_shell() throws -> InheritedShell
{
  os::unset_environment_variable("KOSH_IDENTITY");

  let       bootstrap       = os::take_subshell_bootstrap();
  let const evaluation_mode = bootstrap.evaluation_mode;
  let const should_use_command_string_status =
      bootstrap.should_use_command_string_status;
  let inherited = InheritedShell{steal(bootstrap), evaluation_mode};

  inherited.should_use_command_string_status = should_use_command_string_status;
  inherited.source_origin = steal(inherited.bootstrap.source_origin);
  /* windows cannot fork an evaluator (os::can_fork_evaluator() returns false
     in src/platform/PlatformWin32Process.cpp), so the shell state arrives
     through the environment. */
  if (!os::can_fork_evaluator() && !inherited.bootstrap.payload.is_empty()) {
    inherited.state = os::InheritedSubshellState::take_from_environment();
    if (!inherited.state.has_value()) {
      show_message(Error{"Invalid inherited shell state"}.to_string());
      inherited.has_invalid_state = true;

      return inherited;
    }

    os::set_shell_process_id(inherited.state->shell_process_id);
    os::set_shell_parent_process_id(inherited.state->shell_parent_process_id);
  }

  /* at this point: has_invalid_state is false, and when the state was taken
     from the environment, the shell process ids are set from it. */
  inherited.should_suppress_root_source_trace =
      os::get_environment_variable(internal::SUPPRESS_ROOT_TRACE).has_value();
  os::unset_environment_variable(internal::SUPPRESS_ROOT_TRACE);

  return inherited;
}

static fn
apply_inherited_shell(InheritedShell &inherited,
                      EvalContext    &context) throws -> Maybe<int>
{
  if (!inherited.bootstrap.payload.is_empty()) {
    try {
      context.apply_subshell_bootstrap(steal(inherited.bootstrap));
    } catch (const Error &error) {
      show_message(error.to_string());

      return 1;
    } catch (const std::bad_alloc &) {
      show_message(
          Error{"Could not allocate inherited shell state"}.to_string());

      return 1;
    }

    context.runtime_state().set_show_ast(false);
    context.runtime_state().set_show_lexed_words(false);
  }

  if (inherited.state.has_value()) {
    context.execution_store().set_last_exit_status(
        inherited.state->previous_exit_status);
    context.set_subshell_depth(inherited.state->subshell_depth);
  }

  return None;
}

static pure fn
is_kept_in_restricted_shell(const OptionDescriptor &option) wontthrow -> bool
{
  return option.category != option_class::Semantic &&
         option.storage != option_storage::Mood &&
         option.storage != option_storage::Variable;
}

static fn
keep_restricted_settings(koshconf_reading &reading) throws -> void
{
  let kept = ArrayList<koshconf_setting>{heap_allocator()};

  for (let &setting : reading.settings) {
    if (is_kept_in_restricted_shell(*setting.option)) {
      kept.push(steal(setting));
      continue;
    }

    reading.warnings.push(Warning{StringView{"A restricted shell ignores '"} +
                                  setting.option->koshconf_name +
                                  "' from the configuration files"}
                              .to_string());
  }

  reading.settings = steal(kept);
}

static fn
read_startup_configuration(const CommandLine         &line,
                           const InheritedShell      &inherited,
                           const invocation_identity &identity,
                           bool                       has_elevated_identity) throws
    -> koshconf_reading
{
  let reading = koshconf_reading{};
  let encoded = os::get_environment_variable(KOSHCONF_VARIABLE_NAME);

  if (encoded.has_value())
    os::unset_environment_variable(KOSHCONF_VARIABLE_NAME);
  if (encoded.has_value() && identity.is_restricted_shell) {
    show_message(Warning{"A restricted shell ignores the KOSHCONF environment "
                         "variable"}
                     .to_string()
                     .view());
    encoded = None;
  }

  if (encoded.has_value() && FLAG_PRIVILEGED.is_enabled()) {
    LOG(Info, "privileged mode ignores the KOSHCONF environment variable");
    encoded = None;
  }

  let const should_skip =
      has_elevated_identity || FLAG_PRIVILEGED.is_enabled() ||
      line.is_rescue_mode || FLAG_CLEAN.is_enabled() ||
      FLAG_NO_CONFIG.is_enabled() || FLAG_LINT.is_enabled() ||
      FLAG_FORMAT.is_enabled() || FLAG_LANGUAGE_SERVER.is_enabled() ||
      is_debug_driver_run();

  if (should_skip) {
    LOG(Info, "skipping the configuration files");

    return reading;
  }

  if (!inherited.bootstrap.payload.is_empty()) {
    LOG(Info, "a fresh evaluator applies only the inherited KOSHCONF");
    if (encoded.has_value())
      unused(read_koshconf_blob(encoded->view(), reading));

    return reading;
  }

  /* at this point: no skip applies, and encoded is empty for a restricted or
     privileged shell. */
  if (let const system_path = find_system_koshconf_path();
      system_path.has_value())
  {
    read_system_koshconf_file(*system_path, reading);
  }

  if (let const user_path = get_user_koshconf_path(); user_path.has_value())
    read_koshconf_file(*user_path, reading);

  let const blob_problem = encoded.has_value()
                               ? read_koshconf_blob(encoded->view(), reading)
                               : Maybe<StringView>{};
  if (blob_problem.has_value()) {
    reading.warnings.push(Warning{
        "The KOSHCONF environment variable is ignored because " + *blob_problem}
                              .to_string());
  }

  if (identity.is_restricted_shell) keep_restricted_settings(reading);

  for (let const &warning : reading.warnings)
    show_message(warning.view());

  reading.warnings.clear();

  return reading;
}

static fn
apply_configured_mood(invocation_identity    &identity,
                      const koshconf_reading &reading) throws -> void
{
  if (identity.was_mood_named_on_command_line) return;

  for (let const &setting : reading.settings) {
    if (setting.option->storage != option_storage::Mood) continue;

    let const mood = parse_option_number(*setting.option, setting.value.view());
    if (mood.has_value())
      identity.session_mood = static_cast<mimic_mood>(*mood);
  }
}

static fn
apply_configured_init_moods(ArrayList<mimic_mood>  &init_moods,
                            const koshconf_reading &reading,
                            bool                    should_source_session_files) throws
    -> void
{
  if (FLAG_INIT_MOODS.count() != 0 || !should_source_session_files) {
    return;
  }

  for (let const &setting : reading.settings) {
    if (setting.option->storage != option_storage::InitMoods) continue;

    init_moods.clear();
    unused(parse_mood_list(setting.value.view(), init_moods));
  }
}

static fn
describe_init_moods(const ArrayList<mimic_mood> &init_moods) throws
    -> String
{
  let text = String{heap_allocator()};

  for (let const mood : init_moods) {
    if (!text.is_empty()) text += ',';
    text += mood_name(mood);
  }

  return text;
}

static fn
is_pinned_by_invocation(
    const OptionDescriptor             &option,
    const ArrayList<invocation_option> &invocation_options) wontthrow -> bool
{
  for (let const &named : invocation_options) {
    let const is_same_editor_mode =
        named.option->storage == option_storage::EditorMode &&
        option.storage == option_storage::EditorMode;

    if (named.option == &option || is_same_editor_mode) {
      return true;
    }
  }

  let const is_analysis_inherited =
      os::has_environment_variable(InheritableAnalysisState::ENVIRONMENT_NAME);

  switch (option.storage) {
  case option_storage::Mood: return true;
  case option_storage::TabSelector:
    return FLAG_TAB_SELECTOR.is_set() || FLAG_DUMB.is_enabled();
  case option_storage::WarningLevel:
    return FLAG_WARNINGS.count() != 0 || is_analysis_inherited;
  case option_storage::AnnoyingDiagnostics:
    return FLAG_SUPPRESS_ANNOYING_DIAGNOSTICS.is_enabled() ||
           is_analysis_inherited;
  case option_storage::Analysis:
    return FLAG_SUPPRESS_DIAGNOSTICS.is_enabled() || is_analysis_inherited;
  case option_storage::SourceTraces: return FLAG_NO_TRACES.is_enabled();
  case option_storage::InitMoods:    return FLAG_INIT_MOODS.count() != 0;
  case option_storage::Variable:
    return os::has_environment_variable(option.variable_name);
  case option_storage::ShellOption: break;

  default: return false;
  }

  switch (option.shell_option) {
  case shell_option_id::Errexit:
  case shell_option_id::Noglob:
  case shell_option_id::Verbose:
  case shell_option_id::Xtrace:
  case shell_option_id::Allexport:
  case shell_option_id::Noclobber:
  case shell_option_id::Nounset:
    return find_letter_flag(option.letter)->position() != 0;
  case shell_option_id::ExtendedArithmetic:
    return FLAG_EXTENDED_ARITHMETIC.is_enabled();
  case shell_option_id::Koshkit: return FLAG_ENABLE_KOSHKIT.is_enabled();
  case shell_option_id::Mimicry:
    return FLAG_MIMICRY.is_enabled() || is_analysis_inherited;
  case shell_option_id::ShowAst:        return FLAG_AST.is_enabled();
  case shell_option_id::ShowLexedWords: return FLAG_ESCAPE_MAP.is_enabled();
  case shell_option_id::ShowExitCode:   return FLAG_EXIT_CODE.is_enabled();
  case shell_option_id::ShowAllExitCodes:
    return FLAG_ALL_EXIT_CODES.is_enabled();
  case shell_option_id::ShowStats:     return FLAG_STATS.is_enabled();
  case shell_option_id::ShowMemory:    return FLAG_MEMORY.is_enabled();
  case shell_option_id::TabCompletion: return FLAG_NO_COMPLETION.is_enabled();
  case shell_option_id::SyntaxHighlighting:
    return FLAG_NO_SYNTAX_HIGHLIGHTING.is_enabled();
  default: return false;
  }
}

static fn
apply_startup_configuration(
    EvalContext                        &context,
    koshconf_reading                   &reading,
    const ArrayList<invocation_option> &invocation_options,
    String                             &shopt_listing) throws -> Maybe<int>
{
  let const is_kosh_mood =
      context.runtime_state().get_mood() == mimic_mood::Default;
  let unpinned = ArrayList<koshconf_setting>{heap_allocator()};

  for (let &setting : reading.settings) {
    if (is_pinned_by_invocation(*setting.option, invocation_options)) continue;

    let const &option = *setting.option;
    let const  value  = option.type == option_type::String
                            ? Maybe<u32>{}
                            : parse_option_number(option, setting.value.view());
    let const  is_held_by_kosh_mood =
        is_kosh_mood && option.is_fixed_in_kosh_mood && value.has_value() &&
        *value != option.strict_value;

    if (is_held_by_kosh_mood) continue;

    unpinned.push(steal(setting));
  }

  reading.settings = steal(unpinned);
  apply_koshconf_settings(context, reading, option_origin::Startup);

  for (let const &warning : reading.warnings)
    show_message(warning.view());

  reading.warnings.clear();

  /* Bash applies -O and +O after the command line, so the shopt listing
     leaves them out. */
  let const do_list_shopt_options = [&]() throws -> void {
    if (FLAG_SHOPT_OPTION.was_listing_requested() && shopt_listing.is_empty()) {
      shopt_listing = list_shopt_options(
          context, FLAG_SHOPT_OPTION.was_listing_requested_after_plus(), false,
          false);
    }
  };

  for (let const &named : invocation_options) {
    if (named.origin == option_origin::Shopt) do_list_shopt_options();

    try {
      write_option_number(context, *named.option, named.is_on ? 1 : 0,
                          named.origin);
    } catch (const Error &error) {
      show_message(error.to_string());

      return 2;
    }
  }

  do_list_shopt_options();

  return None;
}

/* -o, +o, -O, or +O without an option name lists the options the way set and
   shopt do, and the shell then runs its input. */
static fn
print_requested_option_listings(const EvalContext &context,
                                const String      &shopt_listing) throws
    -> void
{
  if (FLAG_SET_OPTION.was_listing_requested()) {
    print(list_shell_options(
        context, FLAG_SET_OPTION.was_listing_requested_after_plus()));
  }

  print(shopt_listing);
}

struct session_config
{
  mimic_mood               mood;
  tab_selector_mode        tab_selector;
  InheritableAnalysisState analysis;
  bool                     is_job_control_enabled;
  bool                     is_login_shell;
  bool                     is_restricted_shell;
  bool                     has_execution_string;
  bool                     is_reading_standard_input;
  bool                     is_stats_enabled;
  bool                     should_show_ast;
  bool                     should_show_lexed_words;
  bool                     should_show_exit_code;
  bool                     should_show_all_exit_codes;
  bool                     is_memory_stats_enabled;
  bool                     has_source_traces;
  bool                     is_tab_completion_enabled;
  bool                     is_syntax_highlighting_enabled;
  bool                     is_privileged;
  bool                     is_one_command;
  bool                     is_extended_arithmetic_enabled;
  bool                     is_extended_arithmetic_explicit;
  bool                     is_nounset_enabled;
  bool                     is_no_clobber;
  bool                     is_export_all;
  bool                     is_no_exec;
  bool                     is_koshkit_enabled;
};

static fn
read_analysis_state(const invocation_identity &identity) throws
    -> InheritableAnalysisState
{
  let analysis = InheritableAnalysisState::from_environment();

  analysis.is_mimicry_enabled |= FLAG_MIMICRY.is_enabled();
  analysis.reporting.is_diagnostics_disabled |=
      FLAG_SUPPRESS_DIAGNOSTICS.is_enabled();
  analysis.reporting.is_annoying_disabled |=
      FLAG_SUPPRESS_ANNOYING_DIAGNOSTICS.is_enabled();
  if (let const warnings_specified_count = FLAG_WARNINGS.count();
      warnings_specified_count != 0)
  {
    analysis.reporting.warning_level = static_cast<u8>(
        warnings_specified_count > 3 ? 3 : warnings_specified_count);
  }

  if (FLAG_LINT.is_enabled()) {
    analysis.reporting.is_diagnostics_disabled = false;
    analysis.reporting.is_annoying_disabled    = false;
    analysis.reporting.warning_level =
        warning_level_for_mood(identity.session_mood);
  }

  return analysis;
}

static fn
read_session_config(const invocation_identity &identity,
                    const input_plan          &input) throws -> session_config
{
  return session_config{identity.session_mood,
                        resolve_session_tab_selector(),
                        read_analysis_state(identity),
                        input.is_interactive && os::open_job_control_terminal(),
                        identity.is_login_shell,
                        identity.is_restricted_shell,
                        input.should_execute_commands,
                        input.should_read_stdin ||
                            input.should_use_line_editor ||
                            FLAG_STDIN.is_enabled(),
                        FLAG_STATS.is_enabled(),
                        FLAG_AST.is_enabled(),
                        FLAG_ESCAPE_MAP.is_enabled(),
                        FLAG_EXIT_CODE.is_enabled(),
                        FLAG_ALL_EXIT_CODES.is_enabled(),
                        FLAG_MEMORY.is_enabled(),
                        !FLAG_NO_TRACES.is_enabled(),
                        !FLAG_NO_COMPLETION.is_enabled(),
                        !FLAG_NO_SYNTAX_HIGHLIGHTING.is_enabled(),
                        FLAG_PRIVILEGED.is_enabled(),
                        FLAG_ONE_COMMAND.is_enabled(),
                        identity.session_mood == mimic_mood::Default ||
                            FLAG_EXTENDED_ARITHMETIC.is_enabled(),
                        FLAG_EXTENDED_ARITHMETIC.is_enabled(),
                        FLAG_NOUNSET.is_enabled(),
                        FLAG_NO_CLOBBER.is_enabled(),
                        FLAG_EXPORT_ALL.is_enabled(),
                        FLAG_NO_EXEC.is_enabled() || FLAG_LINT.is_enabled(),
                        FLAG_ENABLE_KOSHKIT.is_enabled()};
}

static fn
apply_session_config(EvalContext          &context,
                     const session_config &config) throws -> void
{
  let &state = context.runtime_state();

  state.set_stats_enabled(config.is_stats_enabled);
  state.set_show_ast(config.should_show_ast);
  state.set_show_lexed_words(config.should_show_lexed_words);
  state.set_show_exit_code(config.should_show_exit_code);
  state.set_show_all_exit_codes(config.should_show_all_exit_codes);
  state.set_memory_stats_enabled(config.is_memory_stats_enabled);
  context.diagnostics_store().set_source_traces_enabled(
      config.has_source_traces);
  state.set_option(shell_option_id::TabCompletion,
                   config.is_tab_completion_enabled);
  state.set_option(shell_option_id::SyntaxHighlighting,
                   config.is_syntax_highlighting_enabled);
  state.set_option(shell_option_id::Privileged, config.is_privileged);
  state.set_option(shell_option_id::Onecmd, config.is_one_command);
  if (config.has_execution_string) {
    context.execution_store().set_execution_string(
        String{heap_allocator(), FLAG_COMMAND.get(0)});
  }
  context.execution_store().set_reading_standard_input(
      config.is_reading_standard_input);

  context.startup_store().set_login_shell(config.is_login_shell);
  context.startup_store().set_restricted_shell(config.is_restricted_shell);

  state.set_mood(config.mood);
  state.set_tab_selector(config.tab_selector);
  state.set_extended_arithmetic(config.is_extended_arithmetic_enabled);
  state.set_extended_arithmetic_set_explicitly(
      config.is_extended_arithmetic_explicit);

  state.set_error_unset(config.is_nounset_enabled);
  state.set_error_unset_set_explicitly(config.is_nounset_enabled);

  state.set_inheritable_analysis_state(config.analysis);
  state.set_pipefail(false);
  state.set_no_clobber(config.is_no_clobber);
  state.set_export_all(config.is_export_all);
  state.set_no_exec(config.is_no_exec);
  state.set_koshkit(config.is_koshkit_enabled);
  state.set_failglob(false);
  state.set_option(shell_option_id::Monitor, config.is_job_control_enabled);
}

static fn
seed_shell_level() throws -> void
{
  i64 shell_level = 0;

  if (Maybe<String> inherited = os::get_environment_variable("SHLVL");
      inherited.has_value())
  {
    if (ErrorOr<i64> parsed_level = inherited->view().to<i64>();
        !parsed_level.is_error() && parsed_level.value() > 0)
    {
      shell_level = parsed_level.value();
    }
  }

  constexpr i64 MAX_SHLVL = 999;

  if (shell_level > MAX_SHLVL) shell_level = 0;
  os::set_environment_variable("SHLVL",
                               String::from(shell_level + 1, heap_allocator()));
}

static fn
seed_session_variables(EvalContext                 &context,
                       invocation_identity         &identity,
                       const ArrayList<mimic_mood> &init_moods,
                       const InheritedShell        &inherited,
                       const input_plan            &input) throws -> void
{
  let const is_interactive = input.is_interactive;

  context.execution_store().set_shell_executable_path(
      steal(identity.executable_path));

  let const shell_executable_path =
      context.execution_store().get_shell_executable_path();

  context.mark_exported("KOSH_IDENTITY");
  context.variable_store().attributes().mark_readonly("KOSH_IDENTITY");
  if (!os::has_environment_variable("SHELL"))
    context.set_shell_variable("SHELL", shell_executable_path);
  context.set_shell_variable("PWD", Path::current_directory().text());
  context.set_shell_variable("KOSH", shell_executable_path);
  context.set_shell_variable("KOSH_VERSION", KOSH_VERSION_STRING);
  context.set_shell_variable("KOSH_COMMIT", KOSH_COMMIT_HASH);
  context.set_shell_variable("KOSH_BUILD_MODE", KOSH_BUILD_MODE);
  context.set_shell_variable("KOSH_OS", KOSH_OS_INFO);

  for (let const name : {StringView{"KOSH"}, StringView{"KOSH_VERSION"},
                         StringView{"KOSH_COMMIT"},
                         StringView{"KOSH_BUILD_MODE"}, StringView{"KOSH_OS"}})
  {
    if (os::has_environment_variable(name))
      context.unexport_shell_variable(name);
  }

  let const ssh_connection = os::get_environment_variable("SSH_CONNECTION");
  if (ssh_connection.has_value() && !ssh_connection->is_empty()) {
    let const previous_connection =
        os::get_environment_variable("KOSH_SSH_CONNECTION");
    let nesting = os::get_environment_variable("KOSH_SSH_NESTING")
                      .value_or(String{heap_allocator()});

    for (usize position = 0; position < nesting.length(); position++) {
      if (nesting[position] != '<') {
        nesting.clear();
        break;
      }
    }

    if (nesting.is_empty() || !previous_connection.has_value() ||
        previous_connection->view() != ssh_connection->view())
    {
      nesting.push('<');
    }

    context.mark_exported("KOSH_SSH_NESTING");
    context.set_shell_variable("KOSH_SSH_NESTING", nesting.view());
    context.mark_exported("KOSH_SSH_CONNECTION");
    context.set_shell_variable("KOSH_SSH_CONNECTION", ssh_connection->view());
  } else if (os::has_environment_variable("KOSH_SSH_NESTING")) {
    context.set_shell_variable("KOSH_SSH_NESTING", "");
  }

  if (!context.variable_store()
           .shell_variables()
           .find("KOSH_HISTORY_FILE")
           .has_value())
  {
    if (let const history_path = toiletline::get_history_path();
        history_path.has_value())
    {
      context.set_shell_variable("KOSH_HISTORY_FILE", history_path->text());
    }
  }

  if (!context.get_variable_value("KOSH_HISTORY_SIZE").has_value())
    context.set_shell_variable("KOSH_HISTORY_SIZE", "4096");
  toiletline::set_history_persistent(input.should_use_line_editor ||
                                     input.should_read_commands_singly);

  let identity_mode = shell_identity_mode::Native;

  if (identity.session_mood == mimic_mood::Bash ||
      identity.session_mood == mimic_mood::BashPosix)
  {
    identity_mode = shell_identity_mode::Bash;
  }

  for (let const listed : init_moods)
    if (listed == mimic_mood::Bash || listed == mimic_mood::BashPosix) {
      identity_mode = shell_identity_mode::Bash;
    }

  context.seed_shell_identity_variables(identity_mode);

  if (!inherited.state.has_value()) seed_shell_level();
  context.mark_exported("SHLVL");

  if (is_interactive && !os::has_environment_variable("PS1")) {
    context.set_shell_variable("PS1",
                               toiletline::get_default_prompt_template());
  }

  if (is_interactive && !os::has_environment_variable("KOSH_WELCOME")) {
    StringView welcome;

    switch (identity.session_mood) {
    case mimic_mood::Posix:     welcome = "POSIX me harder!"; break;
    case mimic_mood::Bash:
    case mimic_mood::BashPosix: welcome = "Bash me harder!"; break;
    case mimic_mood::Default:   welcome = "Welcome :3"; break;
    }

    context.set_shell_variable("KOSH_WELCOME", welcome);
  }

  if (is_interactive && !os::has_environment_variable("KOSH_FAREWELL")) {
    context.set_shell_variable("KOSH_FAREWELL", "Goodbye :c");
  }

  if (!os::has_environment_variable("PS2"))
    context.set_shell_variable("PS2", "> ");
  if (!os::has_environment_variable("PS4"))
    context.set_shell_variable("PS4", "+ ");

  context.set_shell_variable("OPTIND", "1");

  if (is_interactive) {
    if (let const dimensions = os::get_terminal_dimensions()) {
      context.set_shell_variable(
          "COLUMNS", String::from(dimensions->columns, heap_allocator()));
      context.set_shell_variable(
          "LINES", String::from(dimensions->rows, heap_allocator()));
    }
  }
}

struct InitDiagnosticsScope
{
  EvalContext &context;
  bool         should_restore;
  bool         was_diagnostics_disabled;
  u64          saved_mutation_revision;

  InitDiagnosticsScope(EvalContext &target, bool should_suppress)
      : context{target}, should_restore{should_suppress},
        was_diagnostics_disabled{
            target.runtime_state().is_diagnostics_disabled()}
  {
    if (should_suppress) target.runtime_state().set_diagnostics_disabled(true);
    saved_mutation_revision =
        target.runtime_control_store().diagnostics_mutation_revision();
  }

  InitDiagnosticsScope(const InitDiagnosticsScope &) = delete;
  fn
  operator=(const InitDiagnosticsScope &)            = delete;

  ~InitDiagnosticsScope()
  {
    if (should_restore &&
        context.runtime_control_store().diagnostics_mutation_revision() ==
            saved_mutation_revision)
    {
      context.runtime_state().set_diagnostics_disabled(
          was_diagnostics_disabled);
    }
  }
};

static fn
run_startup(EvalContext               &context,
            ArrayList<mimic_mood>     &init_moods,
            const invocation_identity &identity,
            const CommandLine         &line,
            const InheritedShell      &inherited,
            bool                       has_elevated_identity,
            bool                       is_interactive,
            bool                       should_use_line_editor) throws -> void
{
  let const is_fresh_evaluator = !inherited.bootstrap.payload.is_empty();

  if (has_elevated_identity || line.is_rescue_mode || FLAG_CLEAN.is_enabled() ||
      FLAG_LINT.is_enabled() || FLAG_FORMAT.is_enabled() || is_fresh_evaluator)
  {
    LOG(Info, "skipping every startup config file in %s mode",
        line.is_rescue_mode        ? "rescue"
        : is_fresh_evaluator       ? "fresh evaluator"
        : FLAG_CLEAN.is_enabled()  ? "clean"
        : FLAG_FORMAT.is_enabled() ? "format"
        : FLAG_LINT.is_enabled()   ? "lint"
                                   : "privileged");

    return;
  }

  let const diagnostics_scope = InitDiagnosticsScope{
      context, FLAG_SUPPRESS_INIT_DIAGNOSTICS.is_enabled()};

  if (!init_moods.is_empty() || identity.is_login_shell || is_interactive ||
      identity.session_mood == mimic_mood::Bash)
  {
    if (init_moods.is_empty()) init_moods.push(identity.session_mood);
    source_init_moods(context, init_moods, identity.is_login_shell,
                      is_interactive, should_use_line_editor);
  }
}

static fn
finish_startup(EvalContext               &context,
               const invocation_identity &identity,
               InheritedShell            &inherited,
               bool                       is_interactive) throws -> Maybe<int>
{
  if (is_interactive && !context.get_variable_value("PS1").has_value()) {
    context.set_shell_variable("PS1",
                               toiletline::get_default_prompt_template());
  }

  if (is_interactive && !context.get_variable_value("RPS1").has_value() &&
      !context.get_variable_value("RPROMPT").has_value())
  {
    context.set_shell_variable("RPS1",
                               toiletline::get_default_right_prompt_template());
  }

  if (is_interactive &&
      !context.get_variable_value("KOSH_TRANSIENT_RPS1").has_value())
  {
    context.set_shell_variable("KOSH_TRANSIENT_RPS1", "\\[\\]");
  }

  context.set_startup_finished();

  context.select_mood(context.runtime_control_store().was_mood_set_explicitly()
                          ? context.runtime_state().get_mood()
                          : identity.session_mood);
  if (FLAG_LINT.is_enabled()) {
    context.runtime_state().set_warning_level(
        warning_level_for_mood(context.runtime_state().get_mood()));
  }

  if (os::has_environment_variable(InheritableAnalysisState::ENVIRONMENT_NAME))
    context.sync_analysis_environment();

  if (Maybe<int> inherit_status = apply_inherited_shell(inherited, context);
      inherit_status.has_value())
  {
    return inherit_status;
  }

  context.clear_retained_sources();

  return None;
}

struct script_operands
{
  String            shell_name;
  ArrayList<String> positional_params;
};

/* memory: positional_params holds operands.count() - first_param_index
           elements in heap_allocator(). each element is cloned when
           should_retain_operands is true and moved out of operands otherwise.
           the returned script_operands owns both members, and kosh_main()
           moves them into EvalContext.
   time:   O(operands.count()) for the moves, or O(total operand bytes) when
           the operands are cloned. */
static fn
take_script_operands(String             program_name,
                     ArrayList<String> &operands,
                     const input_plan  &input) throws -> script_operands
{
  let       shell_name        = steal(program_name);
  let       positional_params = ArrayList<String>{heap_allocator()};
  let const should_retain_operands =
      input.should_read_files || FLAG_FORMAT.is_enabled();

  usize first_param_index = 0;

  if (FLAG_LINT.is_enabled() && input.should_read_files) {
    first_param_index = operands.count();
  } else if ((input.should_read_files || input.should_execute_commands) &&
             !operands.is_empty())
  {
    shell_name =
        should_retain_operands ? operands[0].clone() : steal(operands[0]);
    first_param_index = 1;
  }

  positional_params.reserve(operands.count() - first_param_index);

  for (usize i = first_param_index; i < operands.count(); i++) {
    if (should_retain_operands)
      positional_params.push(operands[i].clone());
    else
      positional_params.push(steal(operands[i]));
  }

  return script_operands{steal(shell_name), steal(positional_params)};
}

struct script_chunk
{
  String                contents{heap_allocator()};
  Maybe<StringView>     filename                         = None;
  Maybe<StringView>     command_string_name              = None;
  Maybe<SourceLocation> root_frame_call_site             = None;
  Maybe<usize>          history_event_number             = None;
  usize                 start_position                   = 0;
  bool                  should_analyze                   = true;
  bool                  is_fresh_evaluator_command       = false;
  bool                  should_use_command_string_status = true;
  bool                  was_rejected                     = false;
};

struct ScriptCursor
{
  const CommandLine         &line;
  const ArrayList<String>   &operands;
  const input_plan          &input;
  const invocation_identity &identity;
  const String              &cli_invocation;
  Maybe<String>             &prefetched_script_contents;
  bool                       should_quit;
  usize                      next_file_index    = 0;
  usize                      next_command_index = 0;
  String                     single_command_script{heap_allocator()};
  usize                      single_command_script_position = 0;
  usize                      single_command_line_count      = 0;
  bool                       was_single_command_script_read = false;
  bool                       did_reach_input_end            = false;

  /* memory: chunk.contents owns all of standard input until the loop iteration
             in kosh_main() ends.
     time:   O(standard input bytes). the call blocks until the end of input. */
  fn
  read_whole_standard_input(script_chunk &chunk) const throws -> void
  {
    if (is_debug_driver_run()) return;

    LOG(Info, "reading the whole standard input");
    chunk.contents = utils::read_entire_standard_input();
  }

  fn
  read_standard_input(script_chunk &chunk) throws -> void
  {
    read_whole_standard_input(chunk);
    should_quit = true;
  }

  fn
  read_next_command(EvalContext  &context,
                    script_chunk &chunk,
                    bool          is_fresh_evaluator) throws -> void
  {
    ASSERT(has_next_command());

    let const command_index = next_command_index++;

    chunk.contents = String{heap_allocator(), FLAG_COMMAND.get(command_index)};
    chunk.command_string_name = COMMAND_STRING_SOURCE_NAME;
    if (!is_fresh_evaluator) {
      context.execution_store().set_execution_string(
          chunk.contents.clone_to(heap_allocator()));
    }

    LOG(Info, "taking the -c command string %zu of %zu, %zu bytes",
        command_index + 1, FLAG_COMMAND.count(), chunk.contents.count());
    if (FLAG_COMMAND.count() > 1) {
      chunk.root_frame_call_site = FLAG_COMMAND.get_location(command_index);
    }

    if (!has_next_command() &&
        (!FLAG_LINT.is_enabled() || !input.should_read_files))
    {
      should_quit = true;
    }
  }

  pure fn
  has_next_command() const wontthrow -> bool
  {
    return next_command_index < FLAG_COMMAND.count();
  }

  pure fn
  is_reading_script_singly() const wontthrow -> bool
  {
    return input.should_read_commands_singly && input.should_read_files &&
           operands[0] != "-";
  }

  /* takes one line with its newline, or the last line without one, from the
     script operand or from standard input. */
  fn
  take_input_line(String &line) throws -> bool
  {
    if (!is_reading_script_singly()) {
      let result =
          utils::read_line_from_fd(KOSH_STDIN, '\n', 0, heap_allocator());

      if (result.did_read_fail) {
        if (os::INTERRUPT_REQUESTED)
          throw InterruptErrorWithLocation{SourceLocation{}};

        throw Error{"Unable to read standard input: " +
                    os::last_system_error_message()};
      }

      if (!result.line.has_value()) return false;

      line = steal(*result.line);
      if (result.was_delimiter_terminated) line.push('\n');

      return true;
    }

    let const rest =
        single_command_script.view().substring(single_command_script_position);

    if (rest.is_empty()) return false;

    let const newline     = rest.find_character('\n');
    let const line_length = newline.has_value() ? *newline + 1 : rest.length;

    line = String{heap_allocator(), rest.substring_of_length(0, line_length)};
    single_command_script_position += line_length;

    return true;
  }

  fn
  print_input_prompt(EvalContext &context,
                     BumpArena   &ast_arena,
                     bool         is_continuation) const throws -> void
  {
    if (!is_continuation) {
      context.notify_done_jobs();
      run_prompt_command(context, ast_arena);
    }

    let const prompt = toiletline::render_input_prompt(
        context, is_continuation ? StringView{"PS2"} : StringView{"PS1"});

    flush();
    print_error(prompt);
  }

  /* chunk.contents is empty only at the end of input. A command that the end
     of input cuts short is returned as it stands, so running it reports the
     error. */
  fn
  read_single_command(EvalContext  &context,
                      BumpArena    &ast_arena,
                      script_chunk &chunk) throws -> void
  {
    if (is_reading_script_singly()) {
      if (!was_single_command_script_read) {
        read_next_file(context, chunk);
        single_command_script          = steal(chunk.contents);
        chunk.contents                 = String{heap_allocator()};
        was_single_command_script_read = true;
      }

      chunk.filename       = operands[0].view();
      chunk.start_position = single_command_line_count;
    }

    should_quit = false;

    let line = String{heap_allocator()};

    loop {
      if (!is_reading_script_singly()) {
        print_input_prompt(context, ast_arena, !chunk.contents.is_empty());
      }

      if (!take_input_line(line)) {
        did_reach_input_end = true;
        should_quit         = true;

        return;
      }

      line.normalize_crlf_line_endings();
      chunk.contents.append(line.view());

      if (line.is_empty() || line.back() != '\n') return;

      single_command_line_count++;

      let const command_count =
          count_complete_commands(chunk.contents.view(), context, ast_arena);

      if (!command_count.has_value()) continue;

      if (*command_count == 0) {
        chunk.contents.clear();
        if (is_reading_script_singly())
          chunk.start_position = single_command_line_count;
        continue;
      }

      chunk.contents.pop_back();

      return;
    }
  }

  /* error locations and LINENO in a chunk of the script operand count the
     lines before it. */
  fn
  place_in_script(script_chunk &chunk) const throws -> void
  {
    if (chunk.start_position == 0) return;

    let placed = String{heap_allocator()};

    placed.reserve(chunk.start_position + chunk.contents.count());
    placed.append_repeated('\n', chunk.start_position);
    placed.append(chunk.contents.view());
    chunk.contents = steal(placed);
  }

  fn
  announce_end_of_input() const throws -> void
  {
    if (did_reach_input_end && input.should_read_commands_singly &&
        !is_reading_script_singly())
    {
      print_error("exit\n");
    }
  }

  fn
  read_next_file(EvalContext &context, script_chunk &chunk) throws
      -> void
  {
    ASSERT(next_file_index < operands.count());

    const String &file_name = operands[next_file_index++];

    if (file_name == "-")
      read_whole_standard_input(chunk);
    else
      read_script_file(context, chunk, file_name);

    should_quit =
        !FLAG_LINT.is_enabled() || next_file_index == operands.count();
  }

  fn
  read_script_file(EvalContext  &context,
                   script_chunk &chunk,
                   const String &file_name) throws -> void
  {
    let const operand_offset = quoted_argv_offset_until(
        line.get_parse_argc(), line.get_parse_argv(), file_name.view());
    const SourceLocation operand_location{
        operand_offset, shell_quoted_arg_length(file_name.view())};
    const Path script_path{file_name.view()};

    if (script_path.is_directory()) {
      let const verb = FLAG_LINT.is_enabled() ? StringView{"analyze"}
                                              : StringView{"execute"};

      show_operand_error(&operand_location, cli_invocation.view(), context,
                         "Unable to " + verb + " `" + file_name.view() +
                             "`: it is a directory");
      if (!FLAG_LINT.is_enabled()) {
        utils::quit(126, utils::farewell_policy::Goodbye);
      }

      chunk.should_analyze = false;

      return;
    }

    LOG(Info, "reading the script file '%s'", file_name.c_str());

    Maybe<String> contents =
        next_file_index == 1 && prefetched_script_contents.has_value()
            ? steal(prefetched_script_contents)
            : script_path.read_entire_file();

    if (!contents) {
      let const is_command_like =
          !FLAG_LINT.is_enabled() &&
          !file_name.view().find_character('/').has_value();
      let const hint =
          is_command_like
              ? StringView{"Pass -c to run this as a command string"}
              : StringView{};

      let const message = "Could not open '" + file_name.view() +
                          "': " + os::last_system_error_message();

      if (hint.is_empty()) {
        show_operand_error(&operand_location, cli_invocation.view(), context,
                           message.view());
      } else {
        show_message(
            ErrorWithLocationAndDetails{operand_location, message, hint}
                .to_string(cli_invocation.view(), &context));
      }

      if (!FLAG_LINT.is_enabled()) {
        utils::quit(127, utils::farewell_policy::Goodbye);
      }

      chunk.should_analyze = false;

      return;
    }

    /* at this point: file_name is not a directory, and contents holds the
       bytes of the script file. */
    chunk.contents = steal(*contents);
    chunk.filename = file_name.view();
    context.source_store().set_script_run(true);
    chunk.root_frame_call_site = operand_location;
    mimic_script_shell(context, chunk);
  }

  fn
  mimic_script_shell(EvalContext &context, const script_chunk &chunk) const throws -> void
  {
    if (!context.runtime_state().is_mimicry_enabled() ||
        identity.was_mood_named_on_command_line ||
        context.runtime_control_store().was_mood_set_explicitly())
    {
      return;
    }

    /* at this point: mimicry is enabled, and no mood is given on the command
       line or set explicitly. */
    let const detected_mood =
        detect_mimic_shell_from_source(chunk.contents.view());

    LOG(Info, "the script operand '%s' %s a shell to mimic",
        String{heap_allocator(), chunk.filename.value_or(StringView{})}.c_str(),
        detected_mood.has_value() ? "selects" : "does not select");
    context.select_mood(detected_mood.value_or(identity.session_mood));

    if (FLAG_LINT.is_enabled()) {
      context.runtime_state().set_warning_level(
          warning_level_for_mood(context.runtime_state().get_mood()));
    }
  }
};

static fn
enter_line_editor(EvalContext &context) throws -> void
{
  toiletline::set_prompt_mouse(
      context.runtime_state().option_is_enabled(shell_option_id::MouseIsActive));
  toiletline::set_extended_keys(
      context.runtime_state().option_is_enabled(shell_option_id::ExtendedKeys));
  toiletline::enter_raw_mode();
}

static fn
start_line_editor(EvalContext &context) throws -> void
{
  if (toiletline::is_active()) return;

  LOG(Info, "initializing the line editor");
  toiletline::initialize();
  toiletline::set_history_enabled(false);
  toiletline::enable_job_notifications(context);
  toiletline::set_colors_enabled(colors::stdout_wants_color());
  if (let const welcome = context.get_variable_value("KOSH_WELCOME");
      welcome.has_value() && toiletline::get_display_width(welcome->view()) > 0)
  {
    show_message(welcome->view());
  }

  toiletline::exit_raw_mode();
}

static fn
emit_prompt_line_break() throws -> void
{
  let const dimensions = os::get_terminal_dimensions();

  if (!dimensions.has_value() || dimensions->columns == 0) {
    return;
  }

  let const cursor_column = os::get_terminal_cursor_column();

  if (cursor_column.has_value() && *cursor_column == 0) {
    LOG(Debug, "the cursor is at the start of a line, no marker is needed");

    return;
  }

  /* at this point: the terminal has at least one column, and the cursor is not
     at column 0 when cursor_column has a value. */
  String eol_marker{heap_allocator()};

  eol_marker.reserve(dimensions->columns + 12);
  if (colors::stdout_wants_color()) {
    eol_marker += colors::color_to_sv(colors::color::Inverse);
    eol_marker += "\\n";
    eol_marker += colors::color_to_sv(colors::color::Reset);
  } else {
    eol_marker += "\\n";
  }

  constexpr u32 EOL_GLYPH_COLUMN_COUNT = 2;

  if (cursor_column.has_value()) {
    LOG(Debug, "the cursor is at column %u, the marker ends the line",
        *cursor_column);
    eol_marker += "\r\n";
  } else {
    for (u32 column = EOL_GLYPH_COLUMN_COUNT; column < dimensions->columns;
         column++)
      eol_marker.push(' ');

    eol_marker.push('\r');
  }

  print(eol_marker);
  flush();
}

static fn
configure_line_editor(EvalContext &context) throws -> void
{
  let const is_tab_completion_enabled =
      context.runtime_state().option_is_enabled(shell_option_id::TabCompletion);

  if (is_tab_completion_enabled && !toiletline::is_completion_enabled()) {
    toiletline::enable_completion(context);
  } else if (!is_tab_completion_enabled) {
    if (toiletline::is_completion_enabled()) {
      toiletline::disable_shell_completion();
    }
    toiletline::enable_editor_commands(context);
  }

  let const should_highlight =
      is_tab_completion_enabled && context.runtime_state().option_is_enabled(
                                       shell_option_id::SyntaxHighlighting);

  toiletline::set_highlight_enabled(should_highlight);
  toiletline::set_ghost_enabled(should_highlight);
  toiletline::set_edit_mode(
      context.runtime_state().option_is_enabled(shell_option_id::Vi)
          ? toiletline::edit_mode::Vi
          : toiletline::edit_mode::Emacs);
  toiletline::set_tab_selector(context.runtime_state().get_tab_selector());

  let const &state = context.runtime_state();
  let const  should_space_after_completion =
      state.option_is_enabled(shell_option_id::SpaceAfterCompletion);
  let const should_space_after_directory =
      state.option_is_enabled(shell_option_id::SpaceAfterDirectoryCompletion);

  toiletline::set_space_after_completion(!should_space_after_completion ? 0
                                         : should_space_after_directory ? 1
                                                                        : 2);
  toiletline::set_history_prefix_search(
      context.runtime_state().option_is_enabled(
          shell_option_id::HistoryPrefixSearch));
  toiletline::set_hint_row(context.runtime_state().option_is_enabled(
                               shell_option_id::InteractiveHints),
                           context.runtime_state().option_is_enabled(
                               shell_option_id::InteractiveDiagnostics));
  toiletline::set_auto_pair(
      context.runtime_state().option_is_enabled(shell_option_id::AutoPair));
  toiletline::set_history_limit(
      context.variable_store().history_limit("KOSH_HISTORY_SIZE", 4096));
  toiletline::set_wrap_width(context.runtime_state().get_wrap_width());
}

struct InteractiveSession
{
  bool                    did_seed_path_map = false;
  bool                    did_prompt        = false;
  usize                   ignored_eof_count = 0;
  history_expansion_state expansion_state{};

  fn
  read_line(EvalContext       &context,
            BumpArena         &ast_arena,
            const CommandLine &line,
            i32                exit_code,
            script_chunk      &chunk) throws -> void
  {
    start_line_editor(context);

    context.notify_done_jobs();

    toiletline::set_idle_title();

    run_prompt_command(context, ast_arena);

    prepare_completion(context, line);
    if (did_prompt) toiletline::emit_command_end_mark(context, exit_code);
    did_prompt = true;
    emit_prompt_line_break();
    toiletline::emit_prompt_start_marks(context);

    String prompt = toiletline::build_prompt(context);

    toiletline::append_prompt_end_mark(context, prompt);

    let const right_prompt = toiletline::build_right_prompt(context);
    let const transient_right_prompt =
        toiletline::build_transient_right_prompt(context);
    let transient_prompt = toiletline::build_transient_prompt(context);

    if (transient_prompt.has_value()) {
      toiletline::append_prompt_end_mark(context, *transient_prompt);
    }

    enter_line_editor(context);
    configure_line_editor(context);
    read_accepted_line(context, line, prompt, right_prompt, transient_prompt,
                       transient_right_prompt, exit_code, chunk);

    LOG(Info, "accepted an interactive line of %zu bytes",
        chunk.contents.count());
    toiletline::exit_raw_mode();
  }

  fn
  prepare_completion(EvalContext       &context,
                     const CommandLine &line) throws -> void
  {
    let const &state = context.runtime_state();
    let const  is_tab_completion_enabled =
        state.option_is_enabled(shell_option_id::TabCompletion);

    if (did_seed_path_map) {
      context.program_resolver().revalidate_for_prompt();
    } else if (!line.is_rescue_mode && is_tab_completion_enabled &&
               state.option_is_enabled(shell_option_id::SyntaxHighlighting))
    {
      context.program_resolver().initialize_path_map();
      did_seed_path_map = true;
    }

    if (!line.is_rescue_mode && is_tab_completion_enabled) {
      try {
        utils::warm_directory_index(Path::current_directory());
      } catch (const Error &) {}
    }
  }

  fn
  read_accepted_line(EvalContext         &context,
                     const CommandLine   &line,
                     const String        &prompt,
                     const String        &right_prompt,
                     const Maybe<String> &transient_prompt,
                     const Maybe<String> &transient_right_prompt,
                     i32                  exit_code,
                     script_chunk        &chunk) throws -> void
  {
    loop {
      let[code, input, accepted_history_event_number] =
          toiletline::get_input(prompt, right_prompt, transient_prompt,
                                transient_right_prompt, &context);

      switch (code) {
      case TL_PRESSED_TAB: toiletline::set_input(input); continue;
      case TL_PRESSED_EOF:
        if (input.is_empty()) {
          i64 ignored_eof_limit_count = 0;

          if (let const value = context.get_variable_value("IGNOREEOF");
              value.has_value())
          {
            let const parsed = utils::parse_decimal_i64(value->view());

            ignored_eof_limit_count =
                !parsed.is_error() && parsed.value() >= 0 ? parsed.value() : 10;
          }

          if (ignored_eof_count < static_cast<usize>(ignored_eof_limit_count)) {
            ignored_eof_count++;
            toiletline::emit_newlines(input);
            show_message("Use \"exit\" to leave the shell.");
            continue;
          }

          print("^D");
          flush();
          toiletline::emit_newlines(input);
          utils::quit(exit_code, utils::farewell_policy::Goodbye);
        } else {
          toiletline::set_input(input);
          continue;
        }

        break;

      case TL_PRESSED_QUIT:
      case TL_PRESSED_WRITE_QUIT:
        toiletline::emit_newlines(input);
        utils::quit(exit_code, utils::farewell_policy::Goodbye);
        break;

      case TL_PRESSED_INTERRUPT:
        print("^C");
        flush();
        break;

      default:;
      }

      if (code != TL_PRESSED_EOF) ignored_eof_count = 0;

      toiletline::emit_newlines(input);

      if (code == TL_PRESSED_ENTER && !input.is_empty()) {
        chunk.contents             = steal(input);
        chunk.history_event_number = accepted_history_event_number;
        break;
      }

      prepare_completion(context, line);
    }
  }

  fn
  prepare_history(EvalContext &context, script_chunk &chunk) throws
      -> bool
  {
    bool should_execute = true;

    if (context.runtime_state().option_is_enabled(
            shell_option_id::Histexpand) &&
        !chunk.contents.is_empty())
    {
      try {
        let expanded = expand_interactive_history(chunk.contents.view(),
                                                  chunk.history_event_number,
                                                  expansion_state, context);

        if (expanded.has_value()) {
          show_message(expanded->command.view());
          chunk.contents = steal(expanded->command);
          should_execute = expanded->should_execute;
        }
      } catch (const Error &error) {
        show_message(error.to_string(chunk.contents.view()));

        return false;
      }
    }

    if (context.runtime_state().option_is_enabled(shell_option_id::History) &&
        !chunk.contents.is_empty())
    {
      chunk.history_event_number =
          toiletline::append_history_event(chunk.contents.view());
    }

    return should_execute;
  }
};

struct LintRun
{
  StringView                 invocation{};
  bool                       did_input_fail = false;
  analysis_diagnostic_totals totals{};

  fn
  analyze(const script_chunk &chunk,
          EvalContext        &context,
          BumpArena          &ast_arena) throws -> i32
  {
    let const operand_location = chunk.root_frame_call_site.has_value()
                                     ? &*chunk.root_frame_call_site
                                     : nullptr;

    return run_lint_document_contents(
        chunk.contents, context, ast_arena, chunk.filename, &totals, nullptr,
        nullptr, true, chunk.command_string_name, operand_location, invocation);
  }

  fn
  record(i32 exit_code, bool should_quit) wontthrow -> i32
  {
    did_input_fail = did_input_fail || exit_code != EXIT_SUCCESS;

    return should_quit && did_input_fail ? EXIT_FAILURE : exit_code;
  }

  fn
  print_summary(EvalContext &context) throws -> void
  {
    if (context.runtime_state().memory_stats_enabled()) {
      utils::print_memory_report();
      context.runtime_state().set_memory_stats_enabled(false);
    }

    print_analysis_diagnostic_summary(totals);
  }
};

static fn
run_chunk(script_chunk        &chunk,
          EvalContext         &context,
          BumpArena           &ast_arena,
          LintRun             &lint,
          root_evaluation_mode evaluation_mode) throws -> i32
{
  if (!chunk.should_analyze) return EXIT_FAILURE;

  if (FLAG_LINT.is_enabled()) return lint.analyze(chunk, context, ast_arena);
  /* at this point: chunk.should_analyze is true, lint is off, and
     chunk.contents has its CRLF line endings normalized. */

  let run_options = script_run_options{};

  run_options.should_analyze = !chunk.is_fresh_evaluator_command;
  run_options.should_use_command_string_status =
      chunk.should_use_command_string_status;
  run_options.is_whole_line =
      chunk.command_string_name.has_value() || chunk.is_fresh_evaluator_command;
  run_options.out_was_rejected = &chunk.was_rejected;
  run_options.start_position   = chunk.start_position;
  if (chunk.command_string_name.has_value() || chunk.start_position != 0)
    run_options.should_require_shebang = false;

  return run_script_contents(chunk.contents, context, ast_arena,
                             chunk.command_string_name.has_value()
                                 ? chunk.command_string_name
                                 : chunk.filename,
                             nullptr, nullptr, chunk.history_event_number, {},
                             run_options, evaluation_mode);
}

static fn
allow_terminal_exec_on_final_chunk(EvalContext &context,
                                   bool         should_quit) wontthrow -> void
{
  let const should_print_post_run_trailer =
      context.runtime_state().show_exit_code() ||
      context.runtime_state().stats_enabled();

  context.execution_store().is_terminal_exec_allowed() =
      should_quit && !context.execution_store().shell_is_interactive() &&
      !context.has_exit_trap() && !should_print_post_run_trailer;
}

static fn
should_exit_after_chunk(EvalContext        &context,
                        const ScriptCursor &cursor,
                        const script_chunk &chunk,
                        i32                 exit_code) wontthrow -> bool
{
  return cursor.should_quit ||
         (chunk.was_rejected && chunk.command_string_name.has_value()) ||
         (chunk.was_rejected && exit_code == SYNTAX_ERROR_STATUS &&
          cursor.is_reading_script_singly()) ||
         context.runtime_state().option_is_enabled(shell_option_id::Onecmd) ||
         os::is_child_process();
}

wontreturn static fn
exit_after_final_chunk(EvalContext &context,
                       i32          exit_code,
                       LintRun     &lint) throws -> void
{
#if !defined NDEBUG
  if (FLAG_DEBUG_COMPLETE_AT.is_set() && !os::is_child_process()) {
    exit_code =
        run_debug_completion_driver(FLAG_DEBUG_COMPLETE_AT.value(), context);
  }

  if (FLAG_DEBUG_HIGHLIGHT_AT.is_set() && !os::is_child_process()) {
    exit_code =
        run_debug_highlight_driver(FLAG_DEBUG_HIGHLIGHT_AT.value(), context);
  }

  if (FLAG_DEBUG_GHOST_AT.is_set() && !os::is_child_process()) {
    exit_code = run_debug_ghost_driver(FLAG_DEBUG_GHOST_AT.value(), context);
  }

  if (FLAG_DEBUG_BRACKETS_AT.is_set() && !os::is_child_process()) {
    exit_code =
        run_debug_bracket_driver(FLAG_DEBUG_BRACKETS_AT.value(), context);
  }

  if (FLAG_DEBUG_HINT_AT.is_set() && !os::is_child_process()) {
    exit_code = run_debug_hint_driver(FLAG_DEBUG_HINT_AT.value(), context);
  }

  if (FLAG_DEBUG_HIGHLIGHT_RESTARTS_AT.is_set() && !os::is_child_process()) {
    exit_code = run_debug_highlight_restart_driver(
        FLAG_DEBUG_HIGHLIGHT_RESTARTS_AT.value(), context);
  }
#endif
  LOG(Info, "exiting after the final chunk with code %d", exit_code);
  if (!os::is_child_process()) context.run_exit_trap(exit_code);
  if (FLAG_LINT.is_enabled()) lint.print_summary(context);
  utils::quit(exit_code, FLAG_ERROR_EXIT.is_enabled()
                             ? utils::farewell_policy::Goodbye
                             : utils::farewell_policy::Silent);
}

} /* namespace koshka */

fn
kosh_main(int argc, char **argv) -> int
{
  koshka::os::initialize_platform_runtime();
  koshka::os::register_platform_flags(FLAG_LIST);

  if (argc > 0) {
    koshka::StringView invocation =
        koshka::Path::invocation_filename(koshka::StringView{argv[0]}, true);
    let invocation_name = koshka::String{koshka::heap_allocator(), invocation};
    let const invocation_info =
        koshka::os::normalize_program_name(invocation_name);

    invocation =
        invocation_name.substring_of_length(0, invocation_info.stem_length);

    let const is_koshkit_invocation = invocation == "koshkit";
    int       first_operand_index   = 1;

    if (is_koshkit_invocation && argc > 1) {
      invocation          = koshka::StringView{argv[1]};
      first_operand_index = 2;
    }

    let const chosen_utility = koshka::koshkit::find_util(invocation);

    if (is_koshkit_invocation && !chosen_utility.has_value()) {
      invocation          = koshka::StringView{"koshkit"};
      first_operand_index = 1;
    }

    if (chosen_utility.has_value() || is_koshkit_invocation) {
      if (koshka::os::is_running_secure() &&
          !koshka::os::drop_elevated_identity())
      {
        koshka::show_message(
            koshka::Error{"Unable to drop elevated ids: " +
                          koshka::os::last_system_error_message()}
                .to_string());

        return 1;
      }

      LOG(Info, "acting as the koshkit utility '%.*s' from argv[0]",
          static_cast<int>(invocation.length), invocation.data);
      koshka::os::set_default_signal_handlers(
          koshka::os::signal_profile::NonInteractive);

      let ast_arena      = koshka::BumpArena{};
      let function_arena = koshka::BumpArena{};

      let context = koshka::EvalContext{
          koshka::startup_options{},
          koshka::String{koshka::heap_allocator(), invocation}
      };

      context.arena_store().set_parse_arena(&ast_arena);
      context.arena_store().set_function_arena(&function_arena);

      koshka::ArrayList<koshka::String> operands{koshka::heap_allocator()};

      operands.reserve(static_cast<usize>(argc - first_operand_index));

      for (int i = first_operand_index; i < argc; i++)
        operands.push_managed(koshka::StringView{argv[i]});

      return static_cast<int>(koshka::koshkit::run_as_multicall(
          invocation, chosen_utility, steal(operands), context));
    }
  }

  let line = koshka::CommandLine{argc, argv};

  if (koshka::Maybe<int> usage_status = koshka::parse_command_line(line);
      usage_status.has_value())
  {
    return *usage_status;
  }

  let invocation_options =
      koshka::ArrayList<koshka::invocation_option>{koshka::heap_allocator()};

  if (koshka::Maybe<int> usage_status =
          koshka::resolve_invocation_options(invocation_options);
      usage_status.has_value())
  {
    return *usage_status;
  }

  let      &file_names = line.operands;
  let const parse_argc = line.get_parse_argc();
  let const parse_argv = line.get_parse_argv();

  let const has_elevated_identity = koshka::os::is_running_secure();

  if (has_elevated_identity && !koshka::os::drop_elevated_identity()) {
    koshka::show_message(koshka::Error{"Unable to drop elevated ids: " +
                                       koshka::os::last_system_error_message()}
                             .to_string());

    return 1;
  }

  if (FLAG_DUMB.is_enabled()) {
    FLAG_NO_COMPLETION.enable();
    FLAG_SUPPRESS_DIAGNOSTICS.enable();
    koshka::os::set_environment_variable("NO_COLOR", "1");
  }

  if (FLAG_CLEAN.is_enabled()) {
    koshka::os::set_environment_variable("PATH", "/usr/bin:/bin");
  }

#if !defined NDEBUG
  if (FLAG_LOG.is_set()) {
    struct log_level_name
    {
      const char       *name;
      koshka::verbosity level;
    };

    static const log_level_name LOG_LEVEL_NAMES[] = {
        {"info",  koshka::verbosity::Info },
        {"debug", koshka::verbosity::Debug},
        {"all",   koshka::verbosity::All  },
    };
    let is_known_level = false;

    for (let const &entry : LOG_LEVEL_NAMES)
      if (FLAG_LOG.value() == entry.name) {
        koshka::LOGGER_VERBOSITY = entry.level;
        is_known_level           = true;
        break;
      }

    if (!is_known_level) {
      koshka::show_message(koshka::ErrorWithDetails{
          "Unknown debug logging level '" +
              koshka::StringView{FLAG_LOG.value()} + "'",
          "Pass `info`, `debug`, or `all` to `-X`"}
                               .to_string());

      return 2;
    }
  }

  if (FLAG_DEBUG_OUTPUT_FILE.is_set() &&
      !FLAG_DEBUG_OUTPUT_FILE.value().is_empty())
  {
    let const log_file_name = koshka::String{koshka::heap_allocator(),
                                             FLAG_DEBUG_OUTPUT_FILE.value()};

    if (FILE *log_file = fopen(log_file_name.c_str(), "a"); log_file != nullptr)
    {
      koshka::LOGGER_OUTPUT = log_file;
    }
  }
#endif

  let program_path = koshka::String{koshka::heap_allocator()};

  if (file_names.count() > 0) {
    program_path = steal(file_names[0]);
    file_names.remove(0);
  } else {
    program_path = koshka::String{program_path.allocator(), "<unknown>"};
  }

  try {
    if (koshka::Maybe<int> code =
            koshka::print_help_or_version_status(program_path))
      return *code;
  } catch (const koshka::Error &error) {
    koshka::show_message(error.to_string());

    return 1;
  }

  let identity = koshka::make_invocation_identity(steal(program_path));

  let init_moods =
      koshka::ArrayList<koshka::mimic_mood>{koshka::heap_allocator()};
  if (koshka::Maybe<int> usage_status =
          koshka::validate_invocation(line, file_names, init_moods);
      usage_status.has_value())
  {
    return *usage_status;
  }
  /* at this point: line and file_names passed validate_invocation(), and
     any elevated identity has been dropped. */

  let const is_language_server = FLAG_LANGUAGE_SERVER.is_enabled();

  LOG(Info, "privileged mode is %s",
      FLAG_PRIVILEGED.is_enabled() || has_elevated_identity ? "on" : "off");

  let inherited = koshka::take_inherited_shell();

  if (inherited.has_invalid_state) return 1;

  let configuration = koshka::read_startup_configuration(
      line, inherited, identity, has_elevated_identity);

  koshka::apply_configured_mood(identity, configuration);

  let const input = koshka::resolve_input_plan(line, file_names);

  koshka::apply_configured_init_moods(init_moods, configuration,
                                      input.is_interactive ||
                                          identity.is_login_shell);

  let prefetched_script_contents =
      koshka::prefetch_script_shebang(identity, input, file_names);
  let operands = koshka::take_script_operands(steal(identity.program_path),
                                              file_names, input);

  let context = koshka::EvalContext{koshka::make_startup_options(input),
                                    steal(operands.shell_name),
                                    steal(operands.positional_params)};

  koshka::utils::set_quit_context(&context);

  let cli_invocation = koshka::String{koshka::heap_allocator()};

  if (input.should_execute_commands || input.should_read_files ||
      FLAG_FORMAT.is_enabled())
  {
    cli_invocation = koshka::join_command_line(parse_argc, parse_argv);
  }

  koshka::apply_session_config(context,
                               koshka::read_session_config(identity, input));
  if (FLAG_INIT_MOODS.count() != 0) {
    context.startup_store().set_init_moods(
        koshka::describe_init_moods(init_moods).view());
  }

  koshka::seed_session_variables(context, identity, init_moods, inherited,
                                 input);

  let shopt_listing = koshka::String{koshka::heap_allocator()};

  if (koshka::Maybe<int> option_status = koshka::apply_startup_configuration(
          context, configuration, invocation_options, shopt_listing);
      option_status.has_value())
  {
    return *option_status;
  }

  koshka::os::set_default_signal_handlers(
      input.is_interactive ? koshka::os::signal_profile::Interactive
                           : koshka::os::signal_profile::NonInteractive);
  LOG(Info, "installed the default signal handlers");

  let ast_arena = koshka::BumpArena{};

  let function_arena = koshka::BumpArena{};

  context.arena_store().set_parse_arena(&ast_arena);
  context.arena_store().set_function_arena(&function_arena);

  if (is_language_server)
    return koshka::language_server::run(context, ast_arena);

  if (FLAG_LINT.is_enabled() && FLAG_APPLY.is_enabled()) {
    return koshka::run_lint_apply_operation(
        file_names,
        koshka::collect_operand_locations(parse_argc, parse_argv, file_names),
        cli_invocation.view(), FLAG_FORMAT.is_enabled(), context, ast_arena);
  }

  if (FLAG_FORMAT.is_enabled()) {
    try {
      return koshka::run_format_operation(
          file_names,
          koshka::collect_operand_locations(parse_argc, parse_argv, file_names),
          cli_invocation.view(), FLAG_APPLY.is_enabled(),
          FLAG_LINT.is_enabled(), ast_arena, context, identity.session_mood);
    } catch (const koshka::Error &error) {
      koshka::show_message(error.to_string());

      return 1;
    }
  }

  if (!FLAG_LINT.is_enabled()) {
    koshka::print_requested_option_listings(context, shopt_listing);
  }

  koshka::run_startup(context, init_moods, identity, line, inherited,
                      has_elevated_identity, input.is_interactive,
                      input.should_use_line_editor);
  if (koshka::Maybe<int> startup_status = koshka::finish_startup(
          context, identity, inherited, input.is_interactive);
      startup_status.has_value())
  {
    return *startup_status;
  }

  /* at this point: startup finished without a status, context holds the parse
     and function arenas, and the signal handlers match input.is_interactive. */
  let cursor    = koshka::ScriptCursor{line,
                                    file_names,
                                    input,
                                    identity,
                                    cli_invocation,
                                    prefetched_script_contents,
                                    FLAG_ONE_COMMAND.is_enabled() &&
                                        !FLAG_LINT.is_enabled()};
  let session   = koshka::InteractiveSession{};
  let lint      = koshka::LintRun{cli_invocation.view()};
  i32 exit_code = EXIT_SUCCESS;

  loop {
    ASSERT(!koshka::os::can_fork_evaluator() ||
           !koshka::os::is_child_process());

    koshka::os::reap_unowned_children();

    if (koshka::os::TERMINATION_SIGNAL != 0) {
      LOG(Info, "pid 1 received signal %d, so the shell exits",
          static_cast<int>(koshka::os::TERMINATION_SIGNAL));
      koshka::os::INTERRUPT_REQUESTED = 0;
      koshka::exit_after_final_chunk(
          context, 128 + koshka::os::TERMINATION_SIGNAL, lint);
    }

    let  chunk               = koshka::script_chunk{};
    bool did_register_origin = false;

    defer {
      if (did_register_origin) context.unregister_embedded_source();
    };

    try {
      if (input.should_read_commands_singly) {
        cursor.read_single_command(context, ast_arena, chunk);
      } else if (input.should_read_stdin) {
        cursor.read_standard_input(chunk);
      } else if (input.should_execute_commands && cursor.has_next_command()) {
        cursor.read_next_command(context, chunk, inherited.state.has_value());
        chunk.is_fresh_evaluator_command = inherited.state.has_value();
        chunk.should_use_command_string_status =
            !inherited.state.has_value() ||
            inherited.should_use_command_string_status;
        did_register_origin = context.register_inherited_source_origin(
            inherited.source_origin.view(), chunk.contents,
            inherited.source_windows, chunk.command_string_name);
        inherited.source_origin.clear();
      } else if (input.should_read_files) {
        cursor.read_next_file(context, chunk);
      } else if (input.should_use_line_editor) {
        session.read_line(context, ast_arena, line, exit_code, chunk);
      } else {
        unreachable("the input loop has no configured input source");
      }
    } catch (const koshka::InterruptErrorWithLocation &e) {
      if (input.should_use_line_editor) {
        LOG(Info, "an interrupt arrived while reading input, so the prompt "
                  "starts again");
        koshka::os::INTERRUPT_REQUESTED = 0;
        continue;
      }

      if (koshka::os::TERMINATION_SIGNAL == 0)
        koshka::show_message(static_cast<const koshka::Error &>(e).to_string());
      koshka::utils::quit(130);
    } catch (const koshka::Error &e) {
      if (koshka::os::TERMINATION_SIGNAL == 0)
        koshka::show_message(e.to_string());
      koshka::utils::quit(EXIT_FAILURE);
    } catch (const std::exception &e) {
      koshka::show_message(koshka::ErrorWithDetails{
          "Uncaught exception while getting the input, so the shell exits",
          "The exception context is '" + koshka::StringView{e.what()} + "'"}
                               .to_string());
      koshka::utils::quit(EXIT_FAILURE);
    } catch (...) {
      koshka::show_message(koshka::ErrorWithDetails{
          "Unexpected system explosion while getting the input, so the "
          "shell exits",
          "The last system message is '" +
              koshka::os::last_system_error_message() + "'"}
                               .to_string());
      koshka::utils::quit(EXIT_FAILURE);
    }

    if (input.should_read_commands_singly) {
      if (chunk.contents.is_empty()) {
        cursor.announce_end_of_input();
        koshka::exit_after_final_chunk(context, exit_code, lint);
      }

      toiletline::set_history_limit(
          context.variable_store().history_limit("KOSH_HISTORY_SIZE", 4096));
      if (!session.prepare_history(context, chunk)) continue;
      cursor.place_in_script(chunk);
      koshka::print_error(toiletline::render_ps0(context));
    }

    if (input.should_use_line_editor &&
        !session.prepare_history(context, chunk))
    {
      continue;
    }

    koshka::os::INTERRUPT_REQUESTED = 0;

    koshka::allow_terminal_exec_on_final_chunk(context, cursor.should_quit);

    if (input.should_use_line_editor && !chunk.contents.is_empty()) {
      koshka::String ps0 = toiletline::render_ps0(context);

      if (!ps0.is_empty()) {
        koshka::print(ps0);
        koshka::flush();
      }

      toiletline::emit_command_start_marks(context, chunk.contents.view());
    }

    let const has_multiple_root_sources =
        input.should_execute_commands
            ? FLAG_COMMAND.count() > 1
            : FLAG_LINT.is_enabled() && file_names.count() > 1;
    let const should_push_root_frame =
        chunk.root_frame_call_site.has_value() && has_multiple_root_sources &&
        !inherited.should_suppress_root_source_trace;

    {
      if (should_push_root_frame) {
        let const root_source_name = chunk.command_string_name.has_value()
                                         ? *chunk.command_string_name
                                         : chunk.filename.value_or({});

        context.push_root_source_frame(
            &cli_invocation, *chunk.root_frame_call_site, root_source_name,
            koshka::source_frame_kind::CLIRoot);
      }

      defer {
        if (should_push_root_frame) context.pop_root_source_frame();
      };

      if (!input.should_read_commands_singly)
        chunk.contents.normalize_crlf_line_endings();

      exit_code = koshka::run_chunk(chunk, context, ast_arena, lint,
                                    inherited.take_evaluation_mode());
    }

    if (input.should_use_line_editor && koshka::os::INTERRUPT_REQUESTED) {
      LOG(Debug, "clearing the interrupt that ended the command with status %d",
          exit_code);
      koshka::os::INTERRUPT_REQUESTED = 0;
    }

    if (FLAG_LINT.is_enabled())
      exit_code = lint.record(exit_code, cursor.should_quit);

    if (koshka::should_exit_after_chunk(context, cursor, chunk, exit_code)) {
      cursor.announce_end_of_input();
      koshka::exit_after_final_chunk(context, exit_code, lint);
    }
  }

  unreachable("the main command loop terminated without exiting");
}
