/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This routed POSIX source fragment implements fork and exec, output capture,
 * pipelines, process substitution, process groups, terminal handoff, waiting
 * and signals, child accounting, measured execution, priorities, platform
 * identity, and the native entry point. The split confines process lifecycle
 * and job-control dependencies to one backend fragment.
 */

#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../MimicMood.hpp"
#include "../base/Common.hpp"
#include "../base/Debug.hpp"
#include "../base/Trace.hpp"
#include "../util/Utils.hpp"
#include "Platform.hpp"

#if K_PLATFORM_IS K_LINUX
#include <linux/capability.h>
#include <linux/random.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

namespace koshka {

namespace os {

static fn
fork_job_process(bool should_create_process_group) throws -> process;

static process_launch_counts PROCESS_LAUNCH_COUNTS{};

static bool IS_TERMINAL_OWNER = true;

static descriptor JOB_CONTROL_TERMINAL = STDIN_FILENO;

/* a job signal can stop a posix_spawn child before its exec, and the parent
   then waits for it inside the kernel where it cannot stop or report. a process
   inside a job group forks its programs, so the whole group stops. */
static bool IS_INSIDE_JOB_GROUP     = false;
static bool IS_DIRECT_BUILTIN_STAGE = false;

static u64 COMMAND_PEAK_RSS_BYTE_COUNT = 0;

/* a forked child unblocks every signal before exec, since an interactive
   shell blocks the termination and stop signals in itself. */
static fn
clear_child_signal_mask() wontthrow -> void
{
  sigset_t empty_mask;

  sigemptyset(&empty_mask);
  (void) sigprocmask(SIG_SETMASK, &empty_mask, nullptr);
}

static fn
note_reaped_child_usage(const struct rusage &usage) wontthrow -> void
{
  let const byte_count = platform_peak_rss_bytes(usage.ru_maxrss);

  LOG(Debug, "a reaped child and its descendants peaked at %llu bytes",
      static_cast<unsigned long long>(byte_count));
  if (byte_count > COMMAND_PEAK_RSS_BYTE_COUNT)
    COMMAND_PEAK_RSS_BYTE_COUNT = byte_count;
}

#if K_PLATFORM_IS K_APPLE
static fn
mach_ticks_to_nanos(u64 ticks) wontthrow -> u64
{
  static mach_timebase_info_data_t timebase{};

  if (timebase.denom == 0 && mach_timebase_info(&timebase) != KERN_SUCCESS) {
    return ticks;
  }
  if (timebase.denom == 0) return ticks;

  return static_cast<u64>(static_cast<u128>(ticks) * timebase.numer /
                          timebase.denom);
}

static fn
set_nonzero(Maybe<u64> &field, u64 value) wontthrow -> void
{
  if (value != 0) field = value;
}

static fn
fill_usage_from_rusage_info(pid_t                   pid,
                            process_resource_usage &resources) wontthrow -> void
{
  rusage_info_v4 usage{};

  if (::proc_pid_rusage(pid, RUSAGE_INFO_V4,
                        reinterpret_cast<rusage_info_t *>(&usage)) != 0)
  {
    LOG(Debug, "the usage of child %d could not be read",
        static_cast<int>(pid));

    return;
  }

  LOG(Debug, "child %d ran %llu instructions in %llu cycles",
      static_cast<int>(pid),
      static_cast<unsigned long long>(usage.ri_instructions),
      static_cast<unsigned long long>(usage.ri_cycles));
  set_nonzero(resources.cpu_cycle_count, usage.ri_cycles);
  set_nonzero(resources.instruction_count, usage.ri_instructions);
  resources.wakeup_count = usage.ri_interrupt_wkups + usage.ri_pkg_idle_wkups;
  resources.energy_nanojoules          = usage.ri_billed_energy;
  resources.page_in_count              = usage.ri_pageins;
  resources.storage_read_byte_count    = usage.ri_diskio_bytesread;
  resources.storage_written_byte_count = usage.ri_diskio_byteswritten;
  resources.logical_write_byte_count   = usage.ri_logical_writes;
  resources.peak_footprint_byte_count  = usage.ri_lifetime_max_phys_footprint;
  resources.scheduler_wait_nanos = mach_ticks_to_nanos(usage.ri_runnable_time);
}
#endif

static inline fn
note_fork_launch() wontthrow -> void
{
  /* A direct builtin such as eval or timeout becomes a supervisor when it
     launches a child. Keep it alive to reap that child on Ctrl-C. */
  if (IS_DIRECT_BUILTIN_STAGE) {
    struct sigaction current = {};

    if (sigaction(SIGINT, nullptr, &current) == 0 &&
        current.sa_handler == SIG_DFL)
    {
      current.sa_handler = handle_interrupt;
      (void) sigaction(SIGINT, &current, nullptr);
    }
    IS_DIRECT_BUILTIN_STAGE = false;
  }

  PROCESS_LAUNCH_COUNTS.fork_count++;
}

static inline fn
note_exec_launch() wontthrow -> void
{
  PROCESS_LAUNCH_COUNTS.exec_count++;
}

static inline fn
note_spawn_launch() wontthrow -> void
{
  note_fork_launch();
  note_exec_launch();
}

template <typename Call>
alwaysinline static fn
retry_interrupted(Call do_call) wontthrow -> decltype(do_call())
{
  loop {
    let const result = do_call();

    if (result != -1 || errno != EINTR) {
      return result;
    }
  }
}

static fn
reap_child(pid_t child) wontthrow -> void
{
  unused(retry_interrupted([child] { return waitpid(child, nullptr, 0); }));
}

static fn
kill_and_reap(pid_t child) wontthrow -> void
{
  kill(child, SIGKILL);
  reap_child(child);
}

fn
get_process_launch_counts() wontthrow -> process_launch_counts
{
  return PROCESS_LAUNCH_COUNTS;
}

fn
is_child_process() wontthrow -> bool
{
  return getpid() != PARENT_SHELL_PID;
}

static fn
is_running_setuid() wontthrow -> bool
{
  return geteuid() != getuid() || getegid() != getgid();
}

fn
is_running_secure() wontthrow -> bool
{
#if K_PLATFORM_IS K_LINUX
  return is_running_setuid() || getauxval(AT_SECURE) != 0;
#elif K_PLATFORM_IS(K_APPLE | K_FREEBSD | K_OPENBSD | K_NETBSD)
  return is_running_setuid() || issetugid() != 0;
#else
  return is_running_setuid();
#endif
}

fn
get_startup_random() wontthrow -> u64
{
  u64 value = 0;

#if K_PLATFORM_IS K_LINUX
  let const bytes = reinterpret_cast<const u8 *>(getauxval(AT_RANDOM));

  if (bytes != nullptr) memcpy(&value, bytes, sizeof(value));
#elif K_PLATFORM_IS(K_APPLE | K_FREEBSD | K_OPENBSD | K_NETBSD)
  arc4random_buf(&value, sizeof(value));
#endif

  return value ^ static_cast<u64>(reinterpret_cast<uintptr>(&value));
}

fn
get_system_random_u32() throws -> u32
{
  u32 value;

#if K_PLATFORM_IS(K_APPLE | K_FREEBSD | K_OPENBSD | K_NETBSD)
  arc4random_buf(&value, sizeof(value));
#else
#if K_PLATFORM_IS K_LINUX && defined(SYS_getrandom)
  let const random_byte_count = retry_interrupted([&] {
    return syscall(SYS_getrandom, &value, sizeof(value), GRND_NONBLOCK);
  });

  if (random_byte_count == sizeof(value)) return value;
#endif

  let const descriptor = retry_interrupted(
      [] { return ::open("/dev/urandom", O_RDONLY | O_CLOEXEC); });
  if (descriptor == KOSH_INVALID_FD) {
    throw Error{"Unable to open the system random source"};
  }

  defer { ::close(descriptor); };
  let   bytes      = reinterpret_cast<u8 *>(&value);
  usize byte_count = 0;

  while (byte_count < sizeof(value)) {
    let const read_byte_count = retry_interrupted([&] {
      return ::read(descriptor, bytes + byte_count, sizeof(value) - byte_count);
    });
    if (read_byte_count <= 0) {
      throw Error{"Unable to read from the system random source"};
    }

    byte_count += static_cast<usize>(read_byte_count);
  }
#endif

  return value;
}

fn
drop_elevated_identity() wontthrow -> bool
{
  let const real_group_id = getgid();
  let const real_user_id  = getuid();

#if K_PLATFORM_IS K_LINUX
  if (setresgid(real_group_id, real_group_id, real_group_id) != 0) return false;
  if (setresuid(real_user_id, real_user_id, real_user_id) != 0) return false;
  if (real_user_id == 0) return true;

  /* file capabilities survive the id change, so a non-root user also clears
     the capability sets. */
  let header = __user_cap_header_struct{_LINUX_CAPABILITY_VERSION_3, 0};
  __user_cap_data_struct data[_LINUX_CAPABILITY_U32S_3] = {};

  if (syscall(SYS_capset, &header, data) != 0) return false;
  if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) != 0 &&
      errno != EINVAL)
  {
    return false;
  }

  if (setuid(0) == 0) abort();

  return true;
#elif K_PLATFORM_IS(K_FREEBSD | K_OPENBSD)
  if (setresgid(real_group_id, real_group_id, real_group_id) != 0) return false;

  return setresuid(real_user_id, real_user_id, real_user_id) == 0;
#else
  if (setregid(real_group_id, real_group_id) != 0) return false;

  return setreuid(real_user_id, real_user_id) == 0;
#endif
}

fn
process_id_of(process p) wontthrow -> i64
{
  return static_cast<i64>(p);
}

fn
process_group_of(process p) throws -> process
{
  return -p;
}

fn
close_process_reference(process p) wontthrow -> void
{
  unused(p);
}

fn
process_has_id(process p, i64 id) wontthrow -> bool
{
  return p == static_cast<process>(id);
}

/* memory: head[256] is on the stack. the interpreter String is freed when its
           scope ends.
   time:   for ENOENT, one open(), one read() of at most 256 bytes, one close(),
           and at most one access() for a shebang interpreter. */
wontreturn cold static fn
throw_exec_failure_error(SourceLocation location,
                         const Path    &program_path,
                         int            exec_error) throws -> void
{
  let const command_status = exec_error == ENOENT ? 127 : 126;

  if (exec_error == ENOENT) {
    let const descriptor = ::open(program_path.c_str(), O_RDONLY | O_CLOEXEC);

    if (descriptor >= 0) {
      char      head[256];
      let const head_length = ::read(descriptor, head, sizeof(head));

      ::close(descriptor);

      let const text = head_length > 0
                           ? StringView{head, static_cast<usize>(head_length)}
                           : StringView{};

      if (let const line = get_shebang_line(text); line.has_value()) {
        usize     start    = 2;
        let const line_end = 2 + line->length;

        while (start < line_end && (text[start] == ' ' || text[start] == '\t'))
          start++;

        usize end = start;

        while (end < line_end && text[end] != ' ' && text[end] != '\t')
          end++;

        let const interpreter = String{
            heap_allocator(), text.substring_of_length(start, end - start)};

        if (!interpreter.is_empty() && interpreter.view() != "\r" &&
            ::access(interpreter.c_str(), F_OK) != 0)
        {
          LOG(Debug, "the #! interpreter '%s' of '%s' is missing",
              interpreter.c_str(), program_path.c_str());

          let const has_carriage_return = text[end - 1] == '\r';
          let const shown_length =
              has_carriage_return ? end - start - 1 : end - start;
          let const shown_interpreter =
              text.substring_of_length(start, shown_length);
          let note = "`" + shown_interpreter + "` does not exist";

          if (has_carriage_return) {
            note = "`" + shown_interpreter +
                   "` followed by a carriage return does not exist";
          }

          let const shown_line_end =
              text[line_end - 1] == '\r' ? line_end - 1 : line_end;
          let const shebang_location = SourceLocation{
              start, shown_length, intern_source_name(program_path.text())};
          let error = ErrorInOtherSource{
              shebang_location, text.substring_of_length(0, shown_line_end),
              "Unable to execute script with a broken shebang", note.view(),
              steal(location)};

          error.set_command_status(command_status);
          throw error;
        }
      }
    }
  }

  errno = exec_error;

  let error = ErrorWithLocation{steal(location),
                                "Unable to execute `" + program_path.text() +
                                    "`: " + last_system_error_message()};

  error.set_command_status(command_status);
  throw error;
}

static Maybe<i32> SPAWN_FAILURE_STATUS{};

fn
take_spawn_failure_status() wontthrow -> Maybe<i32>
{
  let const status = SPAWN_FAILURE_STATUS;

  SPAWN_FAILURE_STATUS = None;

  return status;
}

static fn
get_spawned_children() wontthrow -> ArrayList<pid_t> &
{
  static ArrayList<pid_t> SPAWNED_CHILDREN{heap_allocator()};

  return SPAWNED_CHILDREN;
}

static fn
note_spawned_child(pid_t child_pid) wontthrow -> void
{
  if (getpid() != 1) return;

  LOG(Debug, "pid 1 records its child %d", static_cast<int>(child_pid));

  if (TERMINATION_SIGNAL != 0 && INTERRUPT_REQUESTED != 0) {
    LOG(Info, "pid 1 forwards signal %d to the new child %d",
        static_cast<int>(TERMINATION_SIGNAL), static_cast<int>(child_pid));
    (void) kill(child_pid, TERMINATION_SIGNAL);
  }

  try {
    get_spawned_children().push(child_pid);
  } catch (...) {
    LOG(Info, "recording the child %d failed, so the orphan reaper may reap it",
        static_cast<int>(child_pid));
  }
}

static fn
fork_tracked() wontthrow -> pid_t
{
  let const child_pid = fork();

  if (child_pid > 0) note_spawned_child(child_pid);

  /* a child of the EXIT trap action did not receive the signal the parent
     holds, so it runs and ends with its own status. */
  if (child_pid == 0 && IS_EXIT_TRAP_RUNNING != 0) {
    TERMINATION_SIGNAL   = 0;
    IS_EXIT_TRAP_RUNNING = 0;
  }

  return child_pid;
}

fn
forget_spawned_child(i64 process_id) wontthrow -> bool
{
  let      &spawned_children = get_spawned_children();
  let const index = spawned_children.find(static_cast<pid_t>(process_id));

  if (!index.has_value()) return false;

  LOG(Debug, "pid 1 forgets its child %lld",
      static_cast<long long>(process_id));
  spawned_children.remove(*index);
  ORPHAN_REAP_PENDING = 1;

  return true;
}

fn
wait_for_every_child() wontthrow -> void
{
  if (getpid() != 1) return;

  LOG(Info, "pid 1 waits for every child before it exits");

  if (TERMINATION_SIGNAL != 0) {
    (void) kill(-1, TERMINATION_SIGNAL);
    (void) kill(-1, SIGCONT);
  }

  while (::waitpid(-1, nullptr, 0) > 0 || errno == EINTR) {}
}

/* a POSIX spawn failure runs in a forked child, which holds a real process
   id, so a placeholder lies above the largest possible pid. */
fn
placeholder_process_id() wontthrow -> i64
{
  static i64 next_index = 0;

  return i64{INT32_MAX} + 1 + next_index++;
}

cold fn
spawn_failure_child(SourceLocation     location,
                    const Path        &program_path,
                    int                spawn_error,
                    StringView         source,
                    i64                process_group_id,
                    process_group_mode process_group) throws -> process
{
  LOG(Debug, "forking a child to report the spawn failure for '%s'",
      program_path.c_str());

  SPAWN_FAILURE_STATUS = spawn_error == ENOENT ? 127 : 126;

  const pid_t child_pid = check_syscall(fork_tracked());

  if (child_pid == 0) {
    if (process_group != process_group_mode::Inherit) {
      let const target_group = process_group == process_group_mode::Join
                                   ? static_cast<pid_t>(process_group_id)
                                   : 0;

      (void) setpgid(0, target_group);
    }

    try {
      throw_exec_failure_error(steal(location), program_path, spawn_error);
    } catch (const ErrorWithLocation &error) {
      koshka::show_message(error.to_string(source));
    } catch (...) {}
    koshka::flush();
    _exit(spawn_error == ENOENT ? 127 : 126);
  }

  if (process_group != process_group_mode::Inherit) {
    let const target_group = process_group == process_group_mode::Join
                                 ? static_cast<pid_t>(process_group_id)
                                 : child_pid;

    (void) setpgid(child_pid, target_group);
  }

  return child_pid;
}

hot fn
execute_program(ExecContext                     &ec,
                const program_execution_options &options) throws
    -> process
{
  SPAWN_FAILURE_STATUS = None;

  let const should_allow_script_fallback =
      options.fallback == script_fallback_policy::Allow;
  let const should_create_process_group =
      options.process_group != process_group_mode::Inherit;
  let const should_stay_in_job_group =
      IS_INSIDE_JOB_GROUP && !should_create_process_group;
  let const should_hand_off_controlling_terminal_before_start =
      options.handoff == terminal_handoff::BeforeStart ||
      should_stay_in_job_group;

  ASSERT(ec.args().count() > 0, "a program needs at least argv[0]");

  LOG(Debug, "spawning '%s' with %zu arguments", ec.program_path().c_str(),
      ec.args().count());

  bool was_fds_handed_to_fallback = false;

  defer {
    if (!was_fds_handed_to_fallback) ec.close_fds();
  };

  if (should_hand_off_controlling_terminal_before_start) {
    /* the child waits on start_pipe until the parent hands off the terminal.
       successful exec closes outcome_pipe through close-on-exec. an allowed
       script fallback writes 'f'. the caller still owns the ec descriptors. */
    let const start_pipe   = os::make_pipe();
    let const outcome_pipe = os::make_pipe();

    if (!start_pipe.has_value() || !outcome_pipe.has_value()) {
      if (start_pipe.has_value()) {
        os::close_fd(start_pipe->in);
        os::close_fd(start_pipe->out);
      }
      if (outcome_pipe.has_value()) {
        os::close_fd(outcome_pipe->in);
        os::close_fd(outcome_pipe->out);
      }
      throw ErrorWithLocation{ec.source_location(),
                              "Could not open the program start gate"};
    }

    process child;

    try {
      koshka::flush();
      child = fork_job_process(!should_stay_in_job_group);
    } catch (...) {
      os::close_fd(start_pipe->in);
      os::close_fd(start_pipe->out);
      os::close_fd(outcome_pipe->in);
      os::close_fd(outcome_pipe->out);
      throw;
    }

    if (child == 0) {
      os::close_fd(start_pipe->out);
      os::close_fd(outcome_pipe->in);

      char      start_byte = 0;
      let const start_read = os::read_fd(start_pipe->in, &start_byte, 1);

      os::close_fd(start_pipe->in);
      if (!start_read.has_value() || *start_read == 0) {
        os::exit_process_immediately(1);
      }

      try {
        os::replace_process(steal(ec));
        if (!should_allow_script_fallback) {
          throw_exec_failure_error(ec.source_location(), ec.program_path(),
                                   ENOEXEC);
        }
        unused(os::write_fd(outcome_pipe->out, "f", 1));
        os::close_fd(outcome_pipe->out);
        os::exit_process_immediately(0);
      } catch (const ErrorBase &error) {
        show_message(error.to_string(options.source));
        flush();
        os::exit_process_immediately(static_cast<i32>(error.command_status()));
      } catch (...) {
        os::exit_process_immediately(1);
      }
    }

    os::close_fd(start_pipe->in);
    os::close_fd(outcome_pipe->out);
    os::give_controlling_terminal_to(child);

    let const start_write = os::write_fd(start_pipe->out, "x", 1);

    os::close_fd(start_pipe->out);
    if (!start_write.has_value()) {
      unused(os::signal_process(child, 9));
      os::reap_process_quietly(child);
      os::close_fd(outcome_pipe->in);
      throw ErrorWithLocation{ec.source_location(),
                              "Could not release the program start gate"};
    }

    char      outcome      = 0;
    let const outcome_read = os::read_fd(outcome_pipe->in, &outcome, 1);

    os::close_fd(outcome_pipe->in);
    if (!outcome_read.has_value()) {
      unused(os::signal_process(child, 9));
      os::reap_process_quietly(child);
      throw ErrorWithLocation{ec.source_location(),
                              "Could not read the program start outcome"};
    }

    if (*outcome_read == 1 && outcome == 'f' && should_allow_script_fallback) {
      os::reap_process_quietly(child);
      was_fds_handed_to_fallback = true;

      return KOSH_INVALID_PROCESS;
    }

    ec.close_fds();

    return child;
  }

  let const child_args = make_os_args(ec.args());

  posix_spawn_file_actions_t file_actions;

  posix_spawn_file_actions_init(&file_actions);
  defer { posix_spawn_file_actions_destroy(&file_actions); };

  let const do_keep_across_exec = [](descriptor fd) {
    let const flags = fcntl(fd, F_GETFD);
    if (flags != -1 && (flags & FD_CLOEXEC) != 0) {
      fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC);
    }
  };

  if (ec.in_fd && *ec.in_fd == STDIN_FILENO) {
    do_keep_across_exec(STDIN_FILENO);
  } else if (ec.in_fd) {
    posix_spawn_file_actions_adddup2(&file_actions, *ec.in_fd, STDIN_FILENO);
    posix_spawn_file_actions_addclose(&file_actions, *ec.in_fd);
  }

  ec.apply_output_routing(
      [&]() {
        if (ec.out_fd && *ec.out_fd == STDOUT_FILENO) {
          do_keep_across_exec(STDOUT_FILENO);
        } else if (ec.out_fd) {
          posix_spawn_file_actions_adddup2(&file_actions, *ec.out_fd,
                                           STDOUT_FILENO);
          posix_spawn_file_actions_addclose(&file_actions, *ec.out_fd);
        }
      },
      [&]() {
        if (ec.err_fd && *ec.err_fd == STDERR_FILENO) {
          do_keep_across_exec(STDERR_FILENO);
        } else if (ec.err_fd) {
          posix_spawn_file_actions_adddup2(&file_actions, *ec.err_fd,
                                           STDERR_FILENO);
          posix_spawn_file_actions_addclose(&file_actions, *ec.err_fd);
        }
      },
      [&]() {
        posix_spawn_file_actions_adddup2(&file_actions, STDOUT_FILENO,
                                         STDERR_FILENO);
      },
      [&]() {
        posix_spawn_file_actions_adddup2(&file_actions, STDERR_FILENO,
                                         STDOUT_FILENO);
      });

  /* a dup2 action onto the same descriptor keeps close-on-exec on macOS,
     so a file already at its target number is kept by clearing the flag. */
  ec.apply_nonstandard_routing(
      [&](os::descriptor file_fd, i32 target_fd) {
        if (file_fd == target_fd) {
          do_keep_across_exec(target_fd);
          return;
        }

        posix_spawn_file_actions_adddup2(&file_actions, file_fd, target_fd);
        posix_spawn_file_actions_addclose(&file_actions, file_fd);
      },
      [&](i32 dup_from_fd, i32 target_fd) {
        posix_spawn_file_actions_adddup2(&file_actions, dup_from_fd, target_fd);
      },
      [&](i32 target_fd) {
        let const do_is_closed_by_slot = [&](const Maybe<os::descriptor> &slot,
                                             i32 standard_fd) {
          return slot.has_value() && *slot == target_fd && *slot != standard_fd;
        };

        if (do_is_closed_by_slot(ec.in_fd, STDIN_FILENO)) return;
        if (do_is_closed_by_slot(ec.out_fd, STDOUT_FILENO)) return;
        if (do_is_closed_by_slot(ec.err_fd, STDERR_FILENO)) return;

        if (fcntl(target_fd, F_GETFD) != -1)
          posix_spawn_file_actions_addclose(&file_actions, target_fd);
      });

  posix_spawnattr_t attr;

  posix_spawnattr_init(&attr);
  defer { posix_spawnattr_destroy(&attr); };

  sigset_t empty_mask;

  sigemptyset(&empty_mask);
  posix_spawnattr_setsigmask(&attr, &empty_mask);

  sigset_t default_signals;

  sigemptyset(&default_signals);
  let const is_interrupt_ignored =
      should_ignore_interrupts(options.process_group);

  if (!IS_INTERRUPT_SIGNAL_IGNORED && !is_interrupt_ignored) {
    sigaddset(&default_signals, SIGINT);
  }
  sigaddset(&default_signals, SIGCHLD);
  if (!IS_PIPE_SIGNAL_IGNORED_BY_TRAP && !WAS_PIPE_SIGNAL_IGNORED_AT_ENTRY) {
    sigaddset(&default_signals, SIGPIPE);
  }
  posix_spawnattr_setsigdefault(&attr, &default_signals);

  short spawn_flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;

  if (should_create_process_group) {
    ASSERT(options.process_group != process_group_mode::Join ||
           options.process_group_id > 0);
    posix_spawnattr_setpgroup(&attr,
                              options.process_group == process_group_mode::Join
                                  ? static_cast<pid_t>(options.process_group_id)
                                  : 0);
    spawn_flags |= POSIX_SPAWN_SETPGROUP;
  }

  posix_spawnattr_setflags(&attr, spawn_flags);

  pid_t       child_pid           = 0;
  char *const empty_environment[] = {nullptr};

  note_spawn_launch();

  /* the child inherits an ignored disposition, so the parent ignores both
     signals for the spawn and restores its own actions after it. */
  struct sigaction saved_interrupt_action = {};
  struct sigaction saved_quit_action      = {};

  if (is_interrupt_ignored) {
    struct sigaction ignored = {};

    ignored.sa_handler = SIG_IGN;
    sigemptyset(&ignored.sa_mask);
    sigaction(SIGINT, &ignored, &saved_interrupt_action);
    sigaction(SIGQUIT, &ignored, &saved_quit_action);
  }

  let const spawn_error =
      posix_spawn(&child_pid, ec.program_path().c_str(), &file_actions, &attr,
                  const_cast<char *const *>(child_args.begin()),
                  ec.should_use_empty_environment
                      ? const_cast<char *const *>(empty_environment)
                      : environ);

  if (is_interrupt_ignored) {
    sigaction(SIGINT, &saved_interrupt_action, nullptr);
    sigaction(SIGQUIT, &saved_quit_action, nullptr);
  }

  if (spawn_error == ENOEXEC && should_allow_script_fallback) {
    was_fds_handed_to_fallback = true;

    return KOSH_INVALID_PROCESS;
  }

  ec.close_fds();

  if (spawn_error != 0)
    return spawn_failure_child(ec.source_location(), ec.program_path(),
                               spawn_error, options.source,
                               options.process_group_id, options.process_group);

  /* at this point: spawn_error is 0, and child_pid is the spawned child. */
  note_spawned_child(child_pid);

  return child_pid;
}

fn
shell_has_controlling_terminal() wontthrow -> bool
{
  return IS_TERMINAL_OWNER && isatty(JOB_CONTROL_TERMINAL) == 1;
}

fn
open_job_control_terminal() wontthrow -> bool
{
  if (tcgetpgrp(STDIN_FILENO) != -1) return true;

  descriptor terminal = KOSH_INVALID_FD;

  if (isatty(STDERR_FILENO) == 1) {
    terminal = save_descriptor_out_of_reach(STDERR_FILENO).saved;
  } else if (let const opened = open_terminal_input(); opened.has_value()) {
    terminal = save_descriptor_out_of_reach(*opened).saved;
    close(*opened);
  }

  if (terminal == KOSH_INVALID_FD) return false;

  if (tcgetpgrp(terminal) == -1) {
    close(terminal);

    return false;
  }

  LOG(Info, "job control uses descriptor %d for the terminal", terminal);
  JOB_CONTROL_TERMINAL = terminal;

  return true;
}

static fn
is_terminal_foreground_group() wontthrow -> bool
{
  return tcgetpgrp(JOB_CONTROL_TERMINAL) == getpgrp();
}

fn
ProgramCapture::start(const ArrayList<String> &argv, u64 timeout_nanos)
    wontthrow
    -> Maybe<ProgramCapture>
{
  if (argv.is_empty()) return None;

  let const pipe = make_pipe();

  if (!pipe.has_value()) return None;

  let const read_end  = pipe->in;
  const int write_end = pipe->out;

  const int devnull_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);

  if (devnull_fd < 0) {
    close(read_end);
    close(write_end);

    return None;
  }

  posix_spawn_file_actions_t file_actions;

  posix_spawn_file_actions_init(&file_actions);
  posix_spawn_file_actions_adddup2(&file_actions, devnull_fd, STDIN_FILENO);
  posix_spawn_file_actions_adddup2(&file_actions, write_end, STDOUT_FILENO);
  posix_spawn_file_actions_adddup2(&file_actions, write_end, STDERR_FILENO);
  posix_spawn_file_actions_addclose(&file_actions, read_end);
  posix_spawn_file_actions_addclose(&file_actions, write_end);
  if (devnull_fd > STDERR_FILENO)
    posix_spawn_file_actions_addclose(&file_actions, devnull_fd);

  let const raw_args = make_os_args(argv);

  posix_spawnattr_t attr;

  posix_spawnattr_init(&attr);

  sigset_t default_signals;

  sigemptyset(&default_signals);
  sigaddset(&default_signals, SIGPIPE);
  posix_spawnattr_setsigdefault(&attr, &default_signals);

  sigset_t empty_mask;

  sigemptyset(&empty_mask);
  posix_spawnattr_setsigmask(&attr, &empty_mask);
  posix_spawnattr_setflags(&attr,
                           POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);

  pid_t child_pid = 0;

  note_spawn_launch();

  let const spawn_result =
      posix_spawn(&child_pid, raw_args[0], &file_actions, &attr,
                  const_cast<char *const *>(raw_args.begin()), environ);

  posix_spawnattr_destroy(&attr);
  posix_spawn_file_actions_destroy(&file_actions);
  close(write_end);
  close(devnull_fd);
  if (spawn_result != 0) {
    close(read_end);

    return None;
  }

  note_spawned_child(child_pid);

  /* at this point: child_pid is a spawned child, read_end is the open read end
     of the output pipe, and write_end and devnull_fd are closed. */

  let capture = ProgramCapture{};

  capture.m_child          = child_pid;
  capture.m_output         = read_end;
  capture.m_deadline_nanos = monotonic_nanos() + timeout_nanos;

  return capture;
}

fn
ProgramCapture::step() wontthrow -> State
{
  if (m_child == KOSH_INVALID_PROCESS) return State::Failed;

  for (u32 step_read_count = 0;
       m_output != KOSH_INVALID_FD && step_read_count < 16; step_read_count++)
  {
    struct pollfd watch;

    watch.fd      = m_output;
    watch.events  = POLLIN;
    watch.revents = 0;

    let const ready = poll(&watch, 1, 0);

    if (ready < 0 && errno == EINTR) {
      continue;
    }

    if (ready < 0) {
      abandon();

      return State::Failed;
    }

    if (ready == 0) break;

    char          buffer[4096];
    const ssize_t read_count = read(m_output, buffer, sizeof(buffer));

    if (read_count < 0 && errno == EINTR) {
      continue;
    }

    if (read_count < 0) {
      abandon();

      return State::Failed;
    }

    if (read_count == 0) {
      close(m_output);
      m_output = KOSH_INVALID_FD;
      break;
    }

    m_captured.append(StringView{buffer, static_cast<usize>(read_count)});
  }

  if (m_output == KOSH_INVALID_FD) {
    int       wait_status = 0;
    let const waited_pid  = retry_interrupted(
        [&] { return waitpid(m_child, &wait_status, WNOHANG); });

    if (waited_pid == m_child) {
      m_child = KOSH_INVALID_PROCESS;
      if (WIFEXITED(wait_status)) m_exit_status = WEXITSTATUS(wait_status);

      return State::Finished;
    }

    if (waited_pid < 0) {
      m_child = KOSH_INVALID_PROCESS;

      return State::Failed;
    }
  }

  if (monotonic_nanos() >= m_deadline_nanos) {
    abandon();

    return State::Failed;
  }

  /* at this point: m_child is a child that has not been reaped, and the
     deadline has not passed. */

  return State::Running;
}

fn
ProgramCapture::wait(u64 wait_nanos) const wontthrow -> void
{
  let const now_nanos = monotonic_nanos();
  let       limit_nanos =
      m_deadline_nanos > now_nanos ? m_deadline_nanos - now_nanos : u64{0};

  if (wait_nanos < limit_nanos) limit_nanos = wait_nanos;

  int wait_millis = static_cast<int>(limit_nanos / 1'000'000);

  if (wait_millis <= 0) wait_millis = 1;

  if (m_output == KOSH_INVALID_FD) {
    poll(nullptr, 0, 1);

    return;
  }

  struct pollfd watch;

  watch.fd      = m_output;
  watch.events  = POLLIN;
  watch.revents = 0;
  poll(&watch, 1, wait_millis);
}

fn
ProgramCapture::abandon() wontthrow -> void
{
  if (m_output != KOSH_INVALID_FD) {
    close(m_output);
    m_output = KOSH_INVALID_FD;
  }

  if (m_child == KOSH_INVALID_PROCESS) return;

  kill_and_reap(m_child);
  m_child = KOSH_INVALID_PROCESS;
}

fn
give_controlling_terminal_to(process p) wontthrow -> void
{
  if (!shell_has_controlling_terminal() || !is_terminal_foreground_group()) {
    return;
  }

  void (*const previous)(int) = signal(SIGTTOU, SIG_IGN);

  tcsetpgrp(JOB_CONTROL_TERMINAL, p);
  signal(SIGTTOU, previous);
}

fn
give_controlling_terminal_to_process_group(i64 process_group_id)
    wontthrow -> void
{
  if (!shell_has_controlling_terminal() || process_group_id <= 0 ||
      !is_terminal_foreground_group())
  {
    return;
  }

  void (*const previous)(int) = signal(SIGTTOU, SIG_IGN);

  tcsetpgrp(JOB_CONTROL_TERMINAL, static_cast<pid_t>(process_group_id));
  signal(SIGTTOU, previous);
}

fn
reclaim_controlling_terminal() wontthrow -> void
{
  if (!shell_has_controlling_terminal()) return;

  void (*const previous)(int) = signal(SIGTTOU, SIG_IGN);

  tcsetpgrp(JOB_CONTROL_TERMINAL, getpgrp());
  signal(SIGTTOU, previous);
}

static fn
fork_compound_stage(
    Maybe<descriptor>  in_fd,
    Maybe<descriptor>  out_fd,
    Maybe<descriptor>  err_fd,
    SourceLocation     location               = {},
    StringView         source                 = {},
    i64                process_group_id       = 0,
    process_group_mode process_group          = process_group_mode::Inherit,
    bool               should_defer_interrupt = true) throws -> process
{
  LOG(Debug, "forking a compound pipeline stage");

  note_fork_launch();

  const pid_t child_pid = check_syscall(fork_tracked());

  if (child_pid == 0) {
    try {
      if (process_group != process_group_mode::Inherit) {
        ASSERT(process_group != process_group_mode::Join ||
               process_group_id > 0);

        let const target_group = process_group == process_group_mode::Join
                                     ? static_cast<pid_t>(process_group_id)
                                     : 0;

        /* Darwin can report EPERM if the parent concurrently sets the same
           group. Continue only if the child is already in that group. */
        let const result = setpgid(0, target_group);

        if (result == -1 &&
            (errno != EPERM ||
             getpgrp() != (target_group == 0 ? getpid() : target_group)))
        {
          check_syscall(result);
        }
      }

      /* a process group answers to its parent, so a command inside a forked
         stage stays in the group and never takes the terminal for itself. */
      if (process_group != process_group_mode::Inherit) {
        IS_TERMINAL_OWNER   = false;
        IS_INSIDE_JOB_GROUP = true;
      }

      if (should_ignore_interrupts(process_group)) {
        signal(SIGINT, SIG_IGN);
        signal(SIGQUIT, SIG_IGN);
        IS_INTERRUPT_SIGNAL_IGNORED = true;
      }

      let const do_lift_above_standard = [](Maybe<descriptor> &fd,
                                            descriptor         target) {
        if (!fd || *fd > STDERR_FILENO || *fd == target) {
          return;
        }

        let const lifted = fcntl(*fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        check_syscall(lifted);
        check_syscall(close(*fd));
        fd = lifted;
      };

      do_lift_above_standard(in_fd, STDIN_FILENO);
      do_lift_above_standard(out_fd, STDOUT_FILENO);
      do_lift_above_standard(err_fd, STDERR_FILENO);

      let const do_install = [](Maybe<descriptor> fd, descriptor target) {
        if (!fd) return;

        check_syscall(install_descriptor(*fd, target));
        if (*fd != target) check_syscall(close(*fd));
      };

      do_install(in_fd, STDIN_FILENO);
      do_install(out_fd, STDOUT_FILENO);
      do_install(err_fd, STDERR_FILENO);

      reset_signal_handlers();
      IS_DIRECT_BUILTIN_STAGE = !should_defer_interrupt &&
                                IS_INSIDE_JOB_GROUP &&
                                !IS_INTERRUPT_SIGNAL_IGNORED;
      /* Evaluators reap their foreground children before reporting SIGINT. */
      if (should_defer_interrupt && IS_INSIDE_JOB_GROUP &&
          !IS_INTERRUPT_SIGNAL_IGNORED)
      {
        install_signal_disposition(SIGINT, handle_interrupt);
      }

#if defined KOSH_HAS_ADDRESS_SANITIZER
      __lsan_disable();
#endif
    } catch (const koshka::Error &e) {
      koshka::show_message(
          ErrorWithLocation{steal(location), e.message()}.to_string(source));
      koshka::flush();
      exit_process_immediately(1);
    } catch (...) {
      LOG(Debug,
          "swallowed an unknown error while preparing the forked stage child");
      exit_process_immediately(1);
    }
  }

  if (process_group != process_group_mode::Inherit) {
    let const target_group = process_group == process_group_mode::Join
                                 ? static_cast<pid_t>(process_group_id)
                                 : child_pid;

    (void) setpgid(child_pid, target_group);
  }

  return child_pid;
}

static fn
fork_job_process(bool should_create_process_group) throws -> process
{
  LOG(Debug, "forking a job process, own process group %d",
      should_create_process_group ? 1 : 0);

  note_fork_launch();

  const pid_t child_pid = check_syscall(fork_tracked());

  if (child_pid == 0) {
    try {
      reset_signal_handlers();
      if (should_create_process_group) (void) setpgid(0, 0);

#if defined KOSH_HAS_ADDRESS_SANITIZER
      __lsan_disable();
#endif
    } catch (...) {
      exit_process_immediately(1);
    }

    return 0;
  }

  if (should_create_process_group) (void) setpgid(child_pid, child_pid);

  return child_pid;
}

fn
try_fork_compound_stage(const fork_compound_stage_options &options)
    throws -> Maybe<process>
{
  return fork_compound_stage(options.in_fd, options.out_fd, options.err_fd,
                             options.location, options.diagnostic_source,
                             options.process_group_id, options.process_group,
                             options.should_defer_interrupt);
}

fn
try_fork_job_process() throws -> Maybe<process>
{
  return fork_job_process(true);
}

fn
can_fork_evaluator() wontthrow -> bool
{
  return true;
}

static constexpr i32 PROCESS_SUBSTITUTION_FD_FLOOR = 63;

fn
launch_process_substitution(
    const process_substitution_options &options) throws
    -> process_substitution_launch
{
  let const is_command_pipe_writer =
      options.direction == process_substitution_direction::CommandWrites;

  let const pipe = make_pipe();

  if (!pipe.has_value())
    throw Error{"Could not open a pipe for the process substitution: " +
                last_system_error_message()};

  bool was_pipe_handed_off = false;

  defer {
    if (!was_pipe_handed_off) {
      close_fd(pipe->in);
      close_fd(pipe->out);
    }
  };

  const process child = is_command_pipe_writer
                            ? fork_compound_stage(None, pipe->out, None)
                            : fork_compound_stage(pipe->in, None, None);

  was_pipe_handed_off = true;

  if (child == 0) {
    return process_substitution_launch{
        .child_close_fd = is_command_pipe_writer ? Maybe<descriptor>{pipe->in}
                                                 : Maybe<descriptor>{pipe->out},
        .child          = child,
        .should_evaluate_child = true,
    };
  }

  /* at this point: child is the pid of a forked stage, and both pipe ends
     are still open in this process. */
  descriptor retained_fd = is_command_pipe_writer ? pipe->in : pipe->out;

  close_fd(is_command_pipe_writer ? pipe->out : pipe->in);
  if (let const moved_fd = move_descriptor_to_free_shell_fd(
          retained_fd, PROCESS_SUBSTITUTION_FD_FLOOR);
      moved_fd != -1)
  {
    retained_fd = moved_fd;
  }

  make_fd_inheritable(retained_fd);

  let path = String{heap_allocator(), "/dev/fd/"};

  path += String::from(static_cast<i64>(retained_fd), heap_allocator());

  return process_substitution_launch{
      .path        = steal(path),
      .retained_fd = retained_fd,
      .child       = child,
  };
}

fn
finish_process_substitution(opaque *cleanup) wontthrow -> void
{
  unused(cleanup);
}

fn
release_finished_process_substitution(opaque *cleanup) wontthrow -> bool
{
  unused(cleanup);

  return true;
}

fn
launch_compound_stage(const compound_stage_options &options) throws
    -> compound_stage_launch
{
  const process child = fork_compound_stage(
      steal(options.in_fd), steal(options.out_fd), steal(options.err_fd),
      steal(options.location), options.diagnostic_source,
      options.process_group_id, options.process_group);

  return compound_stage_launch{
      .child                 = child,
      .should_evaluate_child = child == 0,
  };
}

fn
take_subshell_bootstrap() wontthrow -> SubshellBootstrap
{
  return SubshellBootstrap{};
}

wontreturn fn
exit_process_immediately(i32 status) wontthrow -> void
{
  _exit(status);
}

fn
replace_process(ExecContext &&ec) throws -> void
{
  ASSERT(ec.args().count() > 0, "a program needs at least argv[0]");

  LOG(Debug, "replacing the shell process with '%s'",
      ec.program_path().c_str());

  let const child_args = make_os_args(ec.args());

  let const do_install_for_exec = [](descriptor fd, descriptor target) {
    check_syscall(install_descriptor(fd, target));
    if (fd != target) check_syscall(close(fd));
  };

  if (ec.in_fd) do_install_for_exec(*ec.in_fd, STDIN_FILENO);
  ec.apply_output_routing(
      [&]() {
        if (ec.out_fd) do_install_for_exec(*ec.out_fd, STDOUT_FILENO);
      },
      [&]() {
        if (ec.err_fd) do_install_for_exec(*ec.err_fd, STDERR_FILENO);
      },
      [&]() { check_syscall(dup2(STDOUT_FILENO, STDERR_FILENO)); },
      [&]() { check_syscall(dup2(STDERR_FILENO, STDOUT_FILENO)); });

  ec.apply_nonstandard_routing(
      [&](os::descriptor file_fd, i32 target_fd) {
        check_syscall(install_descriptor(file_fd, target_fd));
        if (file_fd != target_fd) check_syscall(close(file_fd));
      },
      [&](i32 dup_from_fd, i32 target_fd) {
        check_syscall(dup2(dup_from_fd, target_fd));
      },
      [&](i32 target_fd) { close(target_fd); });

  sigset_t         saved_signal_mask;
  struct sigaction saved_sigchild_action     = {};
  struct sigaction saved_sigint_action       = {};
  struct sigaction saved_sigpipe_action      = {};
  struct sigaction saved_sigterm_action      = {};
  let const        saved_interrupt_requested = INTERRUPT_REQUESTED;
  let const        saved_termination_signal  = TERMINATION_SIGNAL;
  let const        saved_orphan_reap_pending = ORPHAN_REAP_PENDING;

  check_syscall(sigprocmask(SIG_SETMASK, nullptr, &saved_signal_mask));
  check_syscall(sigaction(SIGCHLD, nullptr, &saved_sigchild_action));
  check_syscall(sigaction(SIGINT, nullptr, &saved_sigint_action));
  check_syscall(sigaction(SIGPIPE, nullptr, &saved_sigpipe_action));
  check_syscall(sigaction(SIGTERM, nullptr, &saved_sigterm_action));
  defer {
    sigaction(SIGCHLD, &saved_sigchild_action, nullptr);
    sigaction(SIGINT, &saved_sigint_action, nullptr);
    sigaction(SIGPIPE, &saved_sigpipe_action, nullptr);
    sigaction(SIGTERM, &saved_sigterm_action, nullptr);
    INTERRUPT_REQUESTED = saved_interrupt_requested;
    TERMINATION_SIGNAL  = saved_termination_signal;
    ORPHAN_REAP_PENDING = saved_orphan_reap_pending;
    sigprocmask(SIG_SETMASK, &saved_signal_mask, nullptr);
  };

  reset_signal_handlers();

  char *const empty_environment[] = {nullptr};

  note_exec_launch();
  execve(ec.program_path().c_str(),
         const_cast<char *const *>(child_args.begin()),
         ec.should_use_empty_environment
             ? const_cast<char *const *>(empty_environment)
             : environ);

  let const exec_error = errno;

  if (exec_error == ENOEXEC) return;

  throw_exec_failure_error(ec.source_location(), ec.program_path(), exec_error);
}

fn
redirect_self(const ExecContext &ec) throws -> void
{
  if (ec.in_fd) check_syscall(dup2(*ec.in_fd, STDIN_FILENO));
  if (ec.out_fd) check_syscall(dup2(*ec.out_fd, STDOUT_FILENO));
  if (ec.err_fd) check_syscall(dup2(*ec.err_fd, STDERR_FILENO));
}

fn
make_pipe() wontthrow -> Maybe<pipe_ends>
{
  LOG(Debug, "opening a close-on-exec pipe");

  descriptor p[2] = {KOSH_INVALID_FD, KOSH_INVALID_FD};

  if (create_private_pipe(p) != 0) return koshka::None;

  /* ends at or below STDERR_FILENO move above it. a later dup2() onto
     stdin, stdout, or stderr would otherwise overwrite a pipe end. */
  for (descriptor &end : p) {
    if (end > STDERR_FILENO) continue;

    let const lifted = fcntl(end, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);

    if (lifted == -1) {
      close(p[0]);
      close(p[1]);

      return koshka::None;
    }

    close(end);
    end = lifted;
  }

  /* at this point: p[0] and p[1] are open descriptors above STDERR_FILENO. */
  return pipe_ends{p[0], p[1]};
}

/* each thread handle owns one assignment to a detached worker. the
   callback borrows context until join_thread() returns the worker to the
   idle pool. successful workers remain allocated for the process
   lifetime, and a forked child discards the inherited idle list. */
struct pooled_worker
{
  pthread_t       thread_id{};
  pthread_mutex_t mutex   = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t  changed = PTHREAD_COND_INITIALIZER;
  void (*entry)(opaque *){nullptr};
  opaque        *context{nullptr};
  bool           has_job{false};
  bool           is_done{false};
  pooled_worker *next_idle{nullptr};
};

static pthread_mutex_t IDLE_WORKERS_MUTEX = PTHREAD_MUTEX_INITIALIZER;
static pooled_worker  *IDLE_WORKERS       = nullptr;

static fn
forget_idle_workers_in_child() wontthrow -> void
{
  IDLE_WORKERS = nullptr;
  pthread_mutex_init(&IDLE_WORKERS_MUTEX, nullptr);
}

static fn
pooled_worker_main(opaque *raw_worker) wontthrow -> opaque *
{
  let const worker = static_cast<pooled_worker *>(raw_worker);

  sigset_t blocked_signals;

  /* worker threads block every signal except the synchronous fault signals,
     so process-directed signals go to threads that do not block them. a fault
     still reaches the thread that raised it. */
  sigfillset(&blocked_signals);
  sigdelset(&blocked_signals, SIGSEGV);
  sigdelset(&blocked_signals, SIGBUS);
  sigdelset(&blocked_signals, SIGFPE);
  sigdelset(&blocked_signals, SIGILL);
  pthread_sigmask(SIG_BLOCK, &blocked_signals, nullptr);

  pthread_mutex_lock(&worker->mutex);

  loop {
    while (!worker->has_job)
      pthread_cond_wait(&worker->changed, &worker->mutex);

    let const entry   = worker->entry;
    let const context = worker->context;

    pthread_mutex_unlock(&worker->mutex);
    entry(context);
    pthread_mutex_lock(&worker->mutex);

    worker->has_job = false;
    worker->is_done = true;
    pthread_cond_broadcast(&worker->changed);
  }

  return nullptr;
}

static fn
take_idle_worker() wontthrow -> pooled_worker *
{
  pthread_mutex_lock(&IDLE_WORKERS_MUTEX);

  let const worker = IDLE_WORKERS;

  if (worker != nullptr) IDLE_WORKERS = worker->next_idle;
  pthread_mutex_unlock(&IDLE_WORKERS_MUTEX);

  return worker;
}

static fn
create_worker() wontthrow -> pooled_worker *
{
  static bool did_register_fork_handler = false;

  if (!did_register_fork_handler) {
    pthread_atfork(nullptr, nullptr, forget_idle_workers_in_child);
    did_register_fork_handler = true;
  }

  let const storage =
      os::allocate_aligned(sizeof(pooled_worker), alignof(pooled_worker));

  if (storage == nullptr) return nullptr;

  let const worker = new (storage) pooled_worker{};

  if (pthread_create(&worker->thread_id, nullptr, pooled_worker_main, worker) !=
      0)
  {
    os::free_aligned(worker);

    return nullptr;
  }

  pthread_detach(worker->thread_id);

  return worker;
}

fn
start_thread(void (*entry)(opaque *), opaque *context)
    wontthrow -> Maybe<thread>
{
  let worker = take_idle_worker();

  if (worker == nullptr) worker = create_worker();
  if (worker == nullptr) return koshka::None;

  pthread_mutex_lock(&worker->mutex);
  worker->entry   = entry;
  worker->context = context;
  worker->is_done = false;
  worker->has_job = true;
  pthread_cond_broadcast(&worker->changed);
  pthread_mutex_unlock(&worker->mutex);

  return thread{worker};
}

fn
join_thread(thread t) wontthrow -> void
{
  let const worker = static_cast<pooled_worker *>(t.handle);

  pthread_mutex_lock(&worker->mutex);

  while (!worker->is_done)
    pthread_cond_wait(&worker->changed, &worker->mutex);

  worker->is_done = false;
  pthread_mutex_unlock(&worker->mutex);

  pthread_mutex_lock(&IDLE_WORKERS_MUTEX);
  worker->next_idle = IDLE_WORKERS;
  IDLE_WORKERS      = worker;
  pthread_mutex_unlock(&IDLE_WORKERS_MUTEX);
}

static fn
suspend_until_child_state_change(bool should_stop_for_trapped_signal) wontthrow
    -> void;

static fn
decode_monitored_process_status(
    process              changed_pid,
    i32                  status,
    const struct rusage &usage,
    bool                *was_stopped,
    process_termination *termination_out) throws -> i32
{
  if (WIFEXITED(status) || WIFSIGNALED(status)) {
    note_reaped_child_usage(usage);
  }
  if (!WIFCONTINUED(status)) note_child_reaped();

  if (was_stopped != nullptr && WIFSTOPPED(status)) {
    *was_stopped = true;

    return 128 + WSTOPSIG(status);
  }

  if (WIFSIGNALED(status)) {
    const i32 sig = WTERMSIG(status);
    if (termination_out != nullptr) {
      termination_out->signal_number = sig;
      termination_out->did_dump_core = WCOREDUMP(status);
    }
    const char  *sig_str  = strsignal(sig);
    const String sig_desc = (sig_str != nullptr)
                                ? String{heap_allocator(), sig_str}
                                : String{heap_allocator(), "Unknown"};

    sigset_t blocked_signals;
    sigset_t previous_mask;

    sigemptyset(&blocked_signals);
    sigaddset(&blocked_signals, SIGTTOU);
    let const did_block_output_stop =
        sigprocmask(SIG_BLOCK, &blocked_signals, &previous_mask) == 0;

    defer {
      if (did_block_output_stop)
        unused(sigprocmask(SIG_SETMASK, &previous_mask, nullptr));
    };

    /* the newline after ^C goes to a terminal, never into a pipe or a
       command substitution. */
    if (sig == SIGINT) {
      if (is_fd_a_tty(KOSH_STDERR)) {
        koshka::print_error("\n");
      } else if (is_fd_a_tty(KOSH_STDOUT)) {
        koshka::print("\n");
      }
    } else if (sig != SIGPIPE) {
      koshka::print_error(
          "[Process " + String::from(changed_pid, heap_allocator()) + ": " +
          sig_desc + ", signal " + String::from(sig, heap_allocator()) + "]\n");
    }

    return 128 + sig;
  } else if (!WIFEXITED(status)) {
    throw koshka::Error{"The process did not exit, was not signalled, and did "
                        "not stop: " +
                        last_system_error_message()};
  } else {
    return WEXITSTATUS(status);
  }
}

fn
wait_and_monitor_process(process              pid,
                         bool                *was_stopped,
                         process_termination *termination_out) throws
    -> i32
{
  GUARANTEE(pid > 0);

  if (termination_out != nullptr) *termination_out = {};

  LOG(Debug, "waiting on process %lld", static_cast<long long>(pid));

  i32           status{};
  struct rusage usage{};
  let const     wait_flags = was_stopped != nullptr ? WUNTRACED : 0;
  let const     do_wait    = [&] throws -> pid_t {
    if (getpid() != 1 && EXIT_TRAP_PROCESS_ID != getpid()) {
      return retry_interrupted(
          [&] { return wait4(pid, &status, wait_flags, &usage); });
    }

    loop {
      let const waited = retry_interrupted(
          [&] { return wait4(pid, &status, wait_flags | WNOHANG, &usage); });

      if (waited != 0 || is_termination_signal_held()) return waited;

      suspend_until_child_state_change(false);
    }
  };
  let const changed_pid = do_wait();

  check_syscall(changed_pid);

  if (changed_pid == 0) {
    LOG(Info, "signal %d ends the wait and leaves process %lld running",
        static_cast<int>(TERMINATION_SIGNAL), static_cast<long long>(pid));

    return 128 + TERMINATION_SIGNAL;
  }

  return decode_monitored_process_status(changed_pid, status, usage,
                                         was_stopped, termination_out);
}

fn
wait_and_monitor_pipeline_child(const ArrayList<process> &children,
                                usize                    &changed_position,
                                bool                     &was_stopped,
                                process_termination      &termination) throws
    -> i32
{
  loop {
    for (usize position = 0; position < children.count(); position++) {
      let const child = children[position];
      if (child == KOSH_INVALID_PROCESS) continue;

      i32           status{};
      struct rusage usage{};
      let const     changed_pid = retry_interrupted(
          [&] { return wait4(child, &status, WUNTRACED | WNOHANG, &usage); });

      check_syscall(changed_pid);
      if (changed_pid == 0) continue;

      changed_position = position;

      return decode_monitored_process_status(changed_pid, status, usage,
                                             &was_stopped, &termination);
    }

    if (is_termination_signal_held()) {
      changed_position = children.count();

      return 128 + TERMINATION_SIGNAL;
    }

    suspend_until_child_state_change(false);
  }
}

static fn
suspend_until_child_state_change(bool should_stop_for_trapped_signal) wontthrow
    -> void
{
  sigset_t blocked_signals;

  /* a trapped signal may arrive between the flag check and sigsuspend().
     the caller's mask takes effect atomically when suspension begins. */
  if (should_stop_for_trapped_signal)
    blocked_signals = SIGNALS_WITH_TRAP_ACTION;
  else
    sigemptyset(&blocked_signals);

  sigaddset(&blocked_signals, SIGCHLD);

  for (let const signal_number : EXIT_TRAP_SIGNALS) {
    sigaddset(&blocked_signals, signal_number);
  }

  sigset_t previous_mask;

  if (sigprocmask(SIG_BLOCK, &blocked_signals, &previous_mask) != 0) return;

  /* these signals stay blocked while the flags are checked. sigsuspend()
     unblocks them atomically, so a child that exits or a held signal that
     arrives after the check is pending and the suspend returns at once. */
  while (CHILD_STATE_CHANGED == 0 && !is_termination_signal_held() &&
         (!should_stop_for_trapped_signal ||
          peek_pending_signal_besides_child() == 0))
  {
    let wait_mask = previous_mask;

    sigdelset(&wait_mask, SIGCHLD);
    sigsuspend(&wait_mask);
  }

  CHILD_STATE_CHANGED = 0;
  (void) sigprocmask(SIG_SETMASK, &previous_mask, nullptr);
  reap_unowned_children();
}

fn
wait_for_child_state_change() wontthrow -> void
{
  suspend_until_child_state_change(true);
}

fn
reap_process_quietly(process pid) throws -> i32
{
  GUARANTEE(pid > 0);

  LOG(Debug, "quietly reaping process %lld", static_cast<long long>(pid));

  i32           status{};
  struct rusage usage{};

  loop {
    const pid_t w =
        retry_interrupted([&] { return wait4(pid, &status, 0, &usage); });

    if (w == -1 && errno == ECHILD) {
      return 0;
    }

    if (check_syscall(w) == pid) break;
  }

  note_reaped_child_usage(usage);
  note_child_reaped();

  if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
  if (WIFEXITED(status)) return WEXITSTATUS(status);

  return 1;
}

fn
reap_unowned_children() wontthrow -> void
{
  if (ORPHAN_REAP_PENDING == 0) return;

  ORPHAN_REAP_PENDING = 0;

  let &spawned_children = get_spawned_children();

  for (usize index = spawned_children.count(); index > 0; index--) {
    siginfo_t info{};

    if (::waitid(P_PID, static_cast<id_t>(spawned_children[index - 1]), &info,
                 WEXITED | WSTOPPED | WCONTINUED | WNOHANG | WNOWAIT) != 0 &&
        errno == ECHILD)
    {
      spawned_children.remove(index - 1);
    }
  }

  let child_ids = ArrayList<pid_t>{heap_allocator()};

  try {
    if (list_child_process_ids(child_ids)) {
      for (let const child_id : child_ids) {
        if (spawned_children.find(child_id).has_value()) continue;
        if (::waitpid(child_id, nullptr, WNOHANG) == child_id) {
          LOG(Info, "pid 1 reaped the orphan pid %d",
              static_cast<int>(child_id));
        }
      }

      return;
    }
  } catch (...) {
    LOG(Info, "listing the children of pid 1 failed, so it scans for zombies");
  }

  loop {
    siginfo_t info{};

    if (::waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT) != 0) break;
    if (info.si_pid == 0) break;

    /* WNOWAIT leaves the status for the owner. another P_ALL probe could
       return the same child until its owner consumes that status. */
    if (spawned_children.find(info.si_pid).has_value()) {
      ORPHAN_REAP_PENDING = 1;
      break;
    }

    if (::waitpid(info.si_pid, nullptr, WNOHANG) != info.si_pid) break;

    LOG(Info, "pid 1 reaped the orphan pid %d", static_cast<int>(info.si_pid));
  }
}

fn
poll_process(process              p,
             i32                 &status_out,
             process_termination *termination_out) wontthrow -> process_state
{
  i32           status = 0;
  struct rusage usage{};
  let const     result = retry_interrupted([&] {
    return wait4(p, &status, WNOHANG | WUNTRACED | WCONTINUED, &usage);
  });

  if (result == 0) return process_state::Unchanged;
  if (result == -1) {
    LOG(Info, "polling pid %lld failed, so its status is lost: %s",
        static_cast<long long>(p), strerror(errno));
    status_out = 127;

    return process_state::Lost;
  }

  if (WIFSTOPPED(status)) {
    note_child_reaped();
    status_out = 128 + WSTOPSIG(status);

    return process_state::Stopped;
  }

  if (WIFCONTINUED(status)) return process_state::Running;

  /* at this point: p has terminated, and wait4() has reaped it. */
  note_reaped_child_usage(usage);
  note_child_reaped();

  if (WIFSIGNALED(status)) {
    status_out = 128 + WTERMSIG(status);
    if (termination_out != nullptr) {
      termination_out->signal_number = WTERMSIG(status);
      termination_out->did_dump_core = WCOREDUMP(status);
    }

    return process_state::Exited;
  }

  status_out = WEXITSTATUS(status);

  return process_state::Exited;
}

fn
signal_process(process p, i32 signal_number) wontthrow -> bool
{
  return kill(p, signal_number) == 0;
}

fn
is_parent_outside_session() wontthrow -> bool
{
  let const parent = getppid();

  return parent == 1 || getsid(parent) != getsid(0);
}

#if K_PLATFORM_IS K_LINUX
static fn
read_process_stat_after_command(i64 process_id,
                                char (&buffer)[512],
                                StringView &text,
                                usize      &position) wontthrow -> bool
{
  char stat_path[64];

  if (!format_proc_pid_path(stat_path, process_id, "/stat")) return false;

  let const stat_length = read_small_file(stat_path, buffer, sizeof(buffer));

  text = StringView{buffer, stat_length};

  /* the command field is wrapped in parentheses and may contain spaces and ')'
     characters, so the last ')' ends it. */
  let const command_end = text.find_last_character(')');

  if (!command_end.has_value()) return false;

  position = *command_end + 1;

  return true;
}

static fn
is_zombie_process(pid_t process_id) wontthrow -> bool
{
  char       stat_buffer[512];
  StringView stat_text;
  usize      position = 0;

  if (!read_process_stat_after_command(process_id, stat_buffer, stat_text,
                                       position))
  {
    return false;
  }

  let const state = stat_text.next_ascii_whitespace_word(position);

  return !state.is_empty() && state[0] == 'Z';
}
#endif

fn
process_is_running(process p) wontthrow -> bool
{
  if (kill(p, 0) != 0 && errno != EPERM) {
    return false;
  }

#if K_PLATFORM_IS K_LINUX
  if (p > 0 && is_zombie_process(p)) {
    return false;
  }
#endif

  return true;
}

#if K_PLATFORM_IS K_LINUX
static pid_t LAST_RUNNING_GROUP_ID  = 0;
static i64   LAST_RUNNING_MEMBER_ID = 0;

static fn
is_running_group_member(i64 process_id, pid_t group_id) wontthrow -> bool
{
  char       stat_buffer[512];
  StringView stat_text;
  usize      position = 0;

  if (!read_process_stat_after_command(process_id, stat_buffer, stat_text,
                                       position))
  {
    return false;
  }

  let const state = stat_text.next_ascii_whitespace_word(position);

  unused(stat_text.next_ascii_whitespace_word(position));

  let const member_group_id =
      stat_text.next_ascii_whitespace_word(position).to<i64>();

  if (state.is_empty() || member_group_id.is_error() ||
      member_group_id.value() != group_id)
  {
    return false;
  }

  /* at this point: state is not empty, member_group_id equals group_id, and
     position is past the process group field. */

  /* a zombie stays in /proc while other threads of its thread group run.
     field 20 of /proc/<pid>/stat (num_threads) counts the group's threads. */
  if (state[0] != 'Z') return true;

  for (usize field_number = 6; field_number < 20; field_number++)
    unused(stat_text.next_ascii_whitespace_word(position));

  let const thread_count =
      stat_text.next_ascii_whitespace_word(position).to<i64>();

  return !thread_count.is_error() && thread_count.value() > 1;
}

static fn
process_group_has_running_member(pid_t group_id) wontthrow -> bool
{
  if (LAST_RUNNING_GROUP_ID == group_id &&
      is_running_group_member(LAST_RUNNING_MEMBER_ID, group_id))
  {
    return true;
  }

  DIR *proc_directory = ::opendir("/proc");

  if (proc_directory == nullptr) return true;
  defer { ::closedir(proc_directory); };

  for (struct dirent *entry = ::readdir(proc_directory); entry != nullptr;
       entry                = ::readdir(proc_directory))
  {
    let const name = StringView{entry->d_name};

    if (name.is_empty() || !name.is_all_decimal_digits()) {
      continue;
    }

    let const process_id = name.to<i64>();

    if (process_id.is_error()) continue;

    if (is_running_group_member(process_id.value(), group_id)) {
      LOG(Debug, "process group %d keeps running member %.*s",
          static_cast<int>(group_id), static_cast<int>(name.length), name.data);
      LAST_RUNNING_GROUP_ID  = group_id;
      LAST_RUNNING_MEMBER_ID = process_id.value();

      return true;
    }
  }

  LOG(Debug, "process group %d holds only exited members",
      static_cast<int>(group_id));

  return false;
}
#endif

fn
process_group_has_members(process group) wontthrow -> bool
{
  if (kill(group, 0) != 0) return errno == EPERM;

#if K_PLATFORM_IS K_LINUX

  return process_group_has_running_member(static_cast<pid_t>(-group));
#else

  return true;
#endif
}

fn
is_process_signal_supported(i32 signal_number) wontthrow -> bool
{
  return signal_number >= 0 && signal_number < NSIG;
}

fn
process_from_pid(i64 pid) wontthrow -> process
{
  if (pid > INT32_MAX || pid < INT32_MIN) {
    return static_cast<process>(INT32_MAX);
  }

  return static_cast<process>(pid);
}

static const utils::signal_pair SIGNAL_PAIRS[] = {
    {SIGHUP,    "HUP"   },
    {SIGINT,    "INT"   },
    {SIGQUIT,   "QUIT"  },
    {SIGILL,    "ILL"   },
    {SIGTRAP,   "TRAP"  },
    {SIGABRT,   "ABRT"  },
#ifdef SIGEMT
    {SIGEMT,    "EMT"   },
#endif
    {SIGFPE,    "FPE"   },
    {SIGKILL,   "KILL"  },
    {SIGBUS,    "BUS"   },
    {SIGSEGV,   "SEGV"  },
    {SIGSYS,    "SYS"   },
    {SIGPIPE,   "PIPE"  },
    {SIGALRM,   "ALRM"  },
    {SIGTERM,   "TERM"  },
    {SIGURG,    "URG"   },
    {SIGSTOP,   "STOP"  },
    {SIGTSTP,   "TSTP"  },
    {SIGCONT,   "CONT"  },
    {SIGCHLD,   "CHLD"  },
    {SIGTTIN,   "TTIN"  },
    {SIGTTOU,   "TTOU"  },
#ifdef SIGIO
    {SIGIO,     "IO"    },
#endif
    {SIGXCPU,   "XCPU"  },
    {SIGXFSZ,   "XFSZ"  },
    {SIGVTALRM, "VTALRM"},
    {SIGPROF,   "PROF"  },
    {SIGWINCH,  "WINCH" },
#ifdef SIGINFO
    {SIGINFO,   "INFO"  },
#endif
    {SIGUSR1,   "USR1"  },
    {SIGUSR2,   "USR2"  },
#ifdef SIGSTKFLT
    {SIGSTKFLT, "STKFLT"},
#endif
#ifdef SIGPWR
    {SIGPWR,    "PWR"   },
#endif
};

static fn
build_signal_pairs(ArrayList<String> &names) throws
    -> ArrayList<utils::signal_pair>
{
  let pairs = ArrayList<utils::signal_pair>{heap_allocator()};

#if defined SIGRTMIN && defined SIGRTMAX
  let const lowest          = static_cast<i32>(SIGRTMIN);
  let const highest         = static_cast<i32>(SIGRTMAX);
  let const generated_count = static_cast<usize>(highest - lowest + 1);
#else
  let const generated_count = usize{0};
#endif

  pairs.reserve(countof(SIGNAL_PAIRS) + generated_count);
  names.reserve(generated_count);

  for (usize i = 0; i < countof(SIGNAL_PAIRS); i++)
    pairs.push(SIGNAL_PAIRS[i]);

#if defined SIGRTMIN && defined SIGRTMAX

  for (i32 number = lowest; number <= highest; number++) {
    let const from_lowest    = number - lowest;
    let const from_highest   = highest - number;
    let const is_near_lowest = from_lowest <= from_highest;
    let const offset         = is_near_lowest ? from_lowest : from_highest;

    let name = String{heap_allocator(), is_near_lowest ? StringView{"RTMIN"}
                                                       : StringView{"RTMAX"}};

    if (offset > 0) {
      name.push(is_near_lowest ? '+' : '-');
      name.append(String::from(offset, heap_allocator()).view());
    }

    names.push(steal(name));
    pairs.push(utils::signal_pair{number, names.back().view()});
  }
#endif

  return pairs;
}

static fn
signal_pairs() throws -> const ArrayList<utils::signal_pair> &
{
  static ArrayList<String> names = ArrayList<String>{heap_allocator()};
  static ArrayList<utils::signal_pair> pairs = build_signal_pairs(names);

  return pairs;
}

fn
signal_number_from_name(StringView name) throws -> Maybe<i32>
{
  let const &pairs = signal_pairs();

  return utils::find_signal_number(pairs.begin(), pairs.count(), name);
}

fn
signal_name_from_number(i32 number) throws -> Maybe<String>
{
  let const &pairs = signal_pairs();

  return utils::find_signal_name(pairs.begin(), pairs.count(), number);
}

fn
signal_description_from_number(i32 number) throws -> String
{
  let const description = strsignal(number);

  if (description == nullptr) {
    return "Unknown signal " + String::from(number, heap_allocator());
  }

  return String{heap_allocator(), description};
}

fn
signal_names() throws -> const ArrayList<StringView> &
{
  let const                   &pairs = signal_pairs();
  static ArrayList<StringView> names =
      utils::collect_signal_names(pairs.begin(), pairs.count());

  return names;
}

hot fn
make_os_args(const ArrayList<String> &args) throws -> os_args
{
  ASSERT(args.count() > 0, "argv must carry at least the program name");

  os_args result{heap_allocator()};

  result.reserve(args.count() + 1);

  for (let const &arg : args)
    result.push(arg.c_str());

  result.push(nullptr);

  return result;
}

fn
monotonic_nanos() wontthrow -> u64
{
  struct timespec now{};

  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;

  return static_cast<u64>(now.tv_sec) * 1000000000ULL +
         static_cast<u64>(now.tv_nsec);
}

fn
get_parent_process_id() wontthrow -> i64
{
  return static_cast<i64>(getppid());
}

fn
get_real_user_id() wontthrow -> i64
{
  return static_cast<i64>(getuid());
}

fn
get_effective_user_id() wontthrow -> i64
{
  return static_cast<i64>(geteuid());
}

fn
get_real_group_id() wontthrow -> i64
{
  return static_cast<i64>(getgid());
}

fn
get_effective_group_id() wontthrow -> i64
{
  return static_cast<i64>(getegid());
}

fn
get_supplementary_group_ids(Allocator allocator) throws
    -> ArrayList<u32>
{
  let       groups      = ArrayList<u32>{allocator};
  let const group_count = getgroups(0, nullptr);

  if (group_count < 0) return groups;

  let native_groups = ArrayList<gid_t>{allocator};

  native_groups.reserve(static_cast<usize>(group_count));

  for (int index = 0; index < group_count; index++)
    native_groups.push(0);

  let const read_count = getgroups(group_count, native_groups.begin());

  if (read_count < 0) return groups;

  for (int index = 0; index < read_count; index++)
    groups.push(static_cast<u32>(native_groups[static_cast<usize>(index)]));

  let const effective_group = static_cast<u32>(getegid());

  if (!groups.find(effective_group).has_value()) groups.push(effective_group);

  return groups;
}

fn
machine_type() throws -> String
{
  static const String cached = []() -> String {
    struct utsname info{};

    if (uname(&info) != 0) return String{heap_allocator(), "unknown"};
    let const machine = StringView{info.machine, strlen(info.machine)};
#if K_PLATFORM_IS K_APPLE
    if (machine == "arm64") return String{heap_allocator(), "aarch64"};
#endif

    return String{heap_allocator(), machine};
  }();

  return cached;
}

fn
executable_system_name() throws -> String
{
#if K_PLATFORM_IS K_COSMO

  return String{heap_allocator(), "any"};
#elif K_PLATFORM_IS K_APPLE

  return String{heap_allocator(), "Darwin"};
#elif K_PLATFORM_IS K_LINUX

  return String{heap_allocator(), "Linux"};
#else
  struct utsname info{};

  if (uname(&info) != 0) return String{heap_allocator(), "unknown"};

  return String{
      heap_allocator(), StringView{info.sysname, strlen(info.sysname)}
  };
#endif
}

fn
system_release_name() throws -> String
{
  struct utsname info{};

  if (uname(&info) != 0) return String{heap_allocator(), "unknown"};

  return String{heap_allocator(), info.release};
}

fn
system_version_name() throws -> String
{
  struct utsname info{};

  if (uname(&info) != 0) return String{heap_allocator(), "unknown"};

  return String{heap_allocator(), info.version};
}

fn
machine_target_name() throws -> String
{
#if K_PLATFORM_IS K_APPLE

  return machine_type() + "-apple-darwin" + system_release_name();
#else

  return machine_type() + "-unknown-" + ostype_name();
#endif
}

fn
ostype_name() wontthrow -> StringView
{
#if K_PLATFORM_IS K_APPLE

  return "darwin";
#elif K_PLATFORM_IS K_ANDROID
  return "linux-android";
#elif K_PLATFORM_IS K_FREEBSD
  return "freebsd";
#elif K_PLATFORM_IS K_OPENBSD
  return "openbsd";
#elif K_PLATFORM_IS K_NETBSD
  return "netbsd";
#elif K_PLATFORM_IS K_DRAGONFLY
  return "dragonfly";
#elif K_PLATFORM_IS K_BSD
  return "bsd";
#elif K_PLATFORM_IS K_COSMO
  return "cosmopolitan";
#elif defined __GLIBC__

  return "linux-gnu";
#else

  return "linux-musl";
#endif
}

fn
executable_machine_name() throws -> String
{
#if K_PLATFORM_IS K_COSMO

  return String{heap_allocator(), "any"};
#elif K_ARCH_IS K_ARM64

  return String{heap_allocator(), "arm64"};
#elif K_ARCH_IS K_X86_64

  return String{heap_allocator(), "x86_64"};
#else

  return machine_type();
#endif
}

fn
realtime_microseconds() wontthrow -> u64
{
  struct timespec now{};

  if (clock_gettime(CLOCK_REALTIME, &now) != 0) return 0;

  return static_cast<u64>(now.tv_sec) * 1000000ULL +
         static_cast<u64>(now.tv_nsec) / 1000ULL;
}

fn
format_time(StringView format,
            i64        epoch,
            time_zone  zone,
            i64       *out_offset_seconds) throws -> Maybe<String>
{
  const time_t when = static_cast<time_t>(epoch);
  struct tm    broken_down{};
  let const   *converted = zone == time_zone::Utc
                               ? gmtime_r(&when, &broken_down)
                               : localtime_r(&when, &broken_down);

  if (converted == nullptr) return None;
  if (out_offset_seconds != nullptr)
    *out_offset_seconds = broken_down.tm_gmtoff;

  let format_string = String{heap_allocator()};

  for (usize position = 0; position < format.length; position++) {
    if (format[position] != '%' || position + 1 == format.length) {
      format_string += format[position];
      continue;
    }

    position++;
    if (zone == time_zone::Utc && format[position] == 'z') {
      format_string += "+0000";
      continue;
    }

    format_string += '%';
    format_string += format[position];
  }

  char      buffer[8192];
  let const written =
      strftime(buffer, sizeof(buffer), format_string.c_str(), &broken_down);

  if (written == 0 && !format.is_empty()) return None;

  return String{
      heap_allocator(), StringView{buffer, written}
  };
}

fn
format_local_time(StringView format, i64 epoch) throws -> String
{
  return format_time(format, epoch, time_zone::Local)
      .value_or(String{heap_allocator()});
}

fn
read_child_cpu_times() wontthrow -> child_cpu_times
{
  child_cpu_times result{};
  struct rusage   usage{};

  if (getrusage(RUSAGE_CHILDREN, &usage) != 0) return result;
  result.user_seconds = static_cast<double>(usage.ru_utime.tv_sec) +
                        static_cast<double>(usage.ru_utime.tv_usec) / 1000000.0;
  result.system_seconds =
      static_cast<double>(usage.ru_stime.tv_sec) +
      static_cast<double>(usage.ru_stime.tv_usec) / 1000000.0;

  return result;
}

fn
exchange_command_peak_rss_byte_count(u64 next_byte_count) wontthrow -> u64
{
  let const byte_count        = COMMAND_PEAK_RSS_BYTE_COUNT;
  COMMAND_PEAK_RSS_BYTE_COUNT = next_byte_count;

  return byte_count;
}

fn
mark_own_memory() wontthrow -> own_memory_mark
{
  own_memory_mark mark{};
#if K_PLATFORM_IS K_APPLE
  rusage_info_v4 usage{};

  if (::proc_pid_rusage(getpid(), RUSAGE_INFO_V4,
                        reinterpret_cast<rusage_info_t *>(&usage)) == 0)
  {
    mark.current_byte_count = usage.ri_resident_size;
  }

  struct rusage own_usage{};

  if (getrusage(RUSAGE_SELF, &own_usage) == 0)
    mark.peak_byte_count = platform_peak_rss_bytes(own_usage.ru_maxrss);
#elif K_PLATFORM_IS K_LINUX
  char      buffer[16384];
  let const length =
      read_small_file("/proc/self/status", buffer, sizeof(buffer));
  let const status = StringView{buffer, length};

  let const do_read_kib_field = [&](StringView field_name) -> u64 {
    let const field = status.find_substring(field_name);

    if (!field.has_value()) return 0;

    let const kib =
        leading_digits(status, *field + field_name.length).to<u64>();

    return kib.is_error() ? 0 : kib.value() * 1024;
  };

  mark.current_byte_count = do_read_kib_field("VmRSS:");
  mark.peak_byte_count    = do_read_kib_field("VmHWM:");
#endif

  return mark;
}

namespace {

fn
redirect_child_output(measured_output output) wontthrow -> void
{
  if (output != measured_output::Suppress) return;

  let const null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);

  if (null_fd == -1) return;

  install_descriptor(null_fd, STDOUT_FILENO);
  install_descriptor(null_fd, STDERR_FILENO);
  if (null_fd != STDOUT_FILENO && null_fd != STDERR_FILENO) {
    close(null_fd);
  }
}

struct measured_child
{
  pid_t pid;
  int   start_descriptor;
};

enum class barrier_transfer_direction : u8
{
  Read,
  Write,
};

fn
transfer_barrier_byte(int                        descriptor,
                      barrier_transfer_direction direction) wontthrow -> bool
{
  char      byte           = 1;
  let const transfer_count = retry_interrupted([&] {
    return direction == barrier_transfer_direction::Write
               ? write(descriptor, &byte, 1)
               : read(descriptor, &byte, 1);
  });

  return transfer_count == 1;
}

fn
spawn_measured_child(const ArrayList<String> &argv,
                     measured_output          output,
                     measured_child          &child_out) wontthrow -> bool
{
  let const raw_argv = make_os_args(argv);

  int ready_descriptors[2];

  if (create_private_pipe(ready_descriptors) != 0) return false;

  int start_descriptors[2];

  if (create_private_pipe(start_descriptors) != 0) {
    close(ready_descriptors[0]);
    close(ready_descriptors[1]);

    return false;
  }

  note_spawn_launch();

  const pid_t child_pid = fork_tracked();

  if (child_pid == -1) {
    close(ready_descriptors[0]);
    close(ready_descriptors[1]);
    close(start_descriptors[0]);
    close(start_descriptors[1]);

    return false;
  }

  if (child_pid == 0) {
    close(ready_descriptors[0]);
    close(start_descriptors[1]);
    clear_child_signal_mask();
    signal(SIGPIPE, SIG_DFL);
    redirect_child_output(output);

    let const is_ready = transfer_barrier_byte(
        ready_descriptors[1], barrier_transfer_direction::Write);

    close(ready_descriptors[1]);

    let const should_start = transfer_barrier_byte(
        start_descriptors[0], barrier_transfer_direction::Read);

    close(start_descriptors[0]);
    if (!is_ready || !should_start) {
      _exit(127);
    }

    execvp(raw_argv[0], const_cast<char *const *>(raw_argv.begin()));
    _exit(127);
  }

  close(ready_descriptors[1]);
  close(start_descriptors[0]);

  let const is_ready = transfer_barrier_byte(ready_descriptors[0],
                                             barrier_transfer_direction::Read);

  close(ready_descriptors[0]);
  if (!is_ready) {
    close(start_descriptors[1]);
    reap_child(child_pid);

    return false;
  }

  /* at this point: child_pid is an unreaped child blocked on the start
     barrier before execvp(), and the caller owns start_descriptor and closes
     it after writing the start byte. */
  child_out = {child_pid, start_descriptors[1]};

  return true;
}

fn
timeval_nanos(const timeval &value) wontthrow -> u64
{
  return static_cast<u64>(value.tv_sec) * 1000000000ULL +
         static_cast<u64>(value.tv_usec) * 1000ULL;
}

fn
fill_usage_from_rusage(const struct rusage    &usage,
                       process_resource_usage &resources) wontthrow -> void
{
  resources.user_nanos          = timeval_nanos(usage.ru_utime);
  resources.system_nanos        = timeval_nanos(usage.ru_stime);
  resources.peak_rss_byte_count = platform_peak_rss_bytes(usage.ru_maxrss);
  resources.voluntary_context_switch_count = static_cast<u64>(usage.ru_nvcsw);
  resources.involuntary_context_switch_count =
      static_cast<u64>(usage.ru_nivcsw);
  resources.minor_fault_count  = static_cast<u64>(usage.ru_minflt);
  resources.major_fault_count  = static_cast<u64>(usage.ru_majflt);
  resources.block_input_count  = static_cast<u64>(usage.ru_inblock);
  resources.block_output_count = static_cast<u64>(usage.ru_oublock);
}

#if K_PLATFORM_IS K_LINUX
fn
open_proc_io_descriptor(pid_t pid) wontthrow -> int
{
  char path[64];

  unused(format_proc_pid_path(path, pid, "/io"));

  return ::open(path, O_RDONLY | O_CLOEXEC);
}

fn
fill_usage_from_proc_schedstat(pid_t                   pid,
                               process_resource_usage &resources) wontthrow
    -> void
{
  char path[64];

  if (!format_proc_pid_path(path, pid, "/schedstat")) return;

  char      buffer[128];
  let const length   = read_small_file(path, buffer, sizeof(buffer));
  let const text     = StringView{buffer, length};
  usize     position = 0;

  unused(text.next_ascii_whitespace_word(position));

  let const wait_nanos  = text.next_ascii_whitespace_word(position).to<u64>();
  let const slice_count = text.next_ascii_whitespace_word(position).to<u64>();

  if (wait_nanos.is_error() || slice_count.is_error()) {
    return;
  }

  /* at this point: path holds the /proc/<pid>/schedstat path, and
     wait_nanos and slice_count hold parsed u64 values. */
  LOG(Debug, "child %d waited %llu ns for a processor over %llu slices",
      static_cast<int>(pid),
      static_cast<unsigned long long>(wait_nanos.value()),
      static_cast<unsigned long long>(slice_count.value()));
  resources.scheduler_wait_nanos = wait_nanos.value();
  resources.time_slice_count     = slice_count.value();
}

fn
parse_proc_sched_millis(StringView text) wontthrow -> Maybe<u64>
{
  let const dot    = text.find_character('.');
  let const whole  = dot.has_value() ? text.substring_of_length(0, *dot) : text;
  let const millis = whole.to<u64>();

  if (millis.is_error()) return None;

  /* e.g. text = "12345.678901": dot = 5, whole = "12345", so millis = 12345.
          fraction = "678901" adds 6 * 100000 + 7 * 10000 + 8 * 1000 +
          9 * 100 + 0 * 10 + 1 * 1 = 678901, and scale reaches 0 after 6 digits.
          result = 12345 * 1000000 + 678901 = 12345678901 ns. */
  u64 fraction_nanos = 0;

  if (dot.has_value()) {
    let const fraction = text.substring(*dot + 1);
    u64       scale    = 100000;

    for (usize i = 0; i < fraction.length && scale > 0; i++) {
      if (fraction[i] < '0' || fraction[i] > '9') {
        return None;
      }
      fraction_nanos += static_cast<u64>(fraction[i] - '0') * scale;
      scale /= 10;
    }
  }

  return millis.value() * 1000000ULL + fraction_nanos;
}

fn
fill_usage_from_proc_sched(pid_t pid, process_resource_usage &resources)
    wontthrow
    -> void
{
  struct sched_field
  {
    StringView name;
    Maybe<u64> process_resource_usage::*field;
    bool                                is_millis;
  };
  static constexpr sched_field FIELDS[] = {
      {"nr_migrations",     &process_resource_usage::cpu_migration_count,      false},
      {"wait_max",          &process_resource_usage::max_scheduler_wait_nanos, true },
      {"sum_sleep_runtime", &process_resource_usage::sleep_nanos,              true },
      {"sum_block_runtime", &process_resource_usage::block_nanos,              true },
      {"iowait_sum",        &process_resource_usage::io_wait_nanos,            true },
  };

  char path[64];

  if (!format_proc_pid_path(path, pid, "/sched")) return;

  char      buffer[8192];
  let const length   = read_small_file(path, buffer, sizeof(buffer));
  let const text     = StringView{buffer, length};
  usize     position = 0;

  while (position < text.length) {
    let const line  = each_line(text, position);
    let const colon = line.find_character(':');

    if (!colon.has_value()) continue;

    let key = line.substring_of_length(0, *colon).trim_blanks();

    if (let const dot = key.find_last_character('.'))
      key = key.substring(*dot + 1);

    let const value = line.substring(*colon + 1).trim_blanks();

    for (let const &known : FIELDS) {
      if (key != known.name) continue;

      if (known.is_millis) {
        if (let const parsed = parse_proc_sched_millis(value))
          resources.*known.field = *parsed;
      } else if (let const parsed = value.to<u64>(); !parsed.is_error()) {
        resources.*known.field = parsed.value();
      }
      break;
    }
  }
}

fn
fill_usage_from_proc_io(int                     io_descriptor,
                        process_resource_usage &resources) wontthrow -> void
{
  struct io_field
  {
    StringView name;
    Maybe<u64> process_resource_usage::*field;
  };
  static constexpr io_field FIELDS[] = {
      {"rchar:",                 &process_resource_usage::read_byte_count           },
      {"wchar:",                 &process_resource_usage::written_byte_count        },
      {"syscr:",                 &process_resource_usage::read_call_count           },
      {"syscw:",                 &process_resource_usage::write_call_count          },
      {"read_bytes:",            &process_resource_usage::storage_read_byte_count   },
      {"write_bytes:",           &process_resource_usage::storage_written_byte_count},
      {"cancelled_write_bytes:",
       &process_resource_usage::cancelled_write_byte_count                          },
  };

  if (io_descriptor < 0) return;

  char      buffer[2048];
  let const length = retry_interrupted(
      [&] { return ::pread(io_descriptor, buffer, sizeof(buffer), 0); });

  if (length <= 0) return;
  /* at this point: io_descriptor is non-negative, and length bytes of buffer
     hold pread() output. */

  let const text     = StringView{buffer, static_cast<usize>(length)};
  usize     position = 0;

  while (position < text.length) {
    let const line = each_line(text, position);

    for (let const &known : FIELDS) {
      if (!line.starts_with(known.name)) continue;
      if (let const parsed = leading_digits(line, known.name.length).to<u64>();
          !parsed.is_error())
        resources.*known.field = parsed.value();
      break;
    }
  }
}
#endif

/* memory: no heap allocation. the Linux path uses stack buffers.
   time:   blocks until the child exits. on Linux with resources, it then
           performs three bounded /proc file reads. wait4() runs in all
           cases. */
fn
wait_for_measured_child(pid_t                   child_pid,
                        i64                    &status_out,
                        u64                    &peak_rss_out,
                        process_resource_usage *resources,
                        int                     io_descriptor,
                        u64                    &exit_nanos) wontthrow -> bool
{
  exit_nanos = 0;
#if K_PLATFORM_IS(K_LINUX | K_APPLE)
  if (resources != nullptr) {
    siginfo_t info{};
    /* waitid() uses WNOWAIT, so the child stays an unreaped zombie. its /proc
       entries stay readable until wait4() reaps it. */
    let const wait_result = retry_interrupted([&] {
      return waitid(P_PID, static_cast<id_t>(child_pid), &info,
                    WEXITED | WNOWAIT);
    });

    exit_nanos = monotonic_nanos();
    if (wait_result == 0) {
#if K_PLATFORM_IS K_LINUX
      fill_usage_from_proc_io(io_descriptor, *resources);
      fill_usage_from_proc_schedstat(child_pid, *resources);
      fill_usage_from_proc_sched(child_pid, *resources);
#else
      fill_usage_from_rusage_info(child_pid, *resources);
#endif
    }
  }
#endif
#if K_PLATFORM_ISNT K_LINUX
  unused(io_descriptor);
#endif

  int           status = 0;
  struct rusage usage{};
  let const     waited =
      retry_interrupted([&] { return wait4(child_pid, &status, 0, &usage); });

  if (exit_nanos == 0) exit_nanos = monotonic_nanos();
  if (waited != child_pid) {
    if (waited == -1 && errno != ECHILD) {
      kill_and_reap(child_pid);
    }

    return false;
  }

  if (WIFEXITED(status))
    status_out = WEXITSTATUS(status);
  else if (WIFSIGNALED(status))
    status_out = 128 + WTERMSIG(status);
  else
    status_out = -1;

  peak_rss_out = platform_peak_rss_bytes(usage.ru_maxrss);
  note_reaped_child_usage(usage);
  if (resources != nullptr) fill_usage_from_rusage(usage, *resources);

  return true;
}

} /* namespace */

fn
read_own_resource_usage() wontthrow -> process_resource_usage
{
  process_resource_usage resources{};
  struct rusage          usage{};

  if (getrusage(RUSAGE_SELF, &usage) == 0)
    fill_usage_from_rusage(usage, resources);
#if K_PLATFORM_IS K_LINUX
  let const io_descriptor = open_proc_io_descriptor(getpid());

  fill_usage_from_proc_io(io_descriptor, resources);
  if (io_descriptor >= 0) ::close(io_descriptor);
#endif

  return resources;
}

fn
run_measured(const ArrayList<String> &argv,
             const Maybe<descriptor> &,
             measured_output output,
             bool            should_collect_resources,
             bool            should_count_extended_events) throws
    -> Maybe<measured_result>
{
  if (argv.is_empty()) return None;

  measured_result result{};

  measured_child child{};

  if (!spawn_measured_child(argv, output, child)) return None;

  int io_descriptor = -1;
#if K_PLATFORM_IS K_LINUX
  if (should_collect_resources)
    io_descriptor = open_proc_io_descriptor(child.pid);
#endif
  defer {
    if (io_descriptor >= 0) ::close(io_descriptor);
  };

  PlatformPerfSession perf_session;
  bool has_perf = perf_session.prepare(child.pid, should_count_extended_events);

  if (has_perf) has_perf = perf_session.start();
  if (!has_perf) perf_session.cancel();

  const u64 start_nanos = monotonic_nanos();
  let const did_release = transfer_barrier_byte(
      child.start_descriptor, barrier_transfer_direction::Write);

  close(child.start_descriptor);
  if (!did_release) {
    kill_and_reap(child.pid);

    return None;
  }

#if K_PLATFORM_IS K_APPLE
  let const should_read_usage = true;
#else
  let const should_read_usage = should_collect_resources;
#endif
  u64 exit_nanos = 0;

  if (!wait_for_measured_child(child.pid, result.exit_status,
                               result.peak_rss_byte_count,
                               should_read_usage ? &result.resources : nullptr,
                               io_descriptor, exit_nanos))
    return None;

  /* at this point: the child is reaped, and result holds its exit status
     and peak RSS byte count. */
  result.wall_nanos = exit_nanos - start_nanos;

  if (has_perf) {
    result.has_perf = perf_session.finish(result.perf);
    result.is_perf_system_wide =
        result.has_perf && perf_session.is_system_wide();
  }

  if (should_collect_resources) perf_session.finish_extended(result.resources);

  if (!result.has_perf && result.resources.cpu_cycle_count.has_value()) {
    result.perf.cpu_cycles      = result.resources.cpu_cycle_count;
    result.perf.instructions    = result.resources.instruction_count;
    result.has_perf             = true;
    result.is_perf_process_only = true;
  }

  return result;
}

#if K_PLATFORM_IS K_LINUX
namespace {

constexpr long  PTRACE_GET_SYSCALL_INFO_REQUEST   = 0x420e;
constexpr u8    PTRACE_SYSCALL_INFO_ENTRY_OP      = 1;
constexpr u8    PTRACE_SYSCALL_INFO_EXIT_OP       = 2;
constexpr usize PTRACE_SYSCALL_INFO_NUMBER_OFFSET = 24;
constexpr usize TRACED_NEW_TASK_CAPACITY          = 256;
constexpr usize TRACED_WAITING_TASK_CAPACITY      = 1024;
constexpr usize TRACED_KNOWN_TASK_CAPACITY        = 4096;

fn
trace_ptrace(long request, pid_t pid, void *address, uintptr_t data) wontthrow
    -> long
{
  return syscall(SYS_ptrace, request, pid, address, data);
}

[[noreturn]] fn
run_tracer(const char *const *raw_argv,
           measured_output    output,
           int                report_descriptor) wontthrow -> void
{
  traced_counts counts{};
  let const     target = fork();

  if (target == -1) _exit(127);

  if (target == 0) {
    close(report_descriptor);
    clear_child_signal_mask();
    signal(SIGPIPE, SIG_DFL);
    redirect_child_output(output);

    if (trace_ptrace(PTRACE_TRACEME, 0, nullptr, 0) != 0) _exit(127);
    raise(SIGSTOP);
    execvp(raw_argv[0], const_cast<char *const *>(raw_argv));
    _exit(127);
  }

  int status = 0;

  if (waitpid(target, &status, __WALL) != target || !WIFSTOPPED(status)) {
    _exit(127);
  }

  let const options = PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACECLONE |
                      PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK |
                      PTRACE_O_TRACEEXEC | PTRACE_O_EXITKILL;

  if (trace_ptrace(PTRACE_SETOPTIONS, target, nullptr,
                   static_cast<uintptr_t>(options)) != 0 ||
      trace_ptrace(PTRACE_SYSCALL, target, nullptr, 0) != 0)
  {
    kill(target, SIGKILL);
    _exit(127);
  }

  /* at this point: target is traced with the trace options set, and it
     was resumed with PTRACE_SYSCALL. */
  pid_t new_tasks[TRACED_NEW_TASK_CAPACITY]{};
  usize new_task_count = 0;
  pid_t waiting_tasks[TRACED_WAITING_TASK_CAPACITY]{};
  usize waiting_count = 0;
  pid_t early_tasks[TRACED_NEW_TASK_CAPACITY]{};
  usize early_count = 0;
  pid_t known_tasks[TRACED_KNOWN_TASK_CAPACITY]{target};
  usize known_count = 1;
  u64   live_count  = 1;

  u64  last_change_nanos = monotonic_nanos();
  u128 active_nanos_sum  = 0;
  u64  observed_nanos    = 0;

  counts.peak_task_count = 1;

  let const do_account = [&]() {
    let const now_nanos     = monotonic_nanos();
    let const elapsed_nanos = now_nanos - last_change_nanos;
    let const active_count =
        live_count > waiting_count ? live_count - waiting_count : 0;

    active_nanos_sum += static_cast<u128>(elapsed_nanos) * active_count;
    observed_nanos += elapsed_nanos;
    last_change_nanos = now_nanos;
  };

  let const do_take = [](pid_t *tasks, usize &count, pid_t task) {
    for (usize i = 0; i < count; i++) {
      if (tasks[i] != task) continue;

      tasks[i] = tasks[--count];

      return true;
    }

    return false;
  };

  let const do_stop_waiting = [&](pid_t task) {
    for (usize i = 0; i < waiting_count; i++) {
      if (waiting_tasks[i] != task) continue;

      do_account();
      waiting_tasks[i] = waiting_tasks[--waiting_count];
      break;
    }
  };

  loop {
    let const task = waitpid(-1, &status, __WALL);

    if (task == -1) {
      if (errno == EINTR) continue;
      break;
    }

    if (WIFEXITED(status) || WIFSIGNALED(status)) {
      do_stop_waiting(task);
      unused(do_take(known_tasks, known_count, task));
      do_account();
      if (live_count > 0) live_count--;
      continue;
    }

    if (!WIFSTOPPED(status)) continue;

    let const signal_number = WSTOPSIG(status);
    let const event         = static_cast<unsigned>(status) >> 16;
    uintptr_t injected      = 0;

    if (signal_number == (SIGTRAP | 0x80)) {
      u8 info[128]{};

      if (trace_ptrace(PTRACE_GET_SYSCALL_INFO_REQUEST, task,
                       reinterpret_cast<void *>(sizeof(info)),
                       reinterpret_cast<uintptr_t>(info)) > 0)
      {
        if (info[0] == PTRACE_SYSCALL_INFO_ENTRY_OP) {
          u64 number = 0;

          memcpy(&number, info + PTRACE_SYSCALL_INFO_NUMBER_OFFSET,
                 sizeof(number));
          counts.syscall_count++;
          if ((number == SYS_wait4 || number == SYS_waitid) &&
              waiting_count < TRACED_WAITING_TASK_CAPACITY)
          {
            do_account();
            waiting_tasks[waiting_count++] = task;
          }
        } else if (info[0] == PTRACE_SYSCALL_INFO_EXIT_OP) {
          do_stop_waiting(task);
        }
      }
    } else if (signal_number == SIGTRAP && event != 0) {
      if (event == PTRACE_EVENT_CLONE || event == PTRACE_EVENT_FORK ||
          event == PTRACE_EVENT_VFORK)
      {
        unsigned long new_task = 0;

        if (event == PTRACE_EVENT_CLONE)
          counts.thread_count++;
        else
          counts.process_count++;
        do_account();
        live_count++;
        if (live_count > counts.peak_task_count)
          counts.peak_task_count = live_count;
        let const has_new_task =
            trace_ptrace(PTRACE_GETEVENTMSG, task, nullptr,
                         reinterpret_cast<uintptr_t>(&new_task)) == 0;
        let const child = static_cast<pid_t>(new_task);

        if (has_new_task && !do_take(early_tasks, early_count, child) &&
            new_task_count < TRACED_NEW_TASK_CAPACITY)
        {
          new_tasks[new_task_count++] = child;
        }
      } else if (event == PTRACE_EVENT_EXEC) {
        counts.exec_count++;
      }
    } else if (signal_number == SIGSTOP) {
      /* the initial SIGSTOP of a new task can arrive before the parent reports
         PTRACE_EVENT_CLONE for it, so an unmatched stop goes to early_tasks. */
      bool is_known_task = false;

      for (usize i = 0; i < known_count; i++)
        if (known_tasks[i] == task) is_known_task = true;

      let const was_new_task  = do_take(new_tasks, new_task_count, task);
      let const is_early_task = !was_new_task && !is_known_task &&
                                known_count < TRACED_KNOWN_TASK_CAPACITY &&
                                early_count < TRACED_NEW_TASK_CAPACITY;

      if (is_early_task) early_tasks[early_count++] = task;
      if ((was_new_task || is_early_task) &&
          known_count < TRACED_KNOWN_TASK_CAPACITY)
      {
        known_tasks[known_count++] = task;
      }

      if (!was_new_task && !is_early_task) {
        injected = static_cast<uintptr_t>(signal_number);
      }
    } else {
      injected = static_cast<uintptr_t>(signal_number);
    }

    unused(trace_ptrace(PTRACE_SYSCALL, task, nullptr, injected));
  }

  do_account();
  counts.average_active_task_milli_count =
      observed_nanos == 0
          ? 1000
          : static_cast<u64>(active_nanos_sum * 1000 / observed_nanos);

  unused(retry_interrupted(
      [&] { return write(report_descriptor, &counts, sizeof(counts)); }));
  _exit(0);
}

} /* namespace */
#endif

fn
run_traced(const ArrayList<String> &argv, measured_output output) throws
    -> Maybe<traced_counts>
{
#if K_PLATFORM_IS K_LINUX
  if (argv.is_empty()) return None;

  let const raw_argv = make_os_args(argv);
  int       report_descriptors[2];

  if (create_private_pipe(report_descriptors) != 0) return None;

  note_spawn_launch();

  let const tracer = fork_tracked();

  if (tracer == -1) {
    close(report_descriptors[0]);
    close(report_descriptors[1]);

    return None;
  }

  if (tracer == 0) {
    close(report_descriptors[0]);
    run_tracer(raw_argv.begin(), output, report_descriptors[1]);
  }

  close(report_descriptors[1]);

  traced_counts counts{};
  let const     read_byte_count = retry_interrupted(
      [&] { return read(report_descriptors[0], &counts, sizeof(counts)); });

  close(report_descriptors[0]);
  reap_child(tracer);
  if (read_byte_count != static_cast<ssize_t>(sizeof(counts))) return None;

  /* at this point: the tracer is reaped, and counts holds the full report
     written by run_tracer(). */
  return counts;
#else
  unused(argv);
  unused(output);

  return None;
#endif
}

static pure fn
native_priority_target(priority_target target) wontthrow -> int
{
  switch (target) {
  case priority_target::Process:      return PRIO_PROCESS;
  case priority_target::ProcessGroup: return PRIO_PGRP;
  case priority_target::User:         return PRIO_USER;
  }

  unreachable();
}

fn
get_priority(i64 id, priority_target target) wontthrow -> Maybe<i32>
{
  errno = 0;

  let const priority =
      getpriority(native_priority_target(target), static_cast<id_t>(id));

  if (priority == -1 && errno != 0) {
    return None;
  }

  return priority;
}

fn
set_priority(i64 id, i32 priority, priority_target target) wontthrow -> bool
{
  return setpriority(native_priority_target(target), static_cast<id_t>(id),
                     priority) == 0;
}

/* memory: the parent uses stack storage except when it tracks children as
           PID 1. that list can grow on the heap. the child keeps its copy of
           the parent's memory until exec() or _exit().
   time:   blocks on read() until the child calls exec() or exits, then blocks
           on waitpid() until the child exits. */
template <typename PrepareChild>
static fn
run_through_error_pipe(const auto  &raw_argv,
                       PrepareChild do_prepare_child) wontthrow -> Maybe<i32>
{
  int exec_error_pipe[2];

  if (create_private_pipe(exec_error_pipe) != 0) return None;

  note_spawn_launch();

  let const child = fork_tracked();

  if (child == -1) {
    let const saved_errno = errno;

    close(exec_error_pipe[0]);
    close(exec_error_pipe[1]);
    errno = saved_errno;

    return None;
  }

  if (child == 0) {
    close(exec_error_pipe[0]);
    clear_child_signal_mask();
    if (!IS_PIPE_SIGNAL_IGNORED_BY_TRAP && !WAS_PIPE_SIGNAL_IGNORED_AT_ENTRY) {
      signal(SIGPIPE, SIG_DFL);
    }

    do_prepare_child(exec_error_pipe[1]);
    execvp(raw_argv[0], const_cast<char *const *>(raw_argv.begin()));

    let const child_errno = errno;

    unused(
        os::write_all(exec_error_pipe[1], &child_errno, sizeof(child_errno)));
    _exit(child_errno == ENOENT ? 127 : 126);
  }

  close(exec_error_pipe[1]);

  int child_errno = 0;
  /* FD_CLOEXEC closes exec_error_pipe[1] on exec(), so error_byte_count is 0
     after a successful exec(). it is sizeof(child_errno) when exec() failed. */
  let const error_byte_count = retry_interrupted([&] {
    return read(exec_error_pipe[0], &child_errno, sizeof(child_errno));
  });
  let const read_errno       = errno;

  close(exec_error_pipe[0]);

  int       status = 0;
  let const waited =
      retry_interrupted([&] { return waitpid(child, &status, 0); });

  if (waited != child) return None;
  if (error_byte_count == -1) {
    errno = read_errno;

    return None;
  }

  if (error_byte_count == static_cast<ssize_t>(sizeof(child_errno))) {
    errno = child_errno;

    return None;
  }

  /* at this point: child is reaped, no exec() error was reported, and status
     holds the wait status of the command. */

  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);

  return None;
}

fn
run_nice(const ArrayList<String> &argv, i32 increment) throws
    -> Maybe<i32>
{
  if (argv.is_empty()) return None;

  let const raw_argv = make_os_args(argv);

  return run_through_error_pipe(raw_argv, [increment](int) {
    let current = get_priority(0, priority_target::Process);
    let target =
        static_cast<i64>(current.has_value() ? *current : 0) + increment;

    if (target < -20) target = -20;
    if (target > 19) target = 19;
    unused(set_priority(0, static_cast<i32>(target), priority_target::Process));
  });
}

fn
run_nohup(const ArrayList<String> &argv,
          const nohup_options     &options) throws -> Maybe<i32>
{
  if (argv.is_empty()) return None;

  let const raw_argv    = make_os_args(argv);
  let       home_output = String{heap_allocator(), options.home};

  if (!home_output.is_empty() && home_output.back() != '/') {
    home_output += '/';
  }

  home_output += "nohup.out";

  return run_through_error_pipe(raw_argv, [&](int error_descriptor) {
    signal(SIGHUP, SIG_IGN);

    let child_input  = options.input;
    let child_output = options.output;
    let child_error  = options.error;
    int null_input   = -1;
    int nohup_output = -1;

    if (isatty(child_input)) {
      null_input = open("/dev/null", O_RDONLY | O_CLOEXEC);
      if (null_input != -1) child_input = null_input;
    }

    if (isatty(child_output)) {
      nohup_output =
          open("nohup.out", O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
      if (nohup_output == -1 && !options.home.is_empty()) {
        nohup_output = open(home_output.c_str(),
                            O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
      }

      if (nohup_output == -1) {
        let const child_errno = errno;

        unused(
            os::write_all(error_descriptor, &child_errno, sizeof(child_errno)));
        _exit(127);
      }

      child_output = nohup_output;
    }

    if (isatty(child_error)) child_error = child_output;
    install_descriptor(child_input, STDIN_FILENO);
    install_descriptor(child_output, STDOUT_FILENO);
    install_descriptor(child_error, STDERR_FILENO);
    if (null_input > STDERR_FILENO) close(null_input);
    if (nohup_output > STDERR_FILENO) close(nohup_output);
  });
}

} /* namespace os */

} /* namespace koshka */

#if !defined KOSH_FUZZ
fn
kosh_main(int argc, char **argv) -> int;

/* a fuzz build links a harness that supplies its own entry point. */
fn
main(int argc, char **argv) -> int
{
  try {
    return kosh_main(argc, argv);
  } catch (const std::bad_alloc &) {
    fputs("error: The shell ran out of memory.\n", stderr);

    return 1;
  }
}
#endif
