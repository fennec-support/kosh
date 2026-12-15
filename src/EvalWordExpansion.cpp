/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file expands parsed word segments into scalar values and command
 * fields. It coordinates parameter, command, arithmetic, tilde, pathname,
 * brace, quote, assignment, case-pattern, and word-list expansion while
 * preserving segment masks and cache ownership. The split provides one
 * coordinator above the specialized expansion sources.
 */

#include "Errors.hpp"
#include "Eval.hpp"
#include "Expressions.hpp"
#include "Lexer.hpp"
#include "base/Arena.hpp"
#include "base/Debug.hpp"
#include "base/Path.hpp"
#include "base/Trace.hpp"
#include "platform/Platform.hpp"
#include "util/Utils.hpp"

namespace koshka {

static fn
clone_word_segments(const Word &word, Allocator allocator) throws
    -> ArrayList<WordSegment>
{
  let segments = ArrayList<WordSegment>{allocator};

  segments.reserve(word.segments.count());

  for (let const &segment : word.segments)
    segments.push(segment.clone_to(allocator));

  return segments;
}

/* the directory a tilde prefix produced is literal text, while the rest of the
   leading segment keeps its glob characters. */
static fn
separate_tilde_directory(ArrayList<WordSegment> &segments,
                         usize                   directory_byte_count,
                         Allocator               allocator) throws -> void
{
  if (directory_byte_count == 0) return;

  let const text    = segments.front().text.view();
  let       rebuilt = ArrayList<WordSegment>{allocator};

  rebuilt.reserve(segments.count() + 1);
  rebuilt.push(WordSegment{
      WordSegment::Kind::LiteralText,
      SegmentText{allocator, text.substring_of_length(0, directory_byte_count)},
      false
  });
  if (text.length > directory_byte_count) {
    rebuilt.push(WordSegment{
        WordSegment::Kind::UnquotedText,
        SegmentText{allocator, text.substring(directory_byte_count)},
        false
    });
  }

  for (usize i = 1; i < segments.count(); i++)
    rebuilt.push(steal(segments[i]));

  segments = steal(rebuilt);
}

static fn
get_segment_quoting(const WordSegment &segment) wontthrow
    -> parameter_word_quoting
{
  return segment.is_in_double_quotes ? parameter_word_quoting::DoubleQuoted
                                     : parameter_word_quoting::Unquoted;
}

/* memory: fields, result text, and segment clones use the scratch arena.
           the caller releases it to its pre-call mark. glob masks and
           rewritten tilde text use heap_allocator(). their owning fields
           and segments free them.
   time:   visits each segment once. expansion work depends on the dispatched
           parameter, arithmetic, substitution, and tilde operations.
           multibyte field splitting scans the separator characters for each
           candidate character. */
hot fn
EvalContext::expand_word(const Word &word) throws
    -> ArrayList<GlobField>
{
  LOG(All, "expanding a word of %zu segments into fields",
      word.segments.count());

  let const scratch = scratch_allocator();
  let const was_expanding_assignment_value =
      expansion_store().is_expanding_assignment_value();
  let const was_expanding_single_string =
      expansion_store().is_expanding_single_string();

  expansion_store().is_expanding_assignment_value() = false;
  expansion_store().is_expanding_single_string()    = false;
  defer {
    expansion_store().is_expanding_assignment_value() =
        was_expanding_assignment_value;
    expansion_store().is_expanding_single_string() =
        was_expanding_single_string;
  };

  let const *segments                = &word.segments;
  let        tilde_expanded_segments = ArrayList<WordSegment>{scratch};

  if (word.has_fact(Word::Fact::HasLeadingTilde)) {
    usize directory_byte_count = 0;

    tilde_expanded_segments = clone_word_segments(word, scratch);
    expand_tilde(tilde_expanded_segments.front(),
                 tilde_expanded_segments.count() > 1,
                 !runtime_state().is_posix_mode(), &directory_byte_count);
    separate_tilde_directory(tilde_expanded_segments, directory_byte_count,
                             scratch);
    segments = &tilde_expanded_segments;
  } else if (runtime_state().is_bash_compatible() &&
             !runtime_state().is_posix_mode() && !word.segments.is_empty() &&
             word.segments.front().is_tilde_candidate() &&
             lexer::word_looks_like_assignment(
                 word.segments.front().text.view()))
  {
    let const first_text = word.segments.front().text.view();
    let const equals     = first_text.find_character('=');

    let const do_starts_after_separator = [&](usize index) -> bool {
      if (index == 0) {
        return false;
      }

      let const &previous = word.segments[index - 1].text;
      let const &current  = word.segments[index];

      if (!current.is_tilde_candidate() || current.text.is_empty() ||
          current.text.first_character() != '~' ||
          !word.segments[index - 1].is_tilde_candidate() || previous.is_empty())
      {
        return false;
      }

      /* at this point: index is at least 1, current is a tilde candidate
         that starts with '~', and the segment before it is a non-empty tilde
         candidate. */
      let const last = previous.view()[previous.view().length - 1];

      return last == ':' || (index == 1 && equals.has_value() &&
                             *equals + 1 == previous.view().length);
    };

    let has_tilde_after_separator = equals.has_value() &&
                                    *equals + 1 < first_text.length &&
                                    first_text[*equals + 1] == '~';

    for (usize i = 0; i < word.segments.count(); i++) {
      if ((word.segments[i].is_tilde_candidate() &&
           word.segments[i].text.find_substring(":~").has_value()) ||
          do_starts_after_separator(i))
      {
        has_tilde_after_separator = true;
      }
    }

    if (has_tilde_after_separator) {
      tilde_expanded_segments = clone_word_segments(word, scratch);

      for (usize i = 0; i < tilde_expanded_segments.count(); i++) {
        let const is_word_continued = i + 1 < tilde_expanded_segments.count();
        usize     directory_byte_count = 0;

        if (do_starts_after_separator(i)) {
          expand_tilde(tilde_expanded_segments[i], is_word_continued, true,
                       &directory_byte_count);
        }

        expand_colon_tildes(tilde_expanded_segments[i], is_word_continued,
                            directory_byte_count, i == 0 ? equals : None);
      }

      segments = &tilde_expanded_segments;
    }
  }

  let  fields                     = ArrayList<GlobField>{scratch};
  let  current                    = GlobField{scratch};
  let  has_current                = false;
  bool has_whitespace_after_field = false;

  let const do_flush = [&]() {
    has_whitespace_after_field = false;
    if (has_current) {
      fields.push(steal(current));
      current     = GlobField{scratch};
      has_current = false;
    }
  };

  let const do_append_run = [&](StringView text, bool is_glob_active) {
    has_whitespace_after_field  = false;
    let const text_count_before = current.text.count();

    current.text.append(text);

    if (is_glob_active || !current.glob_active.is_empty()) {
      current.glob_active.reserve(current.text.count());

      while (current.glob_active.count() < text_count_before)
        current.glob_active.push(false);

      for (usize k = 0; k < text.length; k++)
        current.glob_active.push(is_glob_active);
    }

    has_current = true;
  };

  let const do_emit_empty_field = [&]() { fields.push(GlobField{scratch}); };

  /* e.g. text = "a::b" with IFS ":"
       the first run appends "a" to current and stops at the first ":".
       the delimiter loop counts 2, and do_flush() pushes "a". one empty
       field is emitted for the second delimiter.
       the run "b" stays in current until a later do_flush().
       -> "a", "", "b" */
  let const do_append_split_run = [&](StringView text, bool is_glob_active) {
    let const separators = variable_store().field_separators();
    let const is_multibyte =
        variable_store().has_non_ascii_field_separators() &&
        get_glob_charset_for(separators) == glob_charset::Utf8 &&
        get_glob_charset_for(text) == glob_charset::Utf8;

    let const do_separator_length = [&](usize at) -> usize {
      let const byte = text.data[at];

      if (!is_multibyte || static_cast<u8>(byte) < 0x80) {
        return variable_store().is_field_separator(byte) ? 1 : 0;
      }

      let const length =
          utils::charset_character_length(text, at, glob_charset::Utf8);
      let const character = text.substring_of_length(at, length);

      for (usize position = 0; position < separators.length;) {
        let const separator_length = utils::charset_character_length(
            separators, position, glob_charset::Utf8);

        if (separators.substring_of_length(position, separator_length) ==
            character)
          return length;
        position += separator_length;
      }

      return 0;
    };

    let const do_step = [&](usize at) -> usize {
      return is_multibyte
                 ? utils::charset_character_length(text, at, glob_charset::Utf8)
                 : 1;
    };

    usize i = 0;

    while (i < text.length) {
      if (do_separator_length(i) == 0) {
        usize start = i;

#pragma clang loop unroll_count(4)
        while (i < text.length && do_separator_length(i) == 0) {
          i += do_step(i);
        }

        do_append_run(StringView{text.data + start, i - start}, is_glob_active);
        continue;
      }

      let const was_field_started = has_current || has_whitespace_after_field;
      usize     delimiter_count   = 0;

      while (i < text.length) {
        let const separator_length = do_separator_length(i);

        if (separator_length == 0) break;

        let const separator = text[i];

        if (separator_length > 1 ||
            (separator != ' ' && separator != '\t' && separator != '\n'))
        {
          delimiter_count++;
        }

        i += separator_length;
      }

      do_flush();
      if (delimiter_count == 0) {
        has_whitespace_after_field = was_field_started;
        continue;
      }

      if (!was_field_started) do_emit_empty_field();

      for (usize k = 1; k < delimiter_count; k++)
        do_emit_empty_field();
    }
  };

  let const do_begin_list_element = [&](usize index) throws {
    if (index == 0) return;

    let const separators = variable_store().field_separators();

    if (separators.is_empty() || separators[0] == ' ' ||
        separators[0] == '\t' || separators[0] == '\n' ||
        runtime_state().is_posix_mode())
    {
      do_flush();

      return;
    }

    /* at this point: index is at least 1, separators is not empty, its first
       byte is not a space, tab, or newline, and the shell is not in POSIX
       mode. */
    do_append_split_run(
        separators.substring_of_length(
            0, utils::charset_character_length(
                   separators, 0, get_glob_charset_for(separators))),
        true);
  };

  let const do_emit_elements = [&](const ArrayList<String> &values,
                                   bool                     is_quoted,
                                   bool                     is_star) throws {
    if (is_quoted && is_star) {
      let const ifs       = variable_store().field_separators();
      let       joined    = String{scratch_allocator()};
      let const separator = first_field_separator();

      for (usize i = 0; i < values.count(); i++) {
        if (i > 0 && !ifs.is_empty()) {
          joined.append(separator);
        }

        joined.append(values[i].view());
      }

      do_append_run(joined, false);

      return;
    }

    for (usize i = 0; i < values.count(); i++) {
      if (is_quoted) {
        if (i > 0) do_flush();
        do_append_run(values[i].view(), false);
      } else {
        do_begin_list_element(i);
        do_append_split_run(values[i].view(), true);
      }
    }
  };

  let const do_emit_operand_word =
      [&](StringView word, const SourceLocation *word_location, bool is_quoted,
          const ParameterReference *reference) throws {
        let const is_field_sensitive =
            reference != nullptr ? reference->is_operand_field_sensitive()
                                 : is_field_sensitive_word(word);

        if (!is_field_sensitive) {
          let const expanded = expand_modifier_word(
              word, true, true, word_location, !is_quoted,
              is_quoted ? parameter_word_quoting::DoubleQuoted
                        : parameter_word_quoting::Unquoted,
              reference);

          if (is_quoted)
            do_append_run(expanded.view(), false);
          else
            do_append_split_run(expanded.view(), true);

          return;
        }

        let active        = Bitset{scratch};
        let break_offsets = ArrayList<usize>{scratch};
        let marks         = ArrayList<quoted_empty_mark>{scratch};
        /* e.g. if missing is unset and the parameters are ["", "a b"],
           ${missing:-"$@"} produces text "a b", break_offsets [0],
           active [false, false, false], and marks [{piece=0, offset=0}].
           the mark starts an empty field in
           piece 0. piece 1 flushes it and appends "a b" without splitting.
           the final fields are ["", "a b"]. */
        let const text =
            expand_modifier_word_fields(word, is_quoted, active, break_offsets,
                                        marks, word_location, reference);
        usize piece_start = 0;
        usize mark_index  = 0;

        for (usize piece = 0; piece <= break_offsets.count(); piece++) {
          let const piece_end = piece < break_offsets.count()
                                    ? break_offsets[piece]
                                    : text.count();

          if (piece > 0) do_flush();
          if (is_quoted) do_append_run(StringView{}, false);

          usize position = piece_start;

          for (;;) {
            while (mark_index < marks.count() &&
                   marks[mark_index].piece == piece &&
                   marks[mark_index].offset == position)
            {
              do_append_run(StringView{}, false);
              mark_index++;
            }

            if (position >= piece_end) break;

            let const has_mark =
                mark_index < marks.count() && marks[mark_index].piece == piece;
            let const run_limit =
                has_mark ? marks[mark_index].offset : piece_end;
            usize run_start = position;

            while (run_start < run_limit) {
              let const is_active = active[run_start] && !is_quoted;
              usize     run_end   = run_start + 1;

              while (run_end < run_limit &&
                     (active[run_end] && !is_quoted) == is_active)
              {
                run_end++;
              }

              let const run =
                  StringView{text.data() + run_start, run_end - run_start};

              if (is_active)
                do_append_split_run(run, true);
              else
                do_append_run(run, false);
              run_start = run_end;
            }

            position = run_limit;
          }

          piece_start = piece_end;
        }
      };

  for (let const &segment : *segments) {
    let segment_text  = StringView{segment.text.data(), segment.text.count()};
    let resolved_text = Maybe<String>{};

    if (segment.kind == WordSegment::Kind::VariableReference &&
        variable_store().attributes().has_namerefs())
    {
      rarely {
        resolved_text = resolve_nameref_parameter(segment_text);
        if (resolved_text.has_value()) {
          segment_text = resolved_text->view();
        }
      }
    }

    switch (segment.kind) {
    case WordSegment::Kind::LiteralText:
    case WordSegment::Kind::DoubleQuotedText:
      do_append_run(segment_text, false);
      break;

    case WordSegment::Kind::UnquotedText:
      do_append_run(segment_text, true);
      if (segment.has_glob_metacharacter()) {
        current.has_literal_glob = true;
      }

      break;

    case WordSegment::Kind::VariableReference: {
      if (segment.text == "@" && segment.is_in_double_quotes) {
        do_emit_elements(variable_store().positional_params(), true, false);

        break;
      }

      if ((segment.text == "@" || segment.text == "*") &&
          !segment.is_in_double_quotes)
      {
        do_emit_elements(variable_store().positional_params(), false, false);

        break;
      }

      let        analyzed  = ParameterReference{};
      let const *reference = resolved_text.has_value()
                                 ? nullptr
                                 : segment.get_parameter_reference();

      if (reference == nullptr) {
        analyze_parameter_reference(segment_text, analyzed);
        reference = &analyzed;
      }

      if (reference->kind == ParameterReference::Form::Name) {
        if (let const stored = variable_store().find_plain_scalar(segment_text);
            stored.has_value())
        {
          if (segment.is_in_double_quotes)
            do_append_run(stored->view(), false);
          else
            do_append_split_run(stored->view(), true);

          break;
        }
      }

      /* ${!prefix*} lists variables only when prefix is a valid identifier, so
         ${!ref%c*} stays an indirect expansion with an operator. */
      if (reference->kind == ParameterReference::Form::PrefixNames) {
        const StringView prefix =
            segment_text.substring_of_length(1, segment_text.length - 2);
        let const is_star = segment_text[segment_text.length - 1] == '*';
        let const names   = matching_prefix_names(prefix);

        do_emit_elements(names, segment.is_in_double_quotes, is_star);
        break;
      }

      if (reference->kind == ParameterReference::Form::Keys) {
        const StringView array_name =
            segment_text.substring_of_length(1, segment_text.length - 4);
        let const is_star    = segment_text[segment_text.length - 2] == '*';
        let const subscripts = collect_array_subscripts(array_name);

        do_emit_elements(subscripts, segment.is_in_double_quotes, is_star);
        break;
      }

      if (reference->has_route(ParameterReference::ROUTE_ARRAY_ELEMENTS)) {
        let const array_name =
            segment_text.substring_of_length(0, segment_text.length - 3);
        let const is_star  = segment_text[segment_text.length - 2] == '*';
        let const elements = collect_array_elements(array_name);

        do_emit_elements(elements, segment.is_in_double_quotes, is_star);
        break;
      }

      let const segment_source_location = segment.get_source_location(
          source_store().current_location().source_name_index);

      let const do_source_location_for =
          [&](StringView      part,
              SourceLocation &storage) -> const SourceLocation * {
        if (!segment_source_location.has_value() || resolved_text.has_value()) {
          return nullptr;
        }

        return segment_source_location->subspan_for_view(segment_text, part,
                                                         storage);
      };

      let const has_positional_test_colon =
          reference->has_route(ParameterReference::ROUTE_POSITIONAL_SLICE);
      const usize positional_test_op_position =
          has_positional_test_colon ? 2 : 1;

      if (reference->has_route(ParameterReference::ROUTE_POSITIONAL_TEST)) {
        let const is_star = segment_text[0] == '*';
        let const op      = segment_text[positional_test_op_position];
        let const word =
            segment_text.substring(positional_test_op_position + 1);
        let const param_count = variable_store().positional_params().count();
        let       is_every_param_empty = true;

        for (let const &param : variable_store().positional_params()) {
          if (!param.is_empty()) {
            is_every_param_empty = false;
            break;
          }
        }

        let const is_positional_null =
            is_every_param_empty &&
            (param_count <= 1 ||
             (is_star && segment.is_in_double_quotes &&
              variable_store().field_separators().is_empty()));
        let const is_posix = runtime_state().is_posix_mode();
        let const should_treat_as_unset =
            is_posix ? is_posix_positional_test_null(
                           has_positional_test_colon, op,
                           segment.is_in_double_quotes && is_star)
            : has_positional_test_colon ? is_positional_null
                                        : param_count == 0;
        let const is_quoted_list = is_posix && segment.is_in_double_quotes;

        let const do_emit_positional = [&]() throws {
          if (is_quoted_list && param_count == 0) {
            do_append_run(StringView{}, false);
          }

          do_emit_elements(variable_store().positional_params(),
                           segment.is_in_double_quotes, is_star);
        };

        let const do_emit_word = [&]() throws {
          let word_location = SourceLocation{};

          do_emit_operand_word(
              word, do_source_location_for(word, word_location),
              segment.is_in_double_quotes,
              reference->is_operand(segment_text, word) ? reference : nullptr);
        };

        switch (op) {
        case '-':
          if (should_treat_as_unset) {
            do_emit_word();
          } else {
            do_emit_positional();
          }

          break;

        case '+':
          if (!should_treat_as_unset) {
            do_emit_word();
          } else if (is_quoted_list || (is_star && segment.is_in_double_quotes))
          {
            do_append_run(StringView{}, false);
          }

          break;

        case '=':
          if (should_treat_as_unset) {
            throw_script_fatal(
                "Unable to assign to the positional parameters this way");
          }

          do_emit_positional();
          break;

        case '?':
          if (should_treat_as_unset) {
            if (word.is_empty()) {
              throw_script_fatal("Unable to expand the positional parameters "
                                 "because they are not set or are empty");
            }

            let word_location = SourceLocation{};

            throw_script_fatal(String{expand_modifier_word(
                word, true, true, do_source_location_for(word, word_location),
                false, parameter_word_quoting::Unquoted,
                reference->is_operand(segment_text, word) ? reference
                                                          : nullptr)});
          }

          do_emit_positional();
          break;

        default: break;
        }

        break;
      }

      if (has_positional_test_colon) {
        let const is_star     = segment_text[0] == '*';
        let const slice       = segment_text.substring(2);
        let const param_count = variable_store().positional_params().count();
        let const total       = static_cast<i64>(param_count) + 1;

        let const do_positional_at = [&](i64 index) wontthrow -> StringView {
          return index == 0
                     ? execution_store().get_shell_name()
                     : variable_store()
                           .positional_params()[static_cast<usize>(index - 1)]
                           .view();
        };

        let       slice_location = SourceLocation{};
        let const bounds         = compute_list_slice_bounds(
            slice, total, do_source_location_for(slice, slice_location));
        let const start = bounds.start;
        let const end   = bounds.end;

        if (segment.is_in_double_quotes && is_star) {
          do_append_run(
              join_list_slice(bounds, variable_store().positional_params(),
                              execution_store().get_shell_name(), true),
              false);
        } else if (segment.is_in_double_quotes) {
          for (i64 j = start; j < end; j++) {
            if (j > start) {
              do_flush();
            }

            do_append_run(do_positional_at(j), false);
          }
        } else {
          for (i64 j = start; j < end; j++) {
            do_begin_list_element(static_cast<usize>(j - start));
            do_append_split_run(do_positional_at(j), true);
          }
        }

        break;
      }

      if (segment.is_in_double_quotes &&
          reference->has_route(ParameterReference::ROUTE_POSITIONAL_DECLARE))
      {
        let const fields = get_declaration_fields("@");

        if (fields.count() > 1) {
          for (usize i = 0; i < fields.count(); i++) {
            if (i > 0) {
              do_flush();
            }

            do_append_run(fields[i].view(), false);
          }

          break;
        }
      }

      if (reference->has_route(ParameterReference::ROUTE_POSITIONAL_MODIFIER)) {
        const char positional_at_op =
            segment_text[1] == '@' ? segment_text[2] : '\0';
        let const  is_star           = segment_text[0] == '*';
        let const  modifier          = segment_text.substring(1);
        let        modifier_location = SourceLocation{};
        let const *modifier_location_pointer =
            do_source_location_for(modifier, modifier_location);

        if (runtime_state().is_posix_mode() &&
            (segment_text[1] == '#' || segment_text[1] == '%'))
        {
          let const trimmed =
              trim_positional_fields(is_star, segment.is_in_double_quotes,
                                     modifier, modifier_location_pointer);

          if (segment.is_in_double_quotes && trimmed.is_empty()) {
            do_append_run(StringView{}, false);
          }

          for (usize i = 0; i < trimmed.count(); i++) {
            if (i > 0) {
              do_flush();
            }

            if (segment.is_in_double_quotes) {
              do_append_run(trimmed[i].view(), false);
            } else {
              do_append_split_run(trimmed[i].view(), true);
            }
          }

          break;
        }

        let const do_transform = [&](StringView value) -> String {
          if (positional_at_op != '\0') {
            return apply_parameter_transform_to_value(value, positional_at_op,
                                                      StringView{});
          }

          return apply_value_modifier(value, modifier,
                                      modifier_location_pointer);
        };

        let const params =
            variable_store().positional_params().clone_to(scratch_allocator());

        if (segment.is_in_double_quotes && is_star) {
          let const ifs    = variable_store().field_separators();
          let       joined = String{scratch_allocator()};

          for (usize i = 0; i < params.count(); i++) {
            if (i > 0 && !ifs.is_empty()) {
              joined.append(first_field_separator());
            }

            joined.append(do_transform(params[i].view()).view());
          }

          do_append_run(joined, false);
        } else {
          for (usize i = 0; i < params.count(); i++) {
            let const modified = do_transform(params[i].view());

            if (segment.is_in_double_quotes) {
              if (i > 0) {
                do_flush();
              }

              do_append_run(modified.view(), false);
            } else {
              do_begin_list_element(i);
              do_append_split_run(modified.view(), true);
            }
          }
        }

        break;
      }

      if (!segment_text.is_empty() &&
          lexer::is_variable_name_start(segment_text[0]))
      {
        let const name_end = static_cast<usize>(reference->name_length);

        if (reference->has_route(ParameterReference::ROUTE_ARRAY_SLICE)) {
          let const array_name = segment_text.substring_of_length(0, name_end);
          let const is_star    = segment_text[name_end + 1] == '*';
          let const slice      = segment_text.substring(name_end + 4);
          let const elements   = collect_array_elements(array_name);
          let const total      = static_cast<i64>(elements.count());

          let       slice_location = SourceLocation{};
          let const bounds         = compute_array_slice_bounds(
              array_name, slice, total,
              do_source_location_for(slice, slice_location));
          let const start = bounds.start;
          let const end   = bounds.end;

          if (segment.is_in_double_quotes && is_star) {
            do_append_run(join_list_slice(bounds, elements, None, true), false);
          } else if (segment.is_in_double_quotes) {
            for (i64 j = start; j < end; j++) {
              if (j > start) {
                do_flush();
              }

              do_append_run(elements[static_cast<usize>(j)].view(), false);
            }
          } else {
            for (i64 j = start; j < end; j++) {
              do_begin_list_element(static_cast<usize>(j - start));
              do_append_split_run(elements[static_cast<usize>(j)].view(), true);
            }
          }

          break;
        }

        if (segment.is_in_double_quotes &&
            reference->has_route(ParameterReference::ROUTE_ARRAY_DECLARE))
        {
          let const fields = get_declaration_fields(
              segment_text.substring_of_length(0, name_end));

          if (fields.count() > 1) {
            for (usize i = 0; i < fields.count(); i++) {
              if (i > 0) {
                do_flush();
              }

              do_append_run(fields[i].view(), false);
            }

            break;
          }
        }

        let const  field_modifier_op = name_end + 3 < segment_text.length
                                           ? segment_text[name_end + 3]
                                           : '\0';
        const char at_transform_op =
            field_modifier_op == '@' && name_end + 4 < segment_text.length
                ? segment_text[name_end + 4]
                : '\0';
        const bool is_mapped_at_op =
            at_transform_op == 'Q' || at_transform_op == 'E' ||
            at_transform_op == 'U' || at_transform_op == 'L' ||
            at_transform_op == 'u' || at_transform_op == 'P' ||
            at_transform_op == 'a' || at_transform_op == 'k';

        if (reference->has_route(ParameterReference::ROUTE_ARRAY_MODIFIER)) {
          let const  array_name = segment_text.substring_of_length(0, name_end);
          let const  modifier   = segment_text.substring(name_end + 3);
          let        modifier_location = SourceLocation{};
          let const *modifier_location_pointer =
              do_source_location_for(modifier, modifier_location);
          let const is_star  = segment_text[name_end + 1] == '*';
          let       elements = collect_array_elements(array_name);

          if (at_transform_op == 'a' && elements.is_empty() &&
              is_valueless_array(array_name))
          {
            elements.push_managed();
          }

          if (at_transform_op == 'k') {
            let const keys  = collect_array_subscripts(array_name);
            let       pairs = ArrayList<String>{heap_allocator()};

            pairs.reserve(keys.count() * 2);

            for (usize i = 0; i < keys.count() && i < elements.count(); i++) {
              pairs.push_managed(keys[i].view());
              pairs.push_managed(elements[i].view());
            }

            do_emit_elements(pairs, segment.is_in_double_quotes, is_star);
            break;
          }

          let const do_transform = [&](StringView element_value) -> String {
            if (is_mapped_at_op) {
              return apply_parameter_transform_to_value(
                  element_value, at_transform_op, array_name);
            }

            return apply_value_modifier(element_value, modifier,
                                        modifier_location_pointer);
          };

          if (segment.is_in_double_quotes && is_star) {
            let const ifs    = variable_store().field_separators();
            let       joined = String{scratch_allocator()};

            for (usize i = 0; i < elements.count(); i++) {
              if (i > 0 && !ifs.is_empty()) {
                joined.append(first_field_separator());
              }

              joined.append(do_transform(elements[i].view()).view());
            }

            do_append_run(joined, false);
          } else if (!segment.is_in_double_quotes &&
                     (field_modifier_op == '#' || field_modifier_op == '%') &&
                     variable_store().field_separators().is_empty())
          {
            let joined = String{scratch_allocator()};

            for (usize i = 0; i < elements.count(); i++) {
              if (i > 0) {
                joined.push(' ');
              }

              joined.append(do_transform(elements[i].view()).view());
            }

            if (!joined.is_empty()) {
              do_append_run(joined, true);
            }
          } else {
            for (usize i = 0; i < elements.count(); i++) {
              let const modified = do_transform(elements[i].view());

              if (segment.is_in_double_quotes) {
                if (i > 0) {
                  do_flush();
                }

                do_append_run(modified.view(), false);
              } else {
                do_begin_list_element(i);
                do_append_split_run(modified.view(), true);
              }
            }
          }

          break;
        }

        if (reference->has_route(ParameterReference::ROUTE_ARRAY_TEST)) {
          let const rest          = segment_text.substring(name_end + 3);
          let const is_colon_form = rest[0] == ':';
          let const op_index      = is_colon_form ? usize{1} : usize{0};
          let const array_test_op = rest[op_index];
          let const array_name  = segment_text.substring_of_length(0, name_end);
          let const modifier_op = array_test_op;
          let const modifier_word          = rest.substring(op_index + 1);
          let const is_star                = segment_text[name_end + 1] == '*';
          let const elements               = collect_array_elements(array_name);
          let       is_every_element_empty = true;

          for (let const &element : elements) {
            if (!element.is_empty()) {
              is_every_element_empty = false;
              break;
            }
          }

          let const is_joined_value_empty =
              is_every_element_empty &&
              (elements.count() <= 1 ||
               (is_star && segment.is_in_double_quotes &&
                variable_store().field_separators().is_empty()));
          let const should_treat_as_unset =
              is_colon_form ? is_joined_value_empty : elements.is_empty();

          if (!should_treat_as_unset && modifier_op != '+') {
            do_emit_elements(elements, segment.is_in_double_quotes, is_star);
            break;
          }

          if (modifier_op == '+' || modifier_op == '-') {
            let const should_expand_word = modifier_op == '+'
                                               ? !should_treat_as_unset
                                               : should_treat_as_unset;

            if (!should_expand_word) {
              if (segment.is_in_double_quotes && modifier_op == '+' &&
                  !elements.is_empty())
              {
                do_append_run(StringView{}, false);
              }

              break;
            }

            let modifier_word_location = SourceLocation{};

            do_emit_operand_word(
                modifier_word,
                do_source_location_for(modifier_word, modifier_word_location),
                segment.is_in_double_quotes,
                reference->is_operand(segment_text, modifier_word) ? reference
                                                                   : nullptr);
            break;
          }
        }
      }

      let subject = Maybe<String>{};

      let const do_read_alternate_element =
          [&](StringView array_name, StringView subscript,
              bool is_in_source) throws {
            let        subscript_location = SourceLocation{};
            let const *subscript_location_pointer =
                is_in_source
                    ? do_source_location_for(subscript, subscript_location)
                    : nullptr;
            let  element_subscript = subscript;
            char evaluated_index_text[24];

            if (is_associative_array(array_name)) {
              let const key = expand_modifier_word(subscript, true, true,
                                                   subscript_location_pointer);
              subject = lookup_associative_element(array_name, key.view());
              return;
            }

            if (!subscript.is_all_decimal_digits()) {
              element_subscript = utils::int_to_text_into(
                  evaluate_arithmetic(subscript, subscript_location_pointer,
                                      true),
                  evaluated_index_text, sizeof(evaluated_index_text));
            }

            if (array_element_is_set(array_name, element_subscript)) {
              subject = apply_array_subscript(array_name, element_subscript,
                                              subscript_location_pointer);
            }
          };

      let const do_read_alternate_subject =
          [&](StringView name) throws -> bool {
        let const is_indirect = name[0] == '!';
        let       target      = Maybe<String>{};

        if (is_indirect) {
          let const pointer = name.substring(1);

          if (variable_store().attributes().is_nameref(pointer)) {
            if (has_generated_value(pointer)) return false;

            target = resolve_nameref(pointer);

            if (!target.has_value() || target->is_empty()) return false;

            subject = steal(target);

            return true;
          }

          target = get_variable_value(pointer);

          if (!target.has_value() || !is_indirect_target(target->view()) ||
              target->view() == "@" || target->view() == "*")
          {
            return false;
          }

          name = target->view();
        }

        let const bracket = name.find_character('[');

        if (!bracket.has_value()) {
          subject = get_variable_value(name);

          return true;
        }

        let const array_name = name.substring_of_length(0, *bracket);
        let const subscript =
            name.substring_of_length(*bracket + 1, name.length - *bracket - 2);

        if (subscript == "@" || subscript == "*") return false;

        if (is_indirect) {
          let const data_scope = guard_expanded_subscript(subscript);

          do_read_alternate_element(array_name, subscript, false);
        } else {
          do_read_alternate_element(array_name, subscript, true);
        }

        return true;
      };

      if (reference->has_route(ParameterReference::ROUTE_ALTERNATE_OPERAND) &&
          do_read_alternate_subject(segment_text.substring_of_length(
              0, static_cast<usize>(reference->alternate_name_end))))
      {
        let const alternate_name_end =
            static_cast<usize>(reference->alternate_name_end);
        let const rest          = segment_text.substring(alternate_name_end);
        let const is_colon_form = rest[0] == ':';
        let const op_index      = is_colon_form ? usize{1} : usize{0};
        let const is_unset =
            !subject.has_value() || (is_colon_form && subject->is_empty());
        let const should_expand_word =
            rest[op_index] == '+' ? !is_unset : is_unset;

        if (should_expand_word) {
          let const modifier_word          = rest.substring(op_index + 1);
          let       modifier_word_location = SourceLocation{};

          do_emit_operand_word(
              modifier_word,
              do_source_location_for(modifier_word, modifier_word_location),
              segment.is_in_double_quotes,
              reference->is_operand(segment_text, modifier_word) ? reference
                                                                 : nullptr);
        } else if (rest[op_index] == '-') {
          if (segment.is_in_double_quotes) {
            do_append_run(subject->view(), false);
          } else {
            do_append_split_run(subject->view(), true);
          }
        } else if (segment.is_in_double_quotes) {
          do_append_run(StringView{}, false);
        }

        break;
      }

      let const source_location = segment.get_source_location(
          source_store().current_location().source_name_index);
      let const value = apply_parameter_expansion(
          segment.text.view(),
          source_location.has_value() ? &*source_location : nullptr, 0,
          !segment.is_in_double_quotes, get_segment_quoting(segment),
          resolved_text.has_value() ? segment.get_parameter_reference()
                                    : reference);

      if (segment.is_in_double_quotes) {
        do_append_run(value, false);
      } else {
        do_append_split_run(value, true);
      }
    } break;

    case WordSegment::Kind::CommandSubstitution:
    case WordSegment::Kind::FunctionSubstitution: {
      let const output = segment.kind == WordSegment::Kind::CommandSubstitution
                             ? capture_command_substitution(segment)
                             : capture_function_substitution(segment);

      if (segment.is_in_double_quotes) {
        do_append_run(output, false);
      } else {
        do_append_split_run(output, true);
      }
    } break;

    case WordSegment::Kind::ProcessSubstitution: {
      let const path = setup_process_substitution(segment);

      do_append_run(path, false);
    } break;

    case WordSegment::Kind::ArithmeticExpansion: {
      let const value = evaluate_arithmetic_segment_text(segment);

      if (segment.is_in_double_quotes) {
        do_append_run(value.view(), false);
      } else {
        do_append_split_run(value.view(), false);
      }
    } break;
    }
  }

  do_flush();

  return fields;
}

/* memory: the result string and segment clones use the scratch arena. the
           caller releases it to its pre-call mark. the segments free their
           rewritten tilde text from heap_allocator().
   time:   visits each segment once. expansion work depends on the dispatched
           parameter, arithmetic, substitution, and tilde operations. */
hot fn
EvalContext::expand_word_for_assignment(const Word &word,
                                        bool        is_assignment_value) throws
    -> String
{
  LOG(All, "expanding an assignment word of %zu segments",
      word.segments.count());

  let const was_expanding_assignment_value =
      expansion_store().is_expanding_assignment_value();
  let const was_expanding_single_string =
      expansion_store().is_expanding_single_string();

  expansion_store().is_expanding_assignment_value() = is_assignment_value;
  expansion_store().is_expanding_single_string()    = true;
  defer {
    expansion_store().is_expanding_assignment_value() =
        was_expanding_assignment_value;
    expansion_store().is_expanding_single_string() =
        was_expanding_single_string;
  };

  let const *segments         = &word.segments;
  let tilde_expanded_segments = ArrayList<WordSegment>{scratch_allocator()};
  let const has_leading_tilde = word.has_fact(Word::Fact::HasLeadingTilde);
  let const has_colon_tilde   = word.has_fact(Word::Fact::HasColonTilde);

  if (has_leading_tilde || has_colon_tilde) {
    usize directory_byte_count = 0;

    tilde_expanded_segments = clone_word_segments(word, scratch_allocator());
    if (has_leading_tilde)
      expand_tilde(tilde_expanded_segments.front(),
                   tilde_expanded_segments.count() > 1, true,
                   &directory_byte_count);
    if (has_colon_tilde)
      for (usize i = 0; i < tilde_expanded_segments.count(); i++)
        expand_colon_tildes(tilde_expanded_segments[i],
                            i + 1 < tilde_expanded_segments.count(),
                            i == 0 ? directory_byte_count : 0);

    segments = &tilde_expanded_segments;
  }

  let result = String{scratch_allocator()};

  for (let const &segment : *segments) {
    let const segment_text = segment.text.view();

    switch (segment.kind) {
    case WordSegment::Kind::VariableReference: {
      let const source_location = segment.get_source_location(
          source_store().current_location().source_name_index);

      result += apply_parameter_expansion(
          segment_text,
          source_location.has_value() ? &*source_location : nullptr, 0,
          !segment.is_in_double_quotes, get_segment_quoting(segment),
          segment.get_parameter_reference());
    } break;

    case WordSegment::Kind::CommandSubstitution: {
      result += capture_command_substitution(segment);
    } break;

    case WordSegment::Kind::FunctionSubstitution: {
      result += capture_function_substitution(segment);
    } break;

    case WordSegment::Kind::ArithmeticExpansion: {
      result += evaluate_arithmetic_segment_text(segment).view();
    } break;

    case WordSegment::Kind::ProcessSubstitution: {
      result += setup_process_substitution(segment);
    } break;

    default: result += segment_text; break;
    }
  }

  return result;
}

fn
EvalContext::expand_case_pattern_masked(const Word &word,
                                        Bitset     &active_out,
                                        bool        is_regex) throws -> String
{
  let const *segments         = &word.segments;
  let tilde_expanded_segments = ArrayList<WordSegment>{scratch_allocator()};

  if (word.has_fact(Word::Fact::HasLeadingTilde)) {
    usize directory_byte_count = 0;

    tilde_expanded_segments = clone_word_segments(word, scratch_allocator());
    expand_tilde(tilde_expanded_segments.front(),
                 tilde_expanded_segments.count() > 1,
                 !runtime_state().is_posix_mode(), &directory_byte_count);
    separate_tilde_directory(tilde_expanded_segments, directory_byte_count,
                             scratch_allocator());
    segments = &tilde_expanded_segments;
  }

  let result = String{scratch_allocator()};

  let const do_emit_run = [&](StringView bytes, bool is_active) {
    result.append(bytes);

    for (usize k = 0; k < bytes.length; k++)
      active_out.push(is_active);
  };

  /* e.g. bytes = a\*b with is_active = true
       a -> result "a", active_out gets true
       the backslash escapes *, so result "a*" and active_out gets false
       b -> result "a*b", active_out gets true */
  let const do_emit_expansion_run = [&](StringView bytes, bool is_active) {
    if (!is_active || is_regex) {
      do_emit_run(bytes, is_active);

      return;
    }

    for (usize k = 0; k < bytes.length; k++) {
      let const is_escape = bytes[k] == '\\' && k + 1 < bytes.length;

      if (is_escape) k++;
      result.push(bytes[k]);
      active_out.push(!is_escape);
    }
  };

  for (let const &segment : *segments) {
    let const segment_text = segment.text.view();

    switch (segment.kind) {
    case WordSegment::Kind::LiteralText:
    case WordSegment::Kind::DoubleQuotedText:
      do_emit_run(segment_text, false);
      break;

    case WordSegment::Kind::UnquotedText:
      do_emit_run(segment_text, true);
      break;

    case WordSegment::Kind::VariableReference: {
      let const source_location = segment.get_source_location(
          source_store().current_location().source_name_index);
      let const value = apply_parameter_expansion(
          segment_text,
          source_location.has_value() ? &*source_location : nullptr, 0,
          !segment.is_in_double_quotes, get_segment_quoting(segment),
          segment.get_parameter_reference());
      do_emit_expansion_run(value.view(), !segment.is_in_double_quotes);
    } break;

    case WordSegment::Kind::CommandSubstitution:
    case WordSegment::Kind::FunctionSubstitution: {
      let const output = segment.kind == WordSegment::Kind::CommandSubstitution
                             ? capture_command_substitution(segment)
                             : capture_function_substitution(segment);

      do_emit_expansion_run(output.view(), !segment.is_in_double_quotes);
    } break;

    case WordSegment::Kind::ProcessSubstitution: {
      let const path = setup_process_substitution(segment);

      do_emit_run(path.view(), false);
    } break;

    case WordSegment::Kind::ArithmeticExpansion: {
      let const number = evaluate_arithmetic_segment_text(segment);

      do_emit_run(number.view(), false);
    } break;
    }
  }

  return result;
}

fn
EvalContext::expand_wordlist_to_fields(
    StringView wordlist, bool should_allow_expansion) throws
    -> ArrayList<String>
{
  let const do_split_plain = [&]() throws -> ArrayList<String> {
    let   words = ArrayList<String>{heap_allocator()};
    usize start = 0;

    for (usize i = 0; i <= wordlist.length; i++) {
      let const character = i < wordlist.length ? wordlist[i] : ' ';

      if (character == ' ' || character == '\t' || character == '\n') {
        if (i > start)
          words.push_managed(wordlist.substring_of_length(start, i - start));
        start = i + 1;
      }
    }

    return words;
  };

  if (!should_allow_expansion) return do_split_plain();

  let has_expandable_byte = false;

  for (usize i = 0; i < wordlist.length && !has_expandable_byte; i++) {
    let const character = wordlist[i];

    has_expandable_byte = character == '$' || character == '`' ||
                          character == '"' || character == '\'' ||
                          character == '\\' || character == '~' ||
                          character == '{';
  }

  if (!has_expandable_byte) return do_split_plain();

  let const do_array_literal_is_safe = [&]() wontthrow -> bool {
    char  quote            = 0;
    usize paren_depth      = 0;
    usize brace_depth      = 0;
    let   is_in_backtick   = false;
    let   is_at_word_start = true;

    for (usize i = 0; i < wordlist.length; i++) {
      let const character = wordlist[i];

      if (quote != 0) {
        /* inside double quotes, a backslash escapes the next byte. */
        if (character == '\\' && quote == '"') {
          i++;
        } else if (character == quote) {
          quote = 0;
        }
        is_at_word_start = false;
        continue;
      }

      if (character == '\\') {
        if (i + 1 == wordlist.length) return false;

        i++;
        is_at_word_start = false;
        continue;
      }

      if (character == '\'' || character == '"') {
        quote = character;
      } else if (character == '`') {
        is_in_backtick = !is_in_backtick;
      } else if (character == '$' && i + 1 < wordlist.length &&
                 wordlist[i + 1] == '(')
      {
        if (i + 2 < wordlist.length && wordlist[i + 2] == '(') {
          paren_depth += 2;
          i += 2;
        } else {
          paren_depth++;
          i++;
        }
      } else if (character == '$' && i + 1 < wordlist.length &&
                 wordlist[i + 1] == '{')
      {
        brace_depth++;
        i++;
      } else if (character == '(' && paren_depth > 0) {
        paren_depth++;
      } else if (character == ')' && paren_depth > 0) {
        paren_depth--;
      } else if (character == '}' && brace_depth > 0) {
        brace_depth--;
      } else if (!is_in_backtick && paren_depth == 0 && brace_depth == 0) {
        if (character == ')' || character == '(' || character == ';' ||
            character == '|' || character == '&' || character == '<' ||
            character == '>' || character == '\n')
        {
          return false;
        }

        if (character == '#' && is_at_word_start) {
          return false;
        }
      }

      is_at_word_start = character == ' ' || character == '\t';
    }

    return quote == 0 && !is_in_backtick && paren_depth == 0 &&
           brace_depth == 0;
  };

  if (!do_array_literal_is_safe()) {
    LOG(Debug, "-W list is not array-literal safe, splitting plain");

    return do_split_plain();
  }

  let *const arena = arena_store().parse_arena();
  if (arena == nullptr) return do_split_plain();

  let const mark = arena->mark();
  defer { arena->release(mark); };

  try {
    let source = String{scratch_allocator(), wordlist};
    source.normalize_crlf_line_endings();
    defer {
      utils::invalidate_line_number_cache_for(source.view());
    };
    let const scope =
        enter_source_scope(&source, String{heap_allocator(), "a -W word list"});
    let const substitution_mark = mark_process_substitutions();
    defer { cleanup_process_substitutions(substitution_mark); };
    let lexer = Lexer{source.view(), *arena, None, runtime_state().get_mood()};
    lexer.set_is_lexing_array_literal(true);
    let words = ArrayList<const Token *>{scratch_allocator()};

    while (let const *token = lexer.next_shell_token()) {
      if (token->kind() == Token::Kind::EndOfFile) break;
      words.push(token);
    }

    return process_args(words, nullptr, argument_lifetime::Persistent,
                        argument_context::ArrayLiteral);
  } catch (const ErrorBase &error) {
    LOG(Debug, "-W expansion failed, splitting plain: %s",
        error.message().c_str());

    return do_split_plain();
  }
}

} /* namespace koshka */
