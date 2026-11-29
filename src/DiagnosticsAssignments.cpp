/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements diagnostics for redirections, test operands, prefix
 * assignments, assignment values, and case patterns. These checks need parsed
 * command or syntax-node context beyond an individual word segment.
 */

#include "DiagnosticsChecksInternal.hpp"
#include "Lexer.hpp"
#include "Tokens.hpp"
#include "base/PackedStringKey.hpp"
#include "base/StaticStringMap.hpp"
#include "util/Utils.hpp"

namespace koshka {

namespace expressions::internal {

namespace {

fn
check_posix_redirection_portability(
    AnalysisContext   &actx,
    const Redirection &redirection,
    SourceLocation     fallback_location) throws -> void
{
  let const do_get_location = [&]() -> SourceLocation {
    return redirection.target != nullptr ? redirection.target->source_location()
                                         : fallback_location;
  };

  if (redirection.fd_allocation_name_token != nullptr) {
    let const name = redirection.fd_allocation_name_token->raw_view();
    actx.report_diagnostic(
        diagnostic_id::sc3022,
        redirection.fd_allocation_name_token->source_location(),
        {name.value_or(StringView{})});
  }

  let const descriptor =
      redirection.fd > redirection.dup_fd ? redirection.fd : redirection.dup_fd;

  if (descriptor > 9) {
    let const descriptor_text = String::from(descriptor, heap_allocator());

    actx.report_diagnostic(diagnostic_id::sc3023, do_get_location(),
                           {descriptor_text.view()});
  }

  if (redirection.is_both_streams_spelling)
    actx.report_diagnostic(diagnostic_id::sc3020, do_get_location());

  if (redirection.heredoc_delimiter != nullptr) {
    let const delimiter_location =
        redirection.heredoc_delimiter->source_location();
    let const &delimiter_word =
        static_cast<const tokens::WordToken *>(redirection.heredoc_delimiter)
            ->word();

    if (delimiter_word.has_locale_translation_quote)
      actx.report_diagnostic(diagnostic_id::sc3004, delimiter_location);

    for (let const &segment : delimiter_word.segments) {
      if (segment.kind == WordSegment::Kind::LiteralText &&
          segment.was_ansi_c_quoted)
      {
        actx.report_diagnostic(diagnostic_id::sc3003, delimiter_location);
        break;
      }
    }
  }

  if (redirection.target == nullptr) return;

  if (redirection.target->kind() == Token::Kind::Word) {
    let const  target_location = redirection.target->source_location();
    let const &target_word =
        static_cast<const tokens::WordToken *>(redirection.target)->word();

    check_posix_word_portability(actx, target_word, target_location);
  }

  let const target_text = redirection.target->raw_view();

  if (!target_text.has_value()) return;

  let const view = *target_text;

  if (redirection.kind == Redirection::Kind::DuplicateOutput &&
      redirection.is_dup_filename_allowed)
  {
    actx.report_diagnostic(diagnostic_id::sc3021, do_get_location(), {view});
  }

  if (view.starts_with(StringView{"/dev/tcp/"}) ||
      view.starts_with(StringView{"/dev/udp/"}))
  {
    actx.report_diagnostic(diagnostic_id::sc3025, do_get_location(), {view});
  }
}

fn
word_names_a_command_as_a_value(StringView word) throws -> bool
{
  return get_analysis_command_info(word).is_in_group(
      COMMAND_GROUP_NAME_AS_VALUE);
}

cold fn
plain_output_redirection_spelling(Redirection::Kind kind) wontthrow
    -> Maybe<StringView>
{
  switch (kind) {
  case Redirection::Kind::TruncateOutput:         return StringView{">"};
  case Redirection::Kind::TruncateOutputOverride: return StringView{">|"};
  case Redirection::Kind::AppendOutput:           return StringView{">>"};
  default:                                        return None;
  }
}

} /* namespace */

fn
check_redirection_lints(AnalysisContext        &actx,
                        const CommandLintInput &input) throws -> void
{
  let has_stderr_to_stdout = false;
  let read_targets         = StringMap<const Token *>{heap_allocator()};

  if (input.redirections.count() > 1) {
    for (let const &redirection : input.redirections) {
      if (redirection.kind != Redirection::Kind::ReadInput ||
          redirection.target == nullptr ||
          redirection.target->kind() != Token::Kind::Word)
      {
        continue;
      }

      let const &word =
          static_cast<const tokens::WordToken *>(redirection.target)->word();
      if (!word_is_fully_literal(word)) continue;
      let const target = word.to_literal_string();
      if (!target.is_empty())
        read_targets.set(target.view(), redirection.target);
    }
  }
  let const is_test_command =
      input.is_in_group(COMMAND_GROUP_TEST) && !input.is_command_shadowed;
  SourceLocation claimed_fd_locations[10]{};
  u16            claimed_fd_mask = 0;

  for (let const &redirection : input.redirections) {
    if (redirection.kind == Redirection::Kind::DuplicateOutput &&
        redirection.fd == 2 && redirection.dup_fd == 1)
    {
      has_stderr_to_stdout = true;
      continue;
    }

    let const is_posix = actx.is_posix_sh_shebang;

    if (is_posix) {
      check_posix_redirection_portability(actx, redirection,
                                          input.command_location());
    }

    if (redirection.claims_descriptor() && redirection.fd >= 0 &&
        redirection.fd < 10 && redirection.target != nullptr)
    {
      let const fd_bit = static_cast<u16>(1u << redirection.fd);
      if ((claimed_fd_mask & fd_bit) != 0) {
        actx.report_diagnostic(
            diagnostic_id::sc2261, redirection.target->source_location(),
            {redirection.target->raw_view().value_or(StringView{})},
            claimed_fd_locations[redirection.fd]);
      } else {
        claimed_fd_mask |= fd_bit;
        claimed_fd_locations[redirection.fd] =
            redirection.target->source_location();
      }
    }

    if (redirection.kind == Redirection::Kind::Heredoc &&
        redirection.should_expand_heredoc &&
        input.command_id() == command_name_id::Ssh &&
        !input.is_command_shadowed)
    {
      actx.report_diagnostic(diagnostic_id::sc2087,
                             redirection.target != nullptr
                                 ? redirection.target->source_location()
                                 : input.command_location());
    }

    let const is_file_output =
        redirection.kind == Redirection::Kind::TruncateOutput ||
        redirection.kind == Redirection::Kind::TruncateOutputOverride;

    if (is_file_output && redirection.fd == 1 && has_stderr_to_stdout &&
        redirection.target != nullptr)
    {
      actx.report_diagnostic(diagnostic_id::sc2069,
                             redirection.target->source_location());
    }

    if (redirection.target != nullptr) {
      let const output_spelling =
          plain_output_redirection_spelling(redirection.kind);
      let const is_input_redirection =
          redirection.kind == Redirection::Kind::ReadInput;

      if (is_test_command) {
        if (output_spelling.has_value()) {
          actx.report_diagnostic(diagnostic_id::sc2065,
                                 redirection.target->source_location(),
                                 {*output_spelling});
        }
        if (is_input_redirection) {
          actx.report_diagnostic(diagnostic_id::sc2073,
                                 redirection.target->source_location());
        }
      } else if (output_spelling.has_value() || is_input_redirection) {
        let const digits = redirection.target->raw_view();

        if (digits.has_value() && !digits->is_empty() &&
            digits->is_all_decimal_digits())
        {
          actx.report_diagnostic(diagnostic_id::sc2210,
                                 redirection.target->source_location(),
                                 {*digits});
        }

        if (digits.has_value() && word_names_a_command_as_a_value(*digits)) {
          let const target_source =
              redirection.target->source_location().get_source_text(
                  actx.source);

          if (target_source.has_value() && !target_source->is_empty() &&
              (*target_source)[0] != '"' && (*target_source)[0] != '\'')
          {
            actx.report_diagnostic(diagnostic_id::sc2238,
                                   redirection.target->source_location(),
                                   {*digits});
          }
        }
      }
    }

    if (redirection.target != nullptr &&
        redirection.target->kind() == Token::Kind::Word)
    {
      let const &target_word =
          static_cast<const tokens::WordToken *>(redirection.target)->word();
      let has_glob_target = false;

      for (let const &segment : target_word.segments) {
        if (is_posix && !has_glob_target) {
          has_glob_target =
              segment.has_live_glob_chars() && segment.has_glob_metacharacter();
        }

        if (segment.kind == WordSegment::Kind::ArithmeticExpansion &&
            arithmetic_has_side_effect(segment.text.view(),
                                       segment.get_arithmetic_tree()))
        {
          actx.report_diagnostic(diagnostic_id::sc2257,
                                 redirection.target->source_location());
          break;
        }
      }

      if (has_glob_target) {
        actx.report_diagnostic(
            diagnostic_id::sc3031, redirection.target->source_location(),
            {redirection.target->raw_view().value_or(StringView{})});
      }
    }

    if (read_targets.count() != 0 && is_file_output &&
        redirection.target != nullptr &&
        redirection.target->kind() == Token::Kind::Word)
    {
      let const &word =
          static_cast<const tokens::WordToken *>(redirection.target)->word();
      if (!word_is_fully_literal(word)) continue;
      let const write_target = word.to_literal_string();

      /* a device or descriptor path such as /dev/null is not checked. */
      let const target = write_target.view();
      let const is_device_path =
          target == "/dev/null" || target == "/dev/zero" ||
          target == "/dev/full" || target == "/dev/random" ||
          target == "/dev/urandom" || target == "/dev/tty" ||
          target == "/dev/stdin" || target == "/dev/stdout" ||
          target == "/dev/stderr" || target.starts_with("/dev/fd/");

      if (let const read_token = read_targets.find(target);
          !is_device_path && read_token.has_value())
      {
        actx.report_diagnostic(diagnostic_id::sc2094,
                               redirection.target->source_location(), {target},
                               (**read_token)->source_location());
      }
    }
  }

  if (input.redirections.is_empty() || input.is_command_shadowed) {
    return;
  }

  if (!input.is_in_group(COMMAND_GROUP_NON_STDIN_READER)) return;
  if (args_have_stdin_operand(input.args)) return;

  /* at this point: input.is_command_shadowed is false, input.redirections is
     non-empty, the command is in COMMAND_GROUP_NON_STDIN_READER, and input.args
     has no stdin operand. */
  for (let const &redirection : input.redirections)
    if (redirection.kind == Redirection::Kind::ReadInput ||
        redirection.kind == Redirection::Kind::Heredoc ||
        redirection.kind == Redirection::Kind::HereString)
    {
      actx.report_diagnostic(diagnostic_id::sc2217, input.command_location(),
                             {input.command_literal});
      break;
    }
}

fn
check_test_operand_lints(AnalysisContext        &actx,
                         const CommandLintInput &input) throws -> void
{
  if (!input.is_in_group(COMMAND_GROUP_TEST) || input.is_command_shadowed) {
    return;
  }

  let const &args     = input.args;
  let const  is_posix = actx.is_posix_sh_shebang;

  usize operand_end            = args.count();
  bool  is_bracket_form_closed = true;

  if (input.command_id() == command_name_id::SingleBracket ||
      input.command_id() == command_name_id::DoubleBracket)
  {
    is_bracket_form_closed =
        args.count() >= 2 &&
        args[args.count() - 1]->kind() == Token::Kind::Word &&
        static_cast<const tokens::WordToken *>(args[args.count() - 1])
                ->word()
                .to_literal_string()
                .view() ==
            (input.command_id() == command_name_id::SingleBracket ? "]" : "]]");
    if (is_bracket_form_closed) operand_end = args.count() - 1;
  }

  let previous_literal = String{heap_allocator()};

  if (args.count() > 1 && args[0]->kind() == Token::Kind::Word) {
    previous_literal = static_cast<const tokens::WordToken *>(args[0])
                           ->word()
                           .to_literal_string();
  }

  for (usize i = 1; i < args.count(); i++) {
    if (args[i]->kind() != Token::Kind::Word) {
      previous_literal.clear();
      continue;
    }

    let literal = static_cast<const tokens::WordToken *>(args[i])
                      ->word()
                      .to_literal_string();
    let const view = literal.view();
    let const is_previous_binary_operator =
        is_test_binary_operator_word(previous_literal.view());

    if (view == "==" && i >= 2 && !is_previous_binary_operator) {
      actx.report_diagnostic(diagnostic_id::sc3014, args[i]->source_location());
    }

    let const is_previous_bang = previous_literal.view() == "!";

    if (view_looks_like_test_operator(view) && view[1] != '-' &&
        !is_known_test_operator_word(view))
    {
      let const &word = static_cast<const tokens::WordToken *>(args[i])->word();
      let const  is_unary_slot =
          i == 1 || is_test_condition_opener_word(previous_literal.view());
      let is_string_operand = false;

      if (is_unary_slot && i + 1 < args.count() &&
          args[i + 1]->kind() == Token::Kind::Word)
      {
        let const next = static_cast<const tokens::WordToken *>(args[i + 1])
                             ->word()
                             .to_literal_string();

        is_string_operand = is_test_binary_operator_word(next.view());
      }

      if (!is_string_operand && word_is_fully_literal(word)) {
        if (is_unary_slot) {
          actx.report_diagnostic(diagnostic_id::sc2058,
                                 args[i]->source_location(), {view});
        } else if (!is_known_test_operator_word(previous_literal.view())) {
          actx.report_diagnostic(diagnostic_id::sc2057,
                                 args[i]->source_location(), {view});
        }
      }
    }

    if (view == ">=" || view == "<=") {
      actx.report_diagnostic(diagnostic_id::sc2122, args[i]->source_location(),
                             {view});
    }

    if (i >= 2 && i + 1 < operand_end && is_test_binary_operator_word(view) &&
        !is_test_file_comparison_word(view) && !is_previous_binary_operator &&
        args[i - 1]->kind() == Token::Kind::Word &&
        args[i + 1]->kind() == Token::Kind::Word)
    {
      let const &left =
          static_cast<const tokens::WordToken *>(args[i - 1])->word();
      let const &right =
          static_cast<const tokens::WordToken *>(args[i + 1])->word();

      if (word_is_fully_literal(left) && word_is_fully_literal(right)) {
        let const left_shape  = classify_test_operand(left);
        let const right_shape = classify_test_operand(right);
        let const is_expanded_before_test =
            left_shape.has_unquoted_glob || right_shape.has_unquoted_glob ||
            left_shape.has_brace_expansion || right_shape.has_brace_expansion;

        if (!is_expanded_before_test) {
          actx.report_diagnostic(
              diagnostic_id::sc2050,
              location_spanning(args[i - 1]->source_location(),
                                args[i + 1]->source_location()),
              {view});
        }
      }
    }

    if (i < operand_end) {
      let const &word = static_cast<const tokens::WordToken *>(args[i])->word();
      let const  shape = classify_test_operand(word);

      let const written =
          analysis_source_text(actx, args[i]->source_location());
      let const previous = previous_literal.view();

      if (shape.has_array_spread) {
        actx.report_diagnostic(diagnostic_id::sc2198,
                               args[i]->source_location(), {written});
      }

      if (shape.has_brace_expansion) {
        actx.report_diagnostic(diagnostic_id::sc2200,
                               args[i]->source_location(), {written});
      }

      if (shape.has_unquoted_glob) {
        if (previous == "-v") {
          actx.report_diagnostic(diagnostic_id::sc2208,
                                 args[i]->source_location(), {written});
        } else if (is_test_path_unary_operator_word(previous)) {
          actx.report_diagnostic(diagnostic_id::sc2245,
                                 args[i]->source_location(),
                                 {previous, written});
        } else if (!is_previous_binary_operator) {
          actx.report_diagnostic(diagnostic_id::sc2202,
                                 args[i]->source_location(), {written});
        }
      }

      if (shape.has_unquoted_expansion && previous == "-n") {
        actx.report_diagnostic(diagnostic_id::sc2070,
                               args[i]->source_location());
      }
    }

    if (is_posix) {
      let const is_operator_slot = i >= 2 && !is_previous_binary_operator;

      if ((view == "<" || view == ">") && is_operator_slot) {
        actx.report_diagnostic(diagnostic_id::sc3012,
                               args[i]->source_location(), {view});
      } else if (is_test_file_comparison_word(view) && is_operator_slot) {
        actx.report_diagnostic(diagnostic_id::sc3013,
                               args[i]->source_location(), {view});
      } else if (view == "-a" && (i == 1 || is_previous_bang)) {
        actx.report_diagnostic(diagnostic_id::sc3017,
                               args[i]->source_location());
      }
    }

    if (view == "-o" && i >= 3) {
      let const before = test_inequality_left_operand(args, i - 2, operand_end);
      let const after  = test_inequality_left_operand(args, i + 2, operand_end);

      if (before.has_value() && after.has_value() && *before == *after &&
          args[i - 1]->kind() == Token::Kind::Word &&
          args[i + 3]->kind() == Token::Kind::Word)
      {
        let const &left =
            static_cast<const tokens::WordToken *>(args[i - 1])->word();
        let const &right =
            static_cast<const tokens::WordToken *>(args[i + 3])->word();
        let const do_is_literal = [](const Word &word) {
          return word_is_fully_literal(word) &&
                 !word.has_fact(Word::Fact::HasUnquotedGlob) &&
                 !word.has_fact(Word::Fact::HasLeadingTilde) &&
                 !word.has_fact(Word::Fact::HasBraceCandidate);
        };
        if (do_is_literal(left) && do_is_literal(right) &&
            left.to_literal_string().view() != right.to_literal_string().view())
        {
          actx.report_diagnostic(diagnostic_id::sc2056,
                                 args[i]->source_location(), {*before});
        }
      }
    }

    if (i >= 2 && !is_previous_bang && (view == "-a" || view == "-o")) {
      actx.report_diagnostic(diagnostic_id::sc2166, args[i]->source_location());
    } else if (view == "!" && i + 1 < args.count() &&
               args[i + 1]->kind() == Token::Kind::Word)
    {
      let const next = static_cast<const tokens::WordToken *>(args[i + 1])
                           ->word()
                           .to_literal_string();

      if (next.view() == "-z") {
        actx.report_diagnostic(diagnostic_id::sc2236,
                               args[i]->source_location());
      } else if (next.view() == "-n") {
        actx.report_diagnostic(diagnostic_id::sc2237,
                               args[i]->source_location());
      } else if (i + 2 < args.count() &&
                 args[i + 2]->kind() == Token::Kind::Word)
      {
        let const op = static_cast<const tokens::WordToken *>(args[i + 2])
                           ->word()
                           .to_literal_string();
        let const inverse = negated_test_operator(op.view());

        if (inverse.has_value()) {
          actx.report_diagnostic(diagnostic_id::sc2335,
                                 args[i]->source_location(),
                                 {op.view(), inverse.value()});
        }
      }
    }

    previous_literal = steal(literal);
  }

  if (is_bracket_form_closed && operand_end == 1) {
    actx.report_diagnostic(diagnostic_id::sc2212, input.command_location());
  }

  if (is_bracket_form_closed && operand_end == 2 &&
      args[1]->kind() == Token::Kind::Word)
  {
    let const &word = static_cast<const tokens::WordToken *>(args[1])->word();
    let const  operand    = word.to_literal_string();
    let const  view       = operand.view();
    let const  location   = args[1]->source_location();
    let const  is_literal = word_is_fully_literal(word);
    let const  constant = is_literal ? get_bracketed_constant_kind(view) : None;

    if (constant.has_value()) {
      switch (*constant) {
      case bracketed_constant_kind::False:
        actx.report_diagnostic(diagnostic_id::sc2158, location);
        break;

      case bracketed_constant_kind::Zero:
        actx.report_diagnostic(diagnostic_id::sc2159, location);
        break;

      case bracketed_constant_kind::True:
        actx.report_diagnostic(diagnostic_id::sc2160, location);
        break;

      case bracketed_constant_kind::One:
        actx.report_diagnostic(diagnostic_id::sc2161, location);
        break;
      }
    } else if (view.length == 0 || view[0] != '-') {
      if (is_literal) {
        actx.report_diagnostic(diagnostic_id::sc2078, location, {view});
      } else if (word.segments.count() == 1 &&
                 word.segments[0].kind ==
                     WordSegment::Kind::CommandSubstitution)
      {
        actx.report_diagnostic(diagnostic_id::sc2243, location);
      } else {
        actx.report_diagnostic(diagnostic_id::sc2244, location);
      }
    }
  }

  for (usize i = 1; i < operand_end; i++) {
    if (args[i]->kind() != Token::Kind::Word) continue;

    let const &word = static_cast<const tokens::WordToken *>(args[i])->word();
    let const  literal = word.to_literal_string();
    let const  view    = literal.view();

    if ((view == "-z" || view == "-n") && i + 1 < operand_end &&
        args[i + 1]->kind() == Token::Kind::Word)
    {
      let const &next =
          static_cast<const tokens::WordToken *>(args[i + 1])->word();

      if (word_is_fully_literal(next)) {
        actx.report_diagnostic(diagnostic_id::sc2157,
                               args[i + 1]->source_location(), {view});
      } else if (next.segments.count() == 1 &&
                 next.segments[0].kind ==
                     WordSegment::Kind::CommandSubstitution &&
                 substitution_runs_pattern_matcher(
                     next.segments[0].text.view()))
      {
        actx.report_diagnostic(diagnostic_id::sc2143,
                               args[i + 1]->source_location());
      }
    }

    if (is_test_numeric_operator_word(view)) {
      for (usize side = i - 1; side <= i + 1; side += 2) {
        if (side == 0 || side >= operand_end ||
            args[side]->kind() != Token::Kind::Word)
        {
          continue;
        }
        check_numeric_comparison_operand(actx, view, args[side], false);
      }
    }

    if (input.command_id() != command_name_id::DoubleBracket &&
        (view == "=" || view == "==") && i + 1 < operand_end &&
        args[i + 1]->kind() == Token::Kind::Word)
    {
      let const &right =
          static_cast<const tokens::WordToken *>(args[i + 1])->word();

      if (word_is_fully_literal(right)) {
        let const right_literal = right.to_literal_string();

        if (right_literal.view().find_character('*').has_value() ||
            right_literal.view().find_character('?').has_value())
        {
          actx.report_diagnostic(diagnostic_id::sc2081,
                                 args[i + 1]->source_location());
        } else if (i >= 2 && args[i - 1]->kind() == Token::Kind::Word) {
          let const &left =
              static_cast<const tokens::WordToken *>(args[i - 1])->word();

          if (word_is_fully_literal(left)) {
            let const left_literal = left.to_literal_string();

            if (left_literal.view() != right_literal.view()) {
              actx.report_diagnostic(
                  diagnostic_id::sc2193, args[i]->source_location(),
                  {left_literal.view(), right_literal.view()});
            }
          }
        }
      }
    }

    if (word.segments.count() == 1 &&
        word.segments[0].kind == WordSegment::Kind::VariableReference &&
        word.segments[0].text.view() == "?")
    {
      actx.report_diagnostic(diagnostic_id::sc2181, args[i]->source_location());
    }
  }
}

namespace {

constexpr PackedStringKey COMMAND_VALUED_VARIABLE_KEYS[] = {
    SSK("BROWSER"), SSK("CC"),     SSK("CXX"),      SSK("DIFFPROG"),
    SSK("EDITOR"),  SSK("FCEDIT"), SSK("MANPAGER"), SSK("PAGER"),
    SSK("SHELL"),   SSK("VISUAL"),
};
constexpr StaticStringSet COMMAND_VALUED_VARIABLES{
    COMMAND_VALUED_VARIABLE_KEYS};

pure fn
prefix_value_is_own_name(const PrefixAssignment &var) wontthrow -> bool
{
  let has_matching_reference = false;

  for (let const &segment : var.get_value().segments) {
    if (segment.kind == WordSegment::Kind::VariableReference) {
      if (has_matching_reference) return false;
      if (segment.text.view() != var.get_name()) return false;

      has_matching_reference = true;
      continue;
    }

    if (!segment.text.is_empty()) return false;
  }

  return has_matching_reference;
}

} /* namespace */

fn
check_prefix_assignment_reads(AnalysisContext        &actx,
                              const CommandLintInput &input) throws
    -> bool
{
  if (input.local_vars.is_empty()) return false;

  let const &args                             = input.args;
  let        has_explained_resolution_failure = false;

  if (input.local_vars.count() == 1 && !input.command_literal.is_empty()) {
    let const &value = input.local_vars[0].get_value();
    let const  is_bare_word_value =
        value.segments.count() == 1 &&
        (value.segments[0].kind == WordSegment::Kind::UnquotedText ||
         value.segments[0].kind == WordSegment::Kind::LiteralText);

    if (is_bare_word_value) {
      let const assigned = value.segments[0].text.view();
      let const name     = input.local_vars[0].get_name();
      let const is_command_value =
          !COMMAND_VALUED_VARIABLES.contains(name) &&
          get_analysis_command_info(assigned).id != command_name_id::Unknown &&
          input.command_id() == command_name_id::Unknown;

      if (input.command_literal[0] == '-' || is_command_value) {
        actx.report_diagnostic(diagnostic_id::sc2037,
                               input.local_vars[0].get_location(),
                               {name, input.command_literal});
        has_explained_resolution_failure = true;
      }
    }
  }

  for (usize i = 1; i < args.count(); i++) {
    if (args[i]->kind() != Token::Kind::Word) continue;

    let const &word = static_cast<const tokens::WordToken *>(args[i])->word();

    for (let const &segment : word.segments) {
      if (segment.kind != WordSegment::Kind::VariableReference) continue;

      const StringView referenced{segment.text.data(), segment.text.count()};
      bool             has_name_prefix = false;

      for (let const &var : input.local_vars) {
        if (var.get_name() != referenced) continue;

        if (prefix_value_is_own_name(var)) continue;

        has_name_prefix = true;
        break;
      }

      if (has_name_prefix) {
        actx.report_diagnostic(diagnostic_id::assignment_prefix_read,
                               args[i]->source_location(),
                               {segment.text.view()});
        break;
      }
    }
  }

  return has_explained_resolution_failure;
}

namespace {

pure fn
value_is_self_arithmetic(StringView name, StringView value) wontthrow -> bool
{
  usize position = 0;

  if (position < value.length && value[position] == '$') {
    position++;
  }

  if (position + name.length > value.length) return false;
  if (value.substring_of_length(position, name.length) != name) return false;
  position += name.length;

  if (position >= value.length) return false;

  switch (value[position]) {
  case '+':
  case '-':
  case '*':
  case '/': position++; break;

  default: return false;
  }

  if (position >= value.length) return false;

  /* at this point: value holds name after an optional $, then one of + - * /,
     then at least one byte. */
  return value.substring(position).is_all_decimal_digits();
}

pure fn
assignment_value_is_own_name(StringView name, StringView value)
    wontthrow -> bool
{
  StringView inner = value;

  if (inner.length >= 2 && inner[0] == '"' && inner[inner.length - 1] == '"') {
    inner = inner.substring_of_length(1, inner.length - 2);
  }

  if (inner.length < 2 || inner[0] != '$') {
    return false;
  }

  if (inner.length >= 4 && inner[1] == '{' && inner[inner.length - 1] == '}') {
    return inner.substring_of_length(2, inner.length - 3) == name;
  }

  return inner.substring(1) == name;
}

pure fn
value_has_written_escape(StringView value) wontthrow -> bool
{
  for (usize i = 0; i + 1 < value.length; i += 1) {
    if (value[i] != '\\') continue;

    switch (value[i + 1]) {
    case 'n':
    case 'r':
    case 't': return true;

    default: break;
    }
  }

  return false;
}

} /* namespace */

static pure fn
segment_holds_literal_pattern(StringView text) wontthrow -> bool
{
  if (text.find_character('*').has_value()) return true;

  let const open = text.find_character('{');

  if (!open.has_value()) return false;

  let const comma = text.substring(*open).find_character(',');

  if (!comma.has_value()) return false;

  return text.substring(*open + *comma).find_character('}').has_value();
}

fn
scan_assignment_value(AnalysisContext      &actx,
                      const Word           &value_word,
                      const SourceLocation &location) throws
    -> assignment_value_shape
{
  assignment_value_shape shape{};
  let                    has_reported_array_collapse = false;

  check_posix_word_portability(actx, value_word, location);

  for (let const &segment : value_word.segments) {
    if (segment.kind != WordSegment::Kind::UnquotedText)
      shape.has_bare_literal_value = false;

    switch (segment.kind) {
    case WordSegment::Kind::LiteralText:
    case WordSegment::Kind::DoubleQuotedText:
      if (segment.text.view().find_character('"').has_value())
        shape.has_quoted_literal_value = true;
      if (value_has_written_escape(segment.text.view()))
        shape.has_written_escape = true;
      break;

    case WordSegment::Kind::UnquotedText: break;

    default: shape.has_only_literal_segments = false; break;
    }

    if (segment.kind == WordSegment::Kind::UnquotedText &&
        segment_holds_literal_pattern(segment.text.view()))
    {
      shape.has_unquoted_pattern = true;
    }

    if (segment.kind == WordSegment::Kind::ArithmeticExpansion)
      check_arithmetic_segment_lints(actx, segment, location, true);

    if (segment.kind == WordSegment::Kind::VariableReference) {
      note_variable_reference(actx, segment, location);

      if (segment.text.view() == "@" && !has_reported_array_collapse) {
        actx.report_diagnostic(diagnostic_id::sc2124, location);
        has_reported_array_collapse = true;
      }
    }
  }

  return shape;
}

fn
check_assignment_value_shape(AnalysisContext             &actx,
                             const assignment_lint_input &input) throws
    -> void
{
  let const equals = input.raw_assignment.find_character('=');

  if (!equals.has_value()) return;

  let const value = input.raw_assignment.substring(*equals + 1);

  if (input.shape.has_unquoted_pattern) {
    actx.report_diagnostic(diagnostic_id::sc2125, input.location, {input.name});
  }

  if (input.name == "PATH" &&
      input.update_mode != assignment_update_mode::Append &&
      !value.is_empty() && input.shape.has_only_literal_segments &&
      !value.find_character(':').has_value() &&
      !view_contains(value, StringView{"PATH"}))
  {
    actx.report_diagnostic(diagnostic_id::sc2123, input.location, {value});
  }

  if (value_is_self_arithmetic(input.name, value)) {
    let const id =
        value[0] == '$' ? diagnostic_id::sc2099 : diagnostic_id::sc2100;

    actx.report_diagnostic(id, input.location, {input.name});
  }

  if (input.update_mode != assignment_update_mode::Append &&
      !input.is_command_prefix &&
      assignment_value_is_own_name(input.name, value))
  {
    actx.report_diagnostic(diagnostic_id::sc2269, input.location, {input.name});
  }

  if (input.name == "IFS" && input.shape.has_only_literal_segments &&
      input.shape.has_written_escape)
  {
    actx.report_diagnostic(diagnostic_id::sc2141, input.location, {input.name});
  }

  let const is_deliberate_command_prefix =
      input.is_command_prefix && COMMAND_VALUED_VARIABLES.contains(input.name);

  if (input.update_mode != assignment_update_mode::Append &&
      !is_deliberate_command_prefix && input.shape.has_bare_literal_value &&
      word_names_a_command_as_a_value(value) &&
      actx.should_report(diagnostic_id::sc2209))
  {
    actx.command_name_assignments.push(command_name_assignment_record{
        String{heap_allocator(), input.name},
        String{heap_allocator(), value     },
        input.location
    });
  }

  let const first_bracket = input.name.find_character('[');

  if (input.shape.has_quoted_literal_value &&
      input.shape.has_only_literal_segments && !first_bracket.has_value())
  {
    actx.quoted_literal_assignments.set(input.name, input.location);
  }

  if (!first_bracket.has_value()) {
    if (actx.array_valued_names.count() != 0 &&
        actx.array_valued_names.contains(input.name))
    {
      let const id = input.update_mode == assignment_update_mode::Append
                         ? diagnostic_id::sc2179
                         : diagnostic_id::sc2178;

      actx.report_diagnostic(id, input.location, {input.name});
    }

    return;
  }

  let const after_first = input.name.substring(*first_bracket + 1);
  let const closer      = after_first.find_character(']');

  if (closer.has_value() &&
      after_first.substring(*closer + 1).find_character('[').has_value())
  {
    actx.report_diagnostic(diagnostic_id::sc2180, input.location, {input.name});
  }
}

namespace {

pure fn
option_letter_index(char letter) wontthrow -> u32
{
  if (letter >= 'a' && letter <= 'z') {
    return static_cast<u32>(letter - 'a');
  }

  if (letter >= 'A' && letter <= 'Z') {
    return static_cast<u32>(letter - 'A') + 26;
  }

  return 64;
}

pure fn
literal_run_length(const Word &case_word, usize start, usize end) wontthrow
    -> usize
{
  usize length = 0;

  for (usize i = start; i < end; i++)
    length += case_word.segments[i].text.view().length;

  return length;
}

pure fn
literal_run_matches_at(const Word &case_word,
                       usize       start,
                       usize       end,
                       StringView  pattern,
                       usize       position) wontthrow -> bool
{
  for (usize i = start; i < end; i++) {
    let const text = case_word.segments[i].text.view();

    if (position + text.length > pattern.length) return false;
    if (pattern.substring_of_length(position, text.length) != text)
      return false;
    position += text.length;
  }

  return true;
}

/* memory: none. the function allocates nothing.
   time:   O(pattern.length * run_bytes), where run_bytes is the total text of
           the literal runs left between the stripped prefix and suffix. each
           run tries every start from front to back. */
pure fn
case_pattern_can_match_word(const Word &case_word, StringView pattern) wontthrow
    -> bool
{
  usize first = 0;
  usize last  = case_word.segments.count();
  usize front = 0;
  usize back  = pattern.length;

  while (first < last && segment_is_literal(case_word.segments[first])) {
    let const text = case_word.segments[first].text.view();

    if (front + text.length > back) return false;
    if (pattern.substring_of_length(front, text.length) != text) return false;
    front += text.length;
    first++;
  }

  if (first == last) return front == back;

  while (last > first && segment_is_literal(case_word.segments[last - 1])) {
    let const text = case_word.segments[last - 1].text.view();

    if (back < front + text.length) return false;
    if (pattern.substring_of_length(back - text.length, text.length) != text)
      return false;
    back -= text.length;
    last--;
  }

  /* e.g. segments = [$x, mid, $y], pattern = zzmidyy. the prefix and suffix
     are empty, so front = 0 and back = 7. the run mid (length 3) fails at
     positions 0 and 1, then matches at position 2, so front = 5. */
  usize at = first;

  while (at < last) {
    if (!segment_is_literal(case_word.segments[at])) {
      at++;
      continue;
    }

    usize run_end = at;

    while (run_end < last && segment_is_literal(case_word.segments[run_end])) {
      run_end++;
    }

    let const run_length = literal_run_length(case_word, at, run_end);
    let       is_found   = false;

    for (usize position = front; position + run_length <= back; position++) {
      if (!literal_run_matches_at(case_word, at, run_end, pattern, position))
        continue;
      front    = position + run_length;
      is_found = true;
      break;
    }

    if (!is_found) return false;

    at = run_end;
  }

  return true;
}

} /* namespace */

fn
check_case_word_shape(AnalysisContext       &actx,
                      const case_lint_input &input) throws -> void
{
  ASSERT(input.case_word != nullptr);

  if (word_is_fully_literal(*input.case_word) &&
      !input.case_word_source.is_empty())
  {
    actx.report_diagnostic(diagnostic_id::sc2194, input.case_location,
                           {input.case_word_source});
  }
}

fn
check_case_pattern_shape(AnalysisContext       &actx,
                         const case_lint_input &input,
                         const Word            &pattern_word,
                         StringView             pattern_literal,
                         StringView             pattern_source,
                         const SourceLocation  &pattern_location,
                         case_arm_tally        &tally) throws -> void
{
  let const is_bare_pattern =
      pattern_word.segments.count() == 1 &&
      pattern_word.segments[0].kind == WordSegment::Kind::UnquotedText;

  if (is_bare_pattern && pattern_word.segments[0].text.view() == "*") {
    tally.has_default_arm = true;

    return;
  }

  if (pattern_literal == "?") tally.has_question_arm = true;

  let has_glob_metacharacter = false;
  let is_literal_pattern     = true;
  let has_unquoted_expansion = false;

  for (let const &segment : pattern_word.segments) {
    switch (segment.kind) {
    case WordSegment::Kind::LiteralText:
    case WordSegment::Kind::UnquotedText:
    case WordSegment::Kind::DoubleQuotedText:
      if (segment.has_live_glob_chars() && segment.has_glob_metacharacter()) {
        has_glob_metacharacter = true;
      }
      break;

    case WordSegment::Kind::VariableReference:
    case WordSegment::Kind::CommandSubstitution:
    case WordSegment::Kind::ArithmeticExpansion:
      is_literal_pattern = false;
      if (!segment.is_in_double_quotes) has_unquoted_expansion = true;
      break;

    default: is_literal_pattern = false; break;
    }
  }

  if (has_unquoted_expansion && !pattern_source.is_empty()) {
    actx.report_diagnostic(diagnostic_id::sc2254, pattern_location,
                           {pattern_source});
  }

  if (input.case_word != nullptr && is_literal_pattern &&
      !has_glob_metacharacter && !pattern_source.is_empty() &&
      !input.case_word_source.is_empty() &&
      input.case_word->segments.count() != 0 &&
      !case_pattern_can_match_word(*input.case_word, pattern_literal))
  {
    actx.report_diagnostic(diagnostic_id::sc2195, pattern_location,
                           {pattern_source, input.case_word_source},
                           input.case_location);
  }

  if (!input.is_getopts_case) return;
  if (pattern_literal.length != 1) return;

  let const letter_index = option_letter_index(pattern_literal[0]);

  if (letter_index == 64) return;

  /* at this point: input.is_getopts_case is true, pattern_literal is one ASCII
     letter, and letter_index is in 0 to 51. */
  tally.handled_option_letters |= u64{1} << letter_index;

  if (!input.getopts_optstring.find_character(pattern_literal[0]).has_value()) {
    actx.report_diagnostic(diagnostic_id::sc2214, pattern_location,
                           {pattern_literal}, input.getopts_location);
  }
}

fn
check_case_option_coverage(AnalysisContext       &actx,
                           const case_lint_input &input,
                           const case_arm_tally  &tally) throws -> void
{
  if (!input.is_getopts_case) return;

  for (usize i = 0; i < input.getopts_optstring.length; i++) {
    let const letter       = input.getopts_optstring[i];
    let const letter_index = option_letter_index(letter);

    if (letter_index == 64) continue;
    if ((tally.handled_option_letters & (u64{1} << letter_index)) != 0)
      continue;

    actx.report_diagnostic(diagnostic_id::sc2213, input.case_location,
                           {input.getopts_optstring.substring_of_length(i, 1)},
                           input.getopts_location);
  }

  if (!tally.has_default_arm && !tally.has_question_arm) {
    actx.report_diagnostic(diagnostic_id::sc2220, input.case_location, {},
                           input.getopts_location);
  }
}

} /* namespace expressions::internal */

} /* namespace koshka */
