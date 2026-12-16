/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements shared command execution and process lifecycle
 * helpers. It dispatches builtins and programs, constructs pipelines and
 * jobs, records PIPESTATUS, updates foreground titles, and handles shutdown
 * and memory reports.
 */

#include "../Builtin.hpp"
#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../EvalVariablesInternal.hpp"
#include "../Koshkit.hpp"
#include "../Lexer.hpp"
#include "../Toiletline.hpp"
#include "../base/Containers.hpp"
#include "../base/Debug.hpp"
#include "../base/Trace.hpp"
#include "../platform/Platform.hpp"
#include "Utils.hpp"

namespace koshka {

namespace utils {

fn
set_foreground_program_title(const ArrayList<String> &arguments,
                             EvalContext             &cxt) throws -> void
{
  if (arguments.is_empty()) return;

  if (!cxt.execution_store().shell_is_interactive() ||
      !cxt.startup_store().startup_finished() ||
      cxt.execution_store().completion_function_running() ||
      cxt.execution_store().prompt_command_running())
  {
    return;
  }

  let &command_title = cxt.job_table_store().foreground_program_title_buffer();

  command_title.clear();

  for (usize index = 0; index < arguments.count(); index++) {
    if (index > 0) command_title.push(' ');
    append_shell_quoted_arg(command_title, arguments[index]);
  }

  toiletline::set_title(command_title.view());
}

fn
has_command_not_found_handler(const EvalContext &cxt) throws -> bool
{
  return cxt.runtime_state().is_bash_compatible() &&
         cxt.execution_store().was_started_interactive() &&
         cxt.function_store()
             .find_function("command_not_found_handle")
             .has_value();
}

fn
run_command_not_found_handler(
    EvalContext                                &cxt,
    const ArrayList<String>                    &arguments,
    const SourceLocation                       &location,
    const ArrayList<handler_prefix_assignment> *assignments) throws
    -> Maybe<i32>
{
  if (arguments.is_empty() ||
      os::has_directory_separator(arguments[0].view()) ||
      !has_command_not_found_handler(cxt))
  {
    return None;
  }

  let source = String{cxt.scratch_allocator(), "("};
  if (assignments != nullptr) {
    for (let const &assignment : *assignments) {
      source += assignment.name;
      source.push('=');
      append_ansi_c_quoted(source, assignment.value.view(), false);
      source.push(' ');
    }
  }

  append_shell_quoted_arg(source, "command_not_found_handle", true);
  for (let const &argument : arguments) {
    source.push(' ');
    append_shell_quoted_arg(source, argument.view(), true);
  }
  source.push(')');

  cxt.run_source(source.view(), "a command-not-found handler", location);

  return cxt.execution_store().last_exit_status();
}

/* memory: command releases its heap_allocator() storage on return. process
           replacement exits before command is built.
   time:   command construction scans the argument bytes for background or
           interactive foreground jobs. spawned external programs use
           os::execute_program(). foreground children are waited for, while
           background children are registered without waiting. interactive
           mimicry attempts a fork. other mimicry paths call
           run_mimicked_script() directly. */
fn
execute_context(ExecContext            &&ec,
                EvalContext             &cxt,
                execution_mode           mode,
                os::process_termination *termination_out) throws -> i32
{
  let const is_async = mode == execution_mode::Background;
  if (termination_out != nullptr) *termination_out = {};

  if (ec.is_builtin()) {
    if (is_async) {
      let contexts = ArrayList<ExecContext>{cxt.scratch_allocator()};

      contexts.push(steal(ec));

      return execute_contexts_with_pipes(steal(contexts), cxt, mode);
    }

    LOG(Debug, "dispatching the builtin '%s'", ec.program().c_str());

    return execute_builtin(steal(ec), cxt);
  }

  let const should_replace_shell = termination_out == nullptr &&
                                   cxt.can_replace_process() &&
                                   !cxt.in_subshell();

  if (cxt.runtime_state().is_mimicry_enabled() && !is_async) {
    if (Maybe<mimic_mood> mode = ec.program_path().detect_mimic_shell();
        mode.has_value())
    {
      LOG(Debug, "execute_context mimicking the shell for '%s'",
          ec.program().c_str());
      if (should_run_as_foreground_job(cxt)) {
        let command = String{heap_allocator()};

        for (usize index = 0; index < ec.args().count(); index++) {
          if (index > 0) command.push(' ');
          append_shell_quoted_arg(command, ec.args()[index]);
        }

        let const sync_pipe = os::make_pipe();

        koshka::flush();

        let const forked_child = os::try_fork_job_process();

        if (forked_child.has_value()) {
          const os::process child = *forked_child;

          if (os::process_id_of(child) == 0) {
            if (sync_pipe.has_value()) {
              os::close_fd(sync_pipe->out);

              char handoff_byte = 0;

              (void) os::read_fd(sync_pipe->in, &handoff_byte, 1);
              os::close_fd(sync_pipe->in);
            }

            i32 status = 1;

            try {
              status =
                  cxt.run_mimicked_script(ec, *mode, script_isolation::Shared);
            } catch (const ErrorBase &error) {
              show_message(error.to_string(
                  cxt.source_store().current_source_view(), &cxt));
              status = static_cast<i32>(error.command_status());
            } catch (...) {}

            os::exit_process_immediately(status);
          }

          if (sync_pipe.has_value()) {
            os::close_fd(sync_pipe->in);
          }

          /* at this point: child is the parent side of the forked mimicry
             process, and process_id_of(child) is not 0. */
          os::give_controlling_terminal_to(child);
          if (sync_pipe.has_value()) {
            (void) os::write_fd(sync_pipe->out, "x", 1);
            os::close_fd(sync_pipe->out);
          }

          let       was_stopped = false;
          const i32 status = os::wait_and_monitor_process(child, &was_stopped,
                                                          termination_out);

          os::reclaim_controlling_terminal();

          if (was_stopped) {
            const i32 id = cxt.job_table_store().register_stopped_job(
                child, command, status, os::process_id_of(child));

            cxt.job_table_store().notify_stopped_job(id);
          }

          return status;
        }

        if (sync_pipe.has_value()) {
          os::close_fd(sync_pipe->in);
          os::close_fd(sync_pipe->out);
        }
      }

      return cxt.run_mimicked_script(ec, *mode,
                                     should_replace_shell
                                         ? script_isolation::Shared
                                         : script_isolation::Isolated);
    }
  }

  if (!is_async && should_replace_shell) {
    LOG(Debug,
        "execute_context replacing the shell with the terminal command '%s'",
        ec.program().c_str());
    cxt.print_deferred_source_traces();
    flush();
    cxt.prepare_child_environment();
    try {
      os::replace_process(steal(ec));
    } catch (const ErrorWithLocation &error) {
      show_message(
          error.to_string(cxt.source_store().current_source_view(), &cxt));
      quit(126, farewell_policy::Silent);
    } catch (const Error &error) {
      let located = ErrorWithLocation{ec.source_location(), error.message()};

      located.set_command_status(error.command_status());
      show_message(
          located.to_string(cxt.source_store().current_source_view(), &cxt));
      quit(127, farewell_policy::Silent);
    }

    LOG(Debug, "running the file as a shell script in place");
    ec.in_fd.reset();
    ec.out_fd.reset();
    ec.err_fd.reset();
    ec.nonstandard_fds.clear();
    const mimic_mood mode = cxt.runtime_state().get_mood();

    quit(cxt.run_program_fallback(ec, mode, script_isolation::Shared),
         farewell_policy::Silent);
  }

  LOG(Debug, "spawning the external command '%s'%s", ec.program().c_str(),
      is_async ? " in the background" : "");
  cxt.release_finished_coprocess();

  let const is_foreground_job = !is_async && should_run_as_foreground_job(cxt);

  let command = String{heap_allocator()};

  if (is_async || is_foreground_job) {
    for (usize i = 0; i < ec.args().count(); i++) {
      if (i > 0) command += ' ';
      append_shell_quoted_arg(command, ec.args()[i]);
    }
  }

  cxt.evaluation_metrics_store().add_external_command_run(
      cxt.runtime_state().stats_enabled());

  let const source_view = cxt.source_store().current_source_view();

  cxt.prepare_child_environment();
  cxt.job_table_store().forget_waited_jobs();

  os::process p = KOSH_INVALID_PROCESS;

  /* a program that the system refuses to start is reported and fails the
     command with its spawn status. */
  try {
    p = os::execute_program(
        ec, os::program_execution_options{
                .source   = source_view,
                .fallback = is_async ? os::script_fallback_policy::Reject
                                     : os::script_fallback_policy::Allow,
                .process_group =
                    is_async            ? os::process_group_mode::NewBackground
                    : is_foreground_job ? os::process_group_mode::New
                                        : os::process_group_mode::Inherit});
  } catch (const ErrorWithLocation &error) {
    let const spawn_status = os::take_spawn_failure_status();

    if (!spawn_status.has_value()) throw;
    show_message(error.to_string(source_view, &cxt));

    /* a background command still sets $!, and wait reports its status. */
    if (is_async) {
      let const process_id = os::placeholder_process_id();

      cxt.job_table_store().remember_finished_status(process_id, *spawn_status);
      cxt.job_table_store().set_last_background_pid(process_id);

      return 0;
    }

    return *spawn_status;
  }

  if (p == KOSH_INVALID_PROCESS) {
    LOG(Debug, "running the file as a shell script in this process");
    const mimic_mood mode   = cxt.runtime_state().get_mood();
    let const        status = cxt.run_program_fallback(
        ec, mode,
        should_replace_shell ? script_isolation::Shared
                                    : script_isolation::Isolated);

    /* the script ran, so a spawn that failed inside it is not a failure to
       run the program. */
    unused(os::take_spawn_failure_status());

    return status;
  }

  if (is_async) {
    cxt.job_table_store().set_last_background_pid(os::process_id_of(p));

    let const process_group_id = os::process_id_of(p);
    const i32 id =
        cxt.job_table_store().register_job(p, command, process_group_id);

    announce_background_job(cxt, id, os::process_id_of(p));

    return 0;
  }

  /* at this point: p holds a started child process, is_async is false, and
     is_foreground_job says whether the child gets the terminal. */
  LOG(Debug, "waiting for the foreground child to finish");

  let was_stopped = false;
  i32 foreground_status;

  if (is_foreground_job) {
    os::give_controlling_terminal_to(p);
    defer { os::reclaim_controlling_terminal(); };

    foreground_status =
        os::wait_and_monitor_process(p, &was_stopped, termination_out);
  } else {
    foreground_status =
        os::wait_and_monitor_process(p, nullptr, termination_out);
  }

  if (was_stopped) {
    const i32 id = cxt.job_table_store().register_stopped_job(
        p, command, foreground_status, os::process_id_of(p));

    cxt.job_table_store().notify_stopped_job(id);
  }

  let const was_interrupt_to_reraise_for_completion =
      foreground_status == 130 &&
      cxt.execution_store().completion_function_running();

  if (was_interrupt_to_reraise_for_completion) os::INTERRUPT_REQUESTED = 1;

  return foreground_status;
}

pure fn
should_run_as_foreground_job(const EvalContext &cxt) wontthrow -> bool
{
  return cxt.execution_store().shell_is_interactive() &&
         cxt.runtime_state().option_is_enabled(shell_option_id::Monitor) &&
         os::shell_has_controlling_terminal();
}

fn
wait_for_foreground_stage(os::process child, bool &was_stopped) throws
    -> i32
{
  let const continue_signal  = os::signal_number_from_name("CONT");
  let const interrupt_signal = os::signal_number_from_name("INT");

  loop {
    was_stopped = false;
    os::process_termination termination{};

    let const status =
        os::wait_and_monitor_process(child, &was_stopped, &termination);

    if (interrupt_signal.has_value() &&
        termination.signal_number == *interrupt_signal)
    {
      os::INTERRUPT_REQUESTED = 1;
    }

    if (!was_stopped || !continue_signal.has_value()) {
      return status;
    }

    let const input_stop  = os::signal_number_from_name("TTIN");
    let const output_stop = os::signal_number_from_name("TTOU");
    let const is_terminal_stop =
        (input_stop.has_value() && status == 128 + *input_stop) ||
        (output_stop.has_value() && status == 128 + *output_stop);

    if (!is_terminal_stop) return status;

    LOG(Debug, "resuming a stage that stopped before the terminal handoff");
    unused(os::signal_process(child, *continue_signal));
  }
}

fn
record_stopped_foreground_job(EvalContext                  &cxt,
                              const ArrayList<os::process> &children,
                              usize                         stopped_position,
                              StringView                    command,
                              i32                           status,
                              i64                           process_group_id,
                              os::process                   primary_process,
                              i32                           final_status,
                              i64 job_process_id) throws -> void
{
  os::reclaim_controlling_terminal();

  let   remaining     = ArrayList<os::process>{heap_allocator()};
  usize stopped_index = 0;

  for (usize index = 0; index < children.count(); index++) {
    if (children[index] == KOSH_INVALID_PROCESS) continue;
    if (index == stopped_position) stopped_index = remaining.count();
    remaining.push(children[index]);
  }

  let      &table = cxt.job_table_store();
  let const id =
      table.register_pipeline_job(remaining, primary_process, command,
                                  process_group_id, None, final_status);
  let &job = table.jobs().back();

  job.process_id     = job_process_id;
  job.state          = Job::State::Stopped;
  job.stopped_status = status;
  if (stopped_index < job.earlier_stop_statuses.count()) {
    job.earlier_stop_statuses[stopped_index] = status;
  } else {
    job.primary_stop_status = status;
  }
  table.notify_stopped_job(id);
}

fn
wait_for_pipeline_children(EvalContext            &cxt,
                           ArrayList<os::process> &children,
                           ArrayList<i32>         &stage_status,
                           const ArrayList<usize> *child_stage,
                           i64                     process_group_id,
                           bool                    is_foreground_job,
                           StringView              command) throws -> Maybe<i32>
{
  let const do_stage_index = [&](usize index) {
    return child_stage != nullptr ? (*child_stage)[index] : index;
  };

#if K_PLATFORM_IS K_POSIX
  if (is_foreground_job && !children.is_empty()) {
    let const continue_signal       = os::signal_number_from_name("CONT");
    let const interrupt_signal      = os::signal_number_from_name("INT");
    let const input_stop            = os::signal_number_from_name("TTIN");
    let const output_stop           = os::signal_number_from_name("TTOU");
    usize     remaining_child_count = children.count();

    let const job_process_id = os::process_id_of(children.back());

    os::give_controlling_terminal_to_process_group(process_group_id);

    while (remaining_child_count != 0) {
      usize                   child_position = 0;
      bool                    was_stopped    = false;
      os::process_termination termination{};
      let const               status = os::wait_and_monitor_pipeline_child(
          children, child_position, was_stopped, termination);

      if (child_position == children.count()) {
        for (usize index = 0; index < children.count(); index++) {
          if (children[index] != KOSH_INVALID_PROCESS)
            stage_status[do_stage_index(index)] = status;
        }

        return None;
      }

      if (!was_stopped) {
        children[child_position] = KOSH_INVALID_PROCESS;
        remaining_child_count--;
        stage_status[do_stage_index(child_position)] = status;

        if (interrupt_signal.has_value() &&
            termination.signal_number == *interrupt_signal)
        {
          os::INTERRUPT_REQUESTED = 1;
        }
        continue;
      }

      let const is_terminal_stop =
          (input_stop.has_value() && status == 128 + *input_stop) ||
          (output_stop.has_value() && status == 128 + *output_stop);

      if (is_terminal_stop && continue_signal.has_value()) {
        unused(os::signal_process(children[child_position], *continue_signal));
        continue;
      }

      let const primary_process =
          do_stage_index(children.count() - 1) == stage_status.count() - 1
              ? children.back()
              : KOSH_INVALID_PROCESS;

      record_stopped_foreground_job(cxt, children, child_position, command,
                                    status, process_group_id, primary_process,
                                    stage_status.back(), job_process_id);

      for (usize index = 0; index < children.count(); index++) {
        if (children[index] != KOSH_INVALID_PROCESS)
          stage_status[do_stage_index(index)] = status;
      }

      return status;
    }

    return None;
  }
#else
  unused(cxt);
  unused(process_group_id);
  unused(is_foreground_job);
  unused(command);
#endif

  for (usize index = 0; index < children.count(); index++) {
    stage_status[do_stage_index(index)] =
        os::wait_and_monitor_process(children[index]);
    children[index] = KOSH_INVALID_PROCESS;
  }

  return None;
}

fn
announce_background_job(EvalContext &cxt, i32 id, i64 process_id) throws
    -> void
{
  if (!cxt.execution_store().shell_is_interactive()) return;

  koshka::print_error(
      "[" + String::from(id, heap_allocator()) + "] " +
      String::from(static_cast<u64>(process_id), heap_allocator()) + "\n");
}

fn
terminate_and_reap_processes(const ArrayList<os::process> &processes) wontthrow
    -> void
{
  for (let const process : processes) {
    if (process != KOSH_INVALID_PROCESS) unused(os::signal_process(process, 9));
  }

  for (let const process : processes) {
    if (process == KOSH_INVALID_PROCESS) continue;

    try {
      os::reap_process_quietly(process);
    } catch (...) {}
  }
}

static fn
report_unresolved_stage(EvalContext       &cxt,
                        const ExecContext &stage) throws -> void
{
  let const should_error_follow_output =
      stage.should_duplicate_error_to_output &&
      (!stage.should_duplicate_output_to_error ||
       stage.was_output_to_error_last);
  let target = should_error_follow_output ? stage.out_fd : stage.err_fd;

  if (should_error_follow_output && !target.has_value()) {
    target = os::descriptor_for_shell_fd(1);
  }

  if (!target.has_value()) {
    show_message(stage.get_unresolved_diagnostic());
    cxt.print_source_backtrace(stage.source_location());

    return;
  }

  /* at this point: target holds a descriptor for the diagnostic output. */
  koshka::flush();

  let const saved = os::save_and_replace_descriptor(2, *target);

  defer { os::restore_descriptor(saved); };

  show_message(stage.get_unresolved_diagnostic());

  cxt.print_source_backtrace(stage.source_location(), !saved.is_dup2_ok);
}

static fn
bind_stage_stream(ExecContext   &ec,
                  i32            shell_fd,
                  os::descriptor stage_fd,
                  bool           is_stage_fd_borrowed = false,
                  bool           is_stdout_routed     = false,
                  bool           is_stderr_routed     = false) throws -> bool
{
  let const do_takes_stream =
      [&](const nonstandard_descriptor &binding) wontthrow -> bool {
    return binding.should_take_stage_stream && binding.dup_from_fd == shell_fd;
  };

  bool has_taker = false;

  for (let const &binding : ec.nonstandard_fds) {
    if (do_takes_stream(binding)) {
      has_taker = true;
      break;
    }
    if (binding.target_fd == 1) is_stdout_routed = false;
    if (binding.target_fd == 2) is_stderr_routed = false;
#if K_PLATFORM_IS K_POSIX
    if (!ec.is_builtin()) {
      if (binding.file_fd == 1) is_stdout_routed = false;
      if (binding.file_fd == 2) is_stderr_routed = false;
    }
#endif
  }

  if (!has_taker) return false;

  let  bindings    = ArrayList<nonstandard_descriptor>{heap_allocator()};
  i32  holder_fd   = -1;
  bool did_take_fd = false;

  for (let binding : ec.nonstandard_fds) {
    if (do_takes_stream(binding)) {
      binding.should_take_stage_stream = false;

      if (holder_fd >= 0) {
        binding.dup_from_fd = holder_fd;
      } else if (is_stdout_routed || is_stderr_routed) {
        binding.dup_from_fd = is_stdout_routed ? 1 : 2;
        holder_fd           = binding.target_fd;
      } else {
        let fd = stage_fd;

        if (is_stage_fd_borrowed) {
          fd = os::duplicate_descriptor(stage_fd);
#if K_PLATFORM_IS K_POSIX
          while (fd != KOSH_INVALID_FD) {
            bool has_descriptor_collision = false;

            for (let const &other : ec.nonstandard_fds) {
              if (other.target_fd == fd || other.dup_from_fd == fd) {
                has_descriptor_collision = true;
                break;
              }
            }

            if (!has_descriptor_collision) break;

            let const relocated_fd =
                fd < INT32_MAX
                    ? os::move_descriptor_to_free_shell_fd(fd, fd + 1)
                    : KOSH_INVALID_FD;
            if (relocated_fd == KOSH_INVALID_FD) os::close_fd(fd);
            fd = relocated_fd;
          }
#endif
          if (fd == KOSH_INVALID_FD) {
            throw ErrorWithLocation{ec.source_location(),
                                    "Could not duplicate the pipeline output"};
          }
        } else if (fd == KOSH_INVALID_FD) {
          fd = os::duplicate_shell_fd(shell_fd);
        }

        if (fd != KOSH_INVALID_FD) {
          binding.file_fd          = fd;
          binding.dup_from_fd      = -1;
          binding.is_file_borrowed = false;
          holder_fd                = binding.target_fd;
          did_take_fd = stage_fd != KOSH_INVALID_FD && !is_stage_fd_borrowed;
        }
      }
    }

    bindings.push(binding);
  }

  ec.nonstandard_fds.fill(steal(bindings));

  return did_take_fd;
}

/* memory: children, child_stage, stage_status, and unresolved_stages use
           heap_allocator() and are freed on return. pipe_status moves into
           publish_pipe_statuses(). job_command uses scratch storage for a
           title alone and heap storage for a job label.
   time:   the stage loop takes O(stage_count). building job_command for a
           background pipeline takes O(total argument bytes). each stage
           except the last needs one os::make_pipe() call. the caller waits
           once per child in order. */
fn
execute_contexts_with_pipes(ArrayList<ExecContext> &&ecs,
                            EvalContext             &cxt,
                            execution_mode           mode,
                            bool                    *was_stopped) throws -> i32
{
  if (was_stopped != nullptr) *was_stopped = false;

  let const is_async = mode == execution_mode::Background;
  ASSERT(!ecs.is_empty());

  let const needs_title =
      !is_async && cxt.execution_store().shell_is_interactive() &&
      cxt.startup_store().startup_finished() &&
      !cxt.execution_store().completion_function_running() &&
      !cxt.execution_store().prompt_command_running();

  LOG(Debug, "running a pipeline of %zu stages%s", ecs.count(),
      is_async ? " in the background" : "");

  let const should_fork_final_builtin =
      cxt.runtime_state().is_bash_compatible() &&
      (!cxt.is_shopt_enabled(shopt_option_id::Lastpipe) ||
       cxt.runtime_state().option_is_enabled(shell_option_id::Monitor));
  let const is_foreground_job =
      !is_async && should_run_as_foreground_job(cxt) &&
      (!ecs.back().is_builtin() || should_fork_final_builtin);

  let const needs_job_label = is_async || is_foreground_job;
  let       job_command =
      String{needs_job_label ? heap_allocator() : cxt.scratch_allocator()};

  if (needs_title || needs_job_label) {
    for (usize stage = 0; stage < ecs.count(); stage++) {
      if (stage > 0) job_command += " | ";

      for (usize argument = 0; argument < ecs[stage].args().count(); argument++)
      {
        if (argument > 0) job_command += ' ';
        append_shell_quoted_arg(job_command, ecs[stage].args()[argument]);
      }
    }
    if (needs_title) toiletline::set_title(job_command.view());
  }

  i32 ret = 0;

  let            children         = ArrayList<os::process>{heap_allocator()};
  os::descriptor last_stdin       = KOSH_INVALID_FD;
  i64            process_group_id = 0;
  bool           should_reap_children_on_unwind = true;

  defer {
    if (should_reap_children_on_unwind) {
      for (ExecContext &pending_context : ecs)
        pending_context.close_fds();

      if (last_stdin != KOSH_INVALID_FD) os::close_fd(last_stdin);
      terminate_and_reap_processes(children);
    }
  };

  defer {
    if (is_foreground_job && process_group_id != 0) {
      os::reclaim_controlling_terminal();
    }
  };

  let const do_get_stage_group_mode = [&]()
                                          wontthrow -> os::process_group_mode {
    if (is_async) return os::background_process_group_mode(process_group_id);
    if (!is_foreground_job) return os::process_group_mode::Inherit;

    return process_group_id == 0 ? os::process_group_mode::New
                                 : os::process_group_mode::Join;
  };

  let const do_note_started_stage = [&](os::process child) wontthrow -> void {
    if ((!is_async && !is_foreground_job) || process_group_id != 0) {
      return;
    }

    process_group_id = os::process_id_of(child);
  };

  let const stage_count  = ecs.count();
  let       stage_status = ArrayList<i32>{heap_allocator()};

  stage_status.reserve(stage_count);

  for (usize i = 0; i < stage_count; i++)
    stage_status.push(0);

  let child_stage = ArrayList<usize>{heap_allocator()};

  let unresolved_stages = ArrayList<usize>{heap_allocator()};

  usize stage_index = 0;
  let   bootstrap   = os::SubshellBootstrap{};

  for (ExecContext &ec : ecs) {
    Maybe<os::pipe_ends> pipe;

    let const is_last = (&ec == &ecs.back());
    let const should_fork_last_builtin =
        is_last && !is_async &&
        (!unresolved_stages.is_empty() || should_fork_final_builtin);

    if (!is_last) {
      pipe = os::make_pipe();
      if (!pipe) {
        throw ErrorWithLocation{ec.source_location(), "Could not open a pipe"};
      }

      let const has_leading_error_dup = ec.should_duplicate_error_to_output &&
                                        ec.did_output_file_follow_error_dup;
      let const has_leading_output_dup = ec.should_duplicate_output_to_error &&
                                         ec.did_error_file_follow_output_dup;

      bool did_stage_take_pipe = false;

      if (has_leading_error_dup && !ec.err_fd) {
        ec.err_fd                           = pipe->out;
        ec.should_duplicate_error_to_output = false;
        did_stage_take_pipe                 = true;
      }

      if (!ec.out_fd && !has_leading_output_dup && !did_stage_take_pipe) {
        ec.out_fd           = pipe->out;
        did_stage_take_pipe = true;
      }

      os::descriptor routed_output = KOSH_STDOUT;
      os::descriptor routed_error  = KOSH_STDERR;

      ec.apply_output_routing(
          [&] {
            if (ec.out_fd.has_value()) routed_output = *ec.out_fd;
          },
          [&] {
            if (ec.err_fd.has_value()) routed_error = *ec.err_fd;
          },
          [&] { routed_error = routed_output; },
          [&] { routed_output = routed_error; });

      bool is_output_closed = false;

      if (routed_output == pipe->out) {
        for (let const &binding : ec.nonstandard_fds) {
          if (binding.target_fd == 1 && binding.dup_from_fd < 0 &&
              binding.file_fd == KOSH_INVALID_FD)
          {
            is_output_closed = true;
            break;
          }
        }
      }

      if (routed_output != pipe->out || is_output_closed) {
        let const is_stderr_routed =
            K_PLATFORM_IS K_POSIX && routed_error == pipe->out;

        try {
          if (!bind_stage_stream(ec, 1, pipe->out, did_stage_take_pipe,
                                 routed_output == pipe->out,
                                 is_stderr_routed) &&
              !did_stage_take_pipe)
          {
            os::close_fd(pipe->out);
          }
        } catch (...) {
          os::close_fd(pipe->in);
          if (!did_stage_take_pipe) os::close_fd(pipe->out);
          throw;
        }
      }
    } else {
      bind_stage_stream(ec, 1, KOSH_INVALID_FD);
    }

    if (stage_index > 0) {
      if (!ec.in_fd)
        ec.in_fd = last_stdin;
      else {
        if (!bind_stage_stream(ec, 0, last_stdin)) os::close_fd(last_stdin);
        last_stdin = KOSH_INVALID_FD;
      }
    } else {
      bind_stage_stream(ec, 0, KOSH_INVALID_FD);
    }

    bind_stage_stream(ec, 2, KOSH_INVALID_FD);

    if (!is_last) {
      last_stdin = pipe->in;
    }

    if (ec.is_unresolved()) {
      stage_status[stage_index] = ec.get_unresolved_status();
      unresolved_stages.push(stage_index);
    } else if (!ec.is_builtin()) {
      cxt.evaluation_metrics_store().add_external_command_run(
          cxt.runtime_state().stats_enabled());
      cxt.prepare_child_environment();

      let const child = os::execute_program(
          ec, os::program_execution_options{
                  .source           = cxt.source_store().current_source_view(),
                  .process_group_id = process_group_id,
                  .fallback         = os::script_fallback_policy::Reject,
                  .process_group    = do_get_stage_group_mode()});

      do_note_started_stage(child);
      children.push(child);
      child_stage.push(stage_index);
    } else if (!is_last || is_async || should_fork_last_builtin) {
      let const source_view   = cxt.source_store().current_source_view();
      let const process_group = do_get_stage_group_mode();
      let       forked_child  = os::try_fork_compound_stage(
          os::fork_compound_stage_options{.in_fd  = ec.in_fd,
                                                 .out_fd = ec.out_fd,
                                                 .err_fd = ec.err_fd,
                                                 .location = ec.source_location(),
                                                 .diagnostic_source = source_view,
                                                 .process_group_id = process_group_id,
                                                 .process_group = process_group,
                                                 .should_defer_interrupt = false});
      let preflight_status   = Maybe<i32>{};
      let preflight_location = SourceLocation{};
      let preflight_message  = String{cxt.scratch_allocator()};

      if (!forked_child.has_value()) {
        const usize utility_index = ec.program() == "koshkit" ? 1 : 0;
        bool        should_restore_environment = false;

        if (ec.builtin_kind() == builtin::Kind::Koshkit &&
            utility_index < ec.args().count())
        {
          let const utility_kind =
              koshkit::find_util(ec.args()[utility_index].view());

          if (utility_kind.has_value()) {
            if (!is_async && *utility_kind == koshkit::utility::Kind::Timeout) {
              preflight_status = koshkit::preflight_timeout_stage(
                  ec, cxt, utility_index, preflight_location,
                  preflight_message);
            }

            should_restore_environment =
                *utility_kind == koshkit::utility::Kind::Env;
          }
        }

        if (!preflight_status.has_value()) {
          let stage_source = String{cxt.scratch_allocator()};

          if (should_restore_environment) {
            static const StringView RESTORED_ENVIRONMENT_NAMES[] = {
                "PWD",
                "KOSH",
                "KOSH_VERSION",
                "KOSH_COMMIT",
                "KOSH_BUILD_MODE",
                "KOSH_OS",
                "BASH_VERSION",
                "BASH",
                "SHLVL",
                "PATH",
                "NO_COLOR",
                internal::SUPPRESS_ROOT_TRACE};

            for (let const name : RESTORED_ENVIRONMENT_NAMES) {
              let const value = os::get_environment_variable(name);

              if (value.has_value()) {
                stage_source.append("export ");
                stage_source.append(name);
                stage_source.push('=');
                append_shell_quoted_arg(stage_source, value->view(), true);
              } else {
                stage_source.append("unset ");
                stage_source.append(name);
              }
              stage_source.append("; ");
            }
          }

          if (ec.builtin_kind() == builtin::Kind::Koshkit &&
              ec.program() != "koshkit" &&
              !cxt.runtime_state().option_is_enabled(
                  shell_option_id::Restricted))
          {
            stage_source.append("koshkit ");
          }

          for (usize argument_index = 0; argument_index < ec.args().count();
               argument_index++)
          {
            if (argument_index > 0) {
              stage_source.push(' ');
            }
            append_shell_quoted_arg(stage_source, ec.args()[argument_index],
                                    true);
          }

          let stage_out = Maybe<os::descriptor>{};
          let stage_err = Maybe<os::descriptor>{};

          ec.apply_output_routing(
              [&]() { stage_out = ec.out_fd; },
              [&]() { stage_err = ec.err_fd; },
              [&]() { stage_err = stage_out.value_or(KOSH_STDOUT); },
              [&]() { stage_out = stage_err.value_or(KOSH_STDERR); });
          try {
            let const launch =
                os::launch_compound_stage(os::compound_stage_options{
                    .source            = stage_source.view(),
                    .in_fd             = ec.in_fd,
                    .out_fd            = stage_out,
                    .err_fd            = stage_err,
                    .location          = ec.source_location(),
                    .diagnostic_source = source_view,
                    .process_group_id  = process_group_id,
                    .evaluator     = cxt.make_child_evaluator_state(bootstrap),
                    .process_group = process_group});

            forked_child = launch.child;
          } catch (...) {
            ec.close_fds();
            os::close_fd(last_stdin);
            last_stdin = KOSH_INVALID_FD;
            throw;
          }
        }
      }

      if (preflight_status.has_value()) {
        let const error =
            ErrorWithLocation{preflight_location, preflight_message.view()};
        let diagnostic = String{cxt.scratch_allocator()};

        diagnostic += error.to_string(source_view, &cxt);
        diagnostic.push('\n');

        let diagnostic_out = Maybe<os::descriptor>{};
        let diagnostic_err = Maybe<os::descriptor>{};

        ec.apply_output_routing(
            [&]() { diagnostic_out = ec.out_fd; },
            [&]() { diagnostic_err = ec.err_fd; },
            [&]() { diagnostic_err = diagnostic_out.value_or(KOSH_STDOUT); },
            [&]() { diagnostic_out = diagnostic_err.value_or(KOSH_STDERR); });
        os::signal_internal_diagnostic();
        if (!os::write_all(diagnostic_err.value_or(KOSH_STDERR),
                           diagnostic.data(), diagnostic.count()))
        {
          let const saved_errno = errno;

          if (saved_errno == EPIPE) {
            throw BrokenPipeExit{};
          }

          throw Error{"Unable to write to stderr: " +
                      os::last_system_error_message()};
        }

        stage_status[stage_index] = *preflight_status;
        ec.close_fds();
      } else if (!forked_child.has_value()) {
        let const was_in_stage = cxt.job_table_store().is_in_pipeline_stage();
        cxt.job_table_store().set_in_pipeline_stage(true);
        defer {
          cxt.job_table_store().set_in_pipeline_stage(was_in_stage);
        };

        let const saved_stage_depth =
            cxt.job_table_store().get_shell_process_stage_depth();

        cxt.job_table_store().set_shell_process_stage_depth(
            cxt.execution_store().subshell_depth());
        defer {
          cxt.job_table_store().set_shell_process_stage_depth(
              saved_stage_depth);
        };

        ret                       = execute_builtin(steal(ec), cxt);
        stage_status[stage_index] = ret;
      } else {
        const os::process child = *forked_child;

        if (os::process_id_of(child) == 0) {
          ec.in_fd  = koshka::None;
          ec.out_fd = koshka::None;
          ec.err_fd = koshka::None;
          if (last_stdin != KOSH_INVALID_FD) {
            os::close_fd(last_stdin);
          }

          for (let const unresolved_index : unresolved_stages) {
            ecs[unresolved_index].close_fds();
          }

          cxt.job_table_store().set_in_pipeline_stage(true);
          cxt.enter_subshell();
          cxt.hide_coprocess_descriptors();
          cxt.job_table_store().inherit_parent_jobs(false);

          i32 child_status = 0;

          try {
            child_status = execute_builtin(steal(ec), cxt);
          } catch (const BrokenPipeExit &) {
            child_status = KOSH_BROKEN_PIPE_EXIT_STATUS;
          } catch (const ErrorWithLocation &e) {
            if (!e.was_rendered()) {
              koshka::show_message(
                  e.to_string(cxt.source_store().current_source_view(), &cxt));
            }
            child_status = static_cast<i32>(e.command_status());
          } catch (const Error &e) {
            koshka::show_message(e.to_string());
            child_status = static_cast<i32>(e.command_status());
          } catch (...) {
            child_status = 1;
          }

          koshka::flush();
          os::exit_process_immediately(child_status);
        }

        do_note_started_stage(child);
        ec.close_fds();
        children.push(child);
        child_stage.push(stage_index);
      }
    } else {
      let const was_in_stage = cxt.job_table_store().is_in_pipeline_stage();
      cxt.job_table_store().set_in_pipeline_stage(true);
      defer {
        cxt.job_table_store().set_in_pipeline_stage(was_in_stage);
      };

      let const saved_stage_depth =
          cxt.job_table_store().get_shell_process_stage_depth();

      cxt.job_table_store().set_shell_process_stage_depth(
          cxt.execution_store().subshell_depth());
      defer {
        cxt.job_table_store().set_shell_process_stage_depth(saved_stage_depth);
      };

      ret                       = execute_builtin(steal(ec), cxt);
      stage_status[stage_index] = ret;
    }

    stage_index++;
  }

  for (let const unresolved_index : unresolved_stages) {
    report_unresolved_stage(cxt, ecs[unresolved_index]);
    ecs[unresolved_index].close_fds();
  }

  if (is_async) {
    let const has_final_child =
        !child_stage.is_empty() && child_stage.back() == stage_count - 1;
    let const primary_process =
        has_final_child ? children.back() : KOSH_INVALID_PROCESS;
    let pending_count  = Maybe<usize>{None};
    i32 initial_status = stage_status.back();

    if (cxt.runtime_state().pipefail()) {
      let const earlier_count  = children.count() - (has_final_child ? 1 : 0);
      usize     eligible_count = earlier_count;

      for (usize position = stage_count; position > 0; position--) {
        if (stage_status[position - 1] == 0) continue;

        initial_status = stage_status[position - 1];
        eligible_count = 0;

        while (eligible_count < earlier_count &&
               child_stage[earlier_count - eligible_count - 1] >= position)
        {
          eligible_count++;
        }

        break;
      }

      pending_count = eligible_count;
    }

    let      &table = cxt.job_table_store();
    let const id    = table.register_pipeline_job(
        children, primary_process, job_command.view(), process_group_id,
        pending_count, initial_status);

    /* the job table owns children after register_pipeline_job() returns, so
       unwinding must not reap them. */
    should_reap_children_on_unwind = false;
    let const process_id           = table.jobs().back().process_id;
    table.set_last_background_pid(process_id);
    announce_background_job(cxt, id, process_id);

    return 0;
  }

  let const stop_status = wait_for_pipeline_children(
      cxt, children, stage_status, &child_stage, process_group_id,
      is_foreground_job, job_command.view());

  should_reap_children_on_unwind = false;
  if (was_stopped != nullptr) *was_stopped = stop_status.has_value();

  let pipe_status = ArrayList<String>{heap_allocator()};

  pipe_status.reserve(stage_count);

  for (usize i = 0; i < stage_count; i++)
    pipe_status.push(String::from(stage_status[i], heap_allocator()));

  cxt.publish_pipe_statuses(steal(pipe_status));

  if (stop_status.has_value()) return *stop_status;

  if (cxt.runtime_state().pipefail()) {
    for (usize i = stage_count; i > 0; i--)
      if (stage_status[i - 1] != 0) return stage_status[i - 1];

    return 0;
  }

  return stage_status[stage_count - 1];
}

static EvalContext *QUIT_CONTEXT = nullptr;

fn
set_quit_context(EvalContext *context) wontthrow -> void
{
  QUIT_CONTEXT = context;
}

cold fn
print_memory_report() wontthrow -> void
{
  let const do_print_arena = [](const char *kind, usize used_byte_count,
                                usize reserved_byte_count, usize block_count,
                                usize destructor_count,
                                usize destructor_capacity) wontthrow {
    unused(fprintf(stderr,
                   "\n  (%s :used %zu :reserved %zu :blocks %zu :destructors "
                   "%zu :destructor-capacity %zu)",
                   kind, used_byte_count, reserved_byte_count, block_count,
                   destructor_count, destructor_capacity));
  };

  unused(fputs("(memory", stderr));

  if (QUIT_CONTEXT != nullptr &&
      QUIT_CONTEXT->arena_store().parse_arena() != nullptr)
  {
    let const &arena = *QUIT_CONTEXT->arena_store().parse_arena();

    do_print_arena("ast-arena", arena.bytes_used(), arena.bytes_capacity(),
                   arena.block_count(), arena.destructor_count(),
                   arena.destructor_capacity());
  }

  if (QUIT_CONTEXT != nullptr) {
    let const stats = QUIT_CONTEXT->function_storage_stats();

    do_print_arena("function-arenas", stats.used_byte_count,
                   stats.capacity_byte_count, stats.block_count,
                   stats.destructor_count, stats.destructor_capacity);
  }

  os::malloc_heap_stats heap_stats{};

  if (os::read_malloc_heap_stats(heap_stats)) {
    unused(fprintf(stderr,
                   "\n  (malloc-heap :in-use %zu :arena %zu :mapped %zu)",
                   heap_stats.in_use_byte_count, heap_stats.arena_byte_count,
                   heap_stats.mapped_byte_count));
  }

  unused(fputs(")\n", stderr));
}

wontreturn fn
quit(i32 code, farewell_policy farewell) throws -> void
{
  let const should_goodbye = farewell == farewell_policy::Goodbye;

  if (os::TERMINATION_SIGNAL != 0) {
    LOG(Info, "replacing exit code %d after signal %d", code,
        static_cast<int>(os::TERMINATION_SIGNAL));
    code = 128 + os::TERMINATION_SIGNAL;
    if (!os::is_termination_signal_held()) os::wait_for_every_child();
  }

  LOG(Info, "quitting with code %d", code);

  if (QUIT_CONTEXT != nullptr) QUIT_CONTEXT->print_deferred_source_traces();

  if (QUIT_CONTEXT != nullptr &&
      QUIT_CONTEXT->runtime_state().memory_stats_enabled())
  {
    print_memory_report();
  }

  const u8 actual_code = static_cast<u8>(code);

  if (!os::is_child_process()) {
    let const was_line_editor_active = toiletline::is_active();

    if (was_line_editor_active || toiletline::is_history_persistent()) {
      try {
        let const history_size_limit =
            QUIT_CONTEXT != nullptr
                ? QUIT_CONTEXT->variable_store().history_limit(
                      "KOSH_HISTORY_SIZE", 4096)
                : 4096;

        toiletline::exit(history_size_limit);
      } catch (const Error &e) {
        show_message(e.to_string());
      }
    }

    if (should_goodbye && was_line_editor_active && QUIT_CONTEXT != nullptr) {
      let const farewell = QUIT_CONTEXT->get_variable_value("KOSH_FAREWELL");

      if (farewell.has_value() &&
          toiletline::get_display_width(farewell->view()) > 0)
      {
        let message = String{heap_allocator(), farewell->view()};

        if (code != 0) {
          message += " (Code ";
          message += String::from(actual_code, heap_allocator());
          message += ')';
        }

        show_message(message);
      }
    }
  }

  koshka::flush();
  os::finish_termination_signal();

  exit(actual_code);
}

} /* namespace utils */

} /* namespace koshka */
