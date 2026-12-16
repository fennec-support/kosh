/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the make utility. It parses makefiles, expands variables
 * and functions, resolves explicit and inferred rules, tracks prerequisites,
 * and schedules recipes.
 */

#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../Lexer.hpp"
#include "../base/Path.hpp"
#include "../base/StaticStringMap.hpp"
#include "../platform/Platform.hpp"
#include "../util/Utils.hpp"

KOSHKIT_UTIL_DECL(
    "[-BeiknpqrSst] [-j[jobs]] [-C directory] [-f makefile]... "
    "[macro=value ...] "
    "[target ...]",
    "The make utility can run the recipe of each requested target.");

FLAG(MAKE_FILE,
     ManyStrings,
     'f',
     "file",
     "Read the specified file instead of Makefile.");
FLAG(MAKE_DIR,
     String,
     'C',
     "directory",
     "Change to this directory before reading the Makefile.");
FLAG(MAKE_ALWAYS_MAKE,
     Bool,
     'B',
     "always-make",
     "Rebuild every target unconditionally.");
FLAG(MAKE_KEEP_GOING,
     Bool,
     'k',
     "keep-going",
     "Keep going after a target fails.");
FLAG(MAKE_ENVIRONMENT_OVERRIDES,
     Bool,
     'e',
     "environment-overrides",
     "Let environment variables override makefile assignments.");
FLAG(MAKE_IGNORE_ERRORS,
     Bool,
     'i',
     "ignore-errors",
     "Treat recipe errors as successful results.");
FLAG(MAKE_STOP,
     Bool,
     'S',
     "stop",
     "Stop after an error, cancelling keep-going mode.");
FLAG(MAKE_DRY_RUN,
     Bool,
     'n',
     "just-print",
     "Print recipes without running them.");
FLAG(MAKE_PRINT_DATABASE,
     Bool,
     'p',
     "print-data-base",
     "Print macro definitions and target descriptions.");
FLAG(MAKE_QUESTION,
     Bool,
     'q',
     "question",
     "Return whether any target is out of date without running recipes.");
FLAG(MAKE_NO_BUILTINS,
     Bool,
     'r',
     "no-builtin-rules",
     "Disable built-in inference rules.");
FLAG(MAKE_SILENT, Bool, 's', "silent", "Do not print recipes before running.");
FLAG(MAKE_TOUCH,
     Bool,
     't',
     "touch",
     "Update targets without running their recipes.");

static pure fn
is_make_job_count(koshka::StringView value) wontthrow -> bool
{
  return !value.is_empty() && value.is_all_decimal_digits();
}

FLAG_OPTIONAL(
    MAKE_JOBS,
    'j',
    "jobs",
    "Accept an optional job count and propagate it through MAKEFLAGS.",
    is_make_job_count);

REGISTER_KOSHKIT_UTIL_FLAGS(Make,
                            {.should_allow_options_after_operands = true});

namespace koshka::koshkit {

namespace {

constexpr static_string_entry<const char *>
    LOWEST_PRECEDENCE_BUILTIN_VARIABLE_ENTRIES[] = {
        {SSK("MAKE"),         "koshkit make"},
        {SSK("AR"),           "ar"          },
        {SSK("ARFLAGS"),      "-rv"         },
        {SSK("YACC"),         "yacc"        },
        {SSK("YFLAGS"),       ""            },
        {SSK("LEX"),          "lex"         },
        {SSK("LFLAGS"),       ""            },
        {SSK("LDFLAGS"),      ""            },
        {SSK("CC"),           "c99"         },
        {SSK("CFLAGS"),       "-O 1"        },
        {SSK("FC"),           "fort77"      },
        {SSK("FFLAGS"),       "-O 1"        },
        {SSK("GET"),          "get"         },
        {SSK("GFLAGS"),       ""            },
        {SSK("SCCSFLAGS"),    ""            },
        {SSK("SCCSGETFLAGS"), "-s"          },
        {SSK("CXX"),          "c++"         },
        {SSK("CPP"),          "c99 -E"      },
        {SSK("RM"),           "rm -f"       },
};
constexpr StaticStringMap BUILTIN_VARIABLES{
    LOWEST_PRECEDENCE_BUILTIN_VARIABLE_ENTRIES};

enum class make_function_kind : u8
{
  Abspath,
  Addprefix,
  Addsuffix,
  And,
  Basename,
  Call,
  Dir,
  Error,
  Eval,
  Filter,
  FilterOut,
  Findstring,
  Firstword,
  Flavor,
  Foreach,
  If,
  Join,
  Lastword,
  Notdir,
  Or,
  Origin,
  Patsubst,
  Realpath,
  Shell,
  Sort,
  Strip,
  Subst,
  Suffix,
  Value,
  Warning,
  Wildcard,
  Word,
  Wordlist,
  Words,
};

struct make_function_spec
{
  make_function_kind kind;
  u8                 minimum_argument_count;
  u8                 maximum_argument_count;
};

constexpr static_string_entry<make_function_spec> MAKE_FUNCTION_ENTRIES[] = {
    {SSK("abspath"),    {make_function_kind::Abspath, 0, 1}     },
    {SSK("addprefix"),  {make_function_kind::Addprefix, 2, 2}   },
    {SSK("addsuffix"),  {make_function_kind::Addsuffix, 2, 2}   },
    {SSK("and"),        {make_function_kind::And, 0, UINT8_MAX} },
    {SSK("basename"),   {make_function_kind::Basename, 0, 1}    },
    {SSK("call"),       {make_function_kind::Call, 1, UINT8_MAX}},
    {SSK("dir"),        {make_function_kind::Dir, 0, 1}         },
    {SSK("error"),      {make_function_kind::Error, 0, 1}       },
    {SSK("eval"),       {make_function_kind::Eval, 0, 1}        },
    {SSK("filter"),     {make_function_kind::Filter, 2, 2}      },
    {SSK("filter-out"), {make_function_kind::FilterOut, 2, 2}   },
    {SSK("findstring"), {make_function_kind::Findstring, 2, 2}  },
    {SSK("firstword"),  {make_function_kind::Firstword, 0, 1}   },
    {SSK("flavor"),     {make_function_kind::Flavor, 0, 1}      },
    {SSK("foreach"),    {make_function_kind::Foreach, 3, 3}     },
    {SSK("if"),         {make_function_kind::If, 2, 3}          },
    {SSK("join"),       {make_function_kind::Join, 2, 2}        },
    {SSK("lastword"),   {make_function_kind::Lastword, 0, 1}    },
    {SSK("notdir"),     {make_function_kind::Notdir, 0, 1}      },
    {SSK("or"),         {make_function_kind::Or, 0, UINT8_MAX}  },
    {SSK("origin"),     {make_function_kind::Origin, 0, 1}      },
    {SSK("patsubst"),   {make_function_kind::Patsubst, 3, 3}    },
    {SSK("realpath"),   {make_function_kind::Realpath, 0, 1}    },
    {SSK("shell"),      {make_function_kind::Shell, 0, 1}       },
    {SSK("sort"),       {make_function_kind::Sort, 0, 1}        },
    {SSK("strip"),      {make_function_kind::Strip, 0, 1}       },
    {SSK("subst"),      {make_function_kind::Subst, 3, 3}       },
    {SSK("suffix"),     {make_function_kind::Suffix, 0, 1}      },
    {SSK("value"),      {make_function_kind::Value, 0, 1}       },
    {SSK("warning"),    {make_function_kind::Warning, 0, 1}     },
    {SSK("wildcard"),   {make_function_kind::Wildcard, 0, 1}    },
    {SSK("word"),       {make_function_kind::Word, 2, 2}        },
    {SSK("wordlist"),   {make_function_kind::Wordlist, 3, 3}    },
    {SSK("words"),      {make_function_kind::Words, 0, 1}       },
};
constexpr StaticStringMap MAKE_FUNCTIONS{MAKE_FUNCTION_ENTRIES};

enum class make_special_target : u8
{
  Default,
  Ignore,
  Phony,
  Posix,
  Precious,
  SccsGet,
  Silent,
  Suffixes,
};

constexpr static_string_entry<make_special_target> SPECIAL_TARGET_ENTRIES[] = {
    {SSK(".DEFAULT"),  make_special_target::Default },
    {SSK(".IGNORE"),   make_special_target::Ignore  },
    {SSK(".PHONY"),    make_special_target::Phony   },
    {SSK(".POSIX"),    make_special_target::Posix   },
    {SSK(".PRECIOUS"), make_special_target::Precious},
    {SSK(".SCCS_GET"), make_special_target::SccsGet },
    {SSK(".SILENT"),   make_special_target::Silent  },
    {SSK(".SUFFIXES"), make_special_target::Suffixes},
};
constexpr StaticStringMap SPECIAL_TARGETS{SPECIAL_TARGET_ENTRIES};

constexpr PackedStringKey CONDITIONAL_DIRECTIVE_KEYS[] = {
    SSK("ifeq"), SSK("ifneq"), SSK("ifdef"), SSK("ifndef")};
constexpr StaticStringSet CONDITIONAL_DIRECTIVES{CONDITIONAL_DIRECTIVE_KEYS};

constexpr PackedStringKey RULE_ENDING_DIRECTIVE_KEYS[] = {
    SSK("else"), SSK("endif"), SSK("include")};
constexpr StaticStringSet RULE_ENDING_DIRECTIVES{RULE_ENDING_DIRECTIVE_KEYS};

struct builtin_rule_entry
{
  const char *target;
  const char *recipe_lines[4];
};

constexpr builtin_rule_entry BUILTIN_RULE_ENTRIES[] = {
    {".c",   {"$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<", nullptr, nullptr, nullptr}},
    {".f",   {"$(FC) $(FFLAGS) $(LDFLAGS) -o $@ $<", nullptr, nullptr, nullptr}},
    {".sh",  {"cp $< $@", "chmod a+x $@", nullptr, nullptr}                    },
    {".c.o", {"$(CC) $(CFLAGS) -c $<", nullptr, nullptr, nullptr}              },
    {".f.o", {"$(FC) $(FFLAGS) -c $<", nullptr, nullptr, nullptr}              },
    {".y.o",
     {"$(YACC) $(YFLAGS) $<", "$(CC) $(CFLAGS) -c y.tab.c", "rm -f y.tab.c",
      "mv y.tab.o $@"}                                                         },
    {".l.o",
     {"$(LEX) $(LFLAGS) $<", "$(CC) $(CFLAGS) -c lex.yy.c", "rm -f lex.yy.c",
      "mv lex.yy.o $@"}                                                        },
    {".y.c", {"$(YACC) $(YFLAGS) $<", "mv y.tab.c $@", nullptr, nullptr}       },
    {".l.c", {"$(LEX) $(LFLAGS) $<", "mv lex.yy.c $@", nullptr, nullptr}       },
    {".c.a",
     {"$(CC) -c $(CFLAGS) $<", "$(AR) $(ARFLAGS) $@ $*.o", "rm -f $*.o",
      nullptr}                                                                 },
    {".f.a",
     {"$(FC) -c $(FFLAGS) $<", "$(AR) $(ARFLAGS) $@ $*.o", "rm -f $*.o",
      nullptr}                                                                 },
};

enum class make_variable_origin : u8
{
  Automatic,
  CommandLine,
  Default,
  Environment,
  File,
  Override,
  Undefined,
};

enum class make_variable_flavor : u8
{
  Recursive,
  Simple,
  Undefined,
};

struct MakeVariable
{
  MakeVariable(String               name,
               String               value,
               make_variable_origin origin,
               make_variable_flavor flavor)
      : name(steal(name)), value(steal(value)), origin(origin), flavor(flavor)
  {}

  String               name;
  String               value;
  make_variable_origin origin;
  make_variable_flavor flavor;
};

struct MakePattern
{
  explicit MakePattern(Allocator allocator)
      : prefix(allocator), suffix(allocator)
  {}

  String prefix;
  String suffix;
  bool   has_wildcard{false};
};

struct MakeRule
{
  explicit MakeRule(Allocator allocator)
      : target(allocator), prerequisites(allocator), recipe_lines(allocator),
        variable_assignments(allocator), prerequisite_line_locations(allocator),
        recipe_line_locations(allocator), static_stem(allocator),
        double_colon_rule_indices(allocator)
  {}

  String                    target;
  ArrayList<String>         prerequisites;
  ArrayList<String>         recipe_lines;
  ArrayList<String>         variable_assignments;
  ArrayList<SourceLocation> prerequisite_line_locations;
  /* the makefile line of each recipe line, or an empty location for a
     built-in rule. */
  ArrayList<SourceLocation> recipe_line_locations;
  String                    static_stem;
  /* the later double-colon rules of this target, which rule_index omits. */
  ArrayList<usize> double_colon_rule_indices;
  bool             has_rule_header{true};
  bool             is_double_colon{false};
  bool             should_replace_recipe{false};
};

struct make_dependent
{
  StringView   goal;
  Maybe<usize> rule_index;
};

struct MakePatternRule
{
  explicit MakePatternRule(Allocator allocator)
      : rule(allocator), pattern(allocator)
  {}

  MakeRule    rule;
  MakePattern pattern;
};

struct make_source_document
{
  String source;
  u32    source_name_index;
};

struct Makefile
{
  explicit Makefile(Allocator allocator)
      : variables(allocator), rules(allocator), pattern_rules(allocator),
        default_goal(allocator), variable_index(allocator),
        rule_index(allocator), command_variable_names(allocator),
        exported_variable_names(allocator),
        unexported_variable_names(allocator), suffixes(allocator),
        phony_targets(allocator), precious_targets(allocator),
        ignored_targets(allocator), silent_targets(allocator)
  {}

  ArrayList<MakeVariable>          variables;
  ArrayList<MakeRule>              rules;
  ArrayList<MakePatternRule>       pattern_rules;
  String                           default_goal;
  StringMap<usize>                 variable_index;
  StringMap<usize>                 rule_index;
  StringMap<bool>                  command_variable_names;
  StringMap<bool>                  exported_variable_names;
  StringMap<bool>                  unexported_variable_names;
  ArrayList<String>                suffixes;
  StringMap<bool>                  phony_targets;
  StringMap<bool>                  precious_targets;
  StringMap<bool>                  ignored_targets;
  StringMap<bool>                  silent_targets;
  bool                             is_environment_overriding{false};
  bool                             should_ignore_errors{false};
  bool                             is_silent{false};
  bool                             is_every_target_precious{false};
  usize                            call_max_argument_count{0};
  usize                            eval_depth{0};
  SourceLocation                   active_source_span{};
  ArrayList<make_source_document> *source_documents{nullptr};

  fn
  find_variable(StringView name) const throws -> const String *
  {
    if (let const index = variable_index.find(name); index.has_value())
      return &variables[*index.value()].value;

    return nullptr;
  }

  fn
  find_variable_record(StringView name) const throws
      -> const MakeVariable *
  {
    if (let const index = variable_index.find(name); index.has_value())
      return &variables[*index.value()];

    return nullptr;
  }

  fn
  find_rule(StringView target) const throws -> const MakeRule *
  {
    let const index = rule_index.find(target);

    return index.has_value() ? &rules[*index.value()] : nullptr;
  }

  fn
  find_mutable_rule(StringView target) throws -> MakeRule *
  {
    let const index = rule_index.find(target);

    return index.has_value() ? &rules[*index.value()] : nullptr;
  }

  fn
  add_rule(MakeRule &&rule) throws -> usize
  {
    let const index = rules.count();
    rule_index.set(rule.target.view(), index);
    rules.push(steal(rule));

    return index;
  }

  fn
  remove_variable(StringView name) throws -> void
  {
    let const stored_index = variable_index.find(name);
    if (!stored_index.has_value()) return;
    let const index      = *stored_index.value();
    let const last_index = variables.count() - 1;
    /* e.g. variables = [A, B, C], name = "B"
            index is 1 and last_index is 2
            B is erased from variable_index
            variables[1] = C, and C is indexed at 1
            -> variables = [A, C] */
    variable_index.erase(name);
    if (index != last_index) {
      variables[index] = steal(variables[last_index]);
      variable_index.set(variables[index].name.view(), index);
    }

    variables.pop_back();
  }
};

static fn
parse_makefile_into(EvalContext                     &cxt,
                    Makefile                        &mk,
                    ArrayList<make_source_document> &sources,
                    usize first_source_position) throws -> void;
static fn
make_expansion_end(StringView       text,
                   usize            start_position,
                   ArrayList<char> &close_stack) throws -> Maybe<usize>;

static fn
automatic_path_part(StringView text,
                    bool       is_filename,
                    Allocator  allocator) throws -> String
{
  String out{allocator};
  usize  word_position = 0;

  while (word_position < text.length) {
    while (word_position < text.length &&
           (text[word_position] == ' ' || text[word_position] == '\t'))
    {
      word_position++;
    }

    let const word_start         = word_position;
    usize     separator_position = word_start;
    bool      has_separator      = false;

    while (word_position < text.length && text[word_position] != ' ' &&
           text[word_position] != '\t')
    {
      if (os::is_directory_separator(text[word_position])) {
        separator_position = word_position;
        has_separator      = true;
      }

      word_position++;
    }

    if (word_position == word_start) continue;
    if (!out.is_empty()) out += ' ';

    if (is_filename) {
      let const filename_start =
          has_separator ? separator_position + 1 : word_start;

      out += text.substring_of_length(filename_start,
                                      word_position - filename_start);
    } else if (!has_separator) {
      out += '.';
    } else if (separator_position == word_start) {
      out += text.substring_of_length(word_start, 1);
    } else {
      out +=
          text.substring_of_length(word_start, separator_position - word_start);
    }
  }

  return out;
}

static fn
substitute_make_words(StringView source,
                      StringView pattern_text,
                      StringView replacement,
                      Allocator  allocator,
                      bool       is_suffix_without_wildcard) throws -> String;

static fn
substitute_automatic(StringView text,
                     StringView target,
                     StringView archive_member,
                     StringView first_prereq,
                     StringView all_prereqs,
                     StringView repeated_prereqs,
                     StringView newer_prereqs,
                     StringView order_only_prereqs,
                     StringView stem,
                     Allocator  allocator) throws -> String
{
  String out{allocator};

  let const do_value_for = [&](char name) -> StringView {
    switch (name) {
    case '@': return target;
    case '%': return archive_member;
    case '<': return first_prereq;
    case '^': return all_prereqs;
    case '+': return repeated_prereqs;
    case '?': return newer_prereqs;
    case '|': return order_only_prereqs;
    case '*': return stem;
    default:  return StringView{};
    }
  };

  usize i = 0;

  while (i < text.length) {
    if (text[i] == '$' && i + 1 < text.length) {
      let const next = text[i + 1];

      if (next == '$') {
        out += "$$";
        i += 2;
        continue;
      }

      if ((next == '(' || next == '{') && i + 3 < text.length) {
        let const close          = next == '(' ? ')' : '}';
        usize     close_position = i + 2;

        while (close_position < text.length && text[close_position] != close) {
          close_position++;
        }

        if (close_position < text.length) {
          let const contents =
              text.substring_of_length(i + 2, close_position - (i + 2));

          if (!contents.is_empty() &&
              StringView{"@%<^+?|*"}.find_character(contents[0]).has_value())
          {
            usize contents_position = 1;
            let   value = String{allocator, do_value_for(contents[0])};

            if (contents_position < contents.length &&
                (contents[contents_position] == 'D' ||
                 contents[contents_position] == 'F'))
            {
              value = automatic_path_part(
                  value.view(), contents[contents_position] == 'F', allocator);
              contents_position++;
            }

            if (contents_position == contents.length) {
              out += value.view();
              i = close_position + 1;
              continue;
            }

            if (contents[contents_position] == ':') {
              let const substitution =
                  contents.substring(contents_position + 1);

              if (let const equals = substitution.find_character('=');
                  equals.has_value())
              {
                out += substitute_make_words(
                           value.view(),
                           substitution.substring_of_length(0, *equals),
                           substitution.substring(*equals + 1), allocator, true)
                           .view();
                i = close_position + 1;
                continue;
              }
            }
          }
        }
      }

      if (StringView{"@%<^+?|*"}.find_character(next).has_value()) {
        out += do_value_for(next);
        i += 2;
        continue;
      }
    }

    out.push(text[i]);
    i++;
  }

  return out;
}

static fn
is_blank(char c) wontthrow -> bool
{
  return c == ' ' || c == '\t' || c == '\r';
}

static fn
trim(StringView text) wontthrow -> StringView
{
  usize start = 0;
  usize end   = text.length;

  while (start < end && is_blank(text[start])) {
    start++;
  }

  while (end > start && is_blank(text[end - 1])) {
    end--;
  }

  return text.substring_of_length(start, end - start);
}

static fn
split_words(StringView text, Allocator allocator) throws
    -> ArrayList<String>
{
  ArrayList<String> words{allocator};

  text.for_each_ascii_whitespace_word(
      [&](StringView word) throws { words.push_managed(word); });

  return words;
}

/* A backslash keeps a following blank inside the word of a target or
   prerequisite. Stored prerequisites keep the backslash until the build. */
static fn
split_make_file_words(StringView text,
                      bool       should_unescape,
                      Allocator  allocator) throws -> ArrayList<String>
{
  ArrayList<String> words{allocator};
  usize             position = 0;

  let const do_is_separator = [&](char c) { return is_blank(c) || c == '\n'; };

  while (position < text.length) {
    if (do_is_separator(text[position])) {
      position++;
      continue;
    }

    String word{allocator};

    while (position < text.length && !do_is_separator(text[position])) {
      if (text[position] == '\\' && position + 1 < text.length &&
          is_blank(text[position + 1]))
      {
        if (!should_unescape) word.push('\\');
        position++;
      }

      word.push(text[position++]);
    }

    words.push(steal(word));
  }

  return words;
}

static fn
split_makeflags_words(StringView text, Allocator allocator) throws
    -> ArrayList<String>
{
  ArrayList<String> words{allocator};
  usize             text_position = 0;

  while (text_position < text.length) {
    while (text_position < text.length && is_blank(text[text_position])) {
      text_position++;
    }

    if (text_position == text.length) break;

    String word{allocator};

    while (text_position < text.length && !is_blank(text[text_position])) {
      if (text[text_position] == '\\' && text_position + 1 < text.length) {
        text_position++;
      }

      word.push(text[text_position++]);
    }

    words.push(steal(word));
  }

  return words;
}

static fn
is_command_line_assignment(StringView operand) wontthrow -> bool;

struct make_runtime_flags
{
  bool should_always_make{false};
  bool is_environment_overriding{false};
  bool should_ignore_errors{false};
  bool should_keep_going{false};
  bool is_dry_run{false};
  bool is_query{false};
  bool is_print_database{false};
  bool should_disable_builtin_rules{false};
  bool is_silent{false};
  bool should_touch{false};
};

static fn
apply_makeflags(StringView          text,
                make_runtime_flags &flags,
                Allocator           allocator) throws -> void
{
  for (let const &word : split_makeflags_words(text, allocator)) {
    if (word.is_empty() || is_command_line_assignment(word.view())) {
      continue;
    }

    let letters = word.view();

    if (letters == "--") break;
    if (letters[0] == '-') letters = letters.substring(1);
    if (letters.is_empty() || letters[0] == '-') {
      continue;
    }

    /* at this point: word is not empty and is not a command line
       assignment, and letters is not empty and does not start with '-'. */
    for (usize letter_position = 0; letter_position < letters.length;
         letter_position++)
    {
      let const letter = letters[letter_position];

      switch (letter) {
      case 'B': flags.should_always_make = true; break;

      case 'e': flags.is_environment_overriding = true; break;

      case 'i': flags.should_ignore_errors = true; break;

      case 'k': flags.should_keep_going = true; break;

      case 'S': flags.should_keep_going = false; break;

      case 'n': flags.is_dry_run = true; break;

      case 'p': flags.is_print_database = true; break;

      case 'q': flags.is_query = true; break;

      case 'r': flags.should_disable_builtin_rules = true; break;

      case 's': flags.is_silent = true; break;

      case 't': flags.should_touch = true; break;

      default: break;
      }
    }
  }
}

/* memory: archive.read_entire_file() copies the whole archive into heap
           memory, freed on return. long_names is a view into this buffer.
   time:   O(archive bytes) for the read. the header loop costs O(1) per member
           plus a scan to the newline of each long name it resolves. */
static fn
archive_member_modification_time(const Path &archive,
                                 StringView  wanted_member) throws
    -> Maybe<i64>
{
  enum class archive_special_member : u8
  {
    LongNames,
    SymbolTable,
  };

  static constexpr static_string_entry<archive_special_member>
      SPECIAL_MEMBER_ENTRIES[] = {
          {SSK("//"),      archive_special_member::LongNames  },
          {SSK("/"),       archive_special_member::SymbolTable},
          {SSK("/SYM64/"), archive_special_member::SymbolTable},
  };
  static constexpr StaticStringMap SPECIAL_MEMBERS{SPECIAL_MEMBER_ENTRIES};

  let const contents = archive.read_entire_file();

  if (!contents.has_value() || contents->view().length < 8 ||
      contents->view().substring_of_length(0, 8) != StringView{"!<arch>\n"})
  {
    return None;
  }

  usize      header_position = 8;
  StringView long_names;

  while (header_position <= contents->view().length &&
         contents->view().length - header_position >= 60)
  {
    let const header =
        contents->view().substring_of_length(header_position, 60);

    if (header[58] != '`' || header[59] != '\n') {
      return None;
    }

    let       member_name = header.substring_of_length(0, 16).trim_blanks();
    let const timestamp   = utils::parse_decimal_i64(
        header.substring_of_length(16, 12).trim_blanks());
    let const member_byte_count = utils::parse_decimal_u64(
        header.substring_of_length(48, 10).trim_blanks());

    if (timestamp.is_error() || member_byte_count.is_error()) {
      return None;
    }

    let const content_position = header_position + 60;

    if (member_byte_count.value() > contents->view().length - content_position)
      return None;

    /* at this point: timestamp and member_byte_count hold parsed values, and
       the member fits in contents after content_position. */
    u64 extended_name_byte_count = 0;

    if (member_name.starts_with(StringView{"#1/"})) {
      let const parsed_name_byte_count =
          utils::parse_decimal_u64(member_name.substring(3));

      if (parsed_name_byte_count.is_error() ||
          parsed_name_byte_count.value() > member_byte_count.value())
      {
        return None;
      }

      extended_name_byte_count = parsed_name_byte_count.value();
      member_name              = contents->view().substring_of_length(
          content_position, static_cast<usize>(extended_name_byte_count));
    } else if (let const special = SPECIAL_MEMBERS.find(member_name);
               special.has_value())
    {
      if (*special == archive_special_member::LongNames) {
        long_names = contents->view().substring_of_length(
            content_position, static_cast<usize>(member_byte_count.value()));
      } else {
        member_name = StringView{};
      }
    } else if (member_name.length > 1 && member_name[0] == '/') {
      let const parsed_offset =
          utils::parse_decimal_u64(member_name.substring(1));

      if (parsed_offset.is_error() ||
          parsed_offset.value() >= long_names.length)
      {
        return None;
      }

      let const name_start = static_cast<usize>(parsed_offset.value());
      usize     name_end   = name_start;

      while (name_end < long_names.length && long_names[name_end] != '\n') {
        name_end++;
      }

      member_name =
          long_names.substring_of_length(name_start, name_end - name_start);
      if (!member_name.is_empty() && member_name[member_name.length - 1] == '/')
      {
        member_name =
            member_name.substring_of_length(0, member_name.length - 1);
      }
    } else if (!member_name.is_empty() &&
               member_name[member_name.length - 1] == '/')
    {
      member_name = member_name.substring_of_length(0, member_name.length - 1);
    }

    if (member_name == wanted_member) return timestamp.value();

    let const padded_byte_count =
        member_byte_count.value() + (member_byte_count.value() & 1u);

    if (padded_byte_count > contents->view().length - content_position)
      return None;
    header_position = content_position + static_cast<usize>(padded_byte_count);
  }

  return None;
}

static fn
expand(EvalContext &cxt,
       Makefile    &mk,
       StringView   text,
       usize        depth) throws -> String;

struct MakeVariableLookup
{
  explicit MakeVariableLookup(Allocator allocator) : owned_value(allocator) {}

  String               owned_value;
  StringView           value;
  make_variable_origin origin{make_variable_origin::Undefined};
  make_variable_flavor flavor{make_variable_flavor::Undefined};
  bool                 is_value_owned{false};

  fn
  set_owned_value(String value_to_own) wontthrow -> void
  {
    owned_value    = steal(value_to_own);
    value          = owned_value.view();
    is_value_owned = true;
  }

  fn
  set_borrowed_value(StringView value_to_borrow) wontthrow -> void
  {
    value          = value_to_borrow;
    is_value_owned = false;
  }

  fn
  into_string(Allocator allocator) throws -> String
  {
    return is_value_owned ? steal(owned_value) : String{allocator, value};
  }
};

static fn
lookup_make_variable(EvalContext    &cxt,
                     const Makefile &mk,
                     StringView      name) throws -> MakeVariableLookup
{
  MakeVariableLookup lookup{cxt.scratch_allocator()};

  let const do_use_stored = [&](const MakeVariable &variable) {
    lookup.set_borrowed_value(variable.value.view());
    lookup.origin = variable.origin;
    lookup.flavor = variable.flavor;
  };

  if (mk.command_variable_names.find(name).has_value())
    if (const MakeVariable *variable = mk.find_variable_record(name);
        variable != nullptr)
    {
      do_use_stored(*variable);

      return lookup;
    }

  if (name.length == 2 && (name[1] == 'D' || name[1] == 'F') &&
      StringView{"@%<^+?|*"}.find_character(name[0]).has_value())
  {
    let const base_name = name.substring_of_length(0, 1);

    if (const MakeVariable *variable = mk.find_variable_record(base_name);
        variable != nullptr &&
        variable->origin == make_variable_origin::Automatic)
    {
      lookup.set_owned_value(automatic_path_part(
          variable->value.view(), name[1] == 'F', cxt.scratch_allocator()));
      lookup.origin = make_variable_origin::Automatic;
      lookup.flavor = make_variable_flavor::Simple;

      return lookup;
    }
  }

  if (name == StringView{".DEFAULT_GOAL"} &&
      mk.find_variable_record(name) == nullptr)
  {
    lookup.set_borrowed_value(mk.default_goal.view());
    lookup.origin = make_variable_origin::Default;
    lookup.flavor = make_variable_flavor::Simple;

    return lookup;
  }

  if (name == StringView{"CURDIR"}) {
    lookup.set_owned_value(Path::current_directory().text().clone());
    lookup.origin = make_variable_origin::File;
    lookup.flavor = make_variable_flavor::Simple;

    return lookup;
  }

  if (name == StringView{"SHELL"}) {
    if (const MakeVariable *variable = mk.find_variable_record(name);
        variable != nullptr)
    {
      do_use_stored(*variable);

      return lookup;
    }

    lookup.set_borrowed_value(
        cxt.execution_store().get_shell_executable_path());
    lookup.origin = make_variable_origin::Default;
    lookup.flavor = make_variable_flavor::Recursive;

    return lookup;
  }

  const MakeVariable *variable = mk.find_variable_record(name);

  if (variable == nullptr || mk.is_environment_overriding) {
    if (Maybe<String> from_environment = os::get_environment_variable(name);
        from_environment.has_value())
    {
      lookup.set_owned_value(steal(*from_environment));
      lookup.origin = make_variable_origin::Environment;
      lookup.flavor = make_variable_flavor::Recursive;

      return lookup;
    }
  }

  if (variable != nullptr) {
    do_use_stored(*variable);

    return lookup;
  }

  if (Maybe<const char *> builtin = BUILTIN_VARIABLES.find(name);
      builtin.has_value())
  {
    lookup.set_borrowed_value(*builtin);
    lookup.origin = make_variable_origin::Default;
    lookup.flavor = make_variable_flavor::Recursive;
  }

  /* at this point: lookup holds the builtin entry for name when one exists.
     otherwise origin is Undefined, flavor is Undefined, and value is empty. */
  return lookup;
}

static fn
expand_variable(EvalContext &cxt,
                Makefile    &mk,
                StringView   name,
                usize        depth) throws -> String
{
  let lookup = lookup_make_variable(cxt, mk, name);

  if (lookup.flavor == make_variable_flavor::Simple)
    return lookup.into_string(cxt.scratch_allocator());
  if (lookup.flavor == make_variable_flavor::Undefined)
    return String{cxt.scratch_allocator()};

  /* at this point: lookup.flavor is recursive, so the value is expanded
     by expand(). */
  let recursive_value = lookup.into_string(cxt.scratch_allocator());

  return expand(cxt, mk, recursive_value.view(), depth + 1);
}

static fn
make_variable_origin_text(make_variable_origin origin) wontthrow -> const char *
{
  switch (origin) {
  case make_variable_origin::Automatic:   return "automatic";
  case make_variable_origin::CommandLine: return "command line";
  case make_variable_origin::Default:     return "default";
  case make_variable_origin::Environment: return "environment";
  case make_variable_origin::File:        return "file";
  case make_variable_origin::Override:    return "override";
  case make_variable_origin::Undefined:   return "undefined";
  }

  unreachable();
}

static fn
make_variable_flavor_text(make_variable_flavor flavor) wontthrow -> const char *
{
  switch (flavor) {
  case make_variable_flavor::Recursive: return "recursive";
  case make_variable_flavor::Simple:    return "simple";
  case make_variable_flavor::Undefined: return "undefined";
  }

  unreachable();
}

static fn
split_word_views(StringView text, Allocator allocator) throws
    -> ArrayList<StringView>
{
  ArrayList<StringView> words{allocator};

  text.for_each_ascii_whitespace_word(
      [&](StringView word) throws { words.push(word); });

  return words;
}

static fn
append_make_word(String &result, StringView word, bool &has_word) throws
    -> void
{
  if (has_word) result += ' ';
  result += word;
  has_word = true;
}

static pure fn
recipe_references_make_variable(StringView recipe) wontthrow -> bool
{
  return recipe.find_substring("$(MAKE)").has_value() ||
         recipe.find_substring("${MAKE}").has_value();
}

struct MakePercentText
{
  explicit MakePercentText(Allocator allocator) : text(allocator) {}
  String       text;
  Maybe<usize> wildcard_position;
};

static fn
decode_make_percent_text(StringView source, Allocator allocator) throws
    -> MakePercentText
{
  MakePercentText decoded{allocator};
  usize           source_position = 0;

  /* e.g. source = x\%y%z
          x is pushed: text "x"
          \% has one backslash, which is odd, so % is pushed: text "x%"
          y is pushed: text "x%y"
          % sets wildcard_position to 3: text "x%y"
          z is pushed: text "x%yz"
          -> text "x%yz", wildcard_position 3 */
  while (source_position < source.length) {
    if (source[source_position] == '%') {
      if (!decoded.wildcard_position.has_value())
        decoded.wildcard_position = decoded.text.count();
      else
        decoded.text.push('%');
      source_position++;
      continue;
    }

    if (source[source_position] != '\\') {
      decoded.text.push(source[source_position++]);
      continue;
    }

    let const backslash_start = source_position;

    while (source_position < source.length && source[source_position] == '\\') {
      source_position++;
    }

    let const backslash_count = source_position - backslash_start;

    if (source_position == source.length || source[source_position] != '%') {
      for (usize backslash_position = 0; backslash_position < backslash_count;
           backslash_position++)
        decoded.text.push('\\');

      continue;
    }

    for (usize backslash_position = 0; backslash_position < backslash_count / 2;
         backslash_position++)
      decoded.text.push('\\');

    if ((backslash_count & 1u) != 0)
      decoded.text.push('%');
    else if (!decoded.wildcard_position.has_value())
      decoded.wildcard_position = decoded.text.count();
    else
      decoded.text.push('%');
    source_position++;
  }

  return decoded;
}

static fn
parse_make_pattern(StringView pattern, Allocator allocator) throws
    -> MakePattern
{
  MakePattern parsed{allocator};
  let         decoded = decode_make_percent_text(pattern, allocator);

  if (decoded.wildcard_position.has_value()) {
    parsed.has_wildcard = true;
    parsed.prefix = String{allocator, decoded.text.view().substring_of_length(
                                          0, *decoded.wildcard_position)};
    parsed.suffix = String{
        allocator, decoded.text.view().substring(*decoded.wildcard_position)};
  } else {
    parsed.prefix = steal(decoded.text);
  }

  return parsed;
}

static fn
match_make_pattern(const MakePattern &pattern, StringView word) wontthrow
    -> Maybe<StringView>
{
  if (!pattern.has_wildcard)
    return word == pattern.prefix.view() ? Maybe<StringView>{StringView{}}
                                         : None;
  if (word.length < pattern.prefix.count() + pattern.suffix.count())
    return None;
  if (!word.starts_with(pattern.prefix.view())) return None;
  if (word.substring(word.length - pattern.suffix.count()) !=
      pattern.suffix.view())
    return None;

  /* at this point: pattern has a wildcard, word starts with prefix, and word
     ends with suffix without overlapping the prefix. */
  return word.substring_of_length(pattern.prefix.count(),
                                  word.length - pattern.prefix.count() -
                                      pattern.suffix.count());
}

static fn
append_make_replacement(String    &result,
                        StringView replacement,
                        StringView stem,
                        bool       has_wildcard) throws -> void
{
  let decoded = decode_make_percent_text(replacement, result.allocator());

  if (has_wildcard && decoded.wildcard_position.has_value()) {
    result +=
        decoded.text.view().substring_of_length(0, *decoded.wildcard_position);
    result += stem;
    result += decoded.text.view().substring(*decoded.wildcard_position);
  } else {
    result += decoded.text.view();
  }
}

static fn
substitute_make_words(StringView source,
                      StringView pattern_text,
                      StringView replacement,
                      Allocator  allocator,
                      bool       is_suffix_without_wildcard) throws -> String
{
  let const pattern  = parse_make_pattern(pattern_text, allocator);
  let       result   = String{allocator};
  bool      has_word = false;

  /* e.g. source = "a.c b.c x.h", pattern = "%.c", replacement = "%.o"
          parse_make_pattern() gives prefix "" and suffix ".c"
          "a.c" matches with stem "a", which gives "a.o"
          "b.c" matches with stem "b", which gives "b.o"
          "x.h" has no match, so it is kept: "x.h"
          -> "a.o b.o x.h" */
  for (StringView word : split_word_views(source, allocator)) {
    if (has_word) result += ' ';
    if (pattern.has_wildcard) {
      if (let const stem = match_make_pattern(pattern, word); stem.has_value())
      {
        append_make_replacement(result, replacement, *stem, true);
      } else {
        result += word;
      }
    } else if (is_suffix_without_wildcard &&
               word.length >= pattern.prefix.count() &&
               word.substring(word.length - pattern.prefix.count()) ==
                   pattern.prefix.view())
    {
      result +=
          word.substring_of_length(0, word.length - pattern.prefix.count());
      result += replacement;
    } else if (!is_suffix_without_wildcard && word == pattern.prefix.view()) {
      append_make_replacement(result, replacement, StringView{}, false);
    } else {
      result += word;
    }

    has_word = true;
  }

  return result;
}

struct MakeVariableSnapshot
{
  explicit MakeVariableSnapshot(Allocator allocator)
      : name(allocator), value(allocator)
  {}

  String               name;
  String               value;
  make_variable_origin origin{make_variable_origin::Undefined};
  make_variable_flavor flavor{make_variable_flavor::Undefined};
  bool                 was_present{false};
};

static fn
save_make_variable(const Makefile &mk,
                   StringView      name,
                   Allocator       allocator) throws -> MakeVariableSnapshot
{
  MakeVariableSnapshot snapshot{allocator};

  snapshot.name = String{allocator, name};
  if (const MakeVariable *variable = mk.find_variable_record(name);
      variable != nullptr)
  {
    snapshot.value       = variable->value.clone_to(allocator);
    snapshot.origin      = variable->origin;
    snapshot.flavor      = variable->flavor;
    snapshot.was_present = true;
  }

  return snapshot;
}

static fn
set_scoped_make_variable(Makefile  &mk,
                         StringView name,
                         StringView value,
                         Allocator  allocator) throws -> void
{
  if (let const index = mk.variable_index.find(name); index.has_value()) {
    MakeVariable &variable = mk.variables[*index.value()];

    variable.value  = String{allocator, value};
    variable.origin = make_variable_origin::Automatic;
    variable.flavor = make_variable_flavor::Simple;

    return;
  }

  mk.variable_index.set(name, mk.variables.count());
  mk.variables.push(MakeVariable{
      String{allocator, name },
      String{allocator, value},
      make_variable_origin::Automatic, make_variable_flavor::Simple
  });
}

static fn
restore_make_variable(Makefile                   &mk,
                      const MakeVariableSnapshot &snapshot,
                      Allocator                   allocator) throws -> void
{
  if (!snapshot.was_present) {
    mk.remove_variable(snapshot.name.view());

    return;
  }

  let const index = mk.variable_index.find(snapshot.name.view());

  ASSERT(index.has_value());

  /* at this point: was_present is true, and index holds the slot of
     snapshot.name in mk.variables. */
  MakeVariable &variable = mk.variables[*index.value()];

  variable.value  = snapshot.value.clone_to(allocator);
  variable.origin = snapshot.origin;
  variable.flavor = snapshot.flavor;
}

static pure fn
has_make_glob_character(StringView word) wontthrow -> bool
{
  return word.find_character('*').has_value() ||
         word.find_character('?').has_value() ||
         word.find_character('[').has_value();
}

/* memory: matches are allocated in the scratch arena behind
           cxt.scratch_allocator() and released when that arena is reset.
   time:   a pattern without glob characters costs one existence check, and a
           symbolic link check when that fails. a glob pattern costs the
           matching in expand_glob_lenient(). */
static fn
expand_make_glob(EvalContext &cxt, StringView pattern) throws
    -> ArrayList<String>
{
  let matches = ArrayList<String>{cxt.scratch_allocator()};

  if (!has_make_glob_character(pattern)) {
    if (Path{pattern, cxt.scratch_allocator()}.exists() ||
        os::path_is_symbolic_link(pattern))
    {
      matches.push_managed(pattern);
    }

    return matches;
  }

  let const runtime_scope = RuntimeStateScope{cxt};

  for (let const option :
       {shopt_option_id::Dotglob, shopt_option_id::Globstar,
        shopt_option_id::Nocaseglob, shopt_option_id::Extglob})
    cxt.set_shopt_option(option, false);

  for (let const &match : cxt.expand_glob_lenient(pattern))
    matches.push(match.clone());

  LOG(Debug, "the make glob '%.*s' matched %zu paths",
      static_cast<int>(pattern.length), pattern.data, matches.count());

  return matches;
}

/* memory: result is allocated in the scratch arena behind
           cxt.scratch_allocator(), which also holds each match from
           expand_make_glob().
   time:   one expand_make_glob() call per word of patterns, plus the appends
           to result, O(result bytes) in total. */
static fn
make_wildcard(EvalContext &cxt, StringView patterns) throws -> String
{
  let result = String{cxt.scratch_allocator()};

  for (let const &pattern : split_words(patterns, cxt.scratch_allocator())) {
    for (let const &match : expand_make_glob(cxt, pattern.view())) {
      if (!result.is_empty()) result += ' ';
      result += match.view();
    }
  }

  return result;
}

/* memory: source and folded are allocated in the scratch arena behind
           cxt.scratch_allocator(). captured is owned by this function and
           freed on return.
   time:   the command runs once in capture_command_substitution(). the fold
           loop is O(captured bytes). */
static fn
run_make_shell_function(EvalContext &cxt,
                        Makefile    &mk,
                        StringView   command) throws -> String
{
  let source = String{cxt.scratch_allocator(), command};

  if (const String *shell_value = mk.find_variable("SHELL");
      shell_value != nullptr)
  {
    let const shell =
        expand(cxt, mk,
               String{cxt.scratch_allocator(), shell_value->view()}.view(), 0);

    if (!shell.is_empty()) {
      source = String{cxt.scratch_allocator()};
      append_shell_quoted_arg(source, shell.view());
      source += " -c ";
      append_shell_quoted_arg(source, command);
    }
  }

  let const source_name =
      source_name_at(mk.active_source_span.source_name_index)
          .value_or(StringView{"make"});

  let const captured = cxt.capture_command_substitution(source, source_name);
  let       folded   = String{cxt.scratch_allocator()};

  /* e.g. captured = "a\r\nb\n"
          "a" is kept
          "\r" is skipped because "\n" follows it
          "\n" becomes " "
          "b" is kept, and the final "\n" becomes " "
          -> "a b " */
  for (usize byte_position = 0; byte_position < captured.count();
       byte_position++)
  {
    if (captured[byte_position] == '\r' &&
        byte_position + 1 < captured.count() &&
        captured[byte_position + 1] == '\n')
    {
      continue;
    }

    folded.push(captured[byte_position] == '\n' ? ' '
                                                : captured[byte_position]);
  }

  return folded;
}

static fn
try_substitution_reference(EvalContext &cxt,
                           Makefile    &mk,
                           StringView   name,
                           usize        depth) throws -> Maybe<String>
{
  let const colon = name.find_character(':');

  if (!colon.has_value() || *colon == 0) {
    return None;
  }

  let const variable_name = name.substring_of_length(0, *colon);

  if (variable_name.find_character(' ').has_value() ||
      variable_name.find_character('\t').has_value())
  {
    return None;
  }

  let const rest   = name.substring(*colon + 1);
  let const equals = rest.find_character('=');

  if (!equals.has_value()) return None;

  /* at this point: variable_name is the text before the first ':', is
     non-empty, and has no blanks. rest holds '=' at *equals. */
  let const pattern =
      expand(cxt, mk, rest.substring_of_length(0, *equals), depth + 1);
  let const replacement =
      expand(cxt, mk, rest.substring(*equals + 1), depth + 1);

  let value = expand_variable(cxt, mk, variable_name, depth + 1);

  return substitute_make_words(value.view(), pattern.view(), replacement.view(),
                               cxt.scratch_allocator(), true);
}

static fn
split_make_function_arguments(StringView text,
                              u8         maximum_argument_count,
                              Allocator  allocator) throws
    -> ArrayList<StringView>
{
  ArrayList<StringView> arguments{allocator};

  if (text.is_empty()) return arguments;

  usize argument_start = 0;
  usize nested_depth   = 0;

  /* e.g. text = "$(x),a,$(f,b),c", maximum_argument_count = 3
          position 0 opens "$(" and nested_depth is 1
          position 3 closes it and nested_depth is 0
          position 4 splits: "$(x)" is the first argument
          position 6 splits: "a" is the second argument
          position 10 is inside "$(f,b)", so there is no split
          position 13 is blocked: 2 + 1 is not below 3
          -> ["$(x)", "a", "$(f,b),c"] */
  for (usize position = 0; position < text.length; position++) {
    if (text[position] == '$' && position + 1 < text.length &&
        (text[position + 1] == '(' || text[position + 1] == '{'))
    {
      nested_depth++;
      position++;
    } else if ((text[position] == ')' || text[position] == '}') &&
               nested_depth > 0)
    {
      nested_depth--;
    } else if (text[position] == ',' && nested_depth == 0 &&
               arguments.count() + 1 < maximum_argument_count)
    {
      arguments.push(
          text.substring_of_length(argument_start, position - argument_start));
      argument_start = position + 1;
    }
  }

  arguments.push(text.substring(argument_start));

  return arguments;
}

static fn
require_make_function_arguments(
    StringView                   function_name,
    const make_function_spec    &spec,
    const ArrayList<StringView> &arguments) throws -> void
{
  if (arguments.count() >= spec.minimum_argument_count &&
      arguments.count() <= spec.maximum_argument_count)
  {
    return;
  }

  throw Error{"The make function '" + function_name +
              "' received an invalid number of arguments"};
}

static fn
make_word_number(StringView text, StringView function_name) throws
    -> usize
{
  let const parsed = utils::parse_decimal_u64(trim(text));

  if (parsed.is_error() || parsed.value() == 0 ||
      static_cast<u64>(static_cast<usize>(parsed.value())) != parsed.value())
  {
    throw Error{"The make function '" + function_name +
                "' requires a positive word index"};
  }

  return static_cast<usize>(parsed.value());
}

static fn
last_path_separator(StringView path) wontthrow -> Maybe<usize>
{
  Maybe<usize> separator = None;

  for (usize position = 0; position < path.length; position++)
    if (os::is_directory_separator(path[position])) separator = position;

  return separator;
}

static fn
last_suffix_position(StringView path) wontthrow -> Maybe<usize>
{
  let const    separator = last_path_separator(path);
  Maybe<usize> suffix    = None;

  for (usize position = separator.has_value() ? *separator + 1 : 0;
       position < path.length; position++)
    if (path[position] == '.') suffix = position;

  return suffix;
}

static fn
show_located_make_error(EvalContext             &cxt,
                        const Makefile          &mk,
                        const ErrorWithLocation &error) throws -> bool;

/* memory: the returned String and each expanded argument are allocated in
           cxt.scratch_allocator(). the caller owns the returned String.
   time:   the expansion of each argument, then the function's own work. sort
           is O(W log W) for W words, filter and filter-out are O(W * P) for P
           wildcard patterns, and most other word functions are linear in the
           input bytes. */
static fn
evaluate_make_function(EvalContext                 &cxt,
                       Makefile                    &mk,
                       StringView                   function_name,
                       const make_function_spec    &spec,
                       const ArrayList<StringView> &arguments,
                       usize                        depth,
                       bool has_expanded_arguments = false) throws
    -> String
{
  require_make_function_arguments(function_name, spec, arguments);

  let const allocator = cxt.scratch_allocator();

  let const do_expand = [&](usize argument_index) -> String {
    if (argument_index >= arguments.count()) return String{allocator};
    if (has_expanded_arguments)
      return String{allocator, arguments[argument_index]};

    return expand(cxt, mk, arguments[argument_index], depth + 1);
  };

  switch (spec.kind) {
  case make_function_kind::Subst: {
    let const from   = do_expand(0);
    let const to     = do_expand(1);
    let const source = do_expand(2);
    let       result = String{allocator};

    if (from.is_empty()) {
      result = source.clone();
      result += to.view();

      return result;
    }

    /* e.g. from = "a", to = "xy", source = "banana"; each pass copies the text
       before the match, then to, and moves past from.
         pass 1: match at 1, copies "b", source_position 0 -> 2
         pass 2: match at 1 in "nana", copies "n", source_position 2 -> 4
         pass 3: match at 1 in "na", copies "n", source_position 4 -> 6
         result: "bxynxynxy" */
    usize source_position = 0;

    while (source_position < source.count()) {
      let const match =
          source.view().substring(source_position).find_substring(from.view());

      if (!match.has_value()) {
        result += source.view().substring(source_position);
        break;
      }

      result += source.view().substring_of_length(source_position, *match);
      result += to.view();
      source_position += *match + from.count();
    }

    return result;
  }
  case make_function_kind::Patsubst: {
    let const pattern_text = do_expand(0);
    let const replacement  = do_expand(1);
    let const source       = do_expand(2);

    return substitute_make_words(source.view(), pattern_text.view(),
                                 replacement.view(), allocator, false);
  }
  case make_function_kind::Strip: {
    let const source   = do_expand(0);
    let       result   = String{allocator};
    bool      has_word = false;

    for (StringView word : split_word_views(source.view(), allocator))
      append_make_word(result, word, has_word);

    return result;
  }
  case make_function_kind::Findstring: {
    let const wanted = do_expand(0);
    let const source = do_expand(1);

    return source.view().find_substring(wanted.view()).has_value()
               ? wanted.clone()
               : String{allocator};
  }
  case make_function_kind::Filter:
  case make_function_kind::FilterOut: {
    let const pattern_text      = do_expand(0);
    let const source            = do_expand(1);
    let       literal_patterns  = StringMap<bool>{allocator};
    let       wildcard_patterns = ArrayList<MakePattern>{allocator};

    for (StringView pattern_text_value :
         split_word_views(pattern_text.view(), allocator))
    {
      let pattern = parse_make_pattern(pattern_text_value, allocator);

      if (pattern.has_wildcard)
        wildcard_patterns.push(steal(pattern));
      else
        literal_patterns.set(pattern.prefix.view(), true);
    }

    let  result   = String{allocator};
    bool has_word = false;

    for (StringView word : split_word_views(source.view(), allocator)) {
      bool is_matched = literal_patterns.find(word).has_value();

      if (!is_matched)
        for (let const &pattern : wildcard_patterns)
          if (match_make_pattern(pattern, word).has_value()) {
            is_matched = true;
            break;
          }

      if (is_matched == (spec.kind == make_function_kind::Filter))
        append_make_word(result, word, has_word);
    }

    return result;
  }
  case make_function_kind::Sort: {
    let const source = do_expand(0);
    let const words  = split_word_views(source.view(), allocator)
                          .make_sorted([](StringView left, StringView right) {
                            return left < right;
                          });
    let  result   = String{allocator};
    bool has_word = false;

    for (usize word_index = 0; word_index < words.count(); word_index++) {
      if (word_index > 0 && words[word_index] == words[word_index - 1]) {
        continue;
      }

      append_make_word(result, words[word_index], has_word);
    }

    return result;
  }
  case make_function_kind::Word:
  case make_function_kind::Wordlist:
  case make_function_kind::Words:
  case make_function_kind::Firstword:
  case make_function_kind::Lastword:  {
    usize source_argument_index = 0;
    if (spec.kind == make_function_kind::Word) source_argument_index = 1;
    if (spec.kind == make_function_kind::Wordlist) source_argument_index = 2;
    let const source = do_expand(source_argument_index);
    let const words  = split_word_views(source.view(), allocator);

    if (spec.kind == make_function_kind::Words) {
      return String::from(words.count(), allocator);
    }

    if (words.is_empty()) return String{allocator};
    if (spec.kind == make_function_kind::Firstword)
      return String{allocator, words[0]};
    if (spec.kind == make_function_kind::Lastword)
      return String{allocator, words[words.count() - 1]};
    let const first_word_number =
        make_word_number(do_expand(0).view(), function_name);

    if (spec.kind == make_function_kind::Word)
      return first_word_number <= words.count()
                 ? String{allocator, words[first_word_number - 1]}
                 : String{allocator};
    let const last_word_number =
        make_word_number(do_expand(1).view(), function_name);

    if (first_word_number > last_word_number ||
        first_word_number > words.count())
    {
      return String{allocator};
    }

    let       result   = String{allocator};
    bool      has_word = false;
    let const last_index =
        last_word_number < words.count() ? last_word_number : words.count();

    for (usize word_index = first_word_number - 1; word_index < last_index;
         word_index++)
      append_make_word(result, words[word_index], has_word);

    return result;
  }
  case make_function_kind::Dir:
  case make_function_kind::Notdir:
  case make_function_kind::Suffix:
  case make_function_kind::Basename: {
    let const source   = do_expand(0);
    let       result   = String{allocator};
    bool      has_word = false;

    for (StringView word : split_word_views(source.view(), allocator)) {
      switch (spec.kind) {
      case make_function_kind::Dir: {
        let const separator = last_path_separator(word);

        append_make_word(result,
                         separator.has_value()
                             ? word.substring_of_length(0, *separator + 1)
                             : StringView{"./"},
                         has_word);
        break;
      }
      case make_function_kind::Notdir: {
        let const separator = last_path_separator(word);

        append_make_word(result,
                         separator.has_value() ? word.substring(*separator + 1)
                                               : word,
                         has_word);
        break;
      }
      case make_function_kind::Suffix: {
        if (let const suffix = last_suffix_position(word); suffix.has_value())
          append_make_word(result, word.substring(*suffix), has_word);
        break;
      }
      default: {
        let const suffix = last_suffix_position(word);

        append_make_word(
            result,
            suffix.has_value() ? word.substring_of_length(0, *suffix) : word,
            has_word);
        break;
      }
      }
    }

    return result;
  }
  case make_function_kind::Addprefix:
  case make_function_kind::Addsuffix: {
    let const affix    = do_expand(0);
    let const source   = do_expand(1);
    let       result   = String{allocator};
    bool      has_word = false;

    for (StringView word : split_word_views(source.view(), allocator)) {
      let combined = String{allocator};

      if (spec.kind == make_function_kind::Addprefix) combined += affix.view();
      combined += word;
      if (spec.kind == make_function_kind::Addsuffix) combined += affix.view();
      append_make_word(result, combined.view(), has_word);
    }

    return result;
  }
  case make_function_kind::Join: {
    let const left_text  = do_expand(0);
    let const right_text = do_expand(1);
    let const left       = split_word_views(left_text.view(), allocator);
    let const right      = split_word_views(right_text.view(), allocator);
    let const joined_count =
        left.count() > right.count() ? left.count() : right.count();
    let  result   = String{allocator};
    bool has_word = false;

    for (usize word_index = 0; word_index < joined_count; word_index++) {
      let joined = String{allocator};

      if (word_index < left.count()) joined += left[word_index];
      if (word_index < right.count()) joined += right[word_index];
      append_make_word(result, joined.view(), has_word);
    }

    return result;
  }
  case make_function_kind::If: {
    let const condition = do_expand(0);

    if (!condition.is_empty()) return do_expand(1);

    return arguments.count() == 3 ? do_expand(2) : String{allocator};
  }
  case make_function_kind::Or: {
    for (usize argument_index = 0; argument_index < arguments.count();
         argument_index++)
    {
      let const value = do_expand(argument_index);
      if (!value.is_empty()) return value;
    }

    return String{allocator};
  }
  case make_function_kind::And: {
    let result = String{allocator};

    for (usize argument_index = 0; argument_index < arguments.count();
         argument_index++)
    {
      result = do_expand(argument_index);
      if (result.is_empty()) return String{allocator};
    }

    return result;
  }
  case make_function_kind::Foreach: {
    let const variable_name_text = do_expand(0);
    let const variable_name      = trim(variable_name_text.view());
    let const values             = do_expand(1);
    let const snapshot = save_make_variable(mk, variable_name, allocator);

    defer { restore_make_variable(mk, snapshot, allocator); };

    let  result    = String{allocator};
    bool has_value = false;

    for (StringView value : split_word_views(values.view(), allocator)) {
      set_scoped_make_variable(mk, variable_name, value, allocator);
      append_make_word(result, do_expand(2).view(), has_value);
    }

    return result;
  }
  case make_function_kind::Call: {
    let const called_name_text   = do_expand(0);
    let const called_name        = trim(called_name_text.view());
    let       expanded_arguments = ArrayList<String>{allocator};

    expanded_arguments.reserve(arguments.count());
    expanded_arguments.push_managed(called_name);

    for (usize argument_index = 1; argument_index < arguments.count();
         argument_index++)
      expanded_arguments.push(do_expand(argument_index));

    let const saved_call_max_argument_count = mk.call_max_argument_count;
    let const binding_count = arguments.count() > mk.call_max_argument_count
                                  ? arguments.count()
                                  : mk.call_max_argument_count;
    let       snapshots     = ArrayList<MakeVariableSnapshot>{allocator};

    snapshots.reserve(binding_count);

    for (usize argument_index = 0; argument_index < binding_count;
         argument_index++)
    {
      let const numeric_name = String::from(argument_index, allocator);
      let const name         = numeric_name.view();

      snapshots.push(save_make_variable(mk, name, allocator));
      let const value = argument_index < expanded_arguments.count()
                            ? expanded_arguments[argument_index].view()
                            : StringView{};

      set_scoped_make_variable(mk, name, value, allocator);
    }

    mk.call_max_argument_count = binding_count;
    defer {
      mk.call_max_argument_count = saved_call_max_argument_count;

      for (usize snapshot_index = snapshots.count(); snapshot_index-- > 0;)
        restore_make_variable(mk, snapshots[snapshot_index], allocator);
    };

    if (let const called_spec = MAKE_FUNCTIONS.find(called_name);
        called_spec.has_value())
    {
      ArrayList<StringView> called_arguments{allocator};

      for (usize argument_index = 1;
           argument_index < expanded_arguments.count(); argument_index++)
        called_arguments.push(expanded_arguments[argument_index].view());

      return evaluate_make_function(cxt, mk, called_name, *called_spec,
                                    called_arguments, depth + 1, true);
    }

    return expand_variable(cxt, mk, called_name, depth + 1);
  }
  case make_function_kind::Value:
  case make_function_kind::Origin:
  case make_function_kind::Flavor: {
    let const variable_name_text = do_expand(0);
    let const variable_name      = trim(variable_name_text.view());
    let       lookup             = lookup_make_variable(cxt, mk, variable_name);

    if (spec.kind == make_function_kind::Value)
      return lookup.into_string(allocator);
    if (spec.kind == make_function_kind::Origin)
      return String{allocator, make_variable_origin_text(lookup.origin)};

    return String{allocator, make_variable_flavor_text(lookup.flavor)};
  }
  case make_function_kind::Abspath:
  case make_function_kind::Realpath: {
    let const source   = do_expand(0);
    let       result   = String{allocator};
    bool      has_word = false;

    for (StringView word : split_word_views(source.view(), allocator)) {
      if (spec.kind == make_function_kind::Abspath) {
        let const path = Path{word, allocator}.to_absolute();

        append_make_word(result, path.view(), has_word);
      } else if (let path = os::canonical_path(Path{word, allocator});
                 path.has_value())
      {
        append_make_word(result, path->text().view(), has_word);
      }
    }

    return result;
  }
  case make_function_kind::Shell: {
    if (cxt.execution_store().make_shell_suppressed()) return String{allocator};

    let const command = do_expand(0);

    return run_make_shell_function(cxt, mk, command.view());
  }
  case make_function_kind::Wildcard: {
    let const patterns = do_expand(0);

    return make_wildcard(cxt, patterns.view());
  }
  case make_function_kind::Eval: {
    if (mk.source_documents == nullptr)
      throw Error{"The make eval parser is unavailable"};
    if (mk.eval_depth >= 17)
      throw Error{"Make eval calls exceed the supported nesting depth"};

    let       evaluated_source = do_expand(0);
    let const active_name =
        source_name_at(mk.active_source_span.source_name_index);
    String source_name{allocator, active_name.value_or(StringView{"make"})};
    source_name += ".eval.";
    source_name +=
        String::from(mk.source_documents->count() + 1, allocator).view();

    let const first_source_position = mk.source_documents->count();

    mk.source_documents->push(make_source_document{
        steal(evaluated_source), intern_source_name(source_name.view())});

    mk.eval_depth++;
    defer { mk.eval_depth--; };

    parse_makefile_into(cxt, mk, *mk.source_documents, first_source_position);

    return String{allocator};
  }
  case make_function_kind::Error:
    throw Error{"The makefile stopped the build with the message '" +
                do_expand(0) + "'"};
  case make_function_kind::Warning: {
    let const message = do_expand(0);

    if (mk.active_source_span.length == 0 ||
        !show_located_make_error(
            cxt, mk,
            WarningWithLocation{mk.active_source_span, message.view()}))
    {
      show_warning(message.view());
    }

    return String{allocator};
  }
  }

  unreachable();
}

static fn
expand(EvalContext &cxt,
       Makefile    &mk,
       StringView   text,
       usize        depth) throws -> String
{
  if (depth >= 128)
    throw Error{"Make variable expansion exceeds the supported depth"};

  String          result{cxt.scratch_allocator()};
  ArrayList<char> close_stack{cxt.scratch_allocator()};
  usize           text_position = 0;

  while (text_position < text.length) {
    if (text[text_position] == '$' && text_position + 1 < text.length &&
        (text[text_position + 1] == '(' || text[text_position + 1] == '{'))
    {
      let const expansion_end =
          make_expansion_end(text, text_position, close_stack);

      if (!expansion_end.has_value()) {
        throw Error{"The make variable reference is unterminated"};
      }

      let const close_position = *expansion_end;

      let const expression = text.substring_of_length(
          text_position + 2, close_position - (text_position + 2));
      usize function_name_length = 0;

      while (function_name_length < expression.length &&
             !is_blank(expression[function_name_length]) &&
             expression[function_name_length] != ',')
      {
        function_name_length++;
      }

      let const function_name =
          expression.substring_of_length(0, function_name_length);
      let const function_spec = MAKE_FUNCTIONS.find(function_name);

      if (function_name_length < expression.length && function_spec.has_value())
      {
        usize arguments_position = function_name_length;

        while (arguments_position < expression.length &&
               is_blank(expression[arguments_position]))
        {
          arguments_position++;
        }

        let const arguments = split_make_function_arguments(
            expression.substring(arguments_position),
            function_spec->maximum_argument_count, cxt.scratch_allocator());

        result += evaluate_make_function(cxt, mk, function_name, *function_spec,
                                         arguments, depth)
                      .view();
      } else if (Maybe<String> substitution =
                     try_substitution_reference(cxt, mk, expression, depth);
                 substitution.has_value())
      {
        result += substitution->view();
      } else {
        let const expanded_name = expand(cxt, mk, expression, depth + 1);

        result +=
            expand_variable(cxt, mk, expanded_name.view(), depth + 1).view();
      }

      text_position = close_position + 1;
    } else if (text[text_position] == '$' && text_position + 1 < text.length &&
               text[text_position + 1] == '$')
    {
      result += '$';
      text_position += 2;
    } else if (text[text_position] == '$' && text_position + 1 < text.length) {
      result += expand_variable(cxt, mk,
                                text.substring_of_length(text_position + 1, 1),
                                depth + 1)
                    .view();
      text_position += 2;
    } else {
      let const rest        = text.substring(text_position);
      let const next_dollar = rest.substring(1).find_character('$');
      let const run_length =
          next_dollar.has_value() ? *next_dollar + 1 : rest.length;

      result += rest.substring_of_length(0, run_length);
      text_position += run_length;
    }
  }

  return result;
}

/* position holds a $. The result is the first byte after the reference. */
static fn
position_after_make_reference(StringView text, usize position)
    wontthrow -> usize
{
  if (position + 1 >= text.length) return text.length;

  let const opener = text[position + 1];

  if (opener != '(' && opener != '{') return position + 2;

  let const closer = opener == '(' ? ')' : '}';
  usize     depth  = 1;

  for (usize i = position + 2; i < text.length; i++) {
    if (text[i] == opener) depth++;
    if (text[i] == closer && --depth == 0) {
      return i + 1;
    }
  }

  return text.length;
}

static fn
find_outside_make_references(StringView text, char wanted) wontthrow
    -> Maybe<usize>
{
  usize position = 0;

  while (position < text.length) {
    if (text[position] == wanted) return position;
    position = text[position] == '$'
                   ? position_after_make_reference(text, position)
                   : position + 1;
  }

  return None;
}

static fn
first_colon_not_followed_by_equals(StringView line) wontthrow -> Maybe<usize>
{
  usize token_start = 0;

  for (usize i = 0; i < line.length; i++) {
    if (line[i] == '$') {
      i = position_after_make_reference(line, i) - 1;
      continue;
    }

    if (is_blank(line[i])) {
      token_start = i + 1;
      continue;
    }

    if (line[i] == ':' && i == token_start + 1 && i + 1 < line.length &&
        ((line[token_start] >= 'a' && line[token_start] <= 'z') ||
         (line[token_start] >= 'A' && line[token_start] <= 'Z')) &&
        (line[i + 1] == '/' || line[i + 1] == '\\'))
    {
      continue;
    }

    if (line[i] == ':') {
      usize colon_end = i;

      while (colon_end < line.length && line[colon_end] == ':') {
        colon_end++;
      }

      if (colon_end == line.length || line[colon_end] != '=') {
        return i;
      }
      i = colon_end;
    }
  }

  return None;
}

static fn
assignment_variable_name(StringView assignment) wontthrow -> StringView
{
  let const equals = find_outside_make_references(assignment, '=');
  if (!equals.has_value()) return StringView{};

  let name = assignment.substring_of_length(0, *equals);

  if (!name.is_empty()) {
    let const last = name[name.length - 1];
    if (last == '+' || last == '?' || last == ':') {
      name = name.substring_of_length(0, name.length - 1);
    }

    while (last == ':' && !name.is_empty() && name[name.length - 1] == ':') {
      name = name.substring_of_length(0, name.length - 1);
    }
  }

  return trim(name);
}

static fn
is_command_line_assignment(StringView operand) wontthrow -> bool
{
  let const equals = operand.find_character('=');

  if (!equals.has_value() || *equals == 0) {
    return false;
  }

  let const name = operand.substring_of_length(0, *equals);

  for (usize i = 0; i < name.length; i++)
    if (is_blank(name[i])) return false;

  return true;
}

static fn
is_target_variable_assignment(StringView after_colon) wontthrow -> bool
{
  let const name = assignment_variable_name(after_colon);

  if (name.is_empty()) return false;

  for (usize i = 0; i < name.length; i++)
    if (name[i] == ' ' || name[i] == '\t') {
      return false;
    }

  return true;
}

static fn
apply_assignment(EvalContext &cxt,
                 Makefile    &mk,
                 StringView   name_part,
                 StringView   operator_and_value,
                 bool         is_command_line = false,
                 bool         is_override     = false) throws -> void
{
  let  value              = operator_and_value.substring(1);
  char operator_character = ' ';

  if (!name_part.is_empty()) {
    let const last = name_part[name_part.length - 1];

    if (last == ':' || last == '?' || last == '+') {
      operator_character = last;
      name_part = name_part.substring_of_length(0, name_part.length - 1);
    }

    while (last == ':' && !name_part.is_empty() &&
           name_part[name_part.length - 1] == ':')
    {
      name_part = name_part.substring_of_length(0, name_part.length - 1);
    }
  }

  let const name          = trim(name_part);
  let const trimmed_value = trim(value);

  if (!is_command_line && !is_override &&
      mk.command_variable_names.find(name).has_value())
  {
    return;
  }

  if (is_command_line || is_override) {
    mk.command_variable_names.set(name, true);
  }

  let const assignment_origin = is_override ? make_variable_origin::Override
                                : is_command_line
                                    ? make_variable_origin::CommandLine
                                    : make_variable_origin::File;

  if (operator_character == '?' && !mk.variable_index.find(name).has_value() &&
      os::get_environment_variable(name).has_value())
  {
    return;
  }

  if (let const index = mk.variable_index.find(name); index.has_value()) {
    if (operator_character == '?') return;

    /* expand() can run $(eval ...), which may grow mk.variables or undefine
       the variable, so the variable is looked up again after the expansion
       and created when it is gone. */
    if (operator_character == '+') {
      let const appended_value =
          mk.variables[*index.value()].flavor == make_variable_flavor::Simple
              ? expand(cxt, mk, trimmed_value, 0)
              : String{cxt.scratch_allocator(), trimmed_value};

      if (let const current = mk.variable_index.find(name); current.has_value())
      {
        MakeVariable &variable = mk.variables[*current.value()];

        if (!variable.value.is_empty()) variable.value += " ";
        variable.value += appended_value.view();
        if (is_override) variable.origin = assignment_origin;

        return;
      }

      mk.variable_index.set(name, mk.variables.count());
      mk.variables.push(MakeVariable{
          String{cxt.scratch_allocator(), name},
          appended_value.clone_to(cxt.scratch_allocator()), assignment_origin,
          make_variable_flavor::Recursive
      });

      return;
    }

    let value_to_store = operator_character == ':'
                             ? expand(cxt, mk, trimmed_value, 0)
                             : String{cxt.scratch_allocator(), trimmed_value};

    if (let const current = mk.variable_index.find(name); current.has_value()) {
      MakeVariable &variable = mk.variables[*current.value()];

      variable.value  = steal(value_to_store);
      variable.origin = assignment_origin;
      variable.flavor = operator_character == ':'
                            ? make_variable_flavor::Simple
                            : make_variable_flavor::Recursive;

      return;
    }

    mk.variable_index.set(name, mk.variables.count());
    mk.variables.push(MakeVariable{
        String{cxt.scratch_allocator(), name},
        steal(value_to_store),
        assignment_origin,
        operator_character == ':' ? make_variable_flavor::Simple
                                  : make_variable_flavor::Recursive
    });

    return;
  }

  let value_to_store = operator_character == ':'
                           ? expand(cxt, mk, trimmed_value, 0)
                           : String{cxt.scratch_allocator(), trimmed_value};

  mk.variable_index.set(name, mk.variables.count());
  mk.variables.push(MakeVariable{
      String{cxt.scratch_allocator(), name},
      steal(value_to_store),
      assignment_origin,
      operator_character == ':' ? make_variable_flavor::Simple
                                : make_variable_flavor::Recursive
  });
}

static fn
ends_with_odd_backslash_run(StringView line) wontthrow -> bool
{
  return lexer::count_backslashes_before(line, line.length) % 2 == 1;
}

struct make_logical_line
{
  String         text;
  SourceLocation source_span;
};

/* memory: one String per logical line, copied from the source, in a list
           allocated from allocator. the caller frees the list.
   time:   O(S) for S source bytes. each physical line is copied once. */
static fn
join_continuations(StringView source,
                   u32        source_name_index,
                   Allocator  allocator) throws
    -> ArrayList<make_logical_line>
{
  let const physical = utils::split_lines(
      source, allocator, utils::line_terminator_mode::Preserve);
  ArrayList<make_logical_line> logical{allocator};
  usize                        i = 0;

  /* e.g. source = "x = a \\\n    b\n\tcmd \\\n\tc\n"; the physical lines are
     "x = a \", "    b", "\tcmd \", and "\tc".
       line 0 ends with an odd backslash run: drop it, add " ", and append
              trim("    b"), giving "x = a  b"
       line 2 is a recipe: keep the backslash, add "\n", and append "c" with the
              leading tab removed, giving "\tcmd \\\nc" */
  while (i < physical.count()) {
    let const raw          = physical[i].without_trailing_newline();
    let const source_start = static_cast<usize>(raw.data - source.data);
    usize     source_end   = source_start + raw.length;
    let       line         = String{allocator, raw};

    if (!raw.is_empty() && raw[0] == '\t') {
      while (ends_with_odd_backslash_run(line.view()) &&
             i + 1 < physical.count())
      {
        line += '\n';
        i++;
        let next = physical[i].without_trailing_newline();

        source_end = static_cast<usize>(next.data - source.data) + next.length;
        if (!next.is_empty() && next[0] == '\t') {
          next = next.substring(1);
        }

        line += next;
      }
    } else {
      while (ends_with_odd_backslash_run(line.view()) &&
             i + 1 < physical.count())
      {
        line.truncate(line.length() - 1);
        i++;

        let const next = physical[i].without_trailing_newline();

        source_end = static_cast<usize>(next.data - source.data) + next.length;
        line += ' ';
        line += trim(next);
      }
    }

    logical.push(make_logical_line{
        steal(line), SourceLocation{source_start, source_end - source_start,
                                    source_name_index}
    });
    i++;
  }

  return logical;
}

static fn
make_expansion_end(StringView       text,
                   usize            start_position,
                   ArrayList<char> &close_stack) throws -> Maybe<usize>
{
  if (start_position + 1 >= text.length || text[start_position] != '$' ||
      (text[start_position + 1] != '(' && text[start_position + 1] != '{'))
  {
    return None;
  }

  close_stack.clear();
  close_stack.push(text[start_position + 1] == '(' ? ')' : '}');
  usize position = start_position + 2;

  while (position < text.length && !close_stack.is_empty()) {
    if (text[position] == '$' && position + 1 < text.length &&
        (text[position + 1] == '(' || text[position + 1] == '{'))
    {
      close_stack.push(text[position + 1] == '(' ? ')' : '}');
      position += 2;
      continue;
    }

    let const current_closer = close_stack.back();

    if (text[position] == current_closer) {
      close_stack.pop_back();
      if (close_stack.is_empty()) {
        return position;
      }
    } else if ((current_closer == ')' && text[position] == '(') ||
               (current_closer == '}' && text[position] == '{'))
    {
      close_stack.push(current_closer);
    }

    position++;
  }

  return None;
}

static fn
leading_word(StringView text) wontthrow -> StringView
{
  usize start = 0;

  while (start < text.length && is_blank(text[start])) {
    start++;
  }

  usize end = start;

  while (end < text.length && !is_blank(text[end])) {
    end++;
  }

  return text.substring_of_length(start, end - start);
}

static fn
makefile_without_comment(StringView line, Allocator allocator) throws
    -> String
{
  let uncommented = String{allocator};

  for (usize line_position = 0; line_position < line.length; line_position++) {
    if (line[line_position] == '\\' && line_position + 1 < line.length &&
        line[line_position + 1] == '#')
    {
      uncommented.push('#');
      line_position++;
      continue;
    }

    if (line[line_position] == '#') break;
    uncommented.push(line[line_position]);
  }

  return uncommented;
}

static fn
split_conditional_arguments_at_top_level_comma(StringView  rest,
                                               StringView &first,
                                               StringView &second) wontthrow
    -> bool
{
  rest = trim(rest);
  if (!rest.is_empty() && (rest[0] == '"' || rest[0] == '\'')) {
    let const first_close = rest.substring(1).find_character(rest[0]);

    if (!first_close.has_value()) return false;
    first = rest.substring_of_length(1, *first_close);

    let const after_first = trim(rest.substring(*first_close + 2));

    if (after_first.is_empty() ||
        (after_first[0] != '"' && after_first[0] != '\''))
    {
      return false;
    }

    let const second_close =
        after_first.substring(1).find_character(after_first[0]);

    if (!second_close.has_value()) return false;
    second = after_first.substring_of_length(1, *second_close);

    return true;
  }

  if (rest.is_empty() || rest[0] != '(') {
    return false;
  }

  usize close = rest.length;

  while (close > 0 && rest[close - 1] != ')') {
    close--;
  }

  if (close <= 1) return false;

  let const    content = rest.substring_of_length(1, close - 2);
  usize        depth   = 0;
  Maybe<usize> comma   = None;

  for (usize k = 0; k < content.length; k++) {
    if (content[k] == '(') {
      depth++;
    } else if (content[k] == ')' && depth > 0) {
      depth--;
    } else if (content[k] == ',' && depth == 0) {
      comma = k;
      break;
    }
  }

  if (!comma.has_value()) return false;

  /* at this point: rest is trimmed and starts with '(', content is the text
     between the outer parentheses, and comma is the offset of the first
     top-level comma in content. */
  first  = trim(content.substring_of_length(0, *comma));
  second = trim(content.substring(*comma + 1));

  return true;
}

static fn
evaluate_conditional(EvalContext &cxt,
                     Makefile    &mk,
                     StringView   directive,
                     StringView   rest) throws -> bool
{
  if (directive == "ifdef" || directive == "ifndef") {
    let const name       = expand(cxt, mk, trim(rest), 0);
    bool      is_defined = false;

    if (const String *stored = mk.find_variable(name.view());
        stored != nullptr && !stored->is_empty())
    {
      is_defined = true;
    } else if (Maybe<String> from_env =
                   os::get_environment_variable(name.view());
               from_env.has_value() && !from_env->is_empty())
    {
      is_defined = true;
    }

    return directive == "ifdef" ? is_defined : !is_defined;
  }

  let first  = StringView{};
  let second = StringView{};

  if (!split_conditional_arguments_at_top_level_comma(rest, first, second))
    return false;
  let const expanded_first  = expand(cxt, mk, first, 0);
  let const expanded_second = expand(cxt, mk, second, 0);
  let const is_equal        = expanded_first.view() == expanded_second.view();

  return directive == "ifeq" ? is_equal : !is_equal;
}

struct conditional_state
{
  bool is_branch_active;
  bool was_any_branch_taken;
  bool is_parent_active;
};

struct MakeSourceFrame
{
  explicit MakeSourceFrame(ArrayList<make_logical_line> &&new_lines,
                           u32                            new_listed_source,
                           bool  new_should_list_source,
                           usize new_include_depth = 0)
      : lines(steal(new_lines)), include_depth(new_include_depth),
        listed_source_name_index(new_listed_source),
        should_list_source(new_should_list_source)
  {}

  ArrayList<make_logical_line> lines;
  usize                        line_position{0};
  usize                        include_depth{0};
  u32                          listed_source_name_index;
  bool                         should_list_source;
};

static fn
parse_makefile_into(EvalContext                     &cxt,
                    Makefile                        &mk,
                    ArrayList<make_source_document> &sources,
                    usize first_source_position) throws -> void
{
  let const saved_source_span = mk.active_source_span;

  defer { mk.active_source_span = saved_source_span; };

  ArrayList<usize>             current_rule_indices{cxt.scratch_allocator()};
  ArrayList<usize>             current_pattern_indices{cxt.scratch_allocator()};
  ArrayList<conditional_state> conditionals{cxt.scratch_allocator()};

  let const do_is_active = [&]() -> bool {
    return conditionals.is_empty() || conditionals.back().is_branch_active;
  };

  let const do_append_recipe_line = [&](usize      index,
                                        StringView text) throws {
    if (mk.rules[index].should_replace_recipe) {
      mk.rules[index].should_replace_recipe = false;
      mk.rules[index].recipe_lines.clear();
      mk.rules[index].recipe_line_locations.clear();
      if (!cxt.execution_store().make_shell_suppressed())
        show_message("make: warning: the target '" + mk.rules[index].target +
                     "' replaces its earlier recipe");
    }

    mk.rules[index].recipe_lines.push_managed(text);
    mk.rules[index].recipe_line_locations.push(mk.active_source_span);
  };

  ArrayList<MakeSourceFrame> source_frames{cxt.scratch_allocator()};

  for (usize source_position = sources.count();
       source_position > first_source_position; source_position--)
    source_frames.push(MakeSourceFrame{
        join_continuations(sources[source_position - 1].source.view(),
                           sources[source_position - 1].source_name_index,
                           cxt.scratch_allocator()),
        sources[source_position - 1].source_name_index,
        first_source_position == 0});

  try {
    while (!source_frames.is_empty()) {
      MakeSourceFrame &source_frame = source_frames[source_frames.count() - 1];

      if (source_frame.should_list_source) {
        let listed_assignment = String{cxt.scratch_allocator(), "="};

        source_frame.should_list_source = false;
        if (let const name =
                source_name_at(source_frame.listed_source_name_index);
            name.has_value())
        {
          listed_assignment += *name;
        }

        apply_assignment(cxt, mk, "MAKEFILE_LIST+", listed_assignment.view());
      }

      if (source_frame.line_position == source_frame.lines.count()) {
        source_frames.pop_back();
        continue;
      }

      const make_logical_line &logical =
          source_frame.lines[source_frame.line_position++];

      mk.active_source_span = logical.source_span;

      let line = logical.text.view();

      if (!line.is_empty() && line[0] == '\t') {
        if (do_is_active()) {
          for (usize index : current_rule_indices) {
            do_append_recipe_line(index, line.substring(1));
          }

          for (usize index : current_pattern_indices) {
            mk.pattern_rules[index].rule.recipe_lines.push_managed(
                line.substring(1));
            mk.pattern_rules[index].rule.recipe_line_locations.push(
                logical.source_span);
          }
        }

        continue;
      }

      let uncommented = makefile_without_comment(line, cxt.scratch_allocator());

      line = uncommented.view();

      let const trimmed = trim(line);

      if (trimmed.is_empty()) continue;

      let const directive = leading_word(trimmed);

      if (CONDITIONAL_DIRECTIVES.contains(directive)) {
        let const is_parent_active = do_is_active();
        let const is_taken =
            is_parent_active &&
            evaluate_conditional(cxt, mk, directive,
                                 trimmed.substring(directive.length));
        conditionals.push(
            conditional_state{is_taken, is_taken, is_parent_active});
        continue;
      }

      if (directive == "else") {
        if (!conditionals.is_empty()) {
          conditional_state &top  = conditionals[conditionals.count() - 1];
          let const          rest = trim(trimmed.substring(directive.length));
          let const          else_directive = leading_word(rest);
          if (CONDITIONAL_DIRECTIVES.contains(else_directive)) {
            let const is_taken =
                top.is_parent_active && !top.was_any_branch_taken &&
                evaluate_conditional(cxt, mk, else_directive,
                                     rest.substring(else_directive.length));
            top.is_branch_active = is_taken;
            if (is_taken) top.was_any_branch_taken = true;
          } else {
            top.is_branch_active =
                top.is_parent_active && !top.was_any_branch_taken;
            top.was_any_branch_taken = true;
          }
        }

        continue;
      }

      if (directive == "endif") {
        if (!conditionals.is_empty()) conditionals.pop_back();
        continue;
      }

      if (directive == "define") {
        let const name = trim(trimmed.substring(directive.length));

        if (name.is_empty())
          throw ErrorWithLocation{logical.source_span,
                                  "A define line must specify a variable"};

        String value{cxt.scratch_allocator()};
        usize  define_depth  = 1;
        bool   is_first_line = true;

        while (source_frame.line_position < source_frame.lines.count()) {
          let const definition_line =
              source_frame.lines[source_frame.line_position++].text.view();
          let const definition_directive = leading_word(trim(definition_line));

          if (definition_directive == "define") {
            define_depth++;
          } else if (definition_directive == "endef") {
            define_depth--;
            if (define_depth == 0) break;
          }

          if (!is_first_line) value += '\n';
          is_first_line = false;
          value += definition_line;
        }

        if (define_depth != 0)
          throw ErrorWithLocation{logical.source_span,
                                  "The define directive is unterminated"};
        if (do_is_active()) {
          String assignment{cxt.scratch_allocator(), "="};
          assignment += value.view();
          apply_assignment(cxt, mk, name, assignment.view());
        }

        current_rule_indices.clear();
        current_pattern_indices.clear();
        continue;
      }

      if (!do_is_active()) {
        current_rule_indices.clear();
        current_pattern_indices.clear();
        continue;
      }

      if (directive == "include") {
        let const expanded_path =
            expand(cxt, mk, trim(trimmed.substring(directive.length)), 0);
        let const include_paths =
            split_words(expanded_path.view(), cxt.scratch_allocator());

        if (include_paths.is_empty()) {
          current_rule_indices.clear();
          current_pattern_indices.clear();
          continue;
        }

        let const include_depth = source_frame.include_depth + 1;

        if (include_depth >= 17)
          throw ErrorWithLocation{
              logical.source_span,
              "Makefile includes exceed the supported nesting depth"};
        /* at this point: include_paths holds at least one path, and
           include_depth is below 17. */
        current_rule_indices.clear();
        current_pattern_indices.clear();

        for (usize include_position = include_paths.count();
             include_position > 0; include_position--)
        {
          let const &include_path = include_paths[include_position - 1];
          let const  included_source =
              Path{include_path.view(), cxt.scratch_allocator()}
                  .read_entire_file();

          if (!included_source.has_value())
            throw ErrorWithLocation{
                logical.source_span,
                "Unable to read the included makefile '" + include_path +
                    "': " + os::last_system_error_message()};
          sources.push(
              make_source_document{steal(*included_source),
                                   intern_source_name(include_path.view())});
          source_frames.push(MakeSourceFrame{
              join_continuations(sources.back().source.view(),
                                 sources.back().source_name_index,
                                 cxt.scratch_allocator()),
              sources.back().source_name_index, true, include_depth});
        }

        continue;
      }

      let expanded_statement = String{cxt.scratch_allocator()};
      let statement          = trimmed;

      if (directive == "override")
        statement = trim(statement.substring(directive.length));

      let const statement_word = leading_word(statement);

      if (statement_word == "undefine") {
        let const names = expand(
            cxt, mk, trim(statement.substring(statement_word.length)), 0);

        for (let const &name :
             split_words(names.view(), cxt.scratch_allocator()))
          if (!mk.command_variable_names.find(name.view()).has_value())
            mk.remove_variable(name.view());

        current_rule_indices.clear();
        current_pattern_indices.clear();
        continue;
      }

      if (statement_word == "unexport") {
        let const names = trim(statement.substring(statement_word.length));

        for (let const &name : split_words(names, cxt.scratch_allocator())) {
          mk.exported_variable_names.erase(name.view());
          mk.unexported_variable_names.set(name.view(), true);
        }

        current_rule_indices.clear();
        current_pattern_indices.clear();
        continue;
      }

      if (statement_word == "export") {
        let const after_export =
            trim(statement.substring(statement_word.length));

        if (after_export.is_empty()) {
          current_rule_indices.clear();
          current_pattern_indices.clear();
          continue;
        }

        if (!after_export.find_character('=').has_value()) {
          for (let const &name :
               split_words(after_export, cxt.scratch_allocator()))
          {
            mk.exported_variable_names.set(name.view(), true);
            mk.unexported_variable_names.erase(name.view());
          }

          current_rule_indices.clear();
          current_pattern_indices.clear();
          continue;
        }

        let const exported_name = assignment_variable_name(after_export);

        if (!exported_name.is_empty()) {
          mk.exported_variable_names.set(exported_name, true);
          mk.unexported_variable_names.erase(exported_name);
        }

        statement = after_export;
      }

      if (statement.length >= 2 && statement[0] == '$' &&
          (statement[1] == '(' || statement[1] == '{'))
      {
        let const raw_colon  = first_colon_not_followed_by_equals(statement);
        let const raw_equals = find_outside_make_references(statement, '=');
        let const is_assignment =
            raw_equals.has_value() &&
            (!raw_colon.has_value() || *raw_equals < *raw_colon);

        if (!is_assignment) {
          /* an inline recipe waits for its automatic variables. */
          let const semicolon = find_outside_make_references(statement, ';');

          expanded_statement =
              expand(cxt, mk,
                     semicolon.has_value()
                         ? statement.substring_of_length(0, *semicolon)
                         : statement,
                     0);
          if (semicolon.has_value()) {
            expanded_statement += statement.substring(*semicolon);
          }

          statement = trim(expanded_statement.view());
        }

        if (statement.is_empty()) {
          current_rule_indices.clear();
          current_pattern_indices.clear();
          continue;
        }
      }

      let const colon  = first_colon_not_followed_by_equals(statement);
      let const equals = find_outside_make_references(statement, '=');
      let const is_rule =
          colon.has_value() && (!equals.has_value() || *colon < *equals);

      if (is_rule) {
        let const is_double_colon =
            *colon + 1 < statement.length && statement[*colon + 1] == ':';
        let const after_colon =
            statement.substring(*colon + (is_double_colon ? 2 : 1));

        let const targets =
            expand(cxt, mk, trim(statement.substring_of_length(0, *colon)), 0);

        if (is_target_variable_assignment(after_colon)) {
          current_rule_indices.clear();
          current_pattern_indices.clear();

          for (let const &target : split_make_file_words(
                   targets.view(), true, cxt.scratch_allocator()))
          {
            MakeRule *rule = mk.find_mutable_rule(target.view());

            if (rule == nullptr) {
              MakeRule fresh{cxt.scratch_allocator()};
              fresh.has_rule_header = false;
              fresh.target          = target.clone();
              rule                  = &mk.rules[mk.add_rule(steal(fresh))];
            }

            rule->variable_assignments.push_managed(trim(after_colon));
          }

          continue;
        }

        let prerequisite_text = after_colon;
        let inline_recipe     = StringView{};

        if (let const semicolon =
                find_outside_make_references(after_colon, ';');
            semicolon.has_value())
        {
          prerequisite_text = after_colon.substring_of_length(0, *semicolon);
          inline_recipe     = trim(after_colon.substring(*semicolon + 1));
        }

        let const static_colon =
            first_colon_not_followed_by_equals(prerequisite_text);
        let static_pattern = MakePattern{cxt.scratch_allocator()};

        if (static_colon.has_value()) {
          let const pattern_text = expand(
              cxt, mk,
              trim(prerequisite_text.substring_of_length(0, *static_colon)), 0);

          static_pattern =
              parse_make_pattern(pattern_text.view(), cxt.scratch_allocator());
          prerequisite_text = prerequisite_text.substring(*static_colon + 1);
        }

        let const prerequisites = expand(cxt, mk, prerequisite_text, 0);

        current_rule_indices.clear();
        current_pattern_indices.clear();

        for (let const &target : split_make_file_words(targets.view(), true,
                                                       cxt.scratch_allocator()))
        {
          let parsed_target =
              parse_make_pattern(target.view(), cxt.scratch_allocator());
          let normalized_target = parsed_target.prefix.clone();

          if (parsed_target.has_wildcard) {
            normalized_target.push('%');
            normalized_target += parsed_target.suffix.view();
          }

          let new_prerequisites = split_make_file_words(
              prerequisites.view(), false, cxt.scratch_allocator());
          let static_stem = String{cxt.scratch_allocator()};

          if (static_colon.has_value()) {
            let const stem = match_make_pattern(static_pattern, target.view());

            if (!stem.has_value() || !static_pattern.has_wildcard) {
              throw ErrorWithLocation{
                  mk.active_source_span,
                  "The target '" + target +
                      "' does not match the pattern of its static rule"};
            }

            static_stem = String{cxt.scratch_allocator(), *stem};

            for (String &prerequisite : new_prerequisites) {
              let substituted = String{cxt.scratch_allocator()};

              append_make_replacement(substituted, prerequisite.view(), *stem,
                                      true);
              prerequisite = steal(substituted);
            }

            parsed_target.has_wildcard = false;
          }

          if (let const special_target =
                  SPECIAL_TARGETS.find(normalized_target.view());
              special_target.has_value())
          {
            switch (*special_target) {
            case make_special_target::Phony:
              for (let const &phony : new_prerequisites)
                mk.phony_targets.set(phony.view(), true);

              continue;
            case make_special_target::Ignore:
              if (new_prerequisites.is_empty())
                mk.should_ignore_errors = true;
              else
                for (let const &ignored : new_prerequisites)
                  mk.ignored_targets.set(ignored.view(), true);

              break;

            case make_special_target::Silent:
              if (new_prerequisites.is_empty())
                mk.is_silent = true;
              else
                for (let const &silent : new_prerequisites)
                  mk.silent_targets.set(silent.view(), true);

              break;

            case make_special_target::Precious:
              if (new_prerequisites.is_empty())
                mk.is_every_target_precious = true;
              else
                for (let const &precious : new_prerequisites)
                  mk.precious_targets.set(precious.view(), true);

              break;

            case make_special_target::Suffixes:
              if (new_prerequisites.is_empty()) {
                mk.suffixes.clear();
              } else {
                for (let const &suffix : new_prerequisites)
                  if (!mk.suffixes.find(suffix.view()).has_value())
                    mk.suffixes.push(suffix.clone());
              }

              break;

            default: break;
            }
          }

          let is_inference_rule = false;

          if (!normalized_target.view().find_character('/').has_value())
            for (let const &source_suffix : mk.suffixes) {
              if (normalized_target.view() == source_suffix.view()) {
                is_inference_rule = true;
                break;
              }

              if (!normalized_target.view().starts_with(source_suffix.view()))
                continue;

              let const target_suffix = normalized_target.view().substring(
                  source_suffix.view().length);

              for (let const &known_suffix : mk.suffixes)
                if (target_suffix == known_suffix.view()) {
                  is_inference_rule = true;
                  break;
                }

              if (is_inference_rule) break;
            }

          if (mk.default_goal.is_empty() && normalized_target[0] != '.' &&
              !parsed_target.has_wildcard &&
              !SPECIAL_TARGETS.find(normalized_target.view()).has_value() &&
              !is_inference_rule)
          {
            mk.default_goal = normalized_target.clone();
          }

          if (!parsed_target.has_wildcard)
            if (MakeRule *existing =
                    mk.find_mutable_rule(normalized_target.view());
                existing != nullptr)
            {
              let const has_rule_header = existing->has_rule_header;

              if (has_rule_header &&
                  existing->is_double_colon != is_double_colon)
              {
                throw ErrorWithLocation{
                    mk.active_source_span,
                    "The target '" + target +
                        "' mixes single-colon and double-colon rules"};
              }

              existing->has_rule_header = true;
              existing->is_double_colon = is_double_colon;

              if (has_rule_header && is_double_colon) {
                let const existing_index =
                    static_cast<usize>(existing - mk.rules.begin());
                MakeRule sibling{cxt.scratch_allocator()};

                sibling.target          = normalized_target.clone();
                sibling.static_stem     = steal(static_stem);
                sibling.is_double_colon = true;

                for (String &prerequisite : new_prerequisites) {
                  sibling.prerequisites.push(steal(prerequisite));
                  sibling.prerequisite_line_locations.push(
                      mk.active_source_span);
                }

                mk.rules.push(steal(sibling));
                mk.rules[existing_index].double_colon_rule_indices.push(
                    mk.rules.count() - 1);
                current_rule_indices.push(mk.rules.count() - 1);
                continue;
              }

              if (is_inference_rule) {
                existing->prerequisites.clear();
                existing->prerequisite_line_locations.clear();
                existing->recipe_lines.clear();
                existing->recipe_line_locations.clear();
              } else if (!existing->recipe_lines.is_empty()) {
                existing->should_replace_recipe = true;
              }

              if (static_colon.has_value()) {
                existing->static_stem = steal(static_stem);
              }

              for (String &prerequisite : new_prerequisites) {
                existing->prerequisites.push(steal(prerequisite));
                existing->prerequisite_line_locations.push(
                    mk.active_source_span);
              }

              current_rule_indices.push(
                  static_cast<usize>(existing - mk.rules.begin()));
              continue;
            }

          if (parsed_target.has_wildcard) {
            MakePatternRule pattern_rule{cxt.scratch_allocator()};

            pattern_rule.rule.target        = target.clone();
            pattern_rule.rule.prerequisites = steal(new_prerequisites);
            pattern_rule.pattern            = steal(parsed_target);
            mk.pattern_rules.push(steal(pattern_rule));
            current_pattern_indices.push(mk.pattern_rules.count() - 1);
          } else {
            MakeRule rule{cxt.scratch_allocator()};

            rule.target          = steal(normalized_target);
            rule.static_stem     = steal(static_stem);
            rule.is_double_colon = is_double_colon;

            for (String &prerequisite : new_prerequisites) {
              rule.prerequisites.push(steal(prerequisite));
              rule.prerequisite_line_locations.push(mk.active_source_span);
            }

            current_rule_indices.push(mk.add_rule(steal(rule)));
          }
        }

        if (!inline_recipe.is_empty()) {
          for (usize index : current_rule_indices) {
            do_append_recipe_line(index, inline_recipe);
          }

          for (usize index : current_pattern_indices) {
            mk.pattern_rules[index].rule.recipe_lines.push_managed(
                inline_recipe);
            mk.pattern_rules[index].rule.recipe_line_locations.push(
                mk.active_source_span);
          }
        }

        continue;
      }

      if (equals.has_value()) {
        let const expanded_name =
            expand(cxt, mk, statement.substring_of_length(0, *equals), 0);

        apply_assignment(cxt, mk, expanded_name.view(),
                         statement.substring(*equals), false,
                         directive == "override");
        current_rule_indices.clear();
        current_pattern_indices.clear();
      }
    }
  } catch (const ErrorBase &error) {
    relocate_if_unlocated(error, mk.active_source_span);
  }
}

/* memory: the makefile tables are allocated in cxt.scratch_allocator(), so
           they are released with the scratch arena.
   time:   O(P^2 * K) for the pattern cancellation loop, with P pattern rules
           and K prerequisites per rule. parsing the sources adds the cost of
           parse_makefile_into(). */
static fn
parse_makefile(EvalContext                     &cxt,
               ArrayList<make_source_document> &sources,
               const ArrayList<String>         &command_assignments,
               make_runtime_flags              &flags,
               String                          &makeflags,
               StringView                       command_goals = {},
               StringView                       make_level    = {}) throws -> Makefile
{
  Makefile mk{cxt.scratch_allocator()};

  mk.source_documents          = &sources;
  mk.is_environment_overriding = flags.is_environment_overriding;

  let const do_define_initial_variable = [&](StringView name, StringView value,
                                             make_variable_origin origin,
                                             make_variable_flavor flavor) {
    mk.variable_index.set(name, mk.variables.count());
    mk.variables.push(MakeVariable{
        String{cxt.scratch_allocator(), name },
        String{cxt.scratch_allocator(), value},
        origin, flavor
    });
  };

  if (!makeflags.is_empty()) {
    do_define_initial_variable("MAKEFLAGS", makeflags.view(),
                               make_variable_origin::Environment,
                               make_variable_flavor::Recursive);
  }

  if (!command_goals.is_empty()) {
    do_define_initial_variable("MAKECMDGOALS", command_goals,
                               make_variable_origin::Default,
                               make_variable_flavor::Simple);
  }

  if (!make_level.is_empty()) {
    do_define_initial_variable("MAKELEVEL", make_level,
                               make_variable_origin::Environment,
                               make_variable_flavor::Simple);
  }

  if (!flags.should_disable_builtin_rules)
    for (let const *suffix : {".o", ".c", ".y", ".l", ".a", ".sh", ".f", ".c~",
                              ".y~", ".l~", ".sh~", ".f~"})
      mk.suffixes.push_managed(suffix);

  for (let const &assignment : command_assignments) {
    let const equals = assignment.view().find_character('=');

    ASSERT(equals.has_value());
    apply_assignment(cxt, mk, assignment.view().substring_of_length(0, *equals),
                     assignment.view().substring(*equals), true);
  }

  parse_makefile_into(cxt, mk, sources, 0);

  ArrayList<MakePatternRule> retained_pattern_rules{cxt.scratch_allocator()};

  for (usize pattern_position = 0; pattern_position < mk.pattern_rules.count();
       pattern_position++)
  {
    MakePatternRule &pattern_rule = mk.pattern_rules[pattern_position];
    MakeRule        &pattern      = pattern_rule.rule;
    if (pattern.recipe_lines.is_empty()) continue;
    bool is_canceled = false;

    for (usize later_position = pattern_position + 1;
         later_position < mk.pattern_rules.count(); later_position++)
    {
      let const &later = mk.pattern_rules[later_position].rule;
      if (!later.recipe_lines.is_empty() ||
          later.target.view() != pattern.target.view() ||
          later.prerequisites.count() != pattern.prerequisites.count())
      {
        continue;
      }

      is_canceled = true;

      for (usize prerequisite_position = 0;
           prerequisite_position < pattern.prerequisites.count();
           prerequisite_position++)
        if (later.prerequisites[prerequisite_position].view() !=
            pattern.prerequisites[prerequisite_position].view())
        {
          is_canceled = false;
          break;
        }

      if (is_canceled) break;
    }

    if (!is_canceled) retained_pattern_rules.push(steal(pattern_rule));
  }

  mk.pattern_rules = steal(retained_pattern_rules);

  if (mk.find_variable_record(".DEFAULT_GOAL") != nullptr)
    mk.default_goal = expand_variable(cxt, mk, ".DEFAULT_GOAL", 0);
  if (mk.find_variable_record("MAKEFLAGS") != nullptr) {
    makeflags = expand_variable(cxt, mk, "MAKEFLAGS", 0);
    apply_makeflags(makeflags.view(), flags, cxt.scratch_allocator());
  }

  if (!flags.should_disable_builtin_rules) {
    for (let const &entry : BUILTIN_RULE_ENTRIES) {
      if (mk.find_rule(entry.target) != nullptr) {
        continue;
      }

      MakeRule rule{cxt.scratch_allocator()};
      rule.target = String{rule.target.allocator(), entry.target};

      for (let const *recipe_line : entry.recipe_lines) {
        if (recipe_line == nullptr) {
          break;
        }

        rule.recipe_lines.push_managed(recipe_line);
        rule.recipe_line_locations.push(SourceLocation{});
      }

      mk.add_rule(steal(rule));
    }
  }

  return mk;
}

struct saved_recipe_environment
{
  String        name;
  Maybe<String> old_value;
};

struct make_build_options
{
  bool should_always_make;
  bool is_query;
  bool should_ignore_errors;
  bool should_keep_going;
  bool is_dry_run;
  bool is_print_database;
  bool is_silent;
  bool should_touch;
};

/* A pattern rule applies once along one chain of targets, which bounds a chain
   through a rule such as %: %.c. A negative answer reached while a rule was
   excluded is not cached, because that rule can apply on another chain. */
struct MakeSupplySearch
{
  explicit MakeSupplySearch(Allocator allocator)
      : active_targets(allocator), supplyability_cache(allocator),
        active_pattern_rule_positions(allocator)
  {}

  StringMap<bool>  active_targets;
  StringMap<bool>  supplyability_cache;
  ArrayList<usize> active_pattern_rule_positions;
  bool             did_exclude_candidate{false};
};

static fn
is_make_target_supplyable(EvalContext      &cxt,
                          Makefile         &mk,
                          StringView        goal,
                          MakeSupplySearch &search) throws -> bool
{
  let &active_targets      = search.active_targets;
  let &supplyability_cache = search.supplyability_cache;

  if (search.active_pattern_rule_positions.is_empty()) {
    search.did_exclude_candidate = false;
  }

  if (active_targets.find(goal).has_value()) {
    search.did_exclude_candidate = true;

    return false;
  }

  if (let const cached = supplyability_cache.find(goal); cached.has_value())
    return *cached.value();
  if (Path{goal, cxt.scratch_allocator()}.exists() ||
      mk.find_rule(goal) != nullptr)
  {
    supplyability_cache.set(goal, true);

    return true;
  }

  active_targets.set(goal, true);
  defer { active_targets.erase(goal); };

  for (usize rule_position = 0; rule_position < mk.pattern_rules.count();
       rule_position++)
  {
    let const &pattern_rule = mk.pattern_rules[rule_position];
    let const &pattern      = pattern_rule.rule;

    if (pattern.recipe_lines.is_empty()) continue;
    let const stem = match_make_pattern(pattern_rule.pattern, goal);

    if (!stem.has_value()) continue;

    if (search.active_pattern_rule_positions.find(rule_position).has_value()) {
      search.did_exclude_candidate = true;
      continue;
    }

    search.active_pattern_rule_positions.push(rule_position);
    defer { search.active_pattern_rule_positions.pop_back(); };

    bool has_supplyable_prerequisites = true;

    for (let const &prerequisite : pattern.prerequisites) {
      let substituted = String{cxt.scratch_allocator()};

      append_make_replacement(substituted, prerequisite.view(), *stem, true);
      let const expanded = expand(cxt, mk, substituted.view(), 0);

      for (let const &word : split_make_file_words(expanded.view(), true,
                                                   cxt.scratch_allocator()))
        if (word.view() != "|" &&
            !is_make_target_supplyable(cxt, mk, word.view(), search))
        {
          has_supplyable_prerequisites = false;
          break;
        }

      if (!has_supplyable_prerequisites) break;
    }

    if (has_supplyable_prerequisites) {
      supplyability_cache.set(goal, true);

      return true;
    }
  }

  StringView target_suffix;

  for (let const &suffix : mk.suffixes) {
    let const candidate = suffix.view();
    if (goal.length >= candidate.length &&
        goal.substring(goal.length - candidate.length) == candidate)
    {
      target_suffix = candidate;
      break;
    }
  }

  for (let const &source_suffix_string : mk.suffixes) {
    let rule_name = source_suffix_string.clone();

    rule_name += target_suffix;
    if (mk.find_rule(rule_name.view()) == nullptr) continue;

    let source =
        String{cxt.scratch_allocator(),
               goal.substring_of_length(0, goal.length - target_suffix.length)};

    source += source_suffix_string.view();
    if (is_make_target_supplyable(cxt, mk, source.view(), search)) {
      supplyability_cache.set(goal, true);

      return true;
    }
  }

  if (!search.did_exclude_candidate) supplyability_cache.set(goal, false);

  return false;
}

static fn
find_prerequisite_line_location(const Makefile       &mk,
                                const make_dependent &dependent,
                                StringView            goal) wontthrow -> SourceLocation
{
  if (!dependent.rule_index.has_value()) return SourceLocation{};

  let const &rule = mk.rules[*dependent.rule_index];

  for (usize index = 0; index < rule.prerequisites.count(); index++) {
    if (rule.prerequisites[index].view() == goal) {
      return rule.prerequisite_line_locations[index];
    }
  }

  return SourceLocation{};
}

static fn
show_located_make_error(EvalContext             &cxt,
                        const Makefile          &mk,
                        const ErrorWithLocation &error) throws -> bool
{
  if (mk.source_documents == nullptr) return false;

  for (let const &document : *mk.source_documents) {
    if (document.source_name_index != error.location().source_name_index) {
      continue;
    }

    show_message(error.to_string(document.source.view(), &cxt));

    return true;
  }

  return false;
}

static fn
build_target(const ExecContext        &ec,
             EvalContext              &cxt,
             Makefile                 &mk,
             StringView                goal,
             const make_dependent     &dependent,
             StringMap<bool>          &active_targets,
             StringMap<bool>          &completed_target_results,
             const make_build_options &options,
             Maybe<usize>              double_colon_rule_index = None) throws -> bool
{
  static constexpr usize MAX_ACTIVE_TARGET_COUNT = 4096;

  if (let const result = completed_target_results.find(goal);
      result.has_value() && !double_colon_rule_index.has_value())
  {
    return *result.value();
  }

  if (active_targets.count() >= MAX_ACTIVE_TARGET_COUNT ||
      os::is_stack_nearly_exhausted())
  {
    throw Error{
        "The dependency chain of '" + String{cxt.scratch_allocator(), goal}
          +
        "' is too deep to build"
    };
  }

  if (active_targets.find(goal).has_value())
    throw Error{
        "The target '" + String{cxt.scratch_allocator(), goal}
          +
        "' is part of a dependency cycle"
    };

  ArrayList<String>         recipe_lines{cxt.scratch_allocator()};
  ArrayList<SourceLocation> recipe_locations{cxt.scratch_allocator()};
  ArrayList<String>         prerequisites{cxt.scratch_allocator()};
  ArrayList<String>         target_assignments{cxt.scratch_allocator()};
  ArrayList<String>         explicit_prerequisites{cxt.scratch_allocator()};
  String                    target_stem{cxt.scratch_allocator()};

  let const do_take_recipe = [&](const MakeRule &rule) throws {
    recipe_lines.clear();
    recipe_locations.clear();

    for (usize index = 0; index < rule.recipe_lines.count(); index++) {
      recipe_lines.push(rule.recipe_lines[index].clone());
      recipe_locations.push(rule.recipe_line_locations[index]);
    }
  };
  String          inferred_first_prerequisite{cxt.scratch_allocator()};
  const MakeRule *explicit_rule = double_colon_rule_index.has_value()
                                      ? &mk.rules[*double_colon_rule_index]
                                      : mk.find_rule(goal);

  if (explicit_rule != nullptr && !double_colon_rule_index.has_value() &&
      !explicit_rule->double_colon_rule_indices.is_empty())
  {
    ArrayList<usize> rule_indices{cxt.scratch_allocator()};

    rule_indices.push(static_cast<usize>(explicit_rule - mk.rules.begin()));

    for (let const index : explicit_rule->double_colon_rule_indices)
      rule_indices.push(index);

    bool was_remade = false;

    for (let const index : rule_indices)
      was_remade |=
          build_target(ec, cxt, mk, goal, dependent, active_targets,
                       completed_target_results, options, Maybe<usize>{index});

    completed_target_results.set(goal, was_remade);

    return was_remade;
  }

  bool has_explicit_rule = explicit_rule != nullptr;
  bool is_double_colon_rule =
      explicit_rule != nullptr && explicit_rule->is_double_colon;
  String automatic_target{cxt.scratch_allocator(), goal};
  String archive_member{cxt.scratch_allocator()};

  if (let const open = goal.find_character('('); open.has_value() &&
                                                 goal.length > *open + 1 &&
                                                 goal[goal.length - 1] == ')')
  {
    automatic_target =
        String{cxt.scratch_allocator(), goal.substring_of_length(0, *open)};
    archive_member =
        String{cxt.scratch_allocator(),
               goal.substring_of_length(*open + 1, goal.length - *open - 2)};
  }

  let explicit_rule_index = Maybe<usize>{};

  if (explicit_rule != nullptr) {
    explicit_rule_index = static_cast<usize>(explicit_rule - mk.rules.begin());

    for (let const &prerequisite : explicit_rule->prerequisites)
      explicit_prerequisites.push(prerequisite.clone());

    do_take_recipe(*explicit_rule);
    target_stem = explicit_rule->static_stem.clone();

    for (let const &prerequisite : explicit_prerequisites) {
      let const expanded = expand(cxt, mk, prerequisite.view(), 0);

      for (let const &word : split_make_file_words(expanded.view(), true,
                                                   cxt.scratch_allocator()))
      {
        let const matches = has_make_glob_character(word.view())
                                ? expand_make_glob(cxt, word.view())
                                : ArrayList<String>{cxt.scratch_allocator()};

        if (matches.is_empty()) {
          prerequisites.push(word.clone());
          continue;
        }

        for (let const &match : matches)
          prerequisites.push(match.clone());
      }
    }
  }

  if (recipe_lines.is_empty()) {
    MakeSupplySearch  supply_search{cxt.scratch_allocator()};
    ArrayList<String> inferred_prerequisites{cxt.scratch_allocator()};
    usize             best_stem_length   = ~usize{0};
    let const         pattern_rule_count = mk.pattern_rules.count();

    for (usize pattern_rule_position = 0;
         pattern_rule_position < pattern_rule_count; pattern_rule_position++)
    {
      let const &stored_pattern_rule = mk.pattern_rules[pattern_rule_position];

      if (stored_pattern_rule.rule.recipe_lines.is_empty()) continue;

      let const stem = match_make_pattern(stored_pattern_rule.pattern, goal);

      if (!stem.has_value() || stem->length >= best_stem_length) {
        continue;
      }

      MakePatternRule pattern_rule{cxt.scratch_allocator()};

      pattern_rule.pattern.prefix = stored_pattern_rule.pattern.prefix.clone();
      pattern_rule.pattern.suffix = stored_pattern_rule.pattern.suffix.clone();
      pattern_rule.pattern.has_wildcard =
          stored_pattern_rule.pattern.has_wildcard;

      for (let const &prerequisite : stored_pattern_rule.rule.prerequisites)
        pattern_rule.rule.prerequisites.push(prerequisite.clone());

      for (let const &recipe : stored_pattern_rule.rule.recipe_lines)
        pattern_rule.rule.recipe_lines.push(recipe.clone());

      for (let const location : stored_pattern_rule.rule.recipe_line_locations)
        pattern_rule.rule.recipe_line_locations.push(location);

      for (let const &assignment :
           stored_pattern_rule.rule.variable_assignments)
        pattern_rule.rule.variable_assignments.push(assignment.clone());

      let const &pattern = pattern_rule.rule;

      ArrayList<String> candidate{cxt.scratch_allocator()};
      bool              is_every_prerequisite_supplyable = true;

      for (let const &prerequisite : pattern.prerequisites) {
        let substituted = String{cxt.scratch_allocator()};

        append_make_replacement(substituted, prerequisite.view(), *stem, true);
        let const expanded = expand(cxt, mk, substituted.view(), 0);

        for (let const &word : split_make_file_words(expanded.view(), true,
                                                     cxt.scratch_allocator()))
        {
          if (word.view() != "|" &&
              !is_make_target_supplyable(cxt, mk, word.view(), supply_search))
          {
            is_every_prerequisite_supplyable = false;
            break;
          }

          candidate.push(word.clone());
        }

        if (!is_every_prerequisite_supplyable) break;
      }

      if (!is_every_prerequisite_supplyable) continue;

      best_stem_length = stem->length;
      inferred_first_prerequisite.clear();
      if (!candidate.is_empty() && candidate[0].view() != "|") {
        inferred_first_prerequisite = candidate[0].clone();
      }

      inferred_prerequisites.clear();

      for (String &prerequisite : candidate)
        inferred_prerequisites.push(steal(prerequisite));

      do_take_recipe(pattern);

      target_assignments.clear();

      for (let const &assignment : pattern.variable_assignments)
        target_assignments.push(assignment.clone());

      target_stem = String{cxt.scratch_allocator(), *stem};
    }

    for (String &prerequisite : inferred_prerequisites)
      prerequisites.push(steal(prerequisite));

    if (recipe_lines.is_empty()) {
      let const inference_target =
          archive_member.is_empty() ? goal : automatic_target.view();
      let target_suffix = StringView{};

      for (let const &suffix : mk.suffixes) {
        let const candidate = suffix.view();

        if (inference_target.length >= candidate.length &&
            inference_target.substring(inference_target.length -
                                       candidate.length) == candidate)
        {
          target_suffix = candidate;
          break;
        }
      }

      for (let const &source_suffix_string : mk.suffixes) {
        let const source_suffix = source_suffix_string.view();
        let       rule_name     = source_suffix_string.clone();

        rule_name += target_suffix;
        let const *suffix_rule = mk.find_rule(rule_name.view());

        if (suffix_rule == nullptr) continue;

        String stem{cxt.scratch_allocator()};

        if (archive_member.is_empty()) {
          stem = String{cxt.scratch_allocator(),
                        inference_target.substring_of_length(
                            0, inference_target.length - target_suffix.length)};
        } else {
          let const member_path =
              Path{archive_member.view(), cxt.scratch_allocator()};
          let const member_extension = member_path.extension();

          stem = String{
              cxt.scratch_allocator(),
              archive_member.view().substring_of_length(
                  0, archive_member.view().length - member_extension.length)};
        }

        let source = stem.clone_to(cxt.scratch_allocator());

        source += source_suffix;
        if (!is_make_target_supplyable(cxt, mk, source.view(), supply_search))
          continue;

        inferred_first_prerequisite = source.clone();
        prerequisites.push(steal(source));
        do_take_recipe(*suffix_rule);

        target_stem = stem.clone();
        break;
      }
    }

    if (recipe_lines.is_empty() && !has_explicit_rule) {
      if (const MakeRule *fallback = mk.find_rule(".DEFAULT");
          fallback != nullptr)
      {
        do_take_recipe(*fallback);

        inferred_first_prerequisite = String{cxt.scratch_allocator(), goal};
      } else {
        if (Path{goal, cxt.scratch_allocator()}.exists()) {
          completed_target_results.set(goal, false);

          return false;
        }

        let message = String{cxt.scratch_allocator(),
                             "There is no rule to make the target '"};

        message += goal;
        message += '\'';

        if (dependent.goal.is_empty()) throw Error{message};

        message += ", which '";
        message += dependent.goal;
        message += "' needs";
        LOG(Info, "the target '%.*s' needs the missing target '%.*s'",
            static_cast<int>(dependent.goal.length), dependent.goal.data,
            static_cast<int>(goal.length), goal.data);

        let const dependent_location =
            find_prerequisite_line_location(mk, dependent, goal);

        if (dependent_location.length == 0) throw Error{message};

        let located = ErrorWithLocation{dependent_location, message.view()};

        located.set_command_status(2);

        throw located;
      }
    }
  }

  if (target_stem.is_empty()) {
    let const stem_source = archive_member.is_empty() ? automatic_target.view()
                                                      : archive_member.view();

    for (let const &suffix : mk.suffixes) {
      let const suffix_text = suffix.view();

      if (stem_source.length <= suffix_text.length ||
          stem_source.substring(stem_source.length - suffix_text.length) !=
              suffix_text)
      {
        continue;
      }

      target_stem = String{cxt.scratch_allocator(),
                           stem_source.substring_of_length(
                               0, stem_source.length - suffix_text.length)};
      break;
    }
  }

  let saved_variables =
      ArrayList<MakeVariableSnapshot>{cxt.scratch_allocator()};

  defer {
    for (usize i = saved_variables.count(); i-- > 0;) {
      restore_make_variable(mk, saved_variables[i], cxt.scratch_allocator());
    }
  };

  if (explicit_rule_index.has_value()) {
    let const &rule = double_colon_rule_index.has_value()
                          ? *mk.find_rule(goal)
                          : mk.rules[*explicit_rule_index];
    for (let const &assignment : rule.variable_assignments)
      target_assignments.push(assignment.clone());
  }

  for (let const &assignment : target_assignments) {
    let const name = assignment_variable_name(assignment.view());

    saved_variables.push(save_make_variable(mk, name, cxt.scratch_allocator()));
    let const equals = assignment.view().find_character('=');

    apply_assignment(cxt, mk, assignment.view().substring_of_length(0, *equals),
                     assignment.view().substring(*equals));
  }

  ArrayList<String> normal_prerequisites{cxt.scratch_allocator()};
  ArrayList<String> order_only_prerequisites{cxt.scratch_allocator()};
  bool              is_order_only_section = false;

  for (let const &prerequisite : prerequisites) {
    if (prerequisite.view() == "|") {
      is_order_only_section = true;
      continue;
    }

    if (is_order_only_section)
      order_only_prerequisites.push(prerequisite.clone());
    else
      normal_prerequisites.push(prerequisite.clone());
  }

  active_targets.set(goal, true);
  defer { active_targets.erase(goal); };

  let has_outdated_prerequisite = false;
  let did_prerequisite_fail     = false;

  let const prerequisite_dependent = make_dependent{goal, explicit_rule_index};

  let const do_build_prerequisite =
      [&](StringView prerequisite) throws -> bool {
    try {
      return build_target(ec, cxt, mk, prerequisite, prerequisite_dependent,
                          active_targets, completed_target_results, options);
    } catch (const InterruptErrorWithLocation &) {
      throw;
    } catch (const ErrorWithLocation &error) {
      if (!options.should_keep_going) throw;
      did_prerequisite_fail = true;
      if (!show_located_make_error(cxt, mk, error)) {
        report_soft_koshkit_error(ec, cxt, error.message().view());
      }
    } catch (Error &error) {
      if (!options.should_keep_going) throw;
      did_prerequisite_fail = true;
      report_soft_koshkit_error(ec, cxt, error.message().view());
    }

    return false;
  };

  for (let const &prerequisite : normal_prerequisites)
    has_outdated_prerequisite |= do_build_prerequisite(prerequisite.view());

  for (let const &prerequisite : order_only_prerequisites)
    unused(do_build_prerequisite(prerequisite.view()));

  if (did_prerequisite_fail)
    throw Error{
        "The target '" + String{cxt.scratch_allocator(), goal}
          +
        "' was not remade because a prerequisite failed"
    };

  let const target_path =
      Path{automatic_target.view(), cxt.scratch_allocator()};
  let const archive_member_time = archive_member.is_empty()
                                      ? Maybe<i64>{}
                                      : archive_member_modification_time(
                                            target_path, archive_member.view());
  let const was_target_existing = archive_member.is_empty()
                                      ? target_path.exists()
                                      : archive_member_time.has_value();
  let       is_out_of_date =
      options.should_always_make || mk.phony_targets.find(goal).has_value() ||
      !was_target_existing || has_outdated_prerequisite ||
      (is_double_colon_rule && normal_prerequisites.is_empty());

  if (!is_out_of_date)
    for (let const &prerequisite : normal_prerequisites) {
      let const prerequisite_path =
          Path{prerequisite.view(), cxt.scratch_allocator()};
      let is_prerequisite_newer = prerequisite_path.is_newer_than(target_path);

      if (!archive_member.is_empty()) {
        let const prerequisite_time = prerequisite_path.modification_time();

        is_prerequisite_newer = prerequisite_time.has_value() &&
                                *prerequisite_time > *archive_member_time;
      }

      if (!prerequisite_path.exists() || is_prerequisite_newer) {
        is_out_of_date = true;
        break;
      }
    }

  if (!is_out_of_date) {
    completed_target_results.set(goal, false);

    return false;
  }

  /* at this point: goal is in active_targets, every normal prerequisite was
     built or found up to date, and goal is out of date. */
  if (options.should_touch && !recipe_lines.is_empty()) {
    if (!options.is_silent)
      ec.print_to_stdout("touch " + String{cxt.scratch_allocator(), goal} +
                         "\n");
    if (!target_path.exists()) {
      let const fd = os::open_file_descriptor(automatic_target.view(),
                                              os::file_open_mode::Append);
      if (!fd.has_value())
        throw Error{
            "Unable to touch the target '" +
            String{cxt.scratch_allocator(), goal}
            + "'"
        };
      os::close_fd(*fd);
    }

    if (!os::touch_file_times(automatic_target.view()))
      throw Error{
          "Unable to touch the target '" +
          String{cxt.scratch_allocator(), goal}
          + "'"
      };
  }

  let const       first_prereq = !inferred_first_prerequisite.is_empty()
                                     ? inferred_first_prerequisite.view()
                                 : normal_prerequisites.is_empty()
                                     ? StringView{}
                                     : normal_prerequisites[0].view();
  StringMap<bool> seen_prerequisites{cxt.scratch_allocator()};
  String          all_prereqs{cxt.scratch_allocator()};
  String          repeated_prereqs{cxt.scratch_allocator()};
  String          newer_prereqs{cxt.scratch_allocator()};
  String          order_only_prereqs{cxt.scratch_allocator()};

  for (let const &prerequisite : order_only_prerequisites) {
    if (!order_only_prereqs.is_empty()) order_only_prereqs += ' ';
    order_only_prereqs += prerequisite.view();
  }

  for (let const &prerequisite : normal_prerequisites) {
    if (!repeated_prereqs.is_empty()) repeated_prereqs += ' ';
    repeated_prereqs += prerequisite.view();

    if (seen_prerequisites.find(prerequisite.view()).has_value()) continue;

    seen_prerequisites.set(prerequisite.view(), true);
    if (!all_prereqs.is_empty()) all_prereqs += ' ';
    all_prereqs += prerequisite.view();

    let const prerequisite_path =
        Path{prerequisite.view(), cxt.scratch_allocator()};
    let is_prerequisite_newer = prerequisite_path.is_newer_than(target_path);

    if (!archive_member.is_empty()) {
      let const prerequisite_time = prerequisite_path.modification_time();

      is_prerequisite_newer = archive_member_time.has_value() &&
                              prerequisite_time.has_value() &&
                              *prerequisite_time > *archive_member_time;
    }

    if (!was_target_existing || !prerequisite_path.exists() ||
        is_prerequisite_newer)
    {
      if (!newer_prereqs.is_empty()) newer_prereqs += ' ';
      newer_prereqs += prerequisite.view();
    }
  }

  struct automatic_variable_value
  {
    StringView name;
    StringView value;
  };

  const automatic_variable_value automatic_values[] = {
      {"@", automatic_target.view()  },
      {"%", archive_member.view()    },
      {"<", first_prereq             },
      {"^", all_prereqs.view()       },
      {"+", repeated_prereqs.view()  },
      {"?", newer_prereqs.view()     },
      {"|", order_only_prereqs.view()},
      {"*", target_stem.view()       },
  };

  let automatic_snapshots =
      ArrayList<MakeVariableSnapshot>{cxt.scratch_allocator()};

  automatic_snapshots.reserve(countof(automatic_values));

  for (let const &automatic : automatic_values) {
    automatic_snapshots.push(
        save_make_variable(mk, automatic.name, cxt.scratch_allocator()));
    set_scoped_make_variable(mk, automatic.name, automatic.value,
                             cxt.scratch_allocator());
  }

  defer {
    for (usize snapshot_position = automatic_snapshots.count();
         snapshot_position-- > 0;)
      restore_make_variable(mk, automatic_snapshots[snapshot_position],
                            cxt.scratch_allocator());
  };

  let const is_target_silent =
      options.is_silent || mk.silent_targets.find(goal).has_value();
  let const should_ignore_target_errors =
      options.should_ignore_errors || mk.ignored_targets.find(goal).has_value();

  os::file_status original_status{};
  let const       was_path_existing =
      os::stat_path(automatic_target.view(), original_status);
  let const was_path_missing =
      !was_path_existing && os::last_system_error_is_missing_file();

  for (usize recipe_index = 0; recipe_index < recipe_lines.count();
       recipe_index++)
  {
    let const &recipe               = recipe_lines[recipe_index];
    let const  recipe_location      = recipe_locations[recipe_index];
    let        body                 = recipe.view();
    bool       is_silent            = false;
    bool       should_ignore_errors = false;
    bool       should_force_run     = false;

    while (!body.is_empty() &&
           (body[0] == '@' || body[0] == '-' || body[0] == '+'))
    {
      if (body[0] == '@') is_silent = true;
      if (body[0] == '-') should_ignore_errors = true;
      if (body[0] == '+') should_force_run = true;
      body = body.substring(1);
    }

    should_force_run |= recipe_references_make_variable(body);

    if ((options.is_query || options.should_touch) && !should_force_run) {
      continue;
    }

    let const with_autos = substitute_automatic(
        body, automatic_target.view(), archive_member.view(), first_prereq,
        all_prereqs.view(), repeated_prereqs.view(), newer_prereqs.view(),
        order_only_prereqs.view(), target_stem.view(), cxt.scratch_allocator());
    let const expanded_command = expand(cxt, mk, with_autos.view(), 0);
    let       command_view     = expanded_command.view();

    /* a prefix can come from a variable such as $(Q). */
    while (!command_view.is_empty() &&
           (command_view[0] == '@' || command_view[0] == '-' ||
            command_view[0] == '+' || is_blank(command_view[0])))
    {
      if (command_view[0] == '@') is_silent = true;
      if (command_view[0] == '-') should_ignore_errors = true;
      if (command_view[0] == '+') should_force_run = true;
      command_view = command_view.substring(1);
    }

    let const command = String{cxt.scratch_allocator(), command_view};

    if (command.is_empty()) continue;
    if ((!is_silent && !is_target_silent) || options.is_dry_run) {
      ec.print_to_stdout(command + "\n");
    }

    if (options.is_dry_run && !should_force_run) {
      continue;
    }

    /* at this point: command is not empty, and should_force_run is set or no
       query, touch, or dry run option is active. */
    let const strict_toggles_off_scope = RuntimeStateScope{cxt};

    cxt.runtime_state().set_mood(mimic_mood::Posix);
    cxt.runtime_state().set_option(shell_option_id::Failglob, false);
    cxt.runtime_state().set_option(shell_option_id::Nounset, false);
    cxt.runtime_state().set_option(shell_option_id::Errexit, false);
    cxt.runtime_state().set_warning_level(0);

    let recipe_source = command.clone();

    if (const String *shell_value = mk.find_variable("SHELL");
        shell_value != nullptr)
    {
      let const shell = expand(
          cxt, mk, String{cxt.scratch_allocator(), shell_value->view()}.view(),
          0);

      if (!shell.is_empty()) {
        recipe_source = String{cxt.scratch_allocator()};
        append_shell_quoted_arg(recipe_source, shell.view());
        recipe_source += " -c ";
        append_shell_quoted_arg(recipe_source, command.view());
      }
    }

    /* the subshell opens on the recipe line, so a trace through it shows the
       recipe and not a line of its own. */
    let subshell_command = String{cxt.scratch_allocator(), "( "};

    subshell_command += recipe_source.view();
    subshell_command += "\n)";
    let const saved_terminal_exec =
        cxt.execution_store().is_terminal_exec_allowed();

    cxt.execution_store().is_terminal_exec_allowed() = false;
    defer {
      cxt.execution_store().is_terminal_exec_allowed() = saved_terminal_exec;
    };

    i32 status = 0;

    try {
      status = cxt.run_source(
          subshell_command.view(), "make",
          recipe_location.length != 0 ? recipe_location : ec.source_location(),
          StringView{"make"}, nullptr, nullptr, return_handling::Consume);
      if (os::INTERRUPT_REQUESTED || status == 130) {
        os::INTERRUPT_REQUESTED = 0;

        let interrupt_error = InterruptErrorWithLocation{ec.source_location()};

        interrupt_error.set_command_status(130);
        throw interrupt_error;
      }
    } catch (InterruptErrorWithLocation &interrupt_error) {
      os::file_status current_status{};
      if (!options.is_dry_run && !options.is_print_database &&
          !options.is_query && !mk.is_every_target_precious &&
          !mk.precious_targets.find(goal).has_value() &&
          os::stat_path(automatic_target.view(), current_status) &&
          os::file_type_letter(current_status.mode) != 'd' &&
          (was_path_missing ||
           (was_path_existing && archive_member.is_empty() &&
            !os::file_status_matches(original_status, current_status))))
      {
        unused(os::remove_file(automatic_target.view()));
      }

      interrupt_error.set_command_status(130);
      throw;
    }

    if (status != 0 && !should_ignore_errors && !should_ignore_target_errors) {
      if (was_path_missing && !mk.is_every_target_precious &&
          !mk.precious_targets.find(goal).has_value())
      {
        unused(os::remove_file(automatic_target.view()));
      }

      throw Error{
          "The recipe for the target '" +
          String{cxt.scratch_allocator(), goal}
          + "' failed with status " +
          String::from(status, cxt.scratch_allocator())
      };
    }
  }

  completed_target_results.set(goal, true);

  return true;
}

} /* namespace */

/* memory: logical lines, comment-stripped copies, nesting stack, and returned
           ranges use allocator. the caller owns the returned ranges. local
           heap storage is freed on return, while arena storage stays with its
           arena.
   time:   source and logical lines are scanned for recipes and shell functions.
           recipe membership uses binary search, then the R ranges are sorted
           in O(R log R). nested or unmatched expansions can rescan source
           suffixes, so their aggregate scan cost can be quadratic. */
fn
parse_makefile_shell_sources(StringView source,
                             Allocator  allocator) throws
    -> SortedArrayList<MakeShellSourceRange,
                       OrderComparator<MakeShellSourceRange>>
{
  let       ranges           = ArrayList<MakeShellSourceRange>{allocator};
  let const logical_lines    = join_continuations(source, 0, allocator);
  bool      has_current_rule = false;
  usize     define_depth     = 0;

  for (let const &logical : logical_lines) {
    let const line         = logical.text.view();
    let const trimmed_line = trim(line);
    let const directive    = leading_word(trimmed_line);

    if (define_depth != 0) {
      if (directive == "define")
        define_depth++;
      else if (directive == "endef")
        define_depth--;
      continue;
    }

    if (!line.is_empty() && line[0] == '\t') {
      if (has_current_rule) {
        usize     start_position = logical.source_span.position + 1;
        let const end_position   = static_cast<usize>(
            logical.source_span.position + logical.source_span.length);

        while (start_position < end_position &&
               (source[start_position] == '@' ||
                source[start_position] == '-' || source[start_position] == '+'))
        {
          start_position++;
        }

        if (start_position < end_position)
          ranges.push(MakeShellSourceRange{start_position, end_position,
                                           make_shell_source_kind::Recipe});
      }

      continue;
    }

    let const uncommented = makefile_without_comment(line, allocator);
    let const statement   = trim(uncommented.view());

    if (statement.is_empty()) continue;

    let const statement_directive = leading_word(statement);

    if (statement_directive == "define") {
      define_depth     = 1;
      has_current_rule = false;
      continue;
    }

    if (CONDITIONAL_DIRECTIVES.contains(statement_directive) ||
        RULE_ENDING_DIRECTIVES.contains(statement_directive))
    {
      has_current_rule = false;
      continue;
    }

    let const colon  = first_colon_not_followed_by_equals(statement);
    let const equals = statement.find_character('=');

    if (colon.has_value() && (!equals.has_value() || *colon < *equals)) {
      let const after_colon = statement.substring(*colon + 1);

      if (is_target_variable_assignment(after_colon)) {
        has_current_rule = false;
        continue;
      }

      has_current_rule = true;

      let const raw_line = source.substring_of_length(
          logical.source_span.position, logical.source_span.length);
      let const raw_colon = first_colon_not_followed_by_equals(raw_line);

      if (!raw_colon.has_value()) continue;

      usize code_end = raw_line.length;

      for (usize raw_position = 0; raw_position < raw_line.length;
           raw_position++)
      {
        if (raw_line[raw_position] == '\\' &&
            raw_position + 1 < raw_line.length &&
            raw_line[raw_position + 1] == '#')
        {
          raw_position++;
          continue;
        }

        if (raw_line[raw_position] == '#') {
          code_end = raw_position;
          break;
        }
      }

      let const semicolon =
          raw_line
              .substring_of_length(*raw_colon + 1, code_end - *raw_colon - 1)
              .find_character(';');

      if (!semicolon.has_value()) continue;
      usize start_position =
          logical.source_span.position + *raw_colon + 2 + *semicolon;
      let const end_position = static_cast<usize>(logical.source_span.position +
                                                  logical.source_span.length);

      while (start_position < end_position &&
             (source[start_position] == ' ' || source[start_position] == '\t'))
      {
        start_position++;
      }

      if (start_position < end_position)
        ranges.push(MakeShellSourceRange{start_position, end_position,
                                         make_shell_source_kind::Recipe});
      continue;
    }

    if (equals.has_value()) has_current_rule = false;
  }

  let const recipe_range_count = ranges.count();

  /* the recipe ranges are appended in source order, so the first
     recipe_range_count ranges are sorted by start_position for the binary
     search. the ShellFunction ranges appended later are not searched. */
  let const do_is_inside_recipe = [&](usize source_position) {
    usize lower = 0;
    usize upper = recipe_range_count;

    while (lower < upper) {
      let const  middle = lower + (upper - lower) / 2;
      let const &range  = ranges[middle];
      if (source_position < range.start_position)
        upper = middle;
      else if (source_position >= range.end_position)
        lower = middle + 1;
      else
        return true;
    }

    return false;
  };

  let   close_stack = ArrayList<char>{allocator};
  usize position    = 0;
  bool  is_comment  = false;

  while (position + 1 < source.length) {
    if (source[position] == '\n') {
      is_comment = false;
      position++;
      continue;
    }

    if (is_comment) {
      position++;
      continue;
    }

    if (source[position] == '#' && !do_is_inside_recipe(position) &&
        (position == 0 || source[position - 1] != '\\'))
    {
      is_comment = true;
      position++;
      continue;
    }

    if (source[position] != '$') {
      position++;
      continue;
    }

    if (source[position + 1] == '$') {
      position += 2;
      continue;
    }

    let const expansion_end = make_expansion_end(source, position, close_stack);

    if (!expansion_end.has_value()) {
      position++;
      continue;
    }

    let const expression_start = position + 2;
    usize     name_end         = expression_start;

    while (name_end < *expansion_end && !is_blank(source[name_end]) &&
           source[name_end] != ',')
    {
      name_end++;
    }

    if (source.substring_of_length(expression_start,
                                   name_end - expression_start) == "shell" &&
        name_end < *expansion_end && is_blank(source[name_end]))
    {
      usize body_start = name_end;

      while (body_start < *expansion_end && is_blank(source[body_start])) {
        body_start++;
      }

      if (!do_is_inside_recipe(body_start) && body_start < *expansion_end) {
        ranges.push(MakeShellSourceRange{
            body_start, *expansion_end, make_shell_source_kind::ShellFunction});
      }

      position = *expansion_end + 1;
      continue;
    }

    position += 2;
  }

  return steal(ranges).make_sorted(sort_order::ascending);
}

/* memory: the result String reserves one byte from heap_allocator() for each
           source byte in the range. the caller owns the result.
   time:   scans back to the first line start, then advances through the range.
           each dollar expansion scans for its end and rescans its line prefix.
           unmatched or out-of-range expansions can scan to the end of source.
           these repeated suffix and prefix scans can take quadratic work. */
fn
makefile_shell_analysis_source(StringView                  source,
                               const MakeShellSourceRange &range) throws
    -> String
{
  let analysis_source = String{heap_allocator()};

  analysis_source.reserve(range.end_position - range.start_position);
  let   close_stack         = ArrayList<char>{heap_allocator()};
  usize position            = range.start_position;
  usize line_start_position = range.start_position;
  char  quote_byte          = '\0';
  bool  is_escaped          = false;

  while (line_start_position > 0 && source[line_start_position - 1] != '\n')
    line_start_position--;

  while (position < range.end_position) {
    let const byte = source[position];

    if (byte != '$' || position + 1 >= range.end_position) {
      if (is_escaped) {
        is_escaped = false;
      } else if (byte == '\\' && quote_byte != '\'') {
        is_escaped = true;
      } else if (quote_byte == '\0' && (byte == '\'' || byte == '"')) {
        quote_byte = byte;
      } else if (byte == quote_byte) {
        quote_byte = '\0';
      }

      analysis_source.push(byte);
      if (byte == '\n') line_start_position = position + 1;
      position++;
      continue;
    }

    is_escaped = false;

    if (source[position + 1] == '$') {
      analysis_source.append(" $");
      position += 2;
      continue;
    }

    let const expansion_end = make_expansion_end(source, position, close_stack);
    let const is_expansion =
        expansion_end.has_value() && *expansion_end < range.end_position;
    let const end_position = is_expansion ? *expansion_end : position + 1;
    let const line_prefix  = source.substring_of_length(
        line_start_position, position - line_start_position);
    let const trimmed_prefix = trim(line_prefix);
    let const is_for_word_list =
        trimmed_prefix.starts_with("for ") &&
        line_prefix.find_substring(" in ").has_value() &&
        end_position - position >= 2;
    let const placeholder_length =
        is_expansion ? (is_for_word_list ? usize{3} : usize{2}) : usize{1};

    /* e.g. "for x in $(LIST); do :; done" has positions 9 through 15 replaced
       with "x y    ". the seven-byte replacement preserves the semicolon's
       position and gives the parser two loop words. */
    if (is_expansion) {
      analysis_source.append(is_for_word_list     ? "x y"
                             : quote_byte == '\0' ? ": "
                                                  : "x ");
    } else {
      analysis_source.push(quote_byte == '\0' ? ':' : 'x');
    }

    for (usize masked_position = position + placeholder_length;
         masked_position <= end_position; masked_position++)
    {
      let const byte = source[masked_position] == '\n' ? '\n' : ' ';

      analysis_source.push(byte);
      if (byte == '\n') line_start_position = masked_position + 1;
    }

    position = end_position + 1;
  }

  return analysis_source;
}

/* memory: make_sources owns each makefile source until return. the parse
           results and the argument lists are in cxt.scratch_allocator().
   time:   parse_makefile() over the total makefile source, one pass over
           mk.variables for the environment, then build_target() for each goal.
           each makefile read and the standard input read are I/O. */
fn
Make::execute(const ExecContext               &ec,
              EvalContext                     &cxt,
              const ArrayList<String>         &args,
              const ArrayList<SourceLocation> &arg_locations) const throws -> i32
{
  ArrayList<String>         parse_arguments{cxt.scratch_allocator()};
  ArrayList<SourceLocation> parse_locations{cxt.scratch_allocator()};
  ArrayList<String>         requested_makefiles{cxt.scratch_allocator()};
  ArrayList<SourceLocation> requested_makefile_locations{
      cxt.scratch_allocator()};
  ArrayList<String> command_assignments{cxt.scratch_allocator()};

  let const do_argument_location = [&](usize argument_position) {
    return argument_position < arg_locations.count()
               ? arg_locations[argument_position]
               : ec.source_location();
  };

  if (!args.is_empty()) {
    parse_arguments.push(args[0].clone());
    parse_locations.push(do_argument_location(0));
  }

  let const do_push_inherited_option = [&](String option) -> bool {
    ArrayList<String> probe{cxt.scratch_allocator()};

    probe.push_managed(StringView{"make"});
    probe.push(option.clone());
    defer { reset_flags(FLAG_LIST); };

    try {
      let const probe_result = parse_util_operands(
          FLAG_LIST, probe, cxt.scratch_allocator(), nullptr,
          {.should_accept_unknown_flag_operand = true});

      if (!probe_result.operands.is_empty()) return false;
    } catch (const ErrorBase &) {
      return false;
    }

    parse_arguments.push(steal(option));
    parse_locations.push(ec.source_location());

    return true;
  };

  bool was_option_end_seen = false;

  if (let inherited_makeflags = os::get_environment_variable("MAKEFLAGS");
      inherited_makeflags.has_value())
    for (let const &word : split_makeflags_words(inherited_makeflags->view(),
                                                 cxt.scratch_allocator()))
    {
      if (word.is_empty()) continue;

      let letters = word.view();

      if (letters == "--") {
        was_option_end_seen = true;
        continue;
      }

      if (!was_option_end_seen && letters[0] == '-') {
        do_push_inherited_option(word.clone());
        continue;
      }

      if (is_command_line_assignment(letters)) {
        command_assignments.push(word.clone());
        continue;
      }

      if (was_option_end_seen) continue;

      let inherited_options = String{cxt.scratch_allocator(), "-"};

      inherited_options += letters;
      if (do_push_inherited_option(steal(inherited_options))) continue;

      for (usize i = 0; i < letters.length; i++) {
        let inherited_option = String{cxt.scratch_allocator(), "-"};

        inherited_option.push(letters[i]);
        do_push_inherited_option(steal(inherited_option));
      }
    }

  for (usize argument_position = 1; argument_position < args.count();
       argument_position++)
  {
    parse_arguments.push(args[argument_position].clone());
    parse_locations.push(do_argument_location(argument_position));
  }

  reset_flags(FLAG_LIST);
  KOSHKIT_PARSE_OPERANDS_OR_HELP(parse_arguments, parse_locations);

  for (usize makefile_position = 0; makefile_position < FLAG_MAKE_FILE.count();
       makefile_position++)
  {
    requested_makefiles.push_managed(FLAG_MAKE_FILE.get(makefile_position));
    requested_makefile_locations.push(
        FLAG_MAKE_FILE.get_location(makefile_position));
  }

  let const should_keep_going =
      FLAG_MAKE_KEEP_GOING.position() > FLAG_MAKE_STOP.position();

  make_runtime_flags runtime_flags{FLAG_MAKE_ALWAYS_MAKE.is_enabled(),
                                   FLAG_MAKE_ENVIRONMENT_OVERRIDES.is_enabled(),
                                   FLAG_MAKE_IGNORE_ERRORS.is_enabled(),
                                   should_keep_going,
                                   FLAG_MAKE_DRY_RUN.is_enabled(),
                                   FLAG_MAKE_QUESTION.is_enabled(),
                                   FLAG_MAKE_PRINT_DATABASE.is_enabled(),
                                   FLAG_MAKE_NO_BUILTINS.is_enabled(),
                                   FLAG_MAKE_SILENT.is_enabled(),
                                   FLAG_MAKE_TOUCH.is_enabled()};
  let const          is_stop_enabled = FLAG_MAKE_STOP.is_enabled();

  let saved_directory = os::DirectoryReference{};

  /* a nested make replaces the flag values before the defer below runs. */
  let const should_restore_directory = FLAG_MAKE_DIR.is_set();

  if (should_restore_directory) {
    saved_directory = os::reference_current_directory();
    if (!saved_directory.is_valid()) {
      report_soft_koshkit_error(ec, cxt, FLAG_MAKE_DIR.value_location(),
                                "Unable to keep the working directory: " +
                                    os::last_system_error_message());

      return 2;
    }

    if (Path::set_current_directory(
            Path{FLAG_MAKE_DIR.value(), cxt.scratch_allocator()})
            .is_error())
    {
      report_soft_koshkit_error(
          ec, cxt, FLAG_MAKE_DIR.value_location(),
          "Unable to change to the directory '" +
              String{cxt.scratch_allocator(), FLAG_MAKE_DIR.value()} +
              "': " + os::last_system_error_message());

      return 2;
    }
  }

  defer {
    if (should_restore_directory &&
        !os::restore_current_directory(saved_directory))
    {
      show_message(Warning{"Unable to return to the original directory after "
                           "`make -C`"}
                       .to_string());
    }
  };

  if (requested_makefiles.is_empty()) {
    if (Path{"Makefile", cxt.scratch_allocator()}.exists()) {
      requested_makefiles.push_managed("Makefile");
      requested_makefile_locations.push(ec.source_location());
    } else if (Path{"makefile", cxt.scratch_allocator()}.exists()) {
      requested_makefiles.push_managed("makefile");
      requested_makefile_locations.push(ec.source_location());
    }
  }

  ArrayList<make_source_document> make_sources{cxt.scratch_allocator()};

  for (usize makefile_position = 0;
       makefile_position < requested_makefiles.count(); makefile_position++)
  {
    let const &makefile_path = requested_makefiles[makefile_position];

    if (makefile_path.view() == StringView{"-"}) {
      let source = utils::read_entire_standard_input();

      source += '\n';
      make_sources.push(
          make_source_document{steal(source), intern_source_name("-")});
      continue;
    }

    let part =
        Path{makefile_path.view(), cxt.scratch_allocator()}.read_entire_file();

    if (!part.has_value()) {
      report_soft_koshkit_error(
          ec, cxt, requested_makefile_locations[makefile_position],
          "Unable to read the makefile '" + makefile_path +
              "': " + os::last_system_error_message());

      return 2;
    }

    let source = steal(*part);

    source += '\n';
    make_sources.push(make_source_document{
        steal(source), intern_source_name(makefile_path.view())});
  }

  ArrayList<String>         goals{cxt.scratch_allocator()};
  ArrayList<SourceLocation> goal_locations{cxt.scratch_allocator()};
  StringMap<bool> command_line_variable_names{cxt.scratch_allocator()};

  for (let const &inherited_assignment : command_assignments)
    command_line_variable_names.set(
        assignment_variable_name(inherited_assignment.view()), true);

  for (usize operand_position = 0; operand_position < operands.count();
       operand_position++)
  {
    let const &operand = operands[operand_position];

    if (is_command_line_assignment(operand.view())) {
      command_assignments.push(operand.clone());
      command_line_variable_names.set(assignment_variable_name(operand.view()),
                                      true);
    } else {
      goals.push(operand.clone());
      goal_locations.push(operand_locations[operand_position]);
    }
  }

  String makeflags{cxt.scratch_allocator()};

  if (runtime_flags.should_always_make) makeflags += 'B';
  if (runtime_flags.is_environment_overriding) makeflags += 'e';
  if (runtime_flags.should_ignore_errors) makeflags += 'i';
  if (FLAG_MAKE_JOBS.is_enabled()) {
    makeflags += 'j';
    if (FLAG_MAKE_JOBS.has_value()) makeflags += FLAG_MAKE_JOBS.value();
  }

  if (runtime_flags.should_keep_going)
    makeflags += 'k';
  else if (is_stop_enabled)
    makeflags += 'S';
  if (runtime_flags.is_dry_run) makeflags += 'n';
  if (runtime_flags.is_print_database) makeflags += 'p';
  if (runtime_flags.is_query) makeflags += 'q';
  if (runtime_flags.should_disable_builtin_rules) makeflags += 'r';
  if (runtime_flags.is_silent) makeflags += 's';
  if (runtime_flags.should_touch) makeflags += 't';

  for (let const &assignment : command_assignments) {
    if (assignment_variable_name(assignment.view()) == StringView{"MAKEFLAGS"})
      continue;
    if (!makeflags.is_empty()) makeflags += ' ';

    for (usize byte_position = 0; byte_position < assignment.view().length;
         byte_position++)
    {
      let const byte = assignment.view()[byte_position];

      if (byte == '\\' || is_blank(byte)) {
        makeflags += '\\';
      }

      makeflags += byte;
    }
  }

  let previous_makeflags = os::get_environment_variable("MAKEFLAGS");

  os::set_environment_variable("MAKEFLAGS", makeflags.view());
  defer {
    if (previous_makeflags.has_value())
      os::set_environment_variable("MAKEFLAGS", previous_makeflags->view());
    else
      os::unset_environment_variable("MAKEFLAGS");
  };

  let const previous_make_level = os::get_environment_variable("MAKELEVEL");
  u64       make_level          = 0;

  if (previous_make_level.has_value()) {
    let const parsed_level =
        utils::parse_decimal_u64(previous_make_level->view());

    if (!parsed_level.is_error()) make_level = parsed_level.value();
  }

  let const make_level_text = String::from(make_level, cxt.scratch_allocator());

  os::set_environment_variable(
      "MAKELEVEL",
      String::from(make_level + 1, cxt.scratch_allocator()).view());
  defer {
    if (previous_make_level.has_value())
      os::set_environment_variable("MAKELEVEL", previous_make_level->view());
    else
      os::unset_environment_variable("MAKELEVEL");
  };

  String command_goals{cxt.scratch_allocator()};

  for (let const &goal : goals) {
    if (!command_goals.is_empty()) command_goals += ' ';
    command_goals += goal.view();
  }

  Maybe<Makefile> parsed_makefile;

  try {
    parsed_makefile =
        parse_makefile(cxt, make_sources, command_assignments, runtime_flags,
                       makeflags, command_goals.view(), make_level_text.view());
  } catch (const ErrorWithLocation &error) {
    for (let const &document : make_sources) {
      if (document.source_name_index != error.location().source_name_index)
        continue;
      show_message(error.to_string(document.source.view(), &cxt));

      return 2;
    }

    throw;
  }

  ASSERT(parsed_makefile.has_value());

  let mk = steal(*parsed_makefile);

  os::set_environment_variable("MAKEFLAGS", makeflags.view());

  ArrayList<saved_recipe_environment> saved_recipe_environment_values{
      cxt.scratch_allocator()};

  defer {
    for (usize environment_index = saved_recipe_environment_values.count();
         environment_index-- > 0;)
    {
      const saved_recipe_environment &saved =
          saved_recipe_environment_values[environment_index];

      if (saved.old_value.has_value())
        os::set_environment_variable(saved.name.view(),
                                     saved.old_value->view());
      else
        os::unset_environment_variable(saved.name.view());
    }
  };

  mk.unexported_variable_names.for_each(
      [&](StringView name, bool is_unexported) throws {
        unused(is_unexported);

        let old_value = os::get_environment_variable(name);

        if (!old_value.has_value()) return;
        saved_recipe_environment_values.push(saved_recipe_environment{
            String{cxt.scratch_allocator(), name},
            Maybe<String>{old_value->clone()}
        });
        os::unset_environment_variable(name);
      });

  for (let const &variable : mk.variables) {
    if (variable.name.view() == StringView{"MAKEFLAGS"} ||
        variable.name.view() == StringView{"MAKELEVEL"})
    {
      continue;
    }

    if (variable.name.view() == StringView{"SHELL"} &&
        !mk.exported_variable_names.find(variable.name.view()).has_value())
    {
      continue;
    }

    if (mk.unexported_variable_names.find(variable.name.view()).has_value())
      continue;

    let       old_value = os::get_environment_variable(variable.name.view());
    let const is_command_variable =
        mk.command_variable_names.find(variable.name.view()).has_value();
    let const is_command_line_variable =
        command_line_variable_names.find(variable.name.view()).has_value();
    let const is_exported_variable =
        mk.exported_variable_names.find(variable.name.view()).has_value();

    if (!is_command_line_variable && !is_exported_variable &&
        !old_value.has_value())
    {
      continue;
    }

    if (!is_command_variable && old_value.has_value() &&
        runtime_flags.is_environment_overriding)
    {
      continue;
    }

    saved_recipe_environment_values.push(saved_recipe_environment{
        variable.name.clone(), old_value.has_value()
                                   ? Maybe<String>{old_value->clone()}
                                   : Maybe<String>{}});

    if (variable.flavor == make_variable_flavor::Simple) {
      os::set_environment_variable(variable.name.view(), variable.value.view());
    } else {
      let const expanded_value = expand(cxt, mk, variable.value.view(), 0);
      os::set_environment_variable(variable.name.view(), expanded_value.view());
    }
  }

  if (runtime_flags.is_print_database) {
    let suffix_description = String{cxt.scratch_allocator(), ".SUFFIXES:"};

    for (let const &suffix : mk.suffixes)
      suffix_description += " " + suffix;

    suffix_description += '\n';
    ec.print_to_stdout(suffix_description);

    for (let const &entry : LOWEST_PRECEDENCE_BUILTIN_VARIABLE_ENTRIES)
      ec.print_to_stdout(entry.key.to_string(heap_allocator()) + " = " +
                         entry.value + "\n");

    for (let const &variable : mk.variables)
      ec.print_to_stdout(variable.name + " = " + variable.value + "\n");

    for (let const &rule : mk.rules) {
      let description = rule.target + ":";

      for (let const &prerequisite : rule.prerequisites)
        description += " " + prerequisite;

      description += '\n';
      ec.print_to_stdout(description);

      for (let const &recipe : rule.recipe_lines)
        ec.print_to_stdout("\t" + recipe + "\n");
    }

    for (let const &pattern_rule : mk.pattern_rules) {
      let const &rule        = pattern_rule.rule;
      let        description = rule.target + ":";

      for (let const &prerequisite : rule.prerequisites)
        description += " " + prerequisite;

      description += '\n';
      ec.print_to_stdout(description);

      for (let const &recipe : rule.recipe_lines)
        ec.print_to_stdout("\t" + recipe + "\n");
    }
  }

  if (goals.is_empty()) {
    if (mk.default_goal.is_empty() && runtime_flags.is_print_database) {
      return 0;
    }

    if (mk.default_goal.is_empty())
      throw ErrorWithLocationAndDetails{
          ec.source_location(),
          "The makefile defines no targets and no default goal",
          "Add a rule or specify a target on the command line"};
    goals.push(mk.default_goal.clone());
    goal_locations.push(ec.source_location());
  }

  StringMap<bool> active_targets{cxt.scratch_allocator()};
  /* completed_target_results records whether each target was out of date even
     during query and dry runs. failures throw exceptions. */
  StringMap<bool> completed_target_results{cxt.scratch_allocator()};
  let const       options = make_build_options{
      runtime_flags.should_always_make,
      runtime_flags.is_query,
      runtime_flags.should_ignore_errors || mk.should_ignore_errors,
      runtime_flags.should_keep_going,
      runtime_flags.is_dry_run,
      runtime_flags.is_print_database,
      runtime_flags.is_silent || mk.is_silent,
      runtime_flags.should_touch};
  let has_outdated_goal = false;
  let did_fail          = false;

  try {
    for (usize goal_position = 0; goal_position < goals.count();
         goal_position++)
    {
      let const &goal = goals[goal_position];

      try {
        has_outdated_goal |=
            build_target(ec, cxt, mk, goal.view(), make_dependent{},
                         active_targets, completed_target_results, options);
      } catch (const InterruptErrorWithLocation &) {
        throw;
      } catch (const ErrorWithLocation &error) {
        if (!show_located_make_error(cxt, mk, error)) throw;

        did_fail = true;
        if (!runtime_flags.should_keep_going) return 2;
      } catch (Error &error) {
        did_fail = true;
        report_soft_koshkit_error(ec, cxt, goal_locations[goal_position],
                                  error.message().view());
        if (!runtime_flags.should_keep_going) return 2;
      }
    }
  } catch (const ErrorWithLocation &) {
    throw;
  } catch (Error &error) {
    error.set_command_status(2);
    throw;
  }

  if (did_fail) return 2;
  if (!options.is_query && !has_outdated_goal) {
    ec.print_to_stdout("make: No action was needed.\n");
  }

  return options.is_query && has_outdated_goal ? 1 : 0;
}

fn
collect_makefile_targets(EvalContext &cxt, const Path &makefile) throws
    -> ArrayList<String>
{
  let targets = ArrayList<String>{cxt.scratch_allocator()};
  let source  = makefile.read_entire_file();
  if (!source.has_value()) return targets;

  let const saved_suppressed = cxt.execution_store().make_shell_suppressed();

  cxt.execution_store().set_make_shell_suppressed(true);
  defer {
    cxt.execution_store().set_make_shell_suppressed(saved_suppressed);
  };

  let const command_assignments = ArrayList<String>{cxt.scratch_allocator()};
  let       sources = ArrayList<make_source_document>{cxt.scratch_allocator()};

  sources.push(make_source_document{steal(*source),
                                    intern_source_name(makefile.view())});

  make_runtime_flags flags;
  String             makeflags{cxt.scratch_allocator()};
  let const          mk =
      parse_makefile(cxt, sources, command_assignments, flags, makeflags);

  for (let const &rule : mk.rules) {
    let const name = rule.target.view();

    if (name.is_empty() || name[0] == '.' || mk.find_rule(name) != &rule) {
      continue;
    }

    targets.push(rule.target.clone());
  }

  return targets;
}

} /* namespace koshka::koshkit */
