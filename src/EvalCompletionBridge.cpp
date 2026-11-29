/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file connects evaluator-owned completion specifications with
 * completion functions, their Bash argument frames, COMPREPLY execution, and
 * the captured output of a -C completion command. The split exists because
 * completion evaluation needs completion types and callbacks that the
 * evaluator core does not otherwise include.
 */

#include "CLI.hpp"
#include "Errors.hpp"
#include "Eval.hpp"
#include "Expressions.hpp"
#include "base/Debug.hpp"
#include "base/Trace.hpp"
#include "util/Utils.hpp"

namespace koshka {

/* points standard input at the null device, so a completion callback cannot
   read the terminal the line editor holds. */
static fn
redirect_stdin_to_null_device() throws -> Maybe<os::saved_descriptor>
{
  let const null_input =
      os::open_file_descriptor("/dev/null", os::file_open_mode::Read);

  if (!null_input.has_value()) return None;

  let const saved_input = os::save_and_replace_descriptor(0, *null_input);

  os::close_fd(*null_input);

  return saved_input;
}

fn
EvalContext::run_completion_command(StringView command,
                                    StringView command_name,
                                    StringView word,
                                    StringView previous_word,
                                    StringView line,
                                    usize      point) throws
    -> ArrayList<String>
{
  LOG(Info, "running the completion command '%.*s' for the word '%.*s'",
      static_cast<int>(command.length), command.data,
      static_cast<int>(word.length), word.data);

  let source = String{heap_allocator(), command};

  for (let const argument : {command_name, word, previous_word}) {
    source.push(' ');
    append_shell_quoted_arg(source, argument, true);
  }

  let const do_export = [&](StringView name,
                            StringView value) throws -> void {
    force_unset_shell_variable(name);
    record_environment_change(name);
    os::set_environment_variable(name, value);
    mark_exported(name);
  };

  char number_buffer[32];
  let  snapshot        = snapshot_state();
  let  output          = String{heap_allocator()};
  let  was_interrupted = false;

  {
    enter_subshell();
    defer { leave_subshell(); };

    let const saved_input = redirect_stdin_to_null_device();

    defer {
      if (saved_input.has_value()) os::restore_descriptor(*saved_input);
    };

    try {
      do_export("COMP_LINE", line);
      do_export("COMP_POINT",
                utils::int_to_text_into(static_cast<i64>(point), number_buffer,
                                        sizeof(number_buffer)));
      do_export("COMP_KEY", "9");
      do_export("COMP_TYPE", "9");
      output = capture_command_substitution(source);
    } catch (const InterruptErrorWithLocation &) {
      was_interrupted = true;
      LOG(Debug, "completion command '%.*s' was interrupted",
          static_cast<int>(command.length), command.data);
    } catch (const ErrorBase &error) {
      LOG(Debug, "completion command '%.*s' threw: %s",
          static_cast<int>(command.length), command.data,
          error.message().c_str());
    }
  }

  restore_state(steal(snapshot));
  if (was_interrupted) {
    os::INTERRUPT_REQUESTED = 1;

    return ArrayList<String>{heap_allocator()};
  }

  /* at this point: the shell state is restored, was_interrupted is false,
     and output holds the captured text or is empty after a caught error. */
  let       candidates = ArrayList<String>{heap_allocator()};
  let const text       = output.view();
  usize     line_start = 0;

  /* e.g. text is "a", LF, "b", BS, LF, "c", LF, LF, "d" (9 bytes), where LF
     is a newline and BS is a backslash.
          line_start 0: line_end stops at index 1, pushes "a".
          line_start 2: BS LF does not end the line, so line_end stops at
                        index 6 and pushes "b", BS, LF, "c".
          line_start 7: line_end stops at index 7, pushes nothing.
          line_start 8: line_end reaches index 9 at the end, pushes "d". */
  while (line_start < text.length) {
    usize line_end = line_start;

    while (line_end < text.length && text[line_end] != '\n') {
      if (text[line_end] == '\\' && line_end + 1 < text.length &&
          text[line_end + 1] == '\n')
      {
        line_end++;
      }

      line_end++;
    }

    if (line_end > line_start) {
      candidates.push_managed(
          text.substring_of_length(line_start, line_end - line_start));
    }

    line_start = line_end + 1;
  }

  LOG(Info, "completion command '%.*s' returned %zu candidates",
      static_cast<int>(command.length), command.data, candidates.count());

  return candidates;
}

/* memory: COMP_WORDS holds a copy of words until the next call resets it.
           Direct COMPREPLY storage moves into the result; a nameref borrows
           the target array, so its candidates are copied. call_params moves
           into the positional parameters until the saved ones are restored.
   time:   O(words.count()) to copy COMP_WORDS, plus callback evaluation
           and the size of a referenced reply array. */
fn
EvalContext::run_completion_function(
    StringView               function_name,
    StringView               command_name,
    const ArrayList<String> &words,
    usize                    cword,
    StringView               line,
    usize                    point,
    i32                     *out_exit_status,
    bool                     should_mark_directories) throws -> ArrayList<String>
{
  FunctionBodyHandle body_storage{};

  if (let const *storage = function_store().find_storage(function_name);
      storage != nullptr)
  {
    body_storage = *storage;
  }

  const Expression *body =
      body_storage.has_value() ? body_storage.get_body() : nullptr;

  if (body == nullptr) return ArrayList<String>{heap_allocator()};

  /* at this point: body is non-null, and body_storage keeps the body alive
     until this function returns. */
  LOG(Info,
      "running the completion function '%.*s' with %zu words, cursor word %zu",
      static_cast<int>(function_name.length), function_name.data, words.count(),
      cword);

  execution_store().completion_function_running() = true;
  execution_store().should_mark_completion_directories() =
      should_mark_directories;
  execution_store().set_completion_command_name(command_name);
  defer {
    execution_store().completion_function_running() = false;
  };

  let defining_state = DefinitionState::from(runtime_state());

  if (let const *definition_info = body_storage.get_definition_info();
      definition_info != nullptr)
    defining_state = definition_info->defining_state;
  else
    defining_state.mood = mimic_mood::Bash;

  let const definition_scope = DefinitionStateScope{
      *this, defining_state, definition_state_exit::RestoreCaller};

  let const do_reset_array =
      [&](StringView name) throws -> ArrayList<String> & {
    if (is_readonly(name)) {
      throw Error{"Unable to assign '" + name + "' because it is read only"};
    }

    variable_store().shell_variables().erase(name);
    clear_sparse_array(name);
    let &storage = variable_store().indexed_arrays().get_or_create(
        name, ArrayList<String>{heap_allocator()});
    storage.clear();

    return storage;
  };

  let &comp_words = do_reset_array("COMP_WORDS");

  comp_words.reserve(words.count());

  for (let const &word : words)
    comp_words.push_managed(word.view());

  char number_buffer[32];

  set_shell_variable("COMP_CWORD", utils::int_to_text_into(
                                       static_cast<i64>(cword), number_buffer,
                                       sizeof(number_buffer)));
  set_shell_variable("COMP_LINE", line);
  set_shell_variable("COMP_POINT", utils::int_to_text_into(
                                       static_cast<i64>(point), number_buffer,
                                       sizeof(number_buffer)));
  if (!has_variable_name("COMP_WORDBREAKS")) {
    set_shell_variable("COMP_WORDBREAKS", StringView{" \t\n\"'><=;|&(:"});
  }

  do_reset_array("COMPREPLY");

  let call_params = ArrayList<String>{heap_allocator()};

  call_params.reserve(3);
  call_params.push_managed(command_name);
  if (cword < words.count())
    call_params.push_managed(words[cword].view());
  else
    call_params.push_managed();

  let const previous_index = cword > 0 ? cword - 1 : 0;

  if (previous_index < words.count())
    call_params.push_managed(words[previous_index].view());
  else
    call_params.push_managed();

  let bash_argument_frame_context = BashArgumentFrameContext{};

  enter_bash_function_argument_frame(bash_argument_frame_context, call_params);
  defer {
    leave_bash_argument_frame(bash_argument_frame_context);
  };

  let saved_params = steal(variable_store().positional_params());

  variable_store().positional_params() = steal(call_params);
  defer {
    variable_store().positional_params() = steal(saved_params);
  };

  enter_function_call(SourceLocation{});
  defer { leave_function_call(); };

  let const saved_loop_depth = execution_store().loop_depth();

  execution_store().loop_depth() = 0;
  defer { execution_store().loop_depth() = saved_loop_depth; };

  enter_function_scope();
  defer { leave_function_scope(); };

  push_function_call_name(function_name, body_storage);
  defer { pop_function_call_name(); };

  let const was_terminal_exec_allowed =
      execution_store().is_terminal_exec_allowed();

  execution_store().is_terminal_exec_allowed() = false;
  defer {
    execution_store().is_terminal_exec_allowed() = was_terminal_exec_allowed;
  };

  let const saved_input = redirect_stdin_to_null_device();

  defer {
    if (saved_input.has_value()) os::restore_descriptor(*saved_input);
  };

  let was_interrupted = false;

  try {
    body->evaluate(*this);
  } catch (const InterruptErrorWithLocation &) {
    was_interrupted         = true;
    os::INTERRUPT_REQUESTED = 1;
    LOG(Debug, "completion function '%.*s' was interrupted",
        static_cast<int>(function_name.length), function_name.data);
  } catch (const ErrorBase &error) {
    LOG(Debug, "completion function '%.*s' threw: %s",
        static_cast<int>(function_name.length), function_name.data,
        error.message().c_str());
  }

  if (out_exit_status != nullptr)
    *out_exit_status = execution_store().last_exit_status();
  control_flow_store().clear();

  let result = ArrayList<String>{heap_allocator()};

  if (!was_interrupted) {
    let const target = resolve_nameref("COMPREPLY");
    let const name =
        target.has_value() ? target->view() : StringView{"COMPREPLY"};

    if (variable_store().sparse_arrays().has(name)) {
      result = collect_array_elements(name);
    } else if (let reply = variable_store().indexed_arrays().find(name);
               reply.has_value())
    {
      result = target.has_value() ? reply->clone_to(heap_allocator())
                                  : steal(*reply.value());
    }
  }

  LOG(Info, "completion function '%.*s' returned %zu candidates with status %d",
      static_cast<int>(function_name.length), function_name.data,
      result.count(),
      out_exit_status != nullptr ? *out_exit_status
                                 : execution_store().last_exit_status());

  return result;
}

} /* namespace koshka */
