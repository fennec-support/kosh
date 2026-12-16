/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file owns the evaluator job table and implements background process
 * registration, pipeline ownership, job lookup, waiting, status updates, and
 * job notifications. It also stores monitor and notification option state. The
 * split keeps process lifetime and job bookkeeping separate from evaluation.
 */

#include "Eval.hpp"
#include "base/Common.hpp"
#include "base/Debug.hpp"
#include "base/Trace.hpp"
#include "platform/Platform.hpp"
#include "util/Utils.hpp"

namespace koshka {

fn
JobTable::set_last_background_pid(i64 pid) wontthrow -> void
{
  m_last_background_pid = pid;
}

fn
JobTable::remember_finished_status(i64 process_id, i32 status) wontthrow -> void
{
  let const entry = finished_process_status{process_id, status};

  if (m_finished_statuses.count() < REMEMBERED_FINISHED_STATUS_COUNT) {
    try {
      m_finished_statuses.push(entry);
    } catch (...) {
      LOG(Debug, "remembering the status of process %lld failed",
          static_cast<long long>(process_id));

      return;
    }
  } else {
    m_finished_statuses[m_next_finished_status_slot] = entry;
  }

  m_next_finished_status_slot =
      (m_next_finished_status_slot + 1) % REMEMBERED_FINISHED_STATUS_COUNT;
}

pure fn
JobTable::find_finished_status(i64 process_id) const wontthrow -> Maybe<i32>
{
  for (usize age = 1; age <= m_finished_statuses.count(); age++) {
    let const slot =
        (m_next_finished_status_slot + REMEMBERED_FINISHED_STATUS_COUNT - age) %
        REMEMBERED_FINISHED_STATUS_COUNT;
    let const &entry = m_finished_statuses[slot];

    if (entry.process_id == process_id) return entry.status;
  }

  return None;
}

fn
JobTable::forget_finished_statuses() wontthrow -> void
{
  m_finished_statuses.clear();
  m_next_finished_status_slot = 0;
}

/* memory: a copy of the finished statuses, at most 1024, allocated in
           m_finished_statuses.allocator(). the returned snapshot owns it, the
           moved jobs, and the moved detached processes until restore_snapshot()
           or destruction.
   time:   O(F) to copy F finished statuses, F <= 1024. moving the job and
           process lists costs O(1). m_next_job_id is reset to 1. */
fn
JobTable::take_snapshot() throws -> job_table_snapshot
{
  let finished_statuses = m_finished_statuses.clone();

  let snapshot = job_table_snapshot{
      m_last_background_pid,           steal(m_jobs),
      steal(m_detached_job_processes), steal(finished_statuses),
      m_next_finished_status_slot,     m_next_job_id};

  m_next_job_id = 1;

  return snapshot;
}

fn
JobTable::inherit_parent_jobs(bool should_keep_finished_statuses) wontthrow
    -> void
{
  if (!should_keep_finished_statuses) forget_finished_statuses();

  for (Job &entry : m_jobs) {
    entry.is_inherited =
        !should_keep_finished_statuses || entry.state != Job::State::Done;
  }
}

fn
JobTable::restore_snapshot(job_table_snapshot snapshot) throws -> void
{
  m_last_background_pid = snapshot.last_background_pid;

  for (let const &child_job : m_jobs) {
    if (child_job.is_primary_process_active)
      m_detached_job_processes.push(child_job.pid);

    for (let const process : child_job.earlier_pipeline_processes)
      m_detached_job_processes.push(process);
  }

  snapshot.detached_job_processes.reserve(
      snapshot.detached_job_processes.count() +
      m_detached_job_processes.count());

  for (let const process : m_detached_job_processes)
    snapshot.detached_job_processes.push(process);

  m_jobs                      = steal(snapshot.jobs);
  m_detached_job_processes    = steal(snapshot.detached_job_processes);
  m_finished_statuses         = steal(snapshot.finished_statuses);
  m_next_finished_status_slot = snapshot.next_finished_status_slot;
  m_next_job_id               = snapshot.next_job_id;
  m_has_waited_jobs           = false;

  for (let const &restored : m_jobs)
    if (restored.was_waited) m_has_waited_jobs = true;
}

fn
JobTable::claim_job_id() throws -> i32
{
  forget_waited_jobs();

  i32 id = 1;

  for (let const &existing : m_jobs)
    if (existing.id >= id) id = existing.id + 1;

  m_next_job_id = id + 1;

  return id;
}

fn
JobTable::register_job(os::process pid,
                       StringView  command,
                       i64         process_group_id) throws -> i32
{
  let new_job = Job{m_jobs.allocator()};

  new_job.id               = claim_job_id();
  new_job.pid              = pid;
  new_job.process_id       = os::process_id_of(pid);
  new_job.process_group_id = process_group_id;
  new_job.command          = String{m_jobs.allocator(), command};
  new_job.state            = Job::State::Running;
  m_jobs.push(steal(new_job));
  ASSERT(!m_jobs.is_empty());
  LOG(Info, "registered job %d", m_jobs.back().id);

  return m_jobs.back().id;
}

fn
JobTable::register_pipeline_job(const ArrayList<os::process> &processes,
                                os::process                   primary_process,
                                StringView                    command,
                                i64                           process_group_id,
                                Maybe<usize> pipefail_pending_count,
                                i32          initial_status) throws -> i32
{
  let new_job = Job{m_jobs.allocator()};

  new_job.id                        = claim_job_id();
  new_job.pid                       = primary_process;
  new_job.is_primary_process_active = primary_process != KOSH_INVALID_PROCESS;
  if (!processes.is_empty()) {
    new_job.process_id = os::process_id_of(processes.back());
  } else {
    loop {
      new_job.process_id = os::placeholder_process_id();
      bool is_used       = find_finished_status(new_job.process_id).has_value();

      for (let const &job : m_jobs) {
        if (job.process_id != new_job.process_id) continue;
        is_used = true;
        break;
      }

      if (!is_used) break;
    }
  }
  new_job.process_group_id       = process_group_id;
  new_job.command                = String{m_jobs.allocator(), command};
  new_job.pipefail_pending_count = pipefail_pending_count;
  new_job.last_status            = initial_status;

  let const earlier_count =
      processes.count() - (new_job.is_primary_process_active ? 1 : 0);

  for (usize index = 0; index < earlier_count; index++) {
    new_job.earlier_pipeline_processes.push(processes[index]);
    new_job.earlier_stop_statuses.push(0);
  }

  if (processes.is_empty()) {
    new_job.state                       = Job::State::Done;
    new_job.has_unreported_state_change = true;
  }

  m_jobs.push(steal(new_job));
  ASSERT(!m_jobs.is_empty());
  LOG(Info, "registered pipeline job %d", m_jobs.back().id);

  return m_jobs.back().id;
}

fn
JobTable::register_stopped_job(os::process pid,
                               StringView  command,
                               i32         status,
                               i64         process_group_id) throws -> i32
{
  let const id         = register_job(pid, command, process_group_id);
  Job      &registered = m_jobs.back();

  registered.state               = Job::State::Stopped;
  registered.stopped_status      = status;
  registered.primary_stop_status = status;

  return id;
}

fn
JobTable::notify_stopped_job(i32 id) throws -> void
{
  for (usize index = 0; index < m_jobs.count(); index++) {
    if (m_jobs[index].id != id) continue;

    let line = String{heap_allocator(), "\n"};

    append_status_line(line, index, job_line_format{});
    line.push('\n');
    print_error(line);

    return;
  }
}

static fn
describe_job_state(const Job             &entry,
                   const job_line_format &format) throws -> String
{
  switch (entry.state) {
  case Job::State::Running: return String{heap_allocator(), "Running"};
  case Job::State::Stopped:
    if (format.should_show_process_id && entry.stopped_status > 128) {
      return os::signal_description_from_number(entry.stopped_status - 128);
    }

    return String{heap_allocator(), "Stopped"};
  case Job::State::Done: break;
  }

  if (entry.termination.signal_number != 0) {
    return os::signal_description_from_number(entry.termination.signal_number);
  }

  if (entry.last_status == 0) return String{heap_allocator(), "Done"};

  let const status = String::from(entry.last_status, heap_allocator());

  if (format.is_posix) return "Done(" + status + ")";

  return "Exit " + status;
}

fn
JobTable::append_status_line(String                &out,
                             usize                  index,
                             const job_line_format &format) const throws
    -> void
{
  constexpr usize PROCESS_ID_COLUMN_WIDTH = 5;
  constexpr usize STATE_COLUMN_WIDTH      = 27;

  let const &entry  = m_jobs[index];
  char       marker = ' ';

  if (index == m_jobs.count() - 1) {
    marker = '+';
  } else if (index + 2 == m_jobs.count()) {
    marker = '-';
  }

  out += "[" + String::from(entry.id, heap_allocator()) + "]";
  out.push(marker);
  out.push(' ');
  if (format.should_show_process_id) {
    let const process_id = String::from(entry.process_id, heap_allocator());

    out.append_repeated(' ', process_id.count() < PROCESS_ID_COLUMN_WIDTH
                                 ? PROCESS_ID_COLUMN_WIDTH - process_id.count()
                                 : 0);
    out += process_id;
  }

  out.push(' ');

  let const state = describe_job_state(entry, format);

  out.append(colors::color_to_sv(format.state_color));
  out.append(state.view());
  if (format.state_color.value != colors::color::None)
    out.append(colors::color_to_sv(colors::color::Reset));
  out.append_repeated(' ', state.count() < STATE_COLUMN_WIDTH
                               ? STATE_COLUMN_WIDTH - state.count()
                               : 1);

  if (entry.state == Job::State::Done && entry.termination.did_dump_core) {
    out += "(core dumped) ";
  }

  out.append(entry.command.view());
  if (entry.state == Job::State::Running) out += " &";
}

/* memory: none allocated. exited entries are removed from processes.
   time:   each entry costs one poll_process() call. removal shifts the
           suffix and can move O(processes^2) entries in total. the loop
           walks from the back, so it never shifts an unvisited entry.
           stopped_status ends with the status of the
           lowest-index stopped entry. */
static fn
record_pipeline_process_result(Job                    &job,
                               usize                   position,
                               i32                     status,
                               os::process_termination termination) wontthrow
    -> void
{
  let const process_count = job.earlier_pipeline_processes.count();

  if (!job.pipefail_pending_count.has_value() ||
      position < process_count - *job.pipefail_pending_count)
  {
    return;
  }

  if (status == 0) {
    --*job.pipefail_pending_count;

    return;
  }

  job.pipefail_pending_count = process_count - position - 1;
  job.last_status            = status;
  job.termination            = termination;
}

static fn
poll_owned_processes(ArrayList<os::process> &processes,
                     Job                    *job = nullptr) wontthrow -> Maybe<i32>
{
  let stopped_status = Maybe<i32>{None};

  for (usize process_position = processes.count(); process_position > 0;
       process_position--)
  {
    i32       status      = 0;
    let       termination = os::process_termination{};
    let const position    = process_position - 1;
    let const state       = os::poll_process(processes[position], status,
                                       job != nullptr ? &termination : nullptr);

    if (state == os::process_state::Exited || state == os::process_state::Lost)
    {
      if (job != nullptr) {
        record_pipeline_process_result(*job, position, status, termination);
        job->earlier_stop_statuses.remove(position);
      }

      processes.remove(position);
    } else if (job != nullptr) {
      let &stop_status = job->earlier_stop_statuses[position];
      if (state == os::process_state::Stopped) stop_status = status;
      if (state == os::process_state::Running) stop_status = 0;
      if (stop_status != 0) stopped_status = stop_status;
    }
  }

  return stopped_status;
}

fn
JobTable::update_jobs() throws -> void
{
  unused(poll_owned_processes(m_detached_job_processes));

  for (Job &job : m_jobs) {
    if (job.state == Job::State::Done || job.is_inherited) {
      continue;
    }

    let const earlier_stopped_status =
        poll_owned_processes(job.earlier_pipeline_processes, &job);

    if (job.is_primary_process_active) {
      i32       status      = 0;
      let       termination = os::process_termination{};
      let const state       = os::poll_process(job.pid, status, &termination);

      switch (state) {
      case os::process_state::Lost:
        LOG(Info, "job %d lost its primary process to another wait", job.id);
        [[fallthrough]];
      case os::process_state::Exited:
        job.is_primary_process_active = false;
        job.primary_stop_status       = 0;
        if (status != 0 || !job.pipefail_pending_count.has_value()) {
          job.last_status = status;
          job.termination = termination;
          if (job.pipefail_pending_count.has_value()) {
            job.pipefail_pending_count = 0;
          }
        }
        break;

      case os::process_state::Stopped: job.primary_stop_status = status; break;
      case os::process_state::Running: job.primary_stop_status = 0; break;

      case os::process_state::Unchanged: break;
      }
    }

    if (!job.is_primary_process_active &&
        job.earlier_pipeline_processes.is_empty())
    {
      LOG(Info, "job %d finished with status %d", job.id, job.last_status);
      job.state                       = Job::State::Done;
      job.has_unreported_state_change = true;
      continue;
    }

    job.stopped_status = job.primary_stop_status != 0
                             ? job.primary_stop_status
                             : earlier_stopped_status.value_or(0);
    let const state =
        job.stopped_status != 0 ? Job::State::Stopped : Job::State::Running;
    if (state != job.state) {
      job.state                       = state;
      job.has_unreported_state_change = true;
    }
  }
}

/* memory: none allocated.
   time:   with os::HAS_CHILD_STATE_CHANGE_WAIT, each pass runs update_jobs()
           and blocks in os::wait_for_child_state_change(). without it, each
           pass blocks on one process, and each wait removes one process from
           the job, so the loop waits at most P + 1 times for P earlier
           pipeline processes, unless a stop is reported first. */
fn
JobTable::wait_for_job_processes(
    Job  &job,
    bool *was_stopped,
    bool  should_wait_for_termination) throws -> i32
{
  if (job.state == Job::State::Done) {
    if (was_stopped != nullptr) *was_stopped = false;

    return job.last_status;
  }

  if (job.state == Job::State::Stopped && !should_wait_for_termination) {
    if (was_stopped != nullptr) *was_stopped = true;

    return job.stopped_status;
  }

  /* at this point: job is not Done, and it is Stopped only when
     should_wait_for_termination is set. */
  if constexpr (os::HAS_CHILD_STATE_CHANGE_WAIT) {
    loop {
      update_jobs();
      if (job.state == Job::State::Done) {
        if (was_stopped != nullptr) *was_stopped = false;

        return job.last_status;
      }

      if (job.state == Job::State::Stopped && !should_wait_for_termination) {
        if (was_stopped != nullptr) *was_stopped = true;

        return job.stopped_status;
      }

      if (let const number = os::peek_pending_signal_besides_child();
          number != 0)
      {
        LOG(Info, "signal %d interrupted the wait on job %d", number, job.id);
        if (was_stopped != nullptr) *was_stopped = false;

        return 128 + number;
      }

      os::wait_for_child_state_change();
    }
  }

  loop {
    let const fallback_process    = job.is_primary_process_active
                                        ? job.pid
                                        : job.earlier_pipeline_processes.back();
    let       was_process_stopped = false;
    let       termination         = os::process_termination{};
    let const process_status      = os::wait_and_monitor_process(
        fallback_process, &was_process_stopped, &termination);

    if (was_process_stopped) {
      if (job.is_primary_process_active) {
        job.primary_stop_status = process_status;
      } else {
        job.earlier_stop_statuses.back() = process_status;
      }

      job.state          = Job::State::Stopped;
      job.stopped_status = process_status;
      if (was_stopped != nullptr) *was_stopped = true;

      return process_status;
    }

    if (job.is_primary_process_active) {
      job.is_primary_process_active = false;
      if (process_status != 0 || !job.pipefail_pending_count.has_value()) {
        job.last_status = process_status;
        job.termination = termination;
        if (job.pipefail_pending_count.has_value()) {
          job.pipefail_pending_count = 0;
        }
      }
    } else {
      record_pipeline_process_result(job,
                                     job.earlier_pipeline_processes.count() - 1,
                                     process_status, termination);
      job.earlier_pipeline_processes.pop_back();
      job.earlier_stop_statuses.pop_back();
    }

    if (!job.is_primary_process_active &&
        job.earlier_pipeline_processes.is_empty())
    {
      job.state = Job::State::Done;
      if (was_stopped != nullptr) *was_stopped = false;

      return job.last_status;
    }
  }
}

/* memory: none allocated.
   time:   each pass runs update_jobs(), O(J + P + D) poll_process() calls, and
           scans the job list in O(J). passes repeat until a selected job is
           Done, no selected job is waitable, or a signal arrives. without
           os::HAS_CHILD_STATE_CHANGE_WAIT, each pass sleeps 5 milliseconds. */
fn
JobTable::wait_for_next_job(const ArrayList<i32> &job_ids,
                            bool                  should_wait_for_termination) throws
    -> next_job_wait
{
  loop {
    update_jobs();

    bool has_waitable_job = false;

    for (let const &entry : m_jobs) {
      if (entry.is_inherited || entry.was_waited ||
          (!job_ids.is_empty() && !job_ids.find(entry.id).has_value()))
      {
        continue;
      }

      if (entry.state == Job::State::Done)
        return next_job_wait{entry.id, entry.process_id, entry.last_status};

      if (entry.state == Job::State::Running || should_wait_for_termination) {
        has_waitable_job = true;
      }
    }

    if (!has_waitable_job) return next_job_wait{};

    if (let const number = os::peek_pending_signal_besides_child(); number != 0)
    {
      LOG(Info, "signal %d interrupted the wait for the next job", number);

      return next_job_wait{None, 0, 128 + number, true};
    }
    /* at this point: no selected job is Done, at least one selected job is
       waitable, and no signal besides the child signal is pending. */

    if constexpr (os::HAS_CHILD_STATE_CHANGE_WAIT)
      os::wait_for_child_state_change();
    else
      os::sleep_for_seconds(0.005);
  }
}

fn
JobTable::find_job_index_by_spec(StringView spec) throws -> Maybe<usize>
{
  if (m_jobs.is_empty()) return koshka::None;

  StringView body = spec;

  if (!body.is_empty() && body[0] == '%') {
    body = body.substring(1);
  }

  if (body.is_empty() || body == "+" || body == "%") {
    return m_jobs.count() - 1;
  }

  if (body == "-") {
    if (m_jobs.count() < 2) return koshka::None;
    return m_jobs.count() - 2;
  }

  if (let const parsed_value = body.to<i64>(); !parsed_value.is_error()) {
    for (usize i = 0; i < m_jobs.count(); i++)
      if (static_cast<i64>(m_jobs[i].id) == parsed_value.value()) return i;

    return koshka::None;
  }

  let const is_substring_match = body[0] == '?';

  if (is_substring_match) body = body.substring(1);

  if (body.is_empty()) return koshka::None;

  /* at this point: m_jobs is not empty, and body is a non-empty pattern.
     is_substring_match selects a substring match over a prefix match. */
  for (usize i = 0; i < m_jobs.count(); i++) {
    if (is_substring_match) {
      if (m_jobs[i].command.find_substring(body).has_value()) return i;
    } else if (m_jobs[i].command.starts_with(body)) {
      return i;
    }
  }

  return koshka::None;
}

fn
JobTable::find_job_by_spec(StringView spec) throws -> Job *
{
  if (let const index = find_job_index_by_spec(spec); index.has_value())
    return &m_jobs[*index];

  return nullptr;
}

fn
JobTable::most_recent_job() wontthrow -> Job *
{
  for (usize i = m_jobs.count(); i > 0; i--) {
    ASSERT(i - 1 < m_jobs.count());
    if (m_jobs[i - 1].state != Job::State::Done) return &m_jobs[i - 1];
  }

  return nullptr;
}

/* memory: a new ArrayList from m_jobs.allocator() holds the kept jobs.
           assigning it to m_jobs frees the previous buffer.
   time:   O(J) moves over m_jobs. each removed job that was not waited adds
           one remember_finished_status() call, O(1) each. */
fn
JobTable::forget_done_jobs() throws -> void
{
  let kept = ArrayList<Job>{m_jobs.allocator()};

  for (Job &job : m_jobs) {
    if (job.state == Job::State::Done && !job.is_inherited) {
      if (!job.was_waited)
        remember_finished_status(job.process_id, job.last_status);

      continue;
    }

    kept.push(steal(job));
  }

  LOG(Debug, "dropping finished jobs, keeping %zu of %zu", kept.count(),
      m_jobs.count());
  m_jobs            = steal(kept);
  m_has_waited_jobs = false;

  for (let const &entry : m_jobs)
    if (entry.was_waited) m_has_waited_jobs = true;
}

fn
JobTable::forget_done_job(i32 id) throws -> void
{
  for (usize position = 0; position < m_jobs.count(); position++) {
    if (m_jobs[position].id != id) continue;

    if (m_jobs[position].state != Job::State::Done) return;

    if (!m_jobs[position].was_waited)
      remember_finished_status(m_jobs[position].process_id,
                               m_jobs[position].last_status);
    m_jobs.remove(position);

    return;
  }
}

fn
JobTable::mark_job_waited(i32 id, bool should_remember_status) wontthrow -> void
{
  for (Job &entry : m_jobs) {
    if (entry.id != id) continue;

    mark_job_waited(entry, should_remember_status);

    return;
  }
}

fn
JobTable::mark_job_waited(Job &entry, bool should_remember_status) wontthrow
    -> void
{
  if (entry.state != Job::State::Done || entry.was_waited) {
    return;
  }

  if (should_remember_status)
    remember_finished_status(entry.process_id, entry.last_status);
  entry.was_waited  = true;
  m_has_waited_jobs = true;
}

fn
JobTable::forget_marked_waited_jobs() throws -> void
{
  for (usize position = m_jobs.count(); position > 0; position--) {
    if (m_jobs[position - 1].was_waited) m_jobs.remove(position - 1);
  }

  m_has_waited_jobs = false;
}

fn
JobTable::remove_job(i32 id) throws -> bool
{
  let removed_index = Maybe<usize>{None};

  for (usize position = 0; position < m_jobs.count(); position++)
    if (m_jobs[position].id == id) {
      removed_index = position;
      break;
    }

  if (!removed_index.has_value()) return false;

  let      &removed        = m_jobs[*removed_index];
  let const detached_count = removed.earlier_pipeline_processes.count() +
                             (removed.is_primary_process_active ? 1 : 0);

  /* the removed processes stay in m_detached_job_processes, and update_jobs()
     polls them until they exit. as process 1, the orphan reaper takes them
     over instead. */
  m_detached_job_processes.reserve(m_detached_job_processes.count() +
                                   detached_count);

  if (removed.is_primary_process_active &&
      !os::forget_spawned_child(os::process_id_of(removed.pid)))
  {
    m_detached_job_processes.push(removed.pid);
  }

  for (let const process : removed.earlier_pipeline_processes) {
    if (!os::forget_spawned_child(os::process_id_of(process))) {
      m_detached_job_processes.push(process);
    }
  }

  m_jobs.remove(*removed_index);

  return true;
}

/* memory: the returned String uses heap_allocator(). the caller owns it.
   time:   update_jobs() makes O(J + P + D) poll_process() calls. the loop then
           appends one status line per Done job not yet waited, O(J). then
           forget_done_jobs() removes every Done job that is not inherited. */
fn
JobTable::format_done_job_notifications(StringView line_ending,
                                        bool       is_posix) throws -> String
{
  update_jobs();

  let out = String{heap_allocator()};

  for (usize i = 0; i < m_jobs.count(); i++) {
    let const &job = m_jobs[i];

    if (job.state != Job::State::Done || job.was_waited) {
      continue;
    }

    append_status_line(out, i, job_line_format{.is_posix = is_posix});
    out += line_ending;
  }

  forget_done_jobs();

  return out;
}

fn
EvalContext::notify_done_jobs() throws -> void
{
  release_finished_held_process_substitutions();

  let const lines = job_table_store().format_done_job_notifications(
      "\n", runtime_state().is_posix_option_on());

  if (!lines.is_empty()) print_error(lines);
}

} /* namespace koshka */
