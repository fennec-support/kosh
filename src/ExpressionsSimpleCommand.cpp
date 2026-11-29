/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements assignment-only commands, simple command storage, and
 * redirection resolution. It prepares descriptors and process substitutions
 * for execution. ExpressionsSimpleCommandEval.cpp owns alias expansion and
 * final dispatch.
 */

#include "Builtin.hpp"
#include "CLI.hpp"
#include "Errors.hpp"
#include "Eval.hpp"
#include "Expressions.hpp"
#include "ExpressionsInternal.hpp"
#include "Koshkit.hpp"
#include "Lexer.hpp"
#include "Optimizer.hpp"
#include "Tokens.hpp"
#include "base/Arena.hpp"
#include "base/Common.hpp"
#include "base/Debug.hpp"
#include "base/Trace.hpp"
#include "platform/Platform.hpp"
#include "util/Utils.hpp"

namespace koshka {

namespace expressions {

using namespace internal;

static pure fn
is_process_dynamic_name(StringView text,
                        usize      position,
                        bool       is_bash_dynamic) wontthrow -> bool
{
  if (!is_bash_dynamic) return false;
  if (position > 0 && lexer::is_variable_name(text[position - 1])) {
    return false;
  }

  usize end_position = position;

  while (end_position < text.length &&
         lexer::is_variable_name(text[end_position]))
  {
    end_position++;
  }

  return is_process_dynamic_variable_name(
      text.substring_of_length(position, end_position - position));
}

static fn
word_is_safe_for_in_process_substitution(const Word &word,
                                         bool        is_bash_dynamic) wontthrow -> bool
{
  for (let const &segment : word.segments) {
    if (segment.kind == WordSegment::Kind::ProcessSubstitution ||
        segment.kind == WordSegment::Kind::FunctionSubstitution)
    {
      return false;
    }

    if (segment.kind == WordSegment::Kind::VariableReference) {
      if (!segment.text.is_empty() && segment.text[0] == '!') {
        return false;
      }

      if (is_process_dynamic_name(segment.text.view(), 0, is_bash_dynamic))
        return false;
    }

    if ((segment.kind == WordSegment::Kind::VariableReference ||
         segment.kind == WordSegment::Kind::ArithmeticExpansion) &&
        utils::has_command_substitution(segment.text.view()))
    {
      return false;
    }

    if (segment.kind == WordSegment::Kind::ArithmeticExpansion)
      for (usize position = 0; position < segment.text.count(); position++)
        if (is_process_dynamic_name(segment.text.view(), position,
                                    is_bash_dynamic))
          return false;
  }

  return true;
}

AssignCommand::AssignCommand(SourceLocation location, const Assignment *a)
    : Command(steal(location)), m_assignment(a)
{}

AssignCommand::~AssignCommand() = default;

pure fn
AssignCommand::assignment() const wontthrow -> const Assignment *
{
  return m_assignment;
}

fn
AssignCommand::is_assignment() const wontthrow -> bool
{
  return true;
}

fn
AssignCommand::as_assign_command() const wontthrow -> const AssignCommand *
{
  return this;
}

fn
AssignCommand::analyze(AnalysisContext &actx, bool is_unconditional) const throws -> void
{
  ASSERT(m_assignment != nullptr);

  analyze_word_substitutions(actx, m_assignment->value_word(),
                             source_location(), is_unconditional);

  if (actx.is_posix_sh_shebang &&
      m_assignment->get_update_mode() == assignment_update_mode::Append)
  {
    actx.report_diagnostic(diagnostic_id::sc3024, source_location(),
                           {m_assignment->key()});
  }

  let const shape = scan_assignment_value(actx, m_assignment->value_word(),
                                          source_location());

  let const raw_assignment = m_assignment->raw_string();

  check_assignment_value_shape(
      actx, assignment_lint_input{
                m_assignment->key(), raw_assignment.view(), source_location(),
                m_assignment->get_update_mode(), false, shape});

  let const first_colon = raw_assignment.view().find_character(':');
  if (m_assignment->key() == "PATH" &&
      (raw_assignment.view().starts_with(StringView{"PATH=~/"}) ||
       raw_assignment.view().starts_with(StringView{"PATH+=~/"}) ||
       (first_colon.has_value() && raw_assignment.view()
                                       .substring(*first_colon + 1)
                                       .starts_with(StringView{"~/"}))))
  {
    actx.report_diagnostic(diagnostic_id::sc2147, source_location());
  }

  let const has_prompt_control_escape =
      view_contains(raw_assignment.view(), StringView{"\\e"}) ||
      view_contains(raw_assignment.view(), StringView{"\\033"}) ||
      view_contains(raw_assignment.view(), StringView{"\\x1b"});
  let const has_prompt_display_guards =
      view_contains(raw_assignment.view(), StringView{"\\["}) &&
      view_contains(raw_assignment.view(), StringView{"\\]"});
  constexpr PackedStringKey GUARDED_PROMPT_KEYS[] = {
      SSK("KOSH_TRANSIENT_PS1"),
      SSK("KOSH_TRANSIENT_RPS1"),
      SSK("PS1"),
      SSK("RPROMPT"),
      SSK("RPS1"),
  };
  constexpr StaticStringSet GUARDED_PROMPTS{GUARDED_PROMPT_KEYS};

  if (has_prompt_control_escape && !has_prompt_display_guards &&
      GUARDED_PROMPTS.contains(m_assignment->key()))
  {
    actx.report_diagnostic(diagnostic_id::sc2025, source_location());
  }

  optimizer::optimize_node(this, actx);

  let const name = String{heap_allocator(), m_assignment->key()};

  if (actx.walk.is_direct_pipeline_stage) {
    actx.report_diagnostic(diagnostic_id::sc2030_assignment, source_location());
    actx.pipeline_lost_names.add(name.view());
  }

  if (utils::environment_name_is_path(name.view()))
    actx.mark_path_unknown(true);
  if (is_source_location_variable(name.view()))
    actx.mark_working_directory_unknown();

  if (let const bracket = name.view().find_character('['); bracket.has_value())
  {
    let const base = name.view().substring_of_length(0, *bracket);

    expressions::internal::note_subscript_arithmetic(actx, name.view(),
                                                     source_location());
    if (actx.walk.is_direct_pipeline_stage) actx.pipeline_lost_names.add(base);
    if (name.length() > *bracket + 1 && name[name.length() - 1] == ']') {
      let const subscript = name.view().substring_of_length(
          *bracket + 1, name.length() - *bracket - 2);
      if (actx.external_input_names.contains(subscript))
        actx.report_diagnostic(diagnostic_id::external_array_subscript,
                               source_location());
    }

    let const name_location = source_location().subspan(0, base.length);

    actx.note_variable_occurrence(
        base, name_location, variable_occurrence_kind::Assignment,
        !is_unconditional || actx.effects.has_seen_runtime_definer);
    actx.note_variable_assignment(base, source_location(),
                                  is_unconditional &&
                                      !actx.effects.has_seen_runtime_definer);
    actx.note_variable_assignment_record(
        base, nullptr, source_location(),
        !is_unconditional || actx.effects.has_seen_runtime_definer,
        m_assignment->get_update_mode());
    actx.add_array_valued_name(base);
    LOG(All,
        "forgetting the constant for the array base '%.*s' after an element "
        "assignment",
        static_cast<int>(*bracket), name.view().data);
    actx.constant_variables.erase(base);

    return;
  }

  let const name_location = source_location().subspan(0, name.count());

  actx.note_variable_occurrence(
      name.view(), name_location, variable_occurrence_kind::Assignment,
      !is_unconditional || actx.effects.has_seen_runtime_definer,
      m_assignment->get_update_mode());
  actx.note_variable_assignment(name.view(), source_location(),
                                is_unconditional &&
                                    !actx.effects.has_seen_runtime_definer);
  actx.note_variable_assignment_record(
      name.view(), &m_assignment->value_word(), source_location(),
      !is_unconditional || actx.effects.has_seen_runtime_definer,
      m_assignment->get_update_mode());

  if (actx.function_scope_depth > 0 &&
      m_assignment->get_update_mode() != assignment_update_mode::Append &&
      !actx.walk.is_inside_substitution_subshell &&
      !actx.function_local_names.find(name.view()).has_value() &&
      !actx.global_assigned_names.find(name.view()).has_value() &&
      !actx.inherited_global_assigned_names.contains(name.view()) &&
      !(actx.eval_context != nullptr &&
        actx.eval_context->get_variable_value(name.view()).has_value()))
  {
    if (actx.is_posix_mood()) {
      if (!actx.top_level_assigned_names.contains(name.view())) {
        actx.function_global_assignments.push(
            {name.clone_to(heap_allocator()), source_location(),
             actx.get_current_variable_scope()});
      }
    } else {
      actx.report_diagnostic(diagnostic_id::no_local, source_location(),
                             {name.view()});
    }
  }

  if (actx.function_scope_depth == 0 && is_unconditional &&
      !actx.effects.has_seen_runtime_definer &&
      !actx.walk.is_inside_substitution_subshell)
  {
    actx.add_global_assigned_name(name.view(), source_location());
  }

  if (!is_unconditional || actx.effects.has_seen_runtime_definer ||
      m_assignment->get_update_mode() == assignment_update_mode::Append)
  {
    LOG(All,
        "forgetting the constant for '%s', the assignment is conditional, "
        "appends, or follows a runtime definer",
        name.c_str());
    actx.constant_variables.erase(name.view());

    return;
  }

  let const literal = optimizer::literal_word_value(m_assignment->value_word());

  if (literal.has_value()) {
    LOG(All, "recording the constant '%s' = '%s'", name.c_str(),
        literal->c_str());
    actx.constant_variables.set(name.view(), literal->view());
    actx.optimizer_eliminated_count++;
  } else {
    LOG(All,
        "forgetting the constant for '%s', its value is only known at run "
        "time",
        name.c_str());
    actx.constant_variables.erase(name.view());
  }
}

hot fn
AssignCommand::evaluate_impl(EvalContext &cxt, root_evaluation_mode) const throws -> StatusResult
{
  ASSERT(m_assignment != nullptr);

  LOG(All, "assigning the variable '%.*s'",
      static_cast<int>(m_assignment->key().length), m_assignment->key().data);

  cxt.source_store().set_current_location(source_location());

  let const should_run_assignment = publish_command_and_run_debug_trap(
      cxt, [&] throws -> const CopyOnWrite<String> & {
        return m_published_command_text.get(
            cxt.runtime_state().bash_additions_enabled(), [&] {
              return source_command_text(
                  cxt, source_location(), source_end_position(), [&] {
                    return String{heap_allocator(),
                                  m_assignment->raw_string().view()};
                  });
            });
      });

  if (!should_run_assignment) return cxt.execution_store().last_exit_status();

  if (is_async() && cxt.runtime_state().get_mood() != mimic_mood::Default) {
    let const do_assign_in_child =
        [](void *context, EvalContext &child_cxt) throws -> i64 {
      return static_cast<const AssignCommand *>(context)->evaluate_assignment(
          child_cxt);
    };

    return evaluate_async_with(
        cxt, do_assign_in_child,
        const_cast<void *>(static_cast<const void *>(this)));
  }

  return evaluate_assignment(cxt);
}

fn
AssignCommand::evaluate_assignment(EvalContext &cxt) const throws -> i64
{
  let const scratch_mark = cxt.expansion_store().scratch_arena().mark();
  defer {
    cxt.expansion_store().scratch_arena().release(scratch_mark);
  };

  let const did_value_run_substitution =
      m_assignment->value_word().runs_substitution();
  let const substitution_mark = cxt.mark_process_substitutions();
  defer { cxt.cleanup_process_substitutions(substitution_mark); };

  try {
    let value =
        cxt.expand_word_for_assignment(m_assignment->value_word(), true);

    if (cxt.runtime_state().should_echo_expanded()) {
      let trace = String{cxt.scratch_allocator(), m_assignment->key()};
      trace += m_assignment->get_update_mode() == assignment_update_mode::Append
                   ? "+="
                   : "=";
      cxt.append_xtrace_quoted(trace, value.view());
      cxt.write_xtrace(trace.view());
    }

    let const key_view = m_assignment->key();
    let const bracket  = key_view.find_character('[');
    let const is_element_assignment =
        bracket.has_value() && key_view[key_view.length - 1] == ']';
    let assigned_name = is_element_assignment
                            ? key_view.substring_of_length(0, *bracket)
                            : key_view;

    if (!is_element_assignment &&
        m_assignment->get_update_mode() == assignment_update_mode::Replace &&
        cxt.assign_caller_binding_of_circular_nameref(assigned_name,
                                                      value.view()))
    {
      if (!did_value_run_substitution)
        cxt.execution_store().set_last_exit_status(0);
      cxt.publish_single_pipe_status(cxt.execution_store().last_exit_status());

      return cxt.execution_store().last_exit_status();
    }

    let resolved_name = Maybe<String>{};

    if (cxt.variable_store().attributes().is_nameref(assigned_name) &&
        !(is_element_assignment && cxt.is_circular_nameref(assigned_name)))
    {
      rarely {
        try {
          resolved_name = cxt.resolve_nameref_base_for_write(assigned_name);
        } catch (ErrorBase &error) {
          cxt.mark_expansion_error(error,
                                   expansion_error_reach::LineOrPosixScript);
          throw;
        }

        assigned_name = resolved_name->view();
      }
    }

    /* a plain assignment passes the entry it checked to set_shell_variable().
     */
    let const is_plain_assignment =
        !resolved_name.has_value() &&
        m_assignment->get_update_mode() != assignment_update_mode::Append;
    let const checked_entry =
        is_plain_assignment
            ? cxt.variable_store().find_variable_for_write(assigned_name)
            : Maybe<VariableEntry *>{};
    let const is_readonly =
        is_plain_assignment
            ? cxt.is_implicitly_readonly(assigned_name) ||
                  (checked_entry.has_value() &&
                   ((*checked_entry)->attribute_bits &
                    static_cast<u8>(variable_attribute::Readonly)) != 0)
            : cxt.is_readonly(assigned_name);

    if (is_readonly) {
      let error = Error{"Unable to assign '" + assigned_name +
                        "' because it is read only"};
      cxt.mark_expansion_error(error, expansion_error_reach::LineOrPosixScript);
      throw steal(error);
    }

    /* at this point: assigned_name is not read only, and resolved_name holds
       the nameref target when assigned_name was resolved through a nameref. */

    if (is_element_assignment) {
      let const array_name = key_view.substring_of_length(0, *bracket);
      let const subscript  = key_view.substring_of_length(
          *bracket + 1, key_view.length - *bracket - 2);
      cxt.assign_array_element(array_name, subscript, value.view(),
                               m_assignment->get_update_mode());
      if (!did_value_run_substitution) {
        cxt.execution_store().set_last_exit_status(0);
      }

      cxt.publish_single_pipe_status(cxt.execution_store().last_exit_status());

      return cxt.execution_store().last_exit_status();
    }

    let const do_is_plain_append_target = [&]() throws -> bool {
      if (cxt.variable_store().attributes().get_bits(assigned_name) != 0 ||
          cxt.runtime_state().export_all() || cxt.is_exported(assigned_name) ||
          cxt.environment_store().confined_write_depth() > 0 ||
          utils::environment_name_is_path(assigned_name))
      {
        return false;
      }

      for (usize i = 0; i < assigned_name.length; i++) {
        if (assigned_name[i] >= 'a' && assigned_name[i] <= 'z') {
          return true;
        }
      }

      return false;
    };
    if (m_assignment->get_update_mode() == assignment_update_mode::Append &&
        do_is_plain_append_target())
    {
      if (let stored = cxt.variable_store().shell_variables().find_for_write(
              assigned_name))
      {
        (*stored)->append(value.view());
        if (!did_value_run_substitution)
          cxt.execution_store().set_last_exit_status(0);
        cxt.publish_single_pipe_status(
            cxt.execution_store().last_exit_status());

        return cxt.execution_store().last_exit_status();
      }
    }

    if (m_assignment->get_update_mode() == assignment_update_mode::Append) {
      let const current = cxt.get_variable_value(m_assignment->key());
      let       appended =
          String{heap_allocator(),
                 current.has_value() ? current->view() : StringView{}};

      if (cxt.is_integer_variable(assigned_name))
        cxt.append_integer_expression(appended, value.view());
      else
        appended += value;
      value = steal(appended);
    }

    cxt.set_shell_variable(m_assignment->key(), value, checked_entry);
    if (cxt.runtime_state().export_all()) {
      let const &key = m_assignment->key();
      cxt.record_environment_change(key);
      os::set_environment_variable(key, value);
      cxt.mark_exported(key);
    }

    if (!did_value_run_substitution)
      cxt.execution_store().set_last_exit_status(0);
    cxt.publish_single_pipe_status(cxt.execution_store().last_exit_status());

    return cxt.execution_store().last_exit_status();
  } catch (const Error &e) {
    relocate_if_unlocated(e, source_location());
  }
}

cold fn
AssignCommand::write_ast(AstWriter &out) const throws -> void
{
  out.open("assign-command");
  write_ast_command_fields(out);
  write_ast_prefix_assignments(out);
  out.token(m_assignment);
  out.close();
}

fn
AssignCommand::can_evaluate_in_process_substitution(
    const EvalContext &cxt, HashSet &active_functions) const throws
    -> bool
{
  unused(active_functions);

  return !is_async() && !is_timed() &&
         word_is_safe_for_in_process_substitution(
             m_assignment->value_word(),
             cxt.runtime_state().bash_dynamic_variables_enabled());
}

static pure fn
command_word_is_glob(const Word &word) wontthrow -> bool
{
  bool has_open_bracket = false;

  for (let const &segment : word.segments) {
    if (segment.kind != WordSegment::Kind::UnquotedText) continue;

    for (usize i = 0; i < segment.text.count(); i++) {
      let const c = segment.text[i];

      if (c == '*' || c == '?') {
        return true;
      }

      if (c == '[') has_open_bracket = true;
      if (c == ']' && has_open_bracket) {
        return true;
      }
    }
  }

  return false;
}

SimpleCommand::SimpleCommand(SourceLocation             location,
                             ArrayList<const Token *> &&args)
    : Command(steal(location)), m_args(steal(args))
{
  m_first_token_position = m_location.position;
  if (m_args.is_empty()) return;

  let const first     = m_args[0]->source_location();
  let const last      = m_args.back()->source_location();
  m_location.position = first.position;
  m_location.length =
      static_cast<u32>(last.position + last.length - first.position);
  set_source_end_position(m_location.position + m_location.length);
}

fn
SimpleCommand::record_command_lookup() throws -> void
{
  if (m_args.is_empty() || m_args[0]->kind() != Token::Kind::Word) return;

  let const &command_word =
      static_cast<const tokens::WordToken *>(m_args[0])->word();

  m_is_command_word_glob = command_word_is_glob(command_word);

  let const name = get_literal_command_name();

  if (!name.has_value()) return;

  let const builtin = search_builtin(*name);

  m_literal_command_lookup = literal_command_lookup{
      builtin, builtin.has_value() && is_special_builtin_name(*name)};
}

fn
SimpleCommand::get_literal_command_name() const throws
    -> Maybe<StringView>
{
  if (m_args.is_empty() || m_args[0]->kind() != Token::Kind::Word) {
    return None;
  }

  let const &command_word =
      static_cast<const tokens::WordToken *>(m_args[0])->word();

  if (command_word.plain_literal_kind() != Word::PlainLiteral::NotPlain)
    return command_word.constant_value();
  if (command_word.segments.count() == 1 &&
      command_word.segments[0].kind == WordSegment::Kind::UnquotedText)
  {
    return command_word.segments[0].text.view();
  }

  return None;
}

SimpleCommand::~SimpleCommand() = default;

fn
SimpleCommand::set_full_source_end_position(usize position) wontthrow -> void
{
  m_full_source_end_position = static_cast<u32>(position);
}

pure fn
SimpleCommand::full_source_start_position() const wontthrow -> usize
{
  let start_position = usize{m_location.position};

  for (let const &var : m_local_vars) {
    let const assignment_position = var.get_location().position;
    if (assignment_position < start_position)
      start_position = assignment_position;
  }

  return start_position;
}

fn
SimpleCommand::set_first_token_position(usize position) wontthrow -> void
{
  m_first_token_position = static_cast<u32>(position);
}

pure fn
SimpleCommand::first_token_position() const wontthrow -> usize
{
  return m_first_token_position;
}

pure fn
SimpleCommand::assignments_source_end_position() const wontthrow -> usize
{
  let end_position = source_end_position();

  for (let const &var : m_local_vars) {
    let const location         = var.get_location();
    let const var_end_position = usize{location.position} + location.length;
    if (var_end_position > end_position) end_position = var_end_position;
  }

  for (let const &assignment : m_array_args) {
    let const assignment_end_position = usize{assignment.end_position};
    if (assignment_end_position > end_position)
      end_position = assignment_end_position;
  }

  return end_position;
}

pure fn
SimpleCommand::full_source_end_position() const wontthrow -> usize
{
  let const words_end_position = source_end_position();

  return m_full_source_end_position > words_end_position
             ? m_full_source_end_position
             : words_end_position;
}

fn
SimpleCommand::can_evaluate_in_process_substitution(
    const EvalContext &cxt, HashSet &active_functions) const throws
    -> bool
{
  if (is_async() || is_timed() || !m_redirections.is_empty() ||
      !m_array_args.is_empty() || m_args.is_empty())
  {
    return false;
  }

  let const is_bash_dynamic =
      cxt.runtime_state().bash_dynamic_variables_enabled();

  for (let const &assignment : m_local_vars) {
    if (!word_is_safe_for_in_process_substitution(assignment.get_value(),
                                                  is_bash_dynamic))
      return false;
  }

  for (let const argument : m_args) {
    const Word *word;

    if (argument->kind() == Token::Kind::Assignment)
      word = &static_cast<const tokens::Assignment *>(argument)->value_word();
    else if (argument->kind() == Token::Kind::Word)
      word = &static_cast<const tokens::WordToken *>(argument)->word();
    else
      continue;

    if (!word_is_safe_for_in_process_substitution(*word, is_bash_dynamic))
      return false;
  }

  let const command_name = static_command_name(m_args[0]);

  if (!command_name.has_value()) return false;

  /* an alias of the command word expands at run time into any command, so
     only a word that is no alias is checked by its name. */
  if (cxt.scope_store().has_aliases() &&
      cxt.is_shopt_enabled(shopt_option_id::ExpandAliases) &&
      cxt.scope_store().find_alias(*command_name).has_value())
  {
    return false;
  }

  /* at this point: command_name is the static name of m_args[0], and every
     word argument is safe for in-process substitution. */
  if (let const function_body =
          cxt.function_store().find_function(*command_name);
      function_body.has_value())
  {
    if (!active_functions.add(*command_name)) return true;
    defer { active_functions.remove(*command_name); };

    return function_body->can_evaluate_in_process_substitution(
        cxt, active_functions);
  }

  /* an in-process substitution keeps no working directory reference, so no
     builtin in this set may change the working directory. */
  constexpr PackedStringKey SAFE_BUILTIN_KEYS[] = {
      SSK(":"),     SSK("echo"),   SSK("false"),  SSK("let"),
      SSK("local"), SSK("printf"), SSK("return"), SSK("true"),
  };
  constexpr StaticStringSet SAFE_BUILTINS{SAFE_BUILTIN_KEYS};

  return SAFE_BUILTINS.contains(*command_name);
}

fn
SimpleCommand::set_redirections(ArrayList<Redirection> &&redirections)
    throws -> void
{
  for (let &redirection : redirections) {
    redirection.has_state_changing_target =
        internal::redirection_target_can_change_state(redirection.target);
  }

  m_redirections.fill(steal(redirections));
}

fn
SimpleCommand::append_redirection(const Redirection &redirection,
                                  Allocator          allocator) throws -> void
{
  ArrayList<Redirection> redirections{allocator};
  redirections.reserve(m_redirections.count() + 1);

  for (let const &existing : m_redirections) {
    redirections.push(existing);
  }

  redirections.push(redirection);
  redirections.back().has_state_changing_target =
      internal::redirection_target_can_change_state(redirection.target);
  m_redirections.fill(steal(redirections));
}

fn
SimpleCommand::set_array_args(
    ArrayList<array_builtin_assignment> &&array_args) throws -> void
{
  m_array_args.fill(steal(array_args));
}

namespace {

using expressions::Redirection;

fn
bind_nonstandard_fd(ArrayList<nonstandard_descriptor> &nonstandard,
                    nonstandard_descriptor             binding) throws -> void
{
  for (let &existing : nonstandard) {
    if (existing.target_fd != binding.target_fd) continue;

    if (existing.file_fd != KOSH_INVALID_FD && !existing.is_file_borrowed) {
      os::close_fd(existing.file_fd);
    }

    existing = binding;

    return;
  }

  nonstandard.push(binding);
}

fn
assign_redirected_fd(ExecContext                       &ec,
                     ArrayList<nonstandard_descriptor> &nonstandard,
                     i32                                fd,
                     os::descriptor                     file_fd,
                     bool is_file_borrowed = false) throws -> void
{
  Maybe<os::descriptor> *slot             = nullptr;
  bool                  *is_slot_borrowed = nullptr;

  switch (fd) {
  case 0:
    slot             = &ec.in_fd;
    is_slot_borrowed = &ec.is_in_fd_borrowed;
    break;
  case 1:
    slot             = &ec.out_fd;
    is_slot_borrowed = &ec.is_out_fd_borrowed;
    break;
  case 2:
    slot             = &ec.err_fd;
    is_slot_borrowed = &ec.is_err_fd_borrowed;
    break;
  default:
    bind_nonstandard_fd(
        nonstandard, nonstandard_descriptor{file_fd, fd, -1, is_file_borrowed});

    return;
  }

  if (*slot && !*is_slot_borrowed) {
    os::close_fd(**slot);
  }

  *slot             = file_fd;
  *is_slot_borrowed = is_file_borrowed;
}

struct resolved_duplication
{
  i32           fd{-1};
  Maybe<String> both_streams_file{};
};

fn
resolve_duplication(const Redirection &redir,
                    EvalContext       &cxt,
                    bool              *did_open_or_stage_fail) throws
    -> resolved_duplication
{
  if (redir.target == nullptr)
    return resolved_duplication{redir.dup_fd, koshka::None};

  ArrayList<const Token *> target_tokens{cxt.scratch_allocator()};
  target_tokens.push(redir.target);
  ArrayList<String> fields = cxt.process_args(target_tokens);

  if (fields.count() != 1) {
    if (did_open_or_stage_fail != nullptr) *did_open_or_stage_fail = true;
    throw ErrorWithLocation{redir.target->source_location(),
                            "Duplication target is not a single descriptor"};
  }

  String &field = fields[0];

  if (field == "-")
    return resolved_duplication{Redirection::DUP_FD_CLOSE, koshka::None};

  let const parsed_descriptor = field.view().to<i64>();

  if (parsed_descriptor.is_error() || parsed_descriptor.value() < 0) {
    if (redir.is_dup_filename_allowed)
      return resolved_duplication{-1, steal(field)};
    if (did_open_or_stage_fail != nullptr) *did_open_or_stage_fail = true;
    throw ErrorWithLocation{redir.target->source_location(),
                            "'" + field + "' is not a valid descriptor"};
  }

  if (parsed_descriptor.value() > INT32_MAX) {
    if (did_open_or_stage_fail != nullptr) *did_open_or_stage_fail = true;
    throw ErrorWithLocation{redir.target->source_location(),
                            field + ": Bad file descriptor"};
  }

  /* at this point: field is a single word other than "-", and the
     parsed descriptor is in the range 0 to INT32_MAX. */
  return resolved_duplication{static_cast<i32>(parsed_descriptor.value()),
                              koshka::None};
}

} /* namespace */

static fn
redirection_open_mode(Redirection::Kind kind, bool is_noclobber_set) wontthrow
    -> os::file_open_mode
{
  switch (kind) {
  case Redirection::Kind::TruncateOutput:
    return is_noclobber_set ? os::file_open_mode::TruncateNoClobber
                            : os::file_open_mode::Truncate;
  case Redirection::Kind::TruncateOutputOverride:
    return os::file_open_mode::Truncate;
  case Redirection::Kind::AppendOutput: return os::file_open_mode::Append;
  case Redirection::Kind::ReadWrite:    return os::file_open_mode::ReadWrite;
  case Redirection::Kind::ReadInput:    return os::file_open_mode::Read;
  default:                              unreachable("only a file-opening redirection has an open mode");
  }
}

static fn
redirection_open_error(StringView path) throws -> String
{
  let const system_error = os::last_system_error_message();

  if (os::path_is_directory(path))
    return String{heap_allocator(), "Is a directory"};

  return system_error;
}

wontreturn fn
reject_restricted_output_redirection(
    const Redirection    &redir,
    const SourceLocation &fallback_location,
    bool                 *did_open_or_stage_fail) throws -> void
{
  if (did_open_or_stage_fail != nullptr) *did_open_or_stage_fail = true;
  throw ErrorWithLocation{
      redir.target != nullptr ? redir.target->source_location()
                              : fallback_location,
      "Output redirection is forbidden in a restricted shell"};
}

static fn
text_can_assign(StringView text) wontthrow -> bool
{
  return text.find_character('=').has_value() ||
         view_contains(text, StringView{"++"}) ||
         view_contains(text, StringView{"--"});
}

pure fn
internal::redirection_target_can_change_state(const Token *target) wontthrow
    -> bool
{
  if (target == nullptr || target->kind() != Token::Kind::Word) {
    return false;
  }

  for (let const &segment :
       static_cast<const tokens::WordToken *>(target)->word().segments)
  {
    switch (segment.kind) {
    case WordSegment::Kind::FunctionSubstitution: return true;

    case WordSegment::Kind::ArithmeticExpansion:
    case WordSegment::Kind::VariableReference:
      if (text_can_assign(segment.text.view())) return true;
      break;

    default: break;
    }
  }

  return false;
}

pure fn
Redirection::can_change_state() const wontthrow -> bool
{
  if (kind == Kind::Heredoc) {
    return should_expand_heredoc && heredoc != nullptr &&
           heredoc->has_state_effect;
  }

  return has_state_changing_target;
}

pure fn
internal::redirections_can_change_state(
    const SparseList<Redirection> &redirections) wontthrow -> bool
{
  for (let const &redir : redirections) {
    if (redir.can_change_state()) return true;
  }

  return false;
}

fn
internal::snapshot_child_redirection_state(EvalContext &cxt) throws
    -> Maybe<eval_state_snapshot>
{
  try {
    return cxt.snapshot_state();
  } catch (const Error &) {
    return None;
  }
}

fn
internal::discard_child_redirection_state(
    EvalContext &cxt, Maybe<eval_state_snapshot> &snapshot) wontthrow -> void
{
  if (!snapshot.has_value()) return;

  try {
    cxt.restore_state(snapshot.take());
  } catch (const Error &) {}
}

fn
internal::install_both_streams(
    os::descriptor                   file_fd,
    ArrayList<os::saved_descriptor> *saved) throws -> bool
{
  let is_installed_in_place = false;
  let did_install_both      = true;

  for (i32 target = 1; target <= 2; target++) {
    if (os::descriptor_is_shell_fd(file_fd, target)) {
      is_installed_in_place = true;
      if (saved != nullptr) {
        saved->push(
            os::saved_descriptor{.shell_fd = target, .was_open = false});
      }
      if (!os::keep_shell_fd_for_children(target)) did_install_both = false;
    } else if (saved != nullptr) {
      let const previous = os::save_and_replace_descriptor(target, file_fd);

      saved->push(previous);
      if (!previous.is_dup2_ok) did_install_both = false;
    } else if (!os::replace_descriptor(target, file_fd)) {
      did_install_both = false;
    }
  }

  if (!is_installed_in_place) os::close_fd(file_fd);

  return did_install_both;
}

fn
internal::resolve_redirection(const Redirection    &redir,
                              EvalContext          &cxt,
                              const SourceLocation &fallback_location,
                              bool                 *did_open_or_stage_fail,
                              bool                  should_memoize_fds) throws
    -> resolved_redirection
{
  if (redir.writes_file() &&
      cxt.runtime_state().option_is_enabled(shell_option_id::Restricted))
  {
    reject_restricted_output_redirection(redir, fallback_location,
                                         did_open_or_stage_fail);
  }

  if (redir.kind == Redirection::Kind::Heredoc ||
      redir.kind == Redirection::Kind::HereString)
  {
    let expanded_body = String{cxt.scratch_allocator()};
    let body          = StringView{};

    if (redir.kind == Redirection::Kind::Heredoc) {
      ASSERT(redir.heredoc != nullptr);
      body = redir.heredoc->text.view();
      if (redir.should_expand_heredoc) {
        let                   source_location         = SourceLocation{};
        const SourceLocation *source_location_pointer = nullptr;

        if (redir.heredoc->source_mapping == heredoc_source_mapping::Contiguous)
        {
          source_location =
              SourceLocation{redir.heredoc->source_position, body.length,
                             fallback_location.source_name_index};
          source_location_pointer = &source_location;
        }

        try {
          expanded_body =
              cxt.expand_heredoc_body(body, source_location_pointer);
        } catch (const InterruptErrorWithLocation &) {
          throw;
        } catch (const Error &error) {
          if (cxt.runtime_state().get_mood() == mimic_mood::Default ||
              (!error.is_script_fatal() &&
               !cxt.runtime_state().is_posix_mode()))
          {
            throw;
          }

          if (did_open_or_stage_fail != nullptr) *did_open_or_stage_fail = true;
          relocate_if_unlocated(error, fallback_location);
        }

        body = expanded_body.view();
      }
    } else {
      ASSERT(redir.target != nullptr);
      expanded_body = cxt.expand_word_for_assignment(
          static_cast<const tokens::WordToken *>(redir.target)->word(), true);
      expanded_body += "\n";
      body = expanded_body.view();
    }

    let opened = os::write_to_temp_file(body);

    if (!opened) {
      if (did_open_or_stage_fail != nullptr) *did_open_or_stage_fail = true;
      throw ErrorWithLocation{redir.target != nullptr
                                  ? redir.target->source_location()
                                  : fallback_location,
                              "Could not stage the heredoc body: " +
                                  os::last_system_error_message()};
    }

    return resolved_redirection{redirection_outcome::Heredoc, redir.fd,
                                opened.take(), -1};
  }

  if (redir.kind == Redirection::Kind::DuplicateOutput ||
      redir.kind == Redirection::Kind::DuplicateInput)
  {
    let resolved_dup = resolve_duplication(redir, cxt, did_open_or_stage_fail);

    if (resolved_dup.both_streams_file.has_value()) {
      if (cxt.runtime_state().option_is_enabled(shell_option_id::Restricted)) {
        reject_restricted_output_redirection(redir, fallback_location,
                                             did_open_or_stage_fail);
      }

      let opened = os::open_file_descriptor(
          *resolved_dup.both_streams_file,
          redirection_open_mode(Redirection::Kind::TruncateOutput,
                                cxt.runtime_state().no_clobber()));
      if (!opened) {
        if (did_open_or_stage_fail != nullptr) *did_open_or_stage_fail = true;
        throw ErrorWithLocation{
            redir.target->source_location(),
            "Could not open '" + *resolved_dup.both_streams_file + "': " +
                redirection_open_error(*resolved_dup.both_streams_file)};
      }

      return resolved_redirection{redirection_outcome::BothStreams, 1,
                                  opened.take(), -1};
    }

    return resolved_redirection{
        redirection_outcome::Duplicate, redir.fd, {}, resolved_dup.fd};
  }

  ASSERT(redir.target != nullptr);

  ArrayList<const Token *> target_tokens{cxt.scratch_allocator()};
  target_tokens.push(redir.target);
  const ArrayList<String> target =
      cxt.process_args(target_tokens, nullptr, argument_lifetime::Transient);

  if (target.count() != 1) {
    if (did_open_or_stage_fail != nullptr) *did_open_or_stage_fail = true;
    throw ErrorWithLocation{redir.target->source_location(),
                            "Redirection target is not a single file"};
  }

  let const mode =
      redirection_open_mode(redir.kind, cxt.runtime_state().no_clobber());

  const String &target_path = target[0];

  const bool should_memoize_append = should_memoize_fds &&
                                     mode == os::file_open_mode::Append &&
                                     cxt.execution_store().loop_depth() > 0 &&
                                     redir.fd_allocation_name_token == nullptr;

  if (should_memoize_append) {
    let const cached = cxt.find_loop_redirect_fd(redir.fd, target_path, mode);

    if (cached.has_value())
      return resolved_redirection{redirection_outcome::OpenedFile, redir.fd,
                                  cached.value(), -1, true};
  }

  bool did_signal_arrive = false;
  let  opened = os::open_file_descriptor_until_signal(target_path, mode,
                                                      did_signal_arrive);

  while (!opened && did_signal_arrive) {
    cxt.run_pending_traps();
    if (cxt.control_flow_store().has_pending() &&
        !cxt.control_flow_store().has_pending_loop_jump())
    {
      throw TrapAbandonedRedirection{};
    }

    opened = os::open_file_descriptor_until_signal(target_path, mode,
                                                   did_signal_arrive);
  }

  if (!opened) {
    if (did_open_or_stage_fail != nullptr) *did_open_or_stage_fail = true;

    if (os::INTERRUPT_REQUESTED)
      throw InterruptErrorWithLocation{redir.target->source_location()};

    throw ErrorWithLocation{redir.target->source_location(),
                            "Could not open '" + target_path +
                                "': " + redirection_open_error(target_path)};
  }

  /* at this point: target_path is the single expanded word, and file_fd is
     an open descriptor that the returned resolved_redirection carries. */
  let const file_fd = opened.take();

  /* a descriptor that already sits at the redirected number is closed when
     the command finishes, so the loop cannot keep it. */
  let const is_retained =
      should_memoize_append && !os::descriptor_is_shell_fd(file_fd, redir.fd) &&
      cxt.retain_loop_redirect_fd(redir.fd, target_path, mode, file_fd);

  return resolved_redirection{redirection_outcome::OpenedFile, redir.fd,
                              file_fd, -1, is_retained};
}

static fn
read_fd_allocation_value(EvalContext                &cxt,
                         const fd_allocation_target &target) throws
    -> Maybe<String>
{
  if (!target.has_subscript) return cxt.get_variable_value(target.name);

  let value =
      cxt.read_array_element_arithmetic_text(target.name, target.subscript);
  if (value.is_empty()) return None;

  return value;
}

fn
internal::allocate_redirection_descriptor(
    const Redirection          &redir,
    const resolved_redirection &resolved,
    EvalContext                &cxt,
    const SourceLocation       &location,
    bool                       *did_open_or_stage_fail,
    const Maybe<String>        *known_current_value) throws -> i32
{
  if (redir.fd_allocation_name_token == nullptr) return redir.fd;

  let const &allocation_word =
      static_cast<const tokens::WordToken *>(redir.fd_allocation_name_token)
          ->word();
  let const target = allocation_word.get_fd_allocation_target();
  ASSERT(target.has_value());
  let const allocation_name = allocation_word.fd_allocation_name();
  ASSERT(allocation_name.has_value());

  if (resolved.kind == redirection_outcome::Duplicate &&
      resolved.dup_from_fd == Redirection::DUP_FD_CLOSE)
  {
    let const  read_value = known_current_value != nullptr
                                ? Maybe<String>{}
                                : read_fd_allocation_value(cxt, *target);
    let const *current_value =
        known_current_value != nullptr ? known_current_value : &read_value;

    if (current_value->has_value()) {
      let const parsed = (*current_value)->view().to<i64>();
      if (!parsed.is_error() && parsed.value() >= 0 &&
          parsed.value() <= INT32_MAX)
      {
        return static_cast<i32>(parsed.value());
      }
    }

    if (did_open_or_stage_fail != nullptr) *did_open_or_stage_fail = true;
    throw ErrorWithLocation{
        location, "'" + String{heap_allocator(), *allocation_name}
           +
                      "' is not associated with any descriptor"
    };
  }

  /* the opened target or staged body is not placed yet, so a throw from here
     on closes it. */
  let const do_close_unplaced = [&] wontthrow {
    if (resolved.kind != redirection_outcome::Duplicate && !resolved.is_cached)
      os::close_fd(resolved.opened_fd);
  };

  let const allocated_fd = os::allocate_free_shell_fd(10);

  if (allocated_fd < 0) {
    do_close_unplaced();
    if (did_open_or_stage_fail != nullptr) *did_open_or_stage_fail = true;
    throw ErrorWithLocation{location, "Could not allocate a file descriptor"};
  }

  /* at this point: allocated_fd is at least 0 and is not yet stored in the
     target variable. */
  let const allocated_text = String::from(allocated_fd, heap_allocator());

  try {
    if (target->has_subscript) {
      cxt.assign_array_element(target->name, target->subscript,
                               allocated_text.view(),
                               assignment_update_mode::Replace);
    } else {
      cxt.set_shell_variable(target->name, allocated_text.view());
    }
  } catch (...) {
    do_close_unplaced();
    throw;
  }

  return allocated_fd;
}

static pure fn
should_reprint_source(StringView source, bool has_bash_additions) wontthrow
    -> bool
{
  for (usize position = 0; position < source.length; position++) {
    let const byte = source[position];

    if (byte == '\t') return true;

    if (position == 0) continue;

    let const previous_byte = source[position - 1];

    if (byte == ' ' && previous_byte == ' ') {
      return true;
    }

    if (byte == '(' &&
        (previous_byte == '$' || previous_byte == '<' || previous_byte == '>'))
    {
      return true;
    }

    if (byte == '\'' && previous_byte == '$' && has_bash_additions) {
      return true;
    }

    if (byte == '\n' && previous_byte == '\\') {
      return true;
    }
  }

  return false;
}

static pure fn
scan_ansi_c_quote_end(StringView source, usize body_start) wontthrow
    -> Maybe<usize>
{
  for (usize position = body_start; position < source.length; position++) {
    if (source[position] == '\'') return position + 1;

    if (source[position] == '\\') position++;
  }

  return None;
}

static fn
append_reprinted_source(String    &out,
                        StringView source,
                        bool       should_collapse_blanks,
                        bool       should_space_operators,
                        bool       should_join_lines,
                        bool       has_bash_additions,
                        bool       is_separate_text = false) throws -> void;

/* memory: none.
   time:   linear in the scanned region. each $( is skipped by one
           scan_balanced_shell_region() call, so each byte is scanned once. */
static fn
find_double_quote_end(StringView source, usize position) throws -> usize
{
  while (position < source.length) {
    let const byte = source[position];

    if (byte == '\\' && position + 1 < source.length) {
      position += 2;
      continue;
    }

    if (byte == '"') return position;

    if (byte == '$' && position + 1 < source.length &&
        source[position + 1] == '(')
    {
      let const end =
          lexer::scan_balanced_shell_region(source, position + 2, ')');

      if (!end.has_value()) return source.length;

      position = *end;
      continue;
    }

    position++;
  }

  return source.length;
}

static pure fn
trimmed_reprint_body(StringView body) wontthrow -> StringView
{
  while (!body.is_empty() && (lexer::is_whitespace(body[0]) || body[0] == '\n'))
  {
    body = body.substring(1);
  }

  while (!body.is_empty() && (lexer::is_whitespace(body[body.length - 1]) ||
                              body[body.length - 1] == '\n'))
  {
    body = body.substring_of_length(0, body.length - 1);
  }

  return body;
}

struct reprinted_redirection
{
  usize      length;
  StringView spelling;
  i32        default_fd;
  i32        fd;
  bool       is_duplication;
};

static pure fn
match_reprinted_redirection(StringView source,
                            usize      position,
                            bool       is_token_start) wontthrow
    -> Maybe<reprinted_redirection>
{
  usize scan = position;
  i32   fd   = -1;

  if (lexer::is_number(source[scan])) {
    if (!is_token_start) return {};

    i64 parsed_fd = 0;

    while (scan < source.length && lexer::is_number(source[scan])) {
      parsed_fd = (parsed_fd * 10) + (source[scan] - '0');

      if (parsed_fd > 0xffff) return {};

      scan++;
    }

    if (scan >= source.length) return {};

    if (source[scan] != '<' && source[scan] != '>') {
      return {};
    }

    fd = static_cast<i32>(parsed_fd);
  }

  /* at this point: fd is -1 when no digits precede the operator, and
     otherwise it holds the parsed descriptor from 0 to 0xffff, with
     source[scan] equal to '<' or '>'. */
  let const byte       = source[scan];
  let const next_byte  = scan + 1 < source.length ? source[scan + 1] : '\0';
  let const third_byte = scan + 2 < source.length ? source[scan + 2] : '\0';

  reprinted_redirection redirection{};
  redirection.default_fd     = -1;
  redirection.fd             = fd;
  redirection.is_duplication = false;

  if (byte == '>') {
    redirection.default_fd = 1;

    switch (next_byte) {
    case '&':
      redirection.spelling       = StringView{">&"};
      redirection.is_duplication = true;
      break;
    case '>': redirection.spelling = StringView{">>"}; break;
    case '|': redirection.spelling = StringView{">|"}; break;
    default:  redirection.spelling = StringView{">"}; break;
    }
  } else if (byte == '<') {
    redirection.default_fd = 0;

    if (next_byte == '&') {
      redirection.spelling       = StringView{"<&"};
      redirection.is_duplication = true;
    } else if (next_byte == '<' && third_byte == '<') {
      redirection.spelling = StringView{"<<<"};
    } else if (next_byte == '<' && third_byte == '-') {
      redirection.spelling = StringView{"<<-"};
    } else if (next_byte == '<') {
      redirection.spelling = StringView{"<<"};
    } else if (next_byte == '>') {
      redirection.spelling = StringView{"<>"};
    } else {
      redirection.spelling = StringView{"<"};
    }
  } else if (byte == '&' && next_byte == '>') {
    redirection.spelling =
        third_byte == '>' ? StringView{"&>>"} : StringView{"&>"};
  } else {
    return {};
  }

  redirection.length = (scan - position) + redirection.spelling.length;

  return redirection;
}

static pure fn
has_reprint_remainder(StringView source, usize position) wontthrow -> bool
{
  while (position < source.length) {
    if (!lexer::is_whitespace(source[position]) && source[position] != '\n') {
      return true;
    }

    position++;
  }

  return false;
}

static fn
append_reprinted_subshell(String    &out,
                          StringView region,
                          bool       has_bash_additions) throws -> void
{
  let const body =
      trimmed_reprint_body(region.substring_of_length(1, region.length - 2));

  if (body.is_empty()) {
    out.append(region);

    return;
  }

  out.append("( ");
  append_reprinted_source(out, body, true, true, true, has_bash_additions);
  out.append(" )");
}

/* memory: appends to out, which the caller owns and which grows through
           heap_allocator(). the decoded ANSI-C string is a local String freed
           at the end of its block. recursion follows nested $( regions, (
           regions, and "..." regions.
   time:   O(n * d) for n source bytes and nesting depth d. each nested region
           is scanned by its scan_balanced_shell_region() call and again by the
           recursive call over its body.

   e.g. source = "a&&b|c" with should_collapse_blanks, should_space_operators,
        and should_join_lines set
     'a'       -> out = "a"
     "&&" at 1 -> " && " appended, out = "a && ", position = 3
     'b'       -> out = "a && b"
     '|' at 4  -> " | " appended, out = "a && b | ", position = 5
     'c'       -> out = "a && b | c" */
static fn
append_reprinted_source(String    &out,
                        StringView source,
                        bool       should_collapse_blanks,
                        bool       should_space_operators,
                        bool       should_join_lines,
                        bool       has_bash_additions,
                        bool       is_separate_text) throws -> void
{
  let const start_length   = out.length();
  let const blank_boundary = is_separate_text ? start_length : 0;
  usize     position       = 0;

  while (position < source.length) {
    let const byte = source[position];

    if (byte == '\\' && position + 1 < source.length) {
      if (source[position + 1] == '\n') {
        position += 2;
        continue;
      }

      out.push(byte);
      out.push(source[position + 1]);
      position += 2;
      continue;
    }

    if (should_collapse_blanks && lexer::is_whitespace(byte)) {
      while (position < source.length && lexer::is_whitespace(source[position]))
      {
        position++;
      }

      if (out.length() > blank_boundary && out.back() != ' ') {
        out.push(' ');
      }

      continue;
    }

    if ((byte == '\'' && should_collapse_blanks) || byte == '`') {
      let const start = position++;

      while (position < source.length && source[position] != byte) {
        position++;
      }

      if (position < source.length) position++;
      out.append(source.substring_of_length(start, position - start));
      continue;
    }

    if (byte == '"') {
      let const end = find_double_quote_end(source, position + 1);
      out.push('"');
      append_reprinted_source(
          out, source.substring_of_length(position + 1, end - position - 1),
          false, false, false, has_bash_additions);

      if (end < source.length) {
        out.push('"');
        position = end + 1;
      } else {
        position = end;
      }

      continue;
    }

    if (byte == '$' && position + 1 < source.length) {
      let const next_byte = source[position + 1];

      if (next_byte == '\'' && should_collapse_blanks && has_bash_additions) {
        let const end = scan_ansi_c_quote_end(source, position + 2);

        if (end.has_value()) {
          let decoded = String{heap_allocator()};
          utils::decode_ansi_c_quote(
              decoded,
              source.substring_of_length(position + 2, *end - position - 3));
          append_shell_quoted_arg(out, decoded.view(), true);
          position = *end;
          continue;
        }
      }

      if (next_byte == '{' || next_byte == '(') {
        let const is_arithmetic = next_byte == '(' &&
                                  position + 2 < source.length &&
                                  source[position + 2] == '(';
        let const closing_byte = next_byte == '{' ? '}' : ')';
        let const end = lexer::scan_balanced_shell_region(source, position + 2,
                                                          closing_byte);

        if (!end.has_value()) {
          out.append(source.substring(position));

          return;
        }

        if (next_byte == '{' || is_arithmetic) {
          out.append(source.substring_of_length(position, *end - position));
          position = *end;
          continue;
        }

        let const body = trimmed_reprint_body(
            source.substring_of_length(position + 2, *end - position - 3));

        out.append(!body.is_empty() && body[0] == '(' ? "$( " : "$(");
        append_reprinted_source(out, body, true, true, false,
                                has_bash_additions);
        out.push(')');
        position = *end;
        continue;
      }
    }

    if (should_collapse_blanks && (byte == '<' || byte == '>') &&
        position + 1 < source.length && source[position + 1] == '(')
    {
      let const end =
          lexer::scan_balanced_shell_region(source, position + 2, ')');

      if (end.has_value()) {
        if (should_space_operators && out.length() > start_length &&
            out.back() != ' ')
        {
          out.push(' ');
        }

        out.push(byte);
        out.push('(');
        append_reprinted_source(out,
                                trimmed_reprint_body(source.substring_of_length(
                                    position + 2, *end - position - 3)),
                                true, true, true, has_bash_additions);
        out.push(')');
        position = *end;
        continue;
      }
    }

    if (should_space_operators) {
      let const is_token_start = out.length() == start_length ||
                                 out.back() == ' ' || out.back() == '\n';
      let const next_byte =
          position + 1 < source.length ? source[position + 1] : '\0';

      let do_trim_trailing_blank = [&] {
        while (out.length() > start_length && out.back() == ' ') {
          out.pop_back();
        }
      };

      let do_skip_following_blanks = [&] {
        while (position < source.length &&
               (lexer::is_whitespace(source[position]) ||
                source[position] == '\n'))
        {
          position++;
        }
      };

      let do_append_operator = [&](StringView text, usize operator_length) {
        do_trim_trailing_blank();

        if (out.length() == start_length) text = text.substring(1);

        out.append(text);
        position += operator_length;
        do_skip_following_blanks();
      };

      if (byte == '#' && is_token_start) {
        while (position < source.length && source[position] != '\n') {
          position++;
        }

        do_trim_trailing_blank();
        continue;
      }

      if (byte == '(' && is_token_start && next_byte != '(') {
        let const end =
            lexer::scan_balanced_shell_region(source, position + 1, ')');

        if (end.has_value()) {
          append_reprinted_subshell(
              out, source.substring_of_length(position, *end - position),
              has_bash_additions);
          position = *end;
          continue;
        }
      }

      let const matched =
          match_reprinted_redirection(source, position, is_token_start);

      if (matched.has_value()) {
        let const redirection = *matched;
        i32       printed_fd  = -1;

        if (out.length() > start_length && out.back() != ' ') {
          out.push(' ');
        }

        if (redirection.is_duplication) {
          printed_fd =
              redirection.fd != -1 ? redirection.fd : redirection.default_fd;
        } else if (redirection.fd != -1 &&
                   redirection.fd != redirection.default_fd)
        {
          printed_fd = redirection.fd;
        }

        if (printed_fd != -1) {
          out += String::from(static_cast<i64>(printed_fd), heap_allocator());
        }

        out.append(redirection.spelling);
        position += redirection.length;

        if (!redirection.is_duplication) {
          out.push(' ');
          do_skip_following_blanks();
        }

        continue;
      }

      if (byte == ';' && (next_byte == ';' || next_byte == '&')) {
        do_trim_trailing_blank();

        while (position < source.length &&
               (source[position] == ';' || source[position] == '&'))
        {
          out.push(source[position]);
          position++;
        }

        do_skip_following_blanks();

        if (position < source.length) out.push(' ');

        continue;
      }

      if (byte == ';' || (should_join_lines && byte == '\n')) {
        position++;
        do_trim_trailing_blank();

        if (!has_reprint_remainder(source, position)) {
          position = source.length;
          continue;
        }

        out.append("; ");
        do_skip_following_blanks();
        continue;
      }

      if (byte == '&' && next_byte == '&') {
        do_append_operator(StringView{" && "}, 2);
        continue;
      }

      if (byte == '|' && next_byte == '|') {
        do_append_operator(StringView{" || "}, 2);
        continue;
      }

      if (byte == '|' && next_byte == '&') {
        do_append_operator(StringView{" 2>&1 | "}, 2);
        continue;
      }

      if (byte == '|') {
        do_append_operator(StringView{" | "}, 1);
        continue;
      }

      if (byte == '&') {
        position++;
        do_trim_trailing_blank();

        if (out.length() > start_length) out.push(' ');

        out.push('&');
        do_skip_following_blanks();

        if (position < source.length) out.push(' ');

        continue;
      }
    }

    out.push(byte);
    position++;
  }
}

static fn
append_command_text(String    &out,
                    StringView source,
                    bool       has_bash_additions) throws -> void
{
  if (!should_reprint_source(source, has_bash_additions)) {
    out.append(source);
    return;
  }

  out.reserve(out.length() + source.length);
  append_reprinted_source(out, source, true, false, false, has_bash_additions,
                          true);
}

/* memory: returns a String from heap_allocator() that the caller owns. when
           the source is reprinted, the String reserves source.length bytes.
   time:   O(n) for the scan in should_reprint_source(). the reprint pass
           costs O(n * d) for nesting depth d, as in
   append_reprinted_source(). */
fn
internal::reprinted_command_text(StringView source,
                                 bool       has_bash_additions) throws
    -> String
{
  let text = String{heap_allocator()};

  append_command_text(text, source, has_bash_additions);

  return text;
}

fn
internal::subshell_command_text(EvalContext          &cxt,
                                const SourceLocation &location,
                                usize                 end_position) throws -> String
{
  let       text   = String{heap_allocator()};
  let const source = cxt.source_text_in_span(location, end_position);

  if (source.length == 0 || source[0] != '(') {
    return text;
  }

  let const body_end = lexer::scan_balanced_shell_region(source, 1, ')');

  if (!body_end.has_value()) return text;

  /* at this point: source starts with '(', and body_end holds the end of
     the balanced region returned by scan_balanced_shell_region(). */
  let const has_bash_additions = cxt.runtime_state().bash_additions_enabled();

  text.reserve(source.length + 2);
  append_reprinted_subshell(text, source.substring_of_length(0, *body_end),
                            has_bash_additions);

  if (*body_end < source.length) {
    append_reprinted_source(text, source.substring(*body_end), true, true,
                            false, has_bash_additions);
  }

  return text;
}

fn
internal::append_word_source_text(EvalContext &cxt,
                                  String      &out,
                                  const Token &word) throws -> void
{
  let const text = cxt.source_text_in_span(word.source_location(), 0);

  if (text.length != 0) {
    append_command_text(out, text,
                        cxt.runtime_state().bash_additions_enabled());

    return;
  }

  out += word.raw_string();
}

static fn
append_redirection_descriptor(String            &out,
                              const Redirection &redir,
                              i32                default_fd) throws -> void
{
  if (redir.fd_allocation_name_token != nullptr) {
    let const name =
        static_cast<const tokens::WordToken *>(redir.fd_allocation_name_token)
            ->word()
            .fd_allocation_name();

    if (name.has_value()) {
      out.push('{');
      out.append(*name);
      out.push('}');

      return;
    }
  }

  if (redir.fd == default_fd) return;

  /* at this point: no fd allocation name was appended, and redir.fd differs
     from default_fd. */
  out += String::from(static_cast<i64>(redir.fd), heap_allocator());
}

fn
internal::heredoc_terminator(const Redirection &redir) throws -> String
{
  ASSERT(redir.heredoc_delimiter != nullptr);
  let terminator =
      static_cast<const tokens::WordToken *>(redir.heredoc_delimiter)
          ->word()
          .to_literal_string();

  if (redir.should_strip_heredoc_tabs && !redir.has_separated_strip_operator &&
      !terminator.is_empty())
  {
    return String{heap_allocator(), terminator.view().substring(1)};
  }

  return terminator;
}

static fn
append_one_redirection(EvalContext       &cxt,
                       String            &out,
                       const Redirection &redir) throws -> void
{
  let const do_append_target = [&] throws {
    if (redir.target != nullptr)
      append_word_source_text(cxt, out, *redir.target);
  };

  switch (redir.kind) {
  case Redirection::Kind::TruncateOutput:
    if (redir.is_both_streams_spelling) {
      out += "&> ";
      do_append_target();

      return;
    }

    append_redirection_descriptor(out, redir, 1);
    out += "> ";
    do_append_target();

    return;

  case Redirection::Kind::TruncateOutputOverride:
    append_redirection_descriptor(out, redir, 1);
    out += ">| ";
    do_append_target();

    return;

  case Redirection::Kind::AppendOutput:
    if (redir.is_both_streams_spelling) {
      out += "&>> ";
      do_append_target();

      return;
    }

    append_redirection_descriptor(out, redir, 1);
    out += ">> ";
    do_append_target();

    return;

  case Redirection::Kind::ReadInput:
    append_redirection_descriptor(out, redir, 0);
    out += "< ";
    do_append_target();

    return;

  case Redirection::Kind::ReadWrite:
    append_redirection_descriptor(out, redir, 0);
    out += "<> ";
    do_append_target();

    return;

  case Redirection::Kind::HereString:
    append_redirection_descriptor(out, redir, 0);
    out += "<<< ";
    do_append_target();

    return;

  case Redirection::Kind::Heredoc:
    append_redirection_descriptor(out, redir, 0);
    out += redir.has_separated_strip_operator ? "<<-" : "<<";
    if (redir.heredoc_delimiter != nullptr)
      append_word_source_text(cxt, out, *redir.heredoc_delimiter);

    return;

  case Redirection::Kind::DuplicateOutput:
  case Redirection::Kind::DuplicateInput:  {
    if (redir.dup_fd == Redirection::DUP_FD_CLOSE) {
      append_redirection_descriptor(out, redir, -1);
      out += ">&-";

      return;
    }

    let const is_output = redir.kind == Redirection::Kind::DuplicateOutput;
    if (redir.dup_fd >= 0) {
      append_redirection_descriptor(out, redir, -1);
      out += is_output ? ">&" : "<&";
      out += String::from(static_cast<i64>(redir.dup_fd), heap_allocator());

      return;
    }

    /* at this point: dup_fd is negative and is not DUP_FD_CLOSE. */
    append_redirection_descriptor(out, redir, is_output ? 1 : 0);
    out += is_output ? ">&" : "<&";
    do_append_target();

    return;
  }
  }
}

fn
internal::append_redirections_text(
    EvalContext                   &cxt,
    String                        &out,
    const SparseList<Redirection> &redirections) throws -> void
{
  /* memory: appends to out, which grows its buffer as needed. the caller owns
             out.
     time:   two passes over R redirections, plus the bytes that
             append_one_redirection() and each heredoc body add to out. */
  bool has_heredoc = false;

  for (let const &redir : redirections) {
    if (redir.origin == Redirection::Origin::BothStreams) continue;
    if (!out.is_empty()) out.push(' ');

    append_one_redirection(cxt, out, redir);
    has_heredoc |= redir.kind == Redirection::Kind::Heredoc;
  }

  if (!has_heredoc) return;

  for (let const &redir : redirections) {
    if (redir.kind != Redirection::Kind::Heredoc) continue;

    out.push('\n');
    if (redir.heredoc != nullptr) out.append(redir.heredoc->text.view());
    out += heredoc_terminator(redir);
    out.push('\n');
  }
}

fn
SimpleCommand::get_published_command_text(EvalContext &cxt) const throws
    -> const CopyOnWrite<String> &
{
  return m_published_command_text.get(
      cxt.runtime_state().bash_additions_enabled(), [&] throws {
        let       location = source_location();
        let const start_position =
            static_cast<u32>(full_source_start_position());

        if (start_position < location.position) {
          location.length += location.position - start_position;
          location.position = start_position;
        }

        let text = source_command_text(
            cxt, location, assignments_source_end_position(),
            [&] { return utils::merge_tokens_to_string(m_args); });

        append_redirections_text(cxt, text, m_redirections);

        return text;
      });
}

fn
internal::publish_simple_command(EvalContext         &cxt,
                                 const SimpleCommand &command,
                                 root_evaluation_mode mode) throws
    -> bool
{
  return publish_command_and_run_debug_trap(
      cxt,
      [&] throws -> const CopyOnWrite<String> & {
        return command.get_published_command_text(cxt);
      },
      mode);
}

struct stage_fd_allocation_restore
{
  fd_allocation_target target;
  String               previous_value;
  bool                 was_set;
};

fn
SimpleCommand::redirect_exec_context(ExecContext &ec, EvalContext &cxt) const
    throws -> void
{
  LOG(Debug, "applying %zu redirections to the pipeline stage",
      m_redirections.count());

  ArrayList<nonstandard_descriptor> nonstandard{heap_allocator()};

  defer {
    for (let const &binding : nonstandard) {
      if (binding.file_fd != KOSH_INVALID_FD && !binding.is_file_borrowed) {
        os::close_fd(binding.file_fd);
      }
    }
  };

  ArrayList<stage_fd_allocation_restore> allocation_restores{heap_allocator()};
  bool was_stream_redirected[3] = {false, false, false};

  defer {
    /* restores run in reverse, so a name that repeats in the list ends with
       the value saved before its first redirection. */
    for (usize i = allocation_restores.count(); i > 0; i--) {
      let const &restore = allocation_restores[i - 1];

      try {
        if (restore.was_set) {
          if (restore.target.has_subscript) {
            cxt.assign_array_element(
                restore.target.name, restore.target.subscript,
                restore.previous_value.view(), assignment_update_mode::Replace);
          } else {
            cxt.set_shell_variable(restore.target.name,
                                   restore.previous_value.view());
          }
        } else if (restore.target.has_subscript) {
          cxt.unset_array_element(restore.target.name,
                                  restore.target.subscript);
        } else {
          cxt.unset_shell_variable(restore.target.name);
        }
      } catch (...) {}
    }
  };

  for (let const &redir : m_redirections) {
    let r = resolve_redirection(redir, cxt, source_location(), nullptr, true);

    let        previous       = Maybe<String>{};
    let const *known_previous = static_cast<const Maybe<String> *>(nullptr);

    if (redir.fd_allocation_name_token != nullptr) {
      let const &allocation_word =
          static_cast<const tokens::WordToken *>(redir.fd_allocation_name_token)
              ->word();
      let const allocation_target = allocation_word.get_fd_allocation_target();
      ASSERT(allocation_target.has_value());

      previous       = read_fd_allocation_value(cxt, *allocation_target);
      known_previous = &previous;
      let record     = stage_fd_allocation_restore{
          *allocation_target,
          previous.has_value() ? String{heap_allocator(), previous->view()}
                                   : String{heap_allocator()},
          previous.has_value()
      };
      allocation_restores.push(steal(record));
    }

    let const target_fd = allocate_redirection_descriptor(
        redir, r, cxt, source_location(), nullptr, known_previous);

    bool should_take_original = false;

    if (r.kind == redirection_outcome::Duplicate && r.dup_from_fd >= 0) {
      if (r.dup_from_fd == target_fd) continue;

      os::descriptor source_file = KOSH_INVALID_FD;

      for (let const &binding : nonstandard) {
        if (binding.target_fd != r.dup_from_fd) continue;
        if (binding.file_fd != KOSH_INVALID_FD) {
          source_file = binding.file_fd;
        } else if (binding.dup_from_fd < 0) {
          throw internal::duplication_error(redir, r.dup_from_fd, target_fd,
                                            source_location());
        } else {
          r.dup_from_fd        = binding.dup_from_fd;
          should_take_original = binding.should_take_stage_stream;
        }

        break;
      }

      if (source_file == KOSH_INVALID_FD && !should_take_original) {
        if (r.dup_from_fd > 2) {
          source_file = os::descriptor_for_shell_fd(r.dup_from_fd);
        } else if (r.dup_from_fd == 0) {
          source_file = ec.in_fd.value_or(KOSH_INVALID_FD);
        } else if (target_fd != 1 && target_fd != 2) {
          os::descriptor output = KOSH_INVALID_FD;
          os::descriptor error  = KOSH_INVALID_FD;

          ec.apply_output_routing(
              [&] {
                if (ec.out_fd) output = *ec.out_fd;
              },
              [&] {
                if (ec.err_fd) error = *ec.err_fd;
              },
              [&] { error = output; }, [&] { output = error; });
          source_file = r.dup_from_fd == 1 ? output : error;
        }
      }

      if (source_file != KOSH_INVALID_FD || r.dup_from_fd > 2) {
        let const copy = os::duplicate_descriptor(source_file);

        if (copy == KOSH_INVALID_FD) {
          throw internal::duplication_error(redir, r.dup_from_fd, target_fd,
                                            source_location());
        }

        r.kind      = redirection_outcome::OpenedFile;
        r.opened_fd = copy;
      }
    }

    if (target_fd >= 0 && target_fd <= 2 && !nonstandard.is_empty()) {
      for (usize i = nonstandard.count(); i > 0; i--) {
        let const fd = nonstandard[i - 1].target_fd;

        if (fd == target_fd ||
            (r.kind == redirection_outcome::BothStreams && fd == 2))
        {
          nonstandard.remove(i - 1);
        }
      }
    }

    switch (r.kind) {
    case redirection_outcome::Heredoc:
      assign_redirected_fd(ec, nonstandard, target_fd, r.opened_fd,
                           r.is_cached);
      break;

    case redirection_outcome::BothStreams:
      assign_redirected_fd(ec, nonstandard, 1, r.opened_fd, r.is_cached);
      ec.should_duplicate_output_to_error = false;
      ec.should_duplicate_error_to_output = true;
      ec.was_output_to_error_last         = false;
      ec.did_output_file_follow_error_dup = false;
      break;

    case redirection_outcome::OpenedFile:
      if (target_fd == 1 && ec.should_duplicate_error_to_output) {
        if (ec.out_fd) {
          if (ec.err_fd && !ec.is_err_fd_borrowed) {
            os::close_fd(*ec.err_fd);
          }

          ec.err_fd                           = ec.out_fd;
          ec.is_err_fd_borrowed               = ec.is_out_fd_borrowed;
          ec.out_fd                           = {};
          ec.is_out_fd_borrowed               = false;
          ec.should_duplicate_error_to_output = false;
        } else {
          ec.did_output_file_follow_error_dup = true;
        }
      }

      if (target_fd == 2 && ec.should_duplicate_output_to_error) {
        if (ec.err_fd) {
          if (ec.out_fd && !ec.is_out_fd_borrowed) {
            os::close_fd(*ec.out_fd);
          }

          ec.out_fd                           = ec.err_fd;
          ec.is_out_fd_borrowed               = ec.is_err_fd_borrowed;
          ec.err_fd                           = {};
          ec.is_err_fd_borrowed               = false;
          ec.should_duplicate_output_to_error = false;
        } else {
          ec.did_error_file_follow_output_dup = true;
        }
      }

      if (target_fd == 1) ec.should_duplicate_output_to_error = false;
      if (target_fd == 2) ec.should_duplicate_error_to_output = false;

      assign_redirected_fd(ec, nonstandard, target_fd, r.opened_fd,
                           r.is_cached);
      break;

    case redirection_outcome::Duplicate: {
      let const source_fd = r.dup_from_fd;

      if (source_fd == target_fd) break;

      if (target_fd == 2 && source_fd == 1) {
        ec.should_duplicate_error_to_output = true;
        ec.was_output_to_error_last         = false;
        ec.did_output_file_follow_error_dup = false;
      } else if (target_fd == 1 && source_fd == 2) {
        ec.should_duplicate_output_to_error = true;
        ec.was_output_to_error_last         = true;
        ec.did_error_file_follow_output_dup = false;
      } else if (target_fd > 2 || source_fd == Redirection::DUP_FD_CLOSE) {
        let const dup_from_fd =
            source_fd == Redirection::DUP_FD_CLOSE ? -1 : source_fd;
        let const should_take_stage_stream =
            dup_from_fd >= 0 && dup_from_fd <= 2 &&
            (should_take_original || !was_stream_redirected[dup_from_fd]);

        bind_nonstandard_fd(nonstandard,
                            nonstandard_descriptor{KOSH_INVALID_FD, target_fd,
                                                   dup_from_fd, false,
                                                   should_take_stage_stream});
      } else {
        let const copied = os::duplicate_shell_fd(source_fd);

        if (copied == KOSH_INVALID_FD) {
          throw internal::duplication_error(redir, source_fd, target_fd,
                                            source_location());
        }

        /* at this point: target_fd is at most 2, source_fd differs from
           target_fd and is not DUP_FD_CLOSE, and copied is not
           KOSH_INVALID_FD. */
        assign_redirected_fd(ec, nonstandard, target_fd, copied);
      }

      break;
    }
    }

    if (target_fd >= 0 && target_fd <= 2) {
      was_stream_redirected[target_fd] = true;
    }
    if (r.kind == redirection_outcome::BothStreams) {
      was_stream_redirected[1] = true;
      was_stream_redirected[2] = true;
    }
  }

  ec.nonstandard_fds.fill(steal(nonstandard));
}

fn
SimpleCommand::is_simple_command() const wontthrow -> bool
{
  return true;
}

pure fn
SimpleCommand::args() const wontthrow -> const ArrayList<const Token *> &
{
  return m_args;
}

pure fn
SimpleCommand::redirections() const wontthrow -> const SparseList<Redirection> &
{
  return m_redirections;
}

fn
SimpleCommand::as_simple_command() const wontthrow -> const SimpleCommand *
{
  return this;
}

fn
SimpleCommand::always_exits(const AnalysisContext &actx) const wontthrow -> bool
{
  if (m_args.is_empty() || is_async()) {
    return false;
  }

  let const name = m_args[0]->raw_view();

  if (!name.has_value()) return false;

  /* at this point: m_args is not empty, the command is not async, and name
     holds the raw view of m_args[0]. */
  if (actx.always_exiting_function_names.contains(*name)) return true;

  return *name == StringView{"exit"} && !actx.functions.defined.contains(*name);
}

cold fn
SimpleCommand::write_ast(AstWriter &out) const throws -> void
{
  out.open("simple-command");

  if (!m_args.is_empty()) {
    let const name = internal::static_command_name(m_args[0]);

    if (name.has_value()) out.quoted("name", *name);
  }

  if (!m_args.is_empty() && m_args[0]->kind() == Token::Kind::Word) {
    let const &command_word =
        static_cast<const tokens::WordToken *>(m_args[0])->word();

    if (command_word.has_fact(Word::Fact::IsDeclarationCommand))
      out.flag("declaration");
    if (command_word.has_fact(Word::Fact::IsLocalCommand)) out.flag("local");
    if (command_word.has_fact(Word::Fact::IsDeclareCommand))
      out.flag("declare");
    if (command_word.has_fact(Word::Fact::IsTestCommand)) out.flag("test");
    if (command_word.has_fact(Word::Fact::IsBracketCommand))
      out.flag("bracket");
    if (command_word.has_fact(Word::Fact::IsLetCommand)) out.flag("let");
  }

  if (m_is_command_word_glob) out.flag("glob-command-word");

  if (m_literal_command_lookup.has_value()) {
    if (m_literal_command_lookup->builtin.has_value()) out.flag("builtin");
    if (m_literal_command_lookup->is_special) out.flag("special-builtin");
  }

  write_ast_command_fields(out);
  if (m_first_token_position != source_location().position ||
      m_full_source_end_position != source_end_position())
  {
    out.span("full", m_first_token_position, m_full_source_end_position);
  }
  write_ast_prefix_assignments(out);

  for (let const *argument : m_args)
    out.token(argument);

  for (let const &array_argument : m_array_args) {
    out.open("array-assignment");
    out.text(array_argument.name.view());
    out.quoted("op",
               array_argument.update_mode == assignment_update_mode::Append
                   ? StringView{"+="}
                   : StringView{"="});
    out.span("at", array_argument.location.position,
             array_argument.end_position);

    for (let const *element : array_argument.elements)
      out.token(element);

    out.close();
  }

  for (let const &redirection : m_redirections)
    internal::write_ast_redirection(out, redirection);

  out.close();
}

} /* namespace expressions */

} /* namespace koshka */
