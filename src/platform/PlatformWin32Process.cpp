/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This routed Win32 source fragment implements argument quoting and process
 * creation, inherited handles, output capture, pipelines, threads, job objects,
 * process substitution, evaluator bootstrap transport, waiting and signals,
 * priorities, child accounting, measured execution, platform identity, process
 * enumeration, and process file-user scans. The split confines Windows process
 * lifecycle and inspection interfaces to one backend fragment.
 */

#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../EvalVariablesInternal.hpp"
#include "../base/Common.hpp"
#include "../base/Debug.hpp"
#include "../base/Trace.hpp"
#include "../util/Utils.hpp"
#include "Platform.hpp"

namespace koshka {
namespace os {

static fn
windows_priority_class(i32 priority) wontthrow -> DWORD
{
  if (priority <= -10) return HIGH_PRIORITY_CLASS;
  if (priority < 0) return ABOVE_NORMAL_PRIORITY_CLASS;
  if (priority <= 5) return NORMAL_PRIORITY_CLASS;
  if (priority <= 10) return BELOW_NORMAL_PRIORITY_CLASS;

  return IDLE_PRIORITY_CLASS;
}

static fn
priority_from_windows_class(DWORD priority_class) wontthrow -> Maybe<i32>
{
  switch (priority_class) {
  case REALTIME_PRIORITY_CLASS:     return -20;
  case HIGH_PRIORITY_CLASS:         return -10;
  case ABOVE_NORMAL_PRIORITY_CLASS: return -1;
  case NORMAL_PRIORITY_CLASS:       return 0;
  case BELOW_NORMAL_PRIORITY_CLASS: return 10;
  case IDLE_PRIORITY_CLASS:         return 19;
  default:                          return None;
  }
}

struct windows_measured_launch_options
{
  DWORD             creation_flags{};
  bool              should_collect_resources{false};
  Maybe<descriptor> inherited_handle;
  Maybe<descriptor> input;
  Maybe<descriptor> output;
  Maybe<descriptor> error;
};

static fn
run_measured_with_options(
    const ArrayList<String>               &argv,
    measured_output                        output,
    const windows_measured_launch_options &options) throws
    -> Maybe<measured_result>;

fn
get_priority(i64 id, priority_target target) wontthrow -> Maybe<i32>
{
  if (target != priority_target::Process || id < 0 || id > UINT32_MAX) {
    SetLastError(ERROR_NOT_SUPPORTED);

    return None;
  }
  let const process_id =
      id == 0 ? GetCurrentProcessId() : static_cast<DWORD>(id);
  let const process =
      OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);

  if (process == nullptr) return None;
  defer { CloseHandle(process); };

  let const priority_class = GetPriorityClass(process);

  if (priority_class == 0) return None;

  return priority_from_windows_class(priority_class);
}

fn
set_priority(i64 id, i32 priority, priority_target target) wontthrow -> bool
{
  if (target != priority_target::Process || id < 0 || id > UINT32_MAX) {
    SetLastError(ERROR_NOT_SUPPORTED);

    return false;
  }
  let const process_id =
      id == 0 ? GetCurrentProcessId() : static_cast<DWORD>(id);
  let const process = OpenProcess(PROCESS_SET_INFORMATION, FALSE, process_id);

  if (process == nullptr) return false;
  defer { CloseHandle(process); };

  return SetPriorityClass(process, windows_priority_class(priority)) != FALSE;
}

fn
run_nice(const ArrayList<String> &argv, i32 increment) throws
    -> Maybe<i32>
{
  let const current_priority_class = GetPriorityClass(GetCurrentProcess());

  if (current_priority_class == 0) return None;

  let const current_priority =
      priority_from_windows_class(current_priority_class);

  if (!current_priority.has_value()) return None;

  let adjusted_priority = static_cast<i64>(*current_priority) + increment;

  if (adjusted_priority < -20) adjusted_priority = -20;
  if (adjusted_priority > 19) adjusted_priority = 19;

  windows_measured_launch_options options{};

  options.creation_flags =
      windows_priority_class(static_cast<i32>(adjusted_priority));

  let const result =
      run_measured_with_options(argv, measured_output::Inherit, options);

  if (!result.has_value()) return None;

  return static_cast<i32>(result->exit_status);
}

fn
run_nohup(const ArrayList<String> &argv,
          const nohup_options     &options) throws -> Maybe<i32>
{
  if (argv.is_empty()) return None;

  SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};

  HANDLE null_input   = INVALID_HANDLE_VALUE;
  HANDLE nohup_output = INVALID_HANDLE_VALUE;
  let    child_input  = options.input;
  let    child_output = options.output;
  let    child_error  = options.error;

  defer {
    if (null_input != INVALID_HANDLE_VALUE) CloseHandle(null_input);
    if (nohup_output != INVALID_HANDLE_VALUE) CloseHandle(nohup_output);
  };

  if (is_fd_a_tty(child_input)) {
    null_input = CreateFileW(L"NUL", GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (null_input == INVALID_HANDLE_VALUE) return None;
    child_input = null_input;
  }

  if (is_fd_a_tty(child_output)) {
    nohup_output = CreateFileW(L"nohup.out", FILE_APPEND_DATA,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
                               OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (nohup_output == INVALID_HANDLE_VALUE && !options.home.is_empty()) {
      let home_output = String{heap_allocator(), options.home};

      if (home_output.back() != '/' && home_output.back() != '\\') {
        home_output += '/';
      }

      home_output += "nohup.out";

      let const wide_home_output =
          utf8_to_wide(home_output.view(), heap_allocator());

      if (!wide_home_output.has_value()) return None;
      nohup_output =
          CreateFileW(wide_home_output->begin(), FILE_APPEND_DATA,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
                      OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }

    if (nohup_output == INVALID_HANDLE_VALUE) return None;
    child_output = nohup_output;
  }

  if (is_fd_a_tty(child_error)) child_error = child_output;

  windows_measured_launch_options launch_options{};

  launch_options.creation_flags = CREATE_NEW_PROCESS_GROUP;
  launch_options.input          = child_input;
  launch_options.output         = child_output;
  launch_options.error          = child_error;

  let const result =
      run_measured_with_options(argv, measured_output::Inherit, launch_options);

  if (!result.has_value()) return None;

  return static_cast<i32>(result->exit_status);
}

volatile sig_atomic_t INTERRUPT_REQUESTED = 0;
volatile sig_atomic_t TERMINATION_SIGNAL  = 0;
volatile sig_atomic_t ORPHAN_REAP_PENDING = 0;
volatile sig_atomic_t CHILD_STATE_CHANGED = 0;
volatile sig_atomic_t SIGNAL_PENDING      = 0;

static constexpr i32         SIGNAL_FLAG_COUNT                       = 128;
static constexpr i32         CHILD_SIGNAL_NUMBER                     = 0;
static volatile sig_atomic_t PENDING_SIGNAL_FLAGS[SIGNAL_FLAG_COUNT] = {};
static volatile LONG64       CHILD_USER_TICKS                        = 0;
static volatile LONG64       CHILD_SYSTEM_TICKS                      = 0;
static volatile LONG64       CHILD_PEAK_RSS_BYTES                    = 0;
static volatile LONG         INTERNAL_PIPE_SEQUENCE                  = 0;

static process_launch_counts PROCESS_LAUNCH_COUNTS{};

fn
get_process_launch_counts() wontthrow -> process_launch_counts
{
  return PROCESS_LAUNCH_COUNTS;
}

static fn
read_process_accounting(HANDLE                  process_handle,
                        process_resource_usage *resources,
                        bool                    should_record_child) wontthrow -> void
{
  FILETIME creation_time{};
  FILETIME exit_time{};
  FILETIME kernel_time{};
  FILETIME user_time{};

  if (GetProcessTimes(process_handle, &creation_time, &exit_time, &kernel_time,
                      &user_time) != FALSE)
  {
    let const user_ticks   = filetime_ticks(user_time);
    let const system_ticks = filetime_ticks(kernel_time);

    if (should_record_child) {
      InterlockedAdd64(&CHILD_USER_TICKS, static_cast<LONG64>(user_ticks));
      InterlockedAdd64(&CHILD_SYSTEM_TICKS, static_cast<LONG64>(system_ticks));
    }
    if (resources != nullptr) {
      resources->user_nanos   = user_ticks * 100ULL;
      resources->system_nanos = system_ticks * 100ULL;
    }
  }

  PROCESS_MEMORY_COUNTERS memory_counters{};
  memory_counters.cb = sizeof(memory_counters);

  if (GetProcessMemoryInfo(process_handle, &memory_counters,
                           sizeof(memory_counters)) == FALSE)
    return;

  if (resources != nullptr) {
    resources->peak_rss_byte_count =
        static_cast<u64>(memory_counters.PeakWorkingSetSize);
    resources->page_fault_count =
        static_cast<u64>(memory_counters.PageFaultCount);
    resources->peak_commit_byte_count =
        static_cast<u64>(memory_counters.PeakPagefileUsage);
  }
  if (!should_record_child) return;
  let const peak_rss_byte_count =
      static_cast<LONG64>(memory_counters.PeakWorkingSetSize);
  let previous_peak_rss_byte_count =
      InterlockedCompareExchange64(&CHILD_PEAK_RSS_BYTES, 0, 0);

  while (peak_rss_byte_count > previous_peak_rss_byte_count) {
    let const observed_peak_rss_byte_count =
        InterlockedCompareExchange64(&CHILD_PEAK_RSS_BYTES, peak_rss_byte_count,
                                     previous_peak_rss_byte_count);

    if (observed_peak_rss_byte_count == previous_peak_rss_byte_count) break;
    previous_peak_rss_byte_count = observed_peak_rss_byte_count;
  }
}

static fn
read_process_io_usage(HANDLE                  process_handle,
                      process_resource_usage &resources) wontthrow -> void
{
  IO_COUNTERS io_counters{};

  if (GetProcessIoCounters(process_handle, &io_counters) != FALSE) {
    resources.read_call_count     = io_counters.ReadOperationCount;
    resources.write_call_count    = io_counters.WriteOperationCount;
    resources.other_io_call_count = io_counters.OtherOperationCount;
    resources.read_byte_count     = io_counters.ReadTransferCount;
    resources.written_byte_count  = io_counters.WriteTransferCount;
  }
}

static fn
fill_job_resource_usage(HANDLE job, process_resource_usage &resources) wontthrow
    -> void
{
  JOBOBJECT_BASIC_AND_IO_ACCOUNTING_INFORMATION accounting{};

  if (QueryInformationJobObject(job, JobObjectBasicAndIoAccountingInformation,
                                &accounting, sizeof(accounting),
                                nullptr) != FALSE)
  {
    let const &basic = accounting.BasicInfo;
    let const &io    = accounting.IoInfo;

    resources.user_nanos =
        static_cast<u64>(basic.TotalUserTime.QuadPart) * 100ULL;
    resources.system_nanos =
        static_cast<u64>(basic.TotalKernelTime.QuadPart) * 100ULL;
    resources.page_fault_count    = basic.TotalPageFaultCount;
    resources.process_count       = basic.TotalProcesses;
    resources.read_call_count     = io.ReadOperationCount;
    resources.write_call_count    = io.WriteOperationCount;
    resources.other_io_call_count = io.OtherOperationCount;
    resources.read_byte_count     = io.ReadTransferCount;
    resources.written_byte_count  = io.WriteTransferCount;
  }

  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};

  if (QueryInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                                sizeof(limits), nullptr) != FALSE)
  {
    resources.peak_commit_byte_count =
        static_cast<u64>(limits.PeakJobMemoryUsed);
  }
}

fn
read_own_resource_usage() wontthrow -> process_resource_usage
{
  process_resource_usage resources{};

  read_process_accounting(GetCurrentProcess(), &resources, false);
  read_process_io_usage(GetCurrentProcess(), resources);

  ULONG64 cycle_count = 0;
  if (QueryProcessCycleTime(GetCurrentProcess(), &cycle_count) != FALSE)
    resources.cpu_cycle_count = static_cast<u64>(cycle_count);

  return resources;
}

static fn
record_child_process_usage(process child) wontthrow -> void
{
  read_process_accounting(child, nullptr, true);
}

} /* namespace os */
} /* namespace koshka */

namespace koshka {

namespace os {

static fn
append_windows_quoted_arg(String &out, StringView arg) throws -> void;

static pure fn
is_batch_program(StringView path) wontthrow -> bool;

static fn
append_batch_quoted_arg(String &out, StringView arg) throws -> bool;

static fn
get_command_processor_path() throws -> Maybe<String>;

static fn
create_process_utf8(StringView           application_path,
                    StringView           command_line,
                    StringView           working_directory,
                    DWORD                creation_flags,
                    LPVOID               environment_block,
                    const STARTUPINFOW  &startup_info,
                    const HANDLE        *inherited_handles,
                    usize                inherited_handle_count,
                    PROCESS_INFORMATION &process_info,
                    const ExecContext   *stage_context = nullptr) throws
    -> bool;

fn
ProgramCapture::start(const ArrayList<String> &argv, u64 timeout_nanos)
    wontthrow
    -> Maybe<ProgramCapture>
{
  if (argv.is_empty()) return None;

  SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE              read_end  = INVALID_HANDLE_VALUE;
  HANDLE              write_end = INVALID_HANDLE_VALUE;

  if (CreatePipe(&read_end, &write_end, &inheritable, 0) == FALSE) return None;

  bool is_read_end_owned = true;

  defer {
    if (is_read_end_owned) CloseHandle(read_end);
  };
  defer {
    if (write_end != INVALID_HANDLE_VALUE) CloseHandle(write_end);
  };
  if (SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0) == FALSE)
    return None;

  let const null_input =
      CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                  &inheritable, OPEN_EXISTING, 0, nullptr);

  if (null_input == INVALID_HANDLE_VALUE) return None;
  defer { CloseHandle(null_input); };

  let application_path              = argv[0].c_str();
  let resolved_program_path_storage = String{heap_allocator()};

  if (let resolved_program_path = canonical_path(Path{argv[0].view()})) {
    resolved_program_path_storage = resolved_program_path->text().clone();
    application_path              = resolved_program_path_storage.c_str();
  }

  let application_path_storage = String{heap_allocator()};
  let command_line             = make_os_args(argv);

  if (is_batch_program(argv[0].view()) ||
      is_batch_program(resolved_program_path_storage.view()))
  {
    let batch_command = String{heap_allocator()};

    if (!append_batch_quoted_arg(batch_command,
                                 resolved_program_path_storage.is_empty()
                                     ? argv[0].view()
                                     : resolved_program_path_storage.view()))
    {
      return None;
    }

    for (usize argument_position = 1; argument_position < argv.count();
         argument_position++)
    {
      batch_command += ' ';
      if (!append_batch_quoted_arg(batch_command,
                                   argv[argument_position].view()))
      {
        return None;
      }
    }

    let command_processor = get_command_processor_path();

    if (!command_processor.has_value()) return None;

    application_path_storage = command_processor.take();
    application_path         = application_path_storage.c_str();

    let processor_command_line = String{heap_allocator()};

    append_windows_quoted_arg(processor_command_line,
                              application_path_storage.view());
    processor_command_line += " /e:ON /v:OFF /d /s /c \"";
    processor_command_line += batch_command;
    processor_command_line += '"';
    command_line = steal(processor_command_line);
  }

  LOG(Debug, "capturing output from '%s' with command line '%s'",
      application_path, command_line.c_str());

  STARTUPINFOW startup_info{};

  startup_info.cb         = sizeof(startup_info);
  startup_info.dwFlags    = STARTF_USESTDHANDLES;
  startup_info.hStdInput  = null_input;
  startup_info.hStdOutput = write_end;
  startup_info.hStdError  = write_end;

  PROCESS_INFORMATION process_info{};
  HANDLE              inherited_handles[] = {null_input, write_end};

  if (!create_process_utf8(StringView{application_path}, command_line.view(),
                           {}, CREATE_NO_WINDOW, nullptr, startup_info,
                           inherited_handles, 2, process_info))
  {
    return None;
  }

  /* at this point: process_info holds a created child process, and read_end
     is still owned by this function. */
  CloseHandle(process_info.hThread);
  CloseHandle(write_end);
  write_end = INVALID_HANDLE_VALUE;

  let capture = ProgramCapture{};

  capture.m_child          = process_info.hProcess;
  capture.m_output         = read_end;
  is_read_end_owned        = false;
  capture.m_deadline_nanos = monotonic_nanos() + timeout_nanos;

  return capture;
}

/* memory: appends to m_captured, which grows with the output. buffer is a
           4096 byte stack array.
   time:   at most 16 iterations of PeekNamedPipe() and ReadFile(), so at most
           65536 bytes per call. on completion, normalize_crlf_line_endings()
           makes one pass over m_captured. */
fn
ProgramCapture::step() wontthrow -> State
{
  if (m_child == KOSH_INVALID_PROCESS) return State::Failed;

  let const do_close_output = [this]() wontthrow -> void {
    CloseHandle(m_output);
    m_output = KOSH_INVALID_FD;
  };

  for (u32 step_read_count = 0;
       m_output != KOSH_INVALID_FD && step_read_count < 16; step_read_count++)
  {
    DWORD available_byte_count = 0;

    if (PeekNamedPipe(m_output, nullptr, 0, nullptr, &available_byte_count,
                      nullptr) == FALSE)
    {
      if (GetLastError() != ERROR_BROKEN_PIPE) {
        abandon();

        return State::Failed;
      }
      do_close_output();
      break;
    }

    if (available_byte_count == 0) break;

    char      buffer[4096];
    let const requested_byte_count = available_byte_count < sizeof(buffer)
                                         ? available_byte_count
                                         : sizeof(buffer);
    DWORD     read_byte_count      = 0;

    if (ReadFile(m_output, buffer, requested_byte_count, &read_byte_count,
                 nullptr) == FALSE)
    {
      if (GetLastError() != ERROR_BROKEN_PIPE) {
        abandon();

        return State::Failed;
      }
      do_close_output();
      break;
    }

    m_captured.append(StringView{buffer, static_cast<usize>(read_byte_count)});
  }

  if (WaitForSingleObject(m_child, 0) == WAIT_OBJECT_0) {
    DWORD remaining_byte_count = 0;

    if (m_output != KOSH_INVALID_FD &&
        ((PeekNamedPipe(m_output, nullptr, 0, nullptr, &remaining_byte_count,
                        nullptr) != FALSE &&
          remaining_byte_count != 0) ||
         WaitForSingleObject(m_output, 1) == WAIT_OBJECT_0))
    {
      if (monotonic_nanos() < m_deadline_nanos) return State::Running;
      abandon();

      return State::Failed;
    }
    if (m_output != KOSH_INVALID_FD) do_close_output();

    DWORD child_exit_code = 0;

    if (GetExitCodeProcess(m_child, &child_exit_code) != FALSE) {
      m_exit_status = static_cast<i32>(child_exit_code);
    }

    record_child_process_usage(m_child);
    CloseHandle(m_child);
    m_child = KOSH_INVALID_PROCESS;
    m_captured.normalize_crlf_line_endings();

    return State::Finished;
  }

  if (monotonic_nanos() >= m_deadline_nanos) {
    abandon();

    return State::Failed;
  }

  return State::Running;
}

fn
ProgramCapture::wait(u64 wait_nanos) const wontthrow -> void
{
  unused(wait_nanos);
  Sleep(1);
}

fn
ProgramCapture::abandon() wontthrow -> void
{
  if (m_output != KOSH_INVALID_FD) {
    CloseHandle(m_output);
    m_output = KOSH_INVALID_FD;
  }

  if (m_child == KOSH_INVALID_PROCESS) return;

  TerminateProcess(m_child, 1);
  WaitForSingleObject(m_child, INFINITE);
  record_child_process_usage(m_child);
  CloseHandle(m_child);
  m_child = KOSH_INVALID_PROCESS;
}

static pure fn
process_is_pid_reference(process p) wontthrow -> bool
{
  return (reinterpret_cast<uintptr_t>(p) & PROCESS_REFERENCE_MASK) ==
         PID_REFERENCE_TAG;
}

static pure fn
process_is_group_reference(process p) wontthrow -> bool
{
  return p != INVALID_HANDLE_VALUE &&
         (reinterpret_cast<uintptr_t>(p) & PROCESS_REFERENCE_MASK) ==
             PROCESS_GROUP_REFERENCE_TAG;
}

static pure fn
pid_from_reference(process p) wontthrow -> DWORD
{
  return static_cast<DWORD>(reinterpret_cast<uintptr_t>(p) >> 2u);
}

static pure fn
process_from_group_reference(process p) wontthrow -> process
{
  return reinterpret_cast<process>(reinterpret_cast<uintptr>(p) &
                                   ~PROCESS_REFERENCE_MASK);
}

fn
is_child_process() wontthrow -> bool
{
  return GetCurrentProcessId() != PARENT_SHELL_PID;
}

fn
drop_elevated_identity() wontthrow -> bool
{
  return true;
}

fn
process_id_of(process p) wontthrow -> i64
{
  if (process_is_pid_reference(p)) return pid_from_reference(p);
  if (process_is_group_reference(p)) p = process_from_group_reference(p);

  return static_cast<i64>(GetProcessId(p));
}

fn
process_group_of(process p) throws -> process
{
  HANDLE duplicate = INVALID_HANDLE_VALUE;
  if (!duplicate_handle(p, duplicate, FALSE)) {
    let       message = last_system_error_message();
    let const group   = reinterpret_cast<process>(reinterpret_cast<uintptr>(p) |
                                                  PROCESS_GROUP_REFERENCE_TAG);
    signal_process(group, 9);
    throw Error{"Could not retain the timeout process group: " + message};
  }

  return reinterpret_cast<process>(reinterpret_cast<uintptr>(duplicate) |
                                   PROCESS_GROUP_REFERENCE_TAG);
}

fn
close_process_reference(process p) wontthrow -> void
{
  if (p == nullptr || p == INVALID_HANDLE_VALUE || process_is_pid_reference(p))
  {
    return;
  }

  if (process_is_group_reference(p)) p = process_from_group_reference(p);
  CloseHandle(p);
}

fn
process_has_id(process p, i64 id) wontthrow -> bool
{
  return process_id_of(p) == id;
}

struct inherited_handle_state
{
  HANDLE handle{INVALID_HANDLE_VALUE};
  DWORD  original_flags{0};
  bool   should_restore{false};
};

static fn
make_handle_inheritable(HANDLE handle, inherited_handle_state &state) wontthrow
    -> bool
{
  if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
    return false;
  }

  DWORD flags = 0;
  if (GetHandleInformation(handle, &flags) == FALSE) return false;
  if ((flags & HANDLE_FLAG_INHERIT) != 0) return true;
  if (SetHandleInformation(handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) ==
      FALSE)
    return false;

  state.handle         = handle;
  state.original_flags = flags;
  state.should_restore = true;

  return true;
}

static fn
restore_handle_inheritance(const inherited_handle_state &state)
    wontthrow -> bool
{
  if (!state.should_restore) return true;

  return SetHandleInformation(state.handle, HANDLE_FLAG_INHERIT,
                              state.original_flags & HANDLE_FLAG_INHERIT) !=
         FALSE;
}

static fn
ensure_valid_standard_handles(STARTUPINFOW &startup_info,
                              HANDLE       &null_handle) wontthrow -> bool
{
  let const is_standard_handle_set_valid =
      startup_info.hStdInput != nullptr &&
      startup_info.hStdInput != INVALID_HANDLE_VALUE &&
      startup_info.hStdOutput != nullptr &&
      startup_info.hStdOutput != INVALID_HANDLE_VALUE &&
      startup_info.hStdError != nullptr &&
      startup_info.hStdError != INVALID_HANDLE_VALUE;
  if (is_standard_handle_set_valid) return true;

  SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  null_handle = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
                            OPEN_EXISTING, 0, nullptr);
  if (null_handle == INVALID_HANDLE_VALUE) return false;
  if (startup_info.hStdInput == nullptr ||
      startup_info.hStdInput == INVALID_HANDLE_VALUE)
  {
    startup_info.hStdInput = null_handle;
  }
  if (startup_info.hStdOutput == nullptr ||
      startup_info.hStdOutput == INVALID_HANDLE_VALUE)
  {
    startup_info.hStdOutput = null_handle;
  }
  if (startup_info.hStdError == nullptr ||
      startup_info.hStdError == INVALID_HANDLE_VALUE)
  {
    startup_info.hStdError = null_handle;
  }

  return true;
}

/* memory: every container and string is heap_allocator() storage that its
           destructor releases on return. inherited_fd_storage is at most
           UINT16_MAX bytes.
   time:   O(H^2) for the dedupe in do_add_unique_handle(), where H is
           inherited_handle_count plus the open shell fds. O(F) for the fd
           block, where F is highest_inherited_fd + 1. launch_lock is held
           across CreateProcessW(). */
static fn
create_process_utf8(StringView           application_path,
                    StringView           command_line,
                    StringView           working_directory,
                    DWORD                creation_flags,
                    LPVOID               environment_block,
                    const STARTUPINFOW  &startup_info,
                    const HANDLE        *inherited_handles,
                    usize                inherited_handle_count,
                    PROCESS_INFORMATION &process_info,
                    const ExecContext   *stage_context) throws -> bool
{
  if ((startup_info.dwFlags & STARTF_USESTDHANDLES) != 0 &&
      (startup_info.hStdInput == nullptr ||
       startup_info.hStdInput == INVALID_HANDLE_VALUE ||
       startup_info.hStdOutput == nullptr ||
       startup_info.hStdOutput == INVALID_HANDLE_VALUE ||
       startup_info.hStdError == nullptr ||
       startup_info.hStdError == INVALID_HANDLE_VALUE))
  {
    SetLastError(ERROR_INVALID_HANDLE);

    return false;
  }

  let wide_application = application_path.is_empty()
                             ? Maybe<ArrayList<wchar_t>>{}
                             : path_to_wide(application_path, heap_allocator());

  if (!application_path.is_empty() && !wide_application.has_value()) {
    return false;
  }

  let wide_command_line = utf8_to_wide(command_line, heap_allocator());

  if (!wide_command_line.has_value()) return false;

  let wide_working_directory =
      working_directory.is_empty()
          ? Maybe<ArrayList<wchar_t>>{}
          : path_to_wide(working_directory, heap_allocator());

  if (!working_directory.is_empty() && !wide_working_directory.has_value()) {
    return false;
  }

  scan_inherited_shell_fds();

  let unique_handles = ArrayList<HANDLE>{heap_allocator()};

  unique_handles.reserve(inherited_handle_count +
                         static_cast<usize>(HIGHEST_OPEN_SHELL_FD + 1));

  let const do_add_unique_handle = [&](HANDLE handle) throws {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
      return;
    }

    for (let const existing : unique_handles)
      if (existing == handle) return;

    unique_handles.push(handle);
  };

  for (usize handle_position = 0; handle_position < inherited_handle_count;
       handle_position++)
    do_add_unique_handle(inherited_handles[handle_position]);

  let const do_raise_highest_fd = [](i32 &highest, i32 target_fd) wontthrow {
    if (target_fd > highest) highest = target_fd;
  };

  i32 highest_inherited_fd = HIGHEST_OPEN_SHELL_FD;

  if (stage_context != nullptr)
    stage_context->apply_nonstandard_routing(
        [&](os::descriptor, i32 target_fd) {
          do_raise_highest_fd(highest_inherited_fd, target_fd);
        },
        [&](i32, i32 target_fd) {
          do_raise_highest_fd(highest_inherited_fd, target_fd);
        },
        [&](i32 target_fd) {
          do_raise_highest_fd(highest_inherited_fd, target_fd);
        });

  let inherited_fd_storage = ArrayList<u8>{heap_allocator()};

  if (highest_inherited_fd > 2) {
    let const inherited_fd_count = highest_inherited_fd + 1;
    let const storage_byte_count = sizeof(i32) +
                                   static_cast<usize>(inherited_fd_count) +
                                   sizeof(intptr_t) * inherited_fd_count;

    if (storage_byte_count > UINT16_MAX) {
      SetLastError(ERROR_TOO_MANY_OPEN_FILES);

      return false;
    }

    inherited_fd_storage.reserve(storage_byte_count);

    for (usize byte_position = 0; byte_position < storage_byte_count;
         byte_position++)
      inherited_fd_storage.push(0);

    __builtin_memcpy(inherited_fd_storage.begin(), &inherited_fd_count,
                     sizeof(inherited_fd_count));

    let *flags   = inherited_fd_storage.begin() + sizeof(inherited_fd_count);
    let *handles = flags + inherited_fd_count;

    let const do_place_inherited_fd = [&](i32 shell_fd, HANDLE handle) wontthrow {
      if (shell_fd < 0 || shell_fd >= inherited_fd_count) {
        return;
      }

      let const handle_value = reinterpret_cast<intptr_t>(handle);
      __builtin_memcpy(handles + sizeof(handle_value) * shell_fd, &handle_value,
                       sizeof(handle_value));
      flags[shell_fd] =
          (handle == nullptr || handle == INVALID_HANDLE_VALUE) ? 0 : 1;
    };

    let const do_read_inherited_fd = [&](i32 shell_fd) wontthrow -> HANDLE {
      if (shell_fd < 0 || shell_fd >= inherited_fd_count) {
        return INVALID_HANDLE_VALUE;
      }

      intptr_t handle_value = 0;
      __builtin_memcpy(&handle_value, handles + sizeof(handle_value) * shell_fd,
                       sizeof(handle_value));

      return reinterpret_cast<HANDLE>(handle_value);
    };

    for (i32 shell_fd = 0; shell_fd < inherited_fd_count; shell_fd++)
      do_place_inherited_fd(shell_fd, is_shell_fd_close_on_exec(shell_fd)
                                          ? INVALID_HANDLE_VALUE
                                          : descriptor_for_shell_fd(shell_fd));

    if ((startup_info.dwFlags & STARTF_USESTDHANDLES) != 0) {
      do_place_inherited_fd(0, startup_info.hStdInput);
      do_place_inherited_fd(1, startup_info.hStdOutput);
      do_place_inherited_fd(2, startup_info.hStdError);
    }

    /* with 3>out 4>&3 3>&-, slot 4 keeps the handle after slot 3 is cleared.
       each duplication reads the table as earlier actions left it. */
    if (stage_context != nullptr)
      stage_context->apply_nonstandard_routing(
          [&](os::descriptor file_fd, i32 target_fd) {
            do_place_inherited_fd(target_fd, file_fd);
          },
          [&](i32 dup_from_fd, i32 target_fd) {
            do_place_inherited_fd(target_fd, do_read_inherited_fd(dup_from_fd));
          },
          [&](i32 target_fd) {
            do_place_inherited_fd(target_fd, INVALID_HANDLE_VALUE);
          });

    for (i32 shell_fd = 0; shell_fd < inherited_fd_count; shell_fd++)
      if (flags[shell_fd] != 0)
        do_add_unique_handle(do_read_inherited_fd(shell_fd));
  }

  /* the inheritance flag belongs to each handle, so two launches that list the
     same handle race on it: one restore can clear the flag while the other
     CreateProcessW() is pending. launch_lock covers the marks, the create, and
     the restore. */
  static SRWLOCK launch_lock = SRWLOCK_INIT;

  AcquireSRWLockExclusive(&launch_lock);
  defer { ReleaseSRWLockExclusive(&launch_lock); };

  let inheritance_states = ArrayList<inherited_handle_state>{heap_allocator()};

  inheritance_states.reserve(unique_handles.count());

  for (usize handle_position = 0; handle_position < unique_handles.count();
       handle_position++)
    inheritance_states.push(inherited_handle_state{});

  usize inheritable_handle_count = 0;
  DWORD preserved_error          = ERROR_SUCCESS;
  bool  did_restore_inheritance  = false;

  defer {
    if (!did_restore_inheritance) {
      for (usize restore_position = 0;
           restore_position < inheritable_handle_count; restore_position++)
      {
        if (!restore_handle_inheritance(inheritance_states[restore_position]) &&
            preserved_error == ERROR_SUCCESS)
        {
          preserved_error = GetLastError();
        }
      }
    }
    if (preserved_error != ERROR_SUCCESS) SetLastError(preserved_error);
  };

  for (usize handle_position = 0; handle_position < unique_handles.count();
       handle_position++)
  {
    if (!make_handle_inheritable(unique_handles[handle_position],
                                 inheritance_states[handle_position]))
    {
      preserved_error = GetLastError();

      return false;
    }

    inheritable_handle_count = handle_position + 1;
  }

  SIZE_T                       attribute_byte_count = 0;
  LPPROC_THREAD_ATTRIBUTE_LIST attribute_list       = nullptr;
  ArrayList<u8>                attribute_storage{heap_allocator()};
  STARTUPINFOEXW               extended_startup{};

  extended_startup.StartupInfo.cb          = unique_handles.is_empty()
                                                 ? sizeof(STARTUPINFOW)
                                                 : sizeof(extended_startup);
  extended_startup.StartupInfo.dwFlags     = startup_info.dwFlags;
  extended_startup.StartupInfo.wShowWindow = startup_info.wShowWindow;
  extended_startup.StartupInfo.hStdInput   = startup_info.hStdInput;
  extended_startup.StartupInfo.hStdOutput  = startup_info.hStdOutput;
  extended_startup.StartupInfo.hStdError   = startup_info.hStdError;

  if (!inherited_fd_storage.is_empty()) {
    extended_startup.StartupInfo.cbReserved2 =
        static_cast<WORD>(inherited_fd_storage.count());
    extended_startup.StartupInfo.lpReserved2 = inherited_fd_storage.begin();
  }

  bool is_attribute_list_initialized = false;

  defer {
    if (is_attribute_list_initialized)
      DeleteProcThreadAttributeList(attribute_list);
  };

  if (!unique_handles.is_empty()) {
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_byte_count);
    if (attribute_byte_count == 0) {
      preserved_error = GetLastError();

      return false;
    }
    attribute_storage.reserve(static_cast<usize>(attribute_byte_count));
    attribute_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(
        attribute_storage.begin());
    if (InitializeProcThreadAttributeList(attribute_list, 1, 0,
                                          &attribute_byte_count) == FALSE)
    {
      preserved_error = GetLastError();

      return false;
    }
    is_attribute_list_initialized = true;
    if (UpdateProcThreadAttribute(
            attribute_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            unique_handles.begin(), sizeof(HANDLE) * unique_handles.count(),
            nullptr, nullptr) == FALSE)
    {
      preserved_error = GetLastError();

      return false;
    }
    extended_startup.lpAttributeList = attribute_list;
    creation_flags |= EXTENDED_STARTUPINFO_PRESENT;
  }

  /* at this point: launch_lock is held, every entry of unique_handles has
     HANDLE_FLAG_INHERIT set, and attribute_list lists unique_handles when that
     list is not empty. */
  PROCESS_LAUNCH_COUNTS.fork_count++;
  PROCESS_LAUNCH_COUNTS.exec_count++;

  let const did_create =
      CreateProcessW(
          wide_application.has_value() ? wide_application->begin() : nullptr,
          wide_command_line->begin(), nullptr, nullptr,
          !unique_handles.is_empty(), creation_flags, environment_block,
          wide_working_directory.has_value() ? wide_working_directory->begin()
                                             : nullptr,
          &extended_startup.StartupInfo, &process_info) != FALSE;
  if (!did_create) preserved_error = GetLastError();

  DWORD restoration_error = ERROR_SUCCESS;

  for (usize restore_position = 0; restore_position < inheritable_handle_count;
       restore_position++)
    if (!restore_handle_inheritance(inheritance_states[restore_position]) &&
        restoration_error == ERROR_SUCCESS)
    {
      restoration_error = GetLastError();
    }

  did_restore_inheritance = true;

  if (restoration_error == ERROR_SUCCESS) return did_create;

  if (did_create) {
    TerminateProcess(process_info.hProcess, 127);
    WaitForSingleObject(process_info.hProcess, INFINITE);
    CloseHandle(process_info.hThread);
    CloseHandle(process_info.hProcess);
    process_info = PROCESS_INFORMATION{};
  }

  preserved_error = restoration_error;

  return false;
}

static fn
timeout_job_name(HANDLE process_handle, char (&name)[64]) wontthrow -> bool
{
  FILETIME creation_time;
  FILETIME exit_time;
  FILETIME kernel_time;
  FILETIME user_time;
  if (GetProcessTimes(process_handle, &creation_time, &exit_time, &kernel_time,
                      &user_time) == FALSE)
    return false;

  let const creation_ticks = filetime_ticks(creation_time);
  ::snprintf(name, sizeof(name), "kosh-timeout-%lu-%llu",
             static_cast<unsigned long>(GetProcessId(process_handle)),
             static_cast<unsigned long long>(creation_ticks));

  return true;
}

enum class timeout_job_lifetime : u8
{
  DescendantOwned,
  LeaderOwned,
};

static fn
attach_timeout_job(const PROCESS_INFORMATION &process_info,
                   timeout_job_lifetime       lifetime) throws -> void
{
  char job_name[64];
  if (!timeout_job_name(process_info.hProcess, job_name))
    throw Error{last_system_error_message()};
  let const job = CreateJobObjectA(nullptr, job_name);
  if (job == nullptr) throw Error{last_system_error_message()};
  defer { CloseHandle(job); };
  if (GetLastError() == ERROR_ALREADY_EXISTS)
    throw Error{"timeout job already exists"};

  if (lifetime == timeout_job_lifetime::LeaderOwned) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limits{};
    job_limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                &job_limits, sizeof(job_limits)) == FALSE)
      throw Error{last_system_error_message()};
  }

  if (AssignProcessToJobObject(job, process_info.hProcess) == FALSE)
    throw Error{last_system_error_message()};

  /* at this point: job is a new job object, and process_info.hProcess is
     assigned to it. */
  HANDLE child_job_handle = nullptr;
  if (DuplicateHandle(GetCurrentProcess(), job, process_info.hProcess,
                      &child_job_handle, 0,
                      lifetime == timeout_job_lifetime::DescendantOwned,
                      DUPLICATE_SAME_ACCESS) == FALSE)
    throw Error{last_system_error_message()};
}

static pure fn
is_batch_program(StringView path) wontthrow -> bool
{
  usize name_length = path.length;

  while (name_length > 0 &&
         (path[name_length - 1] == '.' || path[name_length - 1] == ' '))
  {
    name_length--;
  }

  if (name_length < 4) return false;
  let const suffix = path.substring_of_length(name_length - 4, 4);
  let const first  = utils::ascii_to_lower(suffix[1]);
  let const second = utils::ascii_to_lower(suffix[2]);
  let const third  = utils::ascii_to_lower(suffix[3]);

  if (suffix[0] != '.') return false;

  return (first == 'b' && second == 'a' && third == 't') ||
         (first == 'c' && second == 'm' && third == 'd');
}

static fn
append_batch_quoted_arg(String &out, StringView arg) throws -> bool
{
  constexpr StringView UNQUOTED_SYMBOLS{"#$*+-./:?@\\_"};

  bool should_quote_arg = arg.is_empty() || arg[arg.count() - 1] == '\\';

  for (usize i = 0; i < arg.count(); i++) {
    let const c = static_cast<unsigned char>(arg[i]);

    if (c == '\0' || c == '\n') {
      return false;
    }

    let const is_safe_character =
        c >= 0x80 || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
        (c >= 'A' && c <= 'Z') ||
        UNQUOTED_SYMBOLS.find_character(static_cast<char>(c)).has_value();

    if (!is_safe_character) should_quote_arg = true;
  }

  if (should_quote_arg) out += '"';

  usize backslash_count = 0;

  for (usize i = 0; i < arg.count(); i++) {
    let const c = arg[i];

    if (c == '\\') {
      backslash_count++;
    } else {
      if (c == '"') {
        for (usize k = 0; k < backslash_count; k++)
          out += '\\';

        out += '"';
      } else if (c == '%' || c == '\r') {
        out.append(StringView{"%%cd:~,"});
      }

      backslash_count = 0;
    }

    out += c;
  }

  if (should_quote_arg) {
    for (usize k = 0; k < backslash_count; k++)
      out += '\\';

    out += '"';
  }

  return true;
}

static fn
get_command_processor_path() throws -> Maybe<String>
{
  wchar_t   directory[MAX_PATH];
  let const directory_length = GetSystemDirectoryW(directory, MAX_PATH);

  if (directory_length == 0) return None;

  if (directory_length >= MAX_PATH) {
    SetLastError(ERROR_FILENAME_EXCED_RANGE);

    return None;
  }

  let path = wide_to_utf8(directory, static_cast<usize>(directory_length),
                          heap_allocator());

  if (!path.has_value()) return None;

  path->append(StringView{"\\cmd.exe"});

  return path;
}

/* take_spawn_failure_status() takes the status of the most recent failed
   spawn. */
static Maybe<i32> SPAWN_FAILURE_STATUS{};

/* memory: the returned process handle belongs to the caller, which closes it.
           ec file descriptors close on return unless the script fallback takes
           them. command line and path strings are heap_allocator() storage.
   time:   O(argument bytes) to build and convert the command line. one
           create_process_utf8() call, which takes launch_lock. */
fn
execute_program(ExecContext                     &ec,
                const program_execution_options &options) throws
    -> process
{
  SPAWN_FAILURE_STATUS = None;

  let const should_allow_script_fallback =
      options.fallback == script_fallback_policy::Allow;
  let const should_create_new_process_group =
      options.process_group == process_group_mode::New ||
      options.process_group == process_group_mode::NewBackground ||
      options.process_group == process_group_mode::NewLeaderOwned;
  let const should_attach_timeout_job =
      should_create_new_process_group &&
      options.process_group != process_group_mode::NewBackground;
  let const job_lifetime =
      options.process_group == process_group_mode::NewLeaderOwned
          ? timeout_job_lifetime::LeaderOwned
          : timeout_job_lifetime::DescendantOwned;
  let const should_hand_off_controlling_terminal_before_start =
      options.handoff == terminal_handoff::BeforeStart;
  let const should_start_suspended =
      should_attach_timeout_job ||
      should_hand_off_controlling_terminal_before_start;
  LOG(Debug, "spawning '%s' with %zu arguments", ec.program_path().c_str(),
      ec.args().count());

  bool did_hand_handles_to_fallback = false;
  defer {
    if (!did_hand_handles_to_fallback) ec.close_fds();
  };

  let    application_path = ec.program_path().c_str();
  String resolved_program_path_storage{heap_allocator()};
  if (let resolved_program_path = canonical_path(ec.program_path())) {
    resolved_program_path_storage = resolved_program_path->text().clone();
    application_path              = resolved_program_path_storage.c_str();
  }

  String      application_path_storage{heap_allocator()};
  String      working_directory_storage{heap_allocator()};
  const char *working_directory = nullptr;
  String      command_line      = make_os_args(ec.args());
  if (is_batch_program(ec.program_path().view()) ||
      is_batch_program(resolved_program_path_storage.view()))
  {
    let batch_command = String{heap_allocator()};

    if (!append_batch_quoted_arg(batch_command,
                                 resolved_program_path_storage.is_empty()
                                     ? ec.program_path().view()
                                     : resolved_program_path_storage.view()))
    {
      throw Error{"A batch file path cannot contain a newline or NUL"};
    }

    for (usize argument_index = 1; argument_index < ec.args().count();
         argument_index++)
    {
      batch_command += ' ';
      if (!append_batch_quoted_arg(batch_command,
                                   ec.args()[argument_index].view()))
      {
        throw Error{"A batch file argument cannot contain a newline or NUL"};
      }
    }

    let command_processor = get_command_processor_path();

    if (!command_processor.has_value())
      throw Error{"Unable to locate cmd.exe: " + last_system_error_message()};

    application_path_storage   = command_processor.take();
    application_path           = application_path_storage.c_str();
    let processor_command_line = String{heap_allocator()};
    append_windows_quoted_arg(processor_command_line,
                              application_path_storage.view());
    processor_command_line += " /e:ON /v:OFF /d /s /c \"";
    processor_command_line += batch_command;
    processor_command_line += '"';
    command_line = steal(processor_command_line);

    let const current_directory      = read_current_directory();
    let       current_directory_text = current_directory.view();
    if (current_directory_text.length >= 7 &&
        current_directory_text.starts_with(StringView{"\\\\?\\"}) &&
        current_directory_text[5] == ':' &&
        is_directory_separator(current_directory_text[6]))
    {
      current_directory_text = current_directory_text.substring(4);
      working_directory_storage.append(current_directory_text);
      working_directory = working_directory_storage.c_str();
    }
  }

  PROCESS_INFORMATION process_info{};
  STARTUPINFOW        startup_info{};

  startup_info.cb         = sizeof(startup_info);
  startup_info.hStdInput  = ec.in_fd.value_or(GetStdHandle(STD_INPUT_HANDLE));
  startup_info.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
  startup_info.hStdError  = GetStdHandle(STD_ERROR_HANDLE);

  ec.apply_output_routing(
      [&]() {
        if (ec.out_fd) startup_info.hStdOutput = *ec.out_fd;
      },
      [&]() {
        if (ec.err_fd) startup_info.hStdError = *ec.err_fd;
      },
      [&]() { startup_info.hStdError = startup_info.hStdOutput; },
      [&]() { startup_info.hStdOutput = startup_info.hStdError; });

  let const has_command_redirection =
      ec.in_fd.has_value() || ec.out_fd.has_value() || ec.err_fd.has_value() ||
      ec.should_duplicate_error_to_output ||
      ec.should_duplicate_output_to_error;
  let const should_use_standard_handles =
      has_command_redirection || !is_fd_a_tty(startup_info.hStdInput) ||
      !is_fd_a_tty(startup_info.hStdOutput) ||
      !is_fd_a_tty(startup_info.hStdError);

  HANDLE null_handle = INVALID_HANDLE_VALUE;
  defer {
    if (null_handle != INVALID_HANDLE_VALUE) CloseHandle(null_handle);
  };
  if (should_use_standard_handles) {
    if (!ensure_valid_standard_handles(startup_info, null_handle))
      throw ErrorWithLocation{ec.source_location(),
                              last_system_error_message()};

    startup_info.dwFlags = STARTF_USESTDHANDLES;
  }

  wchar_t empty_environment_block[] = {L'\0', L'\0'};
  LPVOID  environment_block =
      ec.should_use_empty_environment ? empty_environment_block : nullptr;

  DWORD creation_flags =
      should_create_new_process_group ? CREATE_NEW_PROCESS_GROUP : 0;
  if (should_start_suspended) creation_flags |= CREATE_SUSPENDED;
  if (ec.should_use_empty_environment)
    creation_flags |= CREATE_UNICODE_ENVIRONMENT;

  HANDLE inherited_handles[] = {startup_info.hStdInput, startup_info.hStdOutput,
                                startup_info.hStdError};
  let const inherited_handle_count = should_use_standard_handles ? 3 : 0;
  if (!create_process_utf8(
          StringView{application_path}, command_line.view(),
          working_directory != nullptr ? StringView{working_directory}
                                       : StringView{},
          creation_flags, environment_block, startup_info, inherited_handles,
          inherited_handle_count, process_info, &ec))
  {
    if (should_allow_script_fallback && GetLastError() == ERROR_BAD_EXE_FORMAT)
    {
      if (!resolved_program_path_storage.is_empty())
        ec.set_program_path(Path{resolved_program_path_storage.view()});
      did_hand_handles_to_fallback = true;

      return KOSH_INVALID_PROCESS;
    }

    let const spawn_error = GetLastError();

    SPAWN_FAILURE_STATUS = spawn_error == ERROR_FILE_NOT_FOUND ||
                                   spawn_error == ERROR_PATH_NOT_FOUND
                               ? 127
                               : 126;

    let error =
        ErrorWithLocation{ec.source_location(), last_system_error_message()};

    error.set_command_status(*SPAWN_FAILURE_STATUS);
    throw error;
  }

  /* at this point: process_info holds a created child process, and no fallback
     has taken the descriptors, so ec.close_fds() runs on return. */
  /* the child starts suspended when a timeout job is attached, so it cannot
     create descendants before attach_timeout_job() assigns it to the job. */
  if (should_attach_timeout_job) {
    try {
      attach_timeout_job(process_info, job_lifetime);
    } catch (const ErrorBase &error) {
      TerminateProcess(process_info.hProcess, 1);
      CloseHandle(process_info.hProcess);
      CloseHandle(process_info.hThread);
      relocate_error(error, ec.source_location());
    } catch (...) {
      TerminateProcess(process_info.hProcess, 1);
      CloseHandle(process_info.hProcess);
      CloseHandle(process_info.hThread);
      throw;
    }
  }
  if (should_hand_off_controlling_terminal_before_start)
    give_controlling_terminal_to(process_info.hProcess);
  if (should_start_suspended) {
    if (ResumeThread(process_info.hThread) == static_cast<DWORD>(-1)) {
      let const message = last_system_error_message();
      TerminateProcess(process_info.hProcess, 1);
      CloseHandle(process_info.hProcess);
      CloseHandle(process_info.hThread);
      throw ErrorWithLocation{ec.source_location(), steal(message)};
    }
  }

  CloseHandle(process_info.hThread);

  return process_info.hProcess;
}

static fn
spawn_subshell_stage(StringView                   source,
                     Maybe<descriptor>            in_fd,
                     Maybe<descriptor>            out_fd,
                     Maybe<descriptor>            err_fd,
                     bool                         should_trace_sources,
                     const child_evaluator_state &evaluator,
                     process_group_mode           process_group) throws
    -> Maybe<process>;

fn
get_startup_random() wontthrow -> u64
{
  u64 value = 0;

  if (RtlGenRandom(&value, sizeof(value)) == FALSE) value = 0;

  return value ^ static_cast<u64>(reinterpret_cast<uintptr>(&value));
}

fn
get_system_random_u32() throws -> u32
{
  u32 value;

  if (RtlGenRandom(&value, sizeof(value)) == FALSE) {
    throw Error{"Unable to read from the system random source"};
  }

  return value;
}

static fn
make_internal_pipe_path() throws -> String
{
  u8 random_bytes[16];
  if (RtlGenRandom(random_bytes, sizeof(random_bytes)) == FALSE)
    throw Error{"Unable to build the name of an internal pipe: " +
                last_system_error_message()};

  let path = String{heap_allocator(), "\\\\.\\pipe\\kosh-"};
  path += String::from(GetCurrentProcessId(), heap_allocator()) + "-" +
          String::from(InterlockedIncrement(&INTERNAL_PIPE_SEQUENCE),
                       heap_allocator()) +
          "-";
  constexpr char HEX_DIGITS[] = "0123456789abcdef";

  for (let const byte : random_bytes) {
    path.push(HEX_DIGITS[byte >> 4]);
    path.push(HEX_DIGITS[byte & 0xf]);
  }

  return path;
}

static fn
append_subshell_transport_u64(String &output, u64 value) throws -> void
{
  for (usize byte_position = 0; byte_position < sizeof(value); byte_position++)
    output.push(static_cast<char>((value >> (byte_position * 8U)) & 0xffU));
}

/* memory: the returned String belongs to the caller. each duplicated process
           handle is open in child.
   time:   O(payload bytes + source origin bytes) to copy, then one
           DuplicateHandle() per entry of bootstrap.processes that is not a pid
           reference. */
static fn
make_subshell_transport(const SubshellBootstrap &bootstrap,
                        process                  child) throws -> Maybe<String>
{
  let const header = SubshellTransportHeader::from_bootstrap(bootstrap);
  if (!header.has_value()) return koshka::None;

  let transport = String{heap_allocator()};
  header->encode(transport);
  transport.append(bootstrap.payload.view());
  transport.append(bootstrap.source_origin.view());

  for (let const inherited_process : bootstrap.processes) {
    if (inherited_process == nullptr ||
        inherited_process == INVALID_HANDLE_VALUE)
    {
      return koshka::None;
    }

    HANDLE  source_process = inherited_process;
    uintptr process_tag    = 0;
    if (process_is_pid_reference(inherited_process)) {
      append_subshell_transport_u64(
          transport,
          static_cast<u64>(reinterpret_cast<uintptr>(inherited_process)));
      continue;
    }
    if (process_is_group_reference(inherited_process)) {
      source_process = process_from_group_reference(inherited_process);
      process_tag    = PROCESS_GROUP_REFERENCE_TAG;
    }
    HANDLE duplicated_process = INVALID_HANDLE_VALUE;
    if (DuplicateHandle(GetCurrentProcess(), source_process, child,
                        &duplicated_process, 0, FALSE,
                        DUPLICATE_SAME_ACCESS) == FALSE)
    {
      return koshka::None;
    }
    let const child_process_value =
        reinterpret_cast<uintptr>(duplicated_process) | process_tag;
    append_subshell_transport_u64(transport,
                                  static_cast<u64>(child_process_value));
  }

  return transport;
}

/* memory: wide_path releases its heap_allocator() storage on return.
   time:   connection polling checks a 5000 ms deadline and child exit.
           WaitNamedPipeW() waits up to 50 ms per attempt, and failed attempts
           sleep 1 ms. after connecting, write_all() sends content synchronously
           without a deadline. */
static fn
send_internal_pipe(StringView path,
                   StringView content,
                   process    child) throws -> bool
{
  let const wide_path = utf8_to_wide(path, heap_allocator());
  if (!wide_path.has_value()) return false;
  let const deadline_milliseconds = GetTickCount64() + 5000;

  for (;;) {
    if (WaitNamedPipeW(wide_path->begin(), 50) != FALSE) {
      let const client = CreateFileW(wide_path->begin(), GENERIC_WRITE, 0,
                                     nullptr, OPEN_EXISTING, 0, nullptr);
      if (client == INVALID_HANDLE_VALUE) return false;

      ULONG server_process_id = 0;
      if (GetNamedPipeServerProcessId(client, &server_process_id) == FALSE ||
          server_process_id != GetProcessId(child))
      {
        CloseHandle(client);

        return false;
      }

      let const was_written = write_all(client, content.data, content.length);
      CloseHandle(client);

      return was_written;
    }
    if (WaitForSingleObject(child, 0) == WAIT_OBJECT_0) return false;
    if (GetTickCount64() >= deadline_milliseconds) return false;
    Sleep(1);
  }
}

static constexpr usize     SUBSTITUTION_RELAY_CLIENT_COUNT         = 64;
static constexpr usize     SUBSTITUTION_RELAY_SPARE_LISTENER_COUNT = 4;
static constexpr usize     SUBSTITUTION_RELAY_WRITE_COUNT          = 16;
static constexpr u64       SUBSTITUTION_RELAY_RING_BYTES           = 262144;
static constexpr u64       SUBSTITUTION_RELAY_CHUNK_BYTES          = 65536;
static constexpr DWORD     SUBSTITUTION_RELAY_CLIENT_BYTES         = 4096;
static constexpr DWORD     SUBSTITUTION_RELAY_INBOUND_BYTES        = 65536;
static constexpr DWORD     SUBSTITUTION_RELAY_BODY_BYTES           = 262144;
static constexpr usize     SUBSTITUTION_RELAY_PATH_LENGTH          = 128;
static constexpr ULONG_PTR SUBSTITUTION_RELAY_FINISH_KEY           = 1;
static constexpr DWORD     SUBSTITUTION_RELAY_FINISH_WAIT_MS       = 5000;
static constexpr u64       SUBSTITUTION_RELAY_OFFER_TURN_MS        = 20;

enum class relay_client_state : u8
{
  Closed,
  Idle,
  Listening,
  Connected,
  Offering,
  Active,
  Closing,
};

enum class relay_operation_kind : u8
{
  Connect,
  Read,
  Transfer,
  Write,
  BodyRead,
};

struct relay_operation
{
  OVERLAPPED           overlapped{};
  relay_operation_kind kind{relay_operation_kind::Read};
  bool                 is_pending{false};
  bool                 was_immediate{false};
  usize                owner{0};
};

/* the completion port returns the address of the embedded OVERLAPPED. */
static_assert(offsetof(relay_operation, overlapped) == 0);

struct substitution_relay_client
{
  HANDLE             pipe{INVALID_HANDLE_VALUE};
  relay_operation    link{};
  relay_operation    transfer{};
  u64                offer_position{0};
  u64                sequence{0};
  DWORD              held_byte_count{0};
  relay_client_state state{relay_client_state::Closed};
  char               bytes[SUBSTITUTION_RELAY_CLIENT_BYTES];
};

struct substitution_relay_write
{
  relay_operation operation{};
  u64             start{0};
  u64             end{0};
  DWORD           transferred_byte_count{0};
  bool            is_done{false};
  bool            did_succeed{false};
};

struct substitution_relay
{
  wchar_t                   path[SUBSTITUTION_RELAY_PATH_LENGTH]{};
  wchar_t                   body_path[SUBSTITUTION_RELAY_PATH_LENGTH]{};
  HANDLE                    port{nullptr};
  HANDLE                    body{INVALID_HANDLE_VALUE};
  HANDLE                    listeners_closed{nullptr};
  relay_operation           body_read{};
  thread                    worker{};
  u64                       head{0};
  u64                       posted{0};
  u64                       tail{0};
  u64                       next_sequence{0};
  u64                       offer_turn_end_ms{0};
  usize                     active_client{SUBSTITUTION_RELAY_CLIENT_COUNT};
  usize                     offering_client{SUBSTITUTION_RELAY_CLIENT_COUNT};
  usize                     next_offer_client{0};
  usize                     oldest_write{0};
  usize                     write_count{0};
  bool                      is_command_writes{false};
  bool                      is_finishing{false};
  bool                      is_body_finished{false};
  bool                      is_bulk{false};
  bool                      has_active_failed{false};
  bool                      was_offer_withdrawn{false};
  substitution_relay_client clients[SUBSTITUTION_RELAY_CLIENT_COUNT];
  substitution_relay_write  writes[SUBSTITUTION_RELAY_WRITE_COUNT];
  char                      ring[SUBSTITUTION_RELAY_RING_BYTES];
};

static fn
copy_relay_pipe_name(StringView name,
                     wchar_t (&output)[SUBSTITUTION_RELAY_PATH_LENGTH])
    wontthrow
    -> bool
{
  if (name.length >= SUBSTITUTION_RELAY_PATH_LENGTH) return false;

  for (usize position = 0; position < name.length; position++)
    output[position] = static_cast<wchar_t>(static_cast<u8>(name[position]));

  output[name.length] = L'\0';

  return true;
}

static fn
create_relay_instance(const substitution_relay &relay, bool is_first) wontthrow
    -> HANDLE
{
  let const access =
      relay.is_command_writes ? PIPE_ACCESS_DUPLEX : PIPE_ACCESS_INBOUND;
  let const first_flag =
      is_first ? static_cast<DWORD>(FILE_FLAG_FIRST_PIPE_INSTANCE) : 0;
  let const inbound_byte_count = relay.is_command_writes
                                     ? SUBSTITUTION_RELAY_CLIENT_BYTES
                                     : SUBSTITUTION_RELAY_INBOUND_BYTES;
  let const pipe               = create_private_pipe(
      relay.path, access | FILE_FLAG_OVERLAPPED | first_flag,
      PIPE_UNLIMITED_INSTANCES, 0, inbound_byte_count);
  if (pipe == INVALID_HANDLE_VALUE) return pipe;

  if (CreateIoCompletionPort(pipe, relay.port, 0, 0) == nullptr) {
    let const error = GetLastError();
    CloseHandle(pipe);
    SetLastError(error);

    return INVALID_HANDLE_VALUE;
  }

  /* at this point: pipe is an overlapped instance that completes through
     relay.port. */
  return pipe;
}

static fn
note_relay_operation(relay_operation &operation, BOOL was_started) wontthrow
    -> bool
{
  operation.was_immediate = was_started != FALSE;
  operation.is_pending =
      was_started != FALSE || GetLastError() == ERROR_IO_PENDING;

  return operation.is_pending;
}

static fn
prepare_relay_operation(relay_operation     &operation,
                        relay_operation_kind kind,
                        usize                owner) wontthrow -> OVERLAPPED *
{
  operation       = relay_operation{};
  operation.kind  = kind;
  operation.owner = owner;

  return &operation.overlapped;
}

static fn
relay_client_is_busy(const substitution_relay &relay, usize position) wontthrow
    -> bool
{
  let const &client = relay.clients[position];
  if (client.link.is_pending || client.transfer.is_pending) {
    return true;
  }

  return relay.active_client == position && relay.write_count > 0;
}

static fn
close_relay_client(substitution_relay_client &client) wontthrow -> void
{
  if (client.state == relay_client_state::Closed ||
      client.state == relay_client_state::Closing)
  {
    return;
  }

  if (client.pipe != INVALID_HANDLE_VALUE) CancelIoEx(client.pipe, nullptr);
  client.state = relay_client_state::Closing;
}

static fn
reap_relay_clients(substitution_relay &relay) wontthrow -> void
{
  for (usize position = 0; position < SUBSTITUTION_RELAY_CLIENT_COUNT;
       position++)
  {
    let &client = relay.clients[position];
    if (client.state != relay_client_state::Closing ||
        relay_client_is_busy(relay, position))
    {
      continue;
    }

    CloseHandle(client.pipe);
    client.pipe  = INVALID_HANDLE_VALUE;
    client.state = relay_client_state::Closed;
    if (relay.active_client != position) continue;

    relay.active_client     = SUBSTITUTION_RELAY_CLIENT_COUNT;
    relay.posted            = relay.head;
    relay.is_bulk           = false;
    relay.has_active_failed = false;
  }
}

static fn
start_relay_client_read(substitution_relay &relay, usize position) wontthrow
    -> void
{
  let      &client     = relay.clients[position];
  let const overlapped = prepare_relay_operation(
      client.link, relay_operation_kind::Read, position);
  let const was_started =
      ReadFile(client.pipe, client.bytes, SUBSTITUTION_RELAY_CLIENT_BYTES,
               nullptr, overlapped);
  if (!note_relay_operation(client.link, was_started)) {
    close_relay_client(client);
  }
}

static fn
accept_relay_client(substitution_relay &relay, usize position) wontthrow -> void
{
  let &client            = relay.clients[position];
  client.state           = relay_client_state::Connected;
  client.sequence        = relay.next_sequence++;
  client.held_byte_count = 0;
  start_relay_client_read(relay, position);
}

static fn
start_relay_listen(substitution_relay &relay, usize position) wontthrow -> void
{
  let      &client     = relay.clients[position];
  let const overlapped = prepare_relay_operation(
      client.link, relay_operation_kind::Connect, position);
  let const was_started = ConnectNamedPipe(client.pipe, overlapped);
  let const error       = GetLastError();
  if (note_relay_operation(client.link, was_started)) {
    client.state = relay_client_state::Listening;

    return;
  }

  if (error == ERROR_PIPE_CONNECTED || error == ERROR_NO_DATA) {
    accept_relay_client(relay, position);

    return;
  }

  close_relay_client(client);
}

static fn
ensure_relay_listeners(substitution_relay &relay) wontthrow -> void
{
  if (relay.is_finishing) return;

  usize listener_count = 0;

  for (usize position = 0; position < SUBSTITUTION_RELAY_CLIENT_COUNT;
       position++)
  {
    let &client = relay.clients[position];
    if (client.state == relay_client_state::Idle)
      start_relay_listen(relay, position);
    if (client.state == relay_client_state::Listening) listener_count++;
  }

  for (usize position = 0; position < SUBSTITUTION_RELAY_CLIENT_COUNT;
       position++)
  {
    if (listener_count >= SUBSTITUTION_RELAY_SPARE_LISTENER_COUNT) return;

    let &client = relay.clients[position];
    if (client.state != relay_client_state::Closed) continue;

    client.pipe = create_relay_instance(relay, false);
    if (client.pipe == INVALID_HANDLE_VALUE) return;

    client.state = relay_client_state::Idle;
    start_relay_listen(relay, position);
    if (client.state == relay_client_state::Listening) listener_count++;
  }
}

static fn
start_relay_finish(substitution_relay &relay) wontthrow -> void
{
  relay.is_finishing = true;

  for (let &client : relay.clients) {
    if (client.state == relay_client_state::Idle) close_relay_client(client);
    if (client.state == relay_client_state::Listening)
      CancelIoEx(client.pipe, &client.link.overlapped);
  }
}

static fn
finish_relay_connect(substitution_relay &relay,
                     usize               position,
                     DWORD               error) wontthrow -> void
{
  let &client = relay.clients[position];
  if (client.state != relay_client_state::Listening) return;

  if (error != ERROR_SUCCESS && error != ERROR_PIPE_CONNECTED &&
      error != ERROR_NO_DATA)
  {
    close_relay_client(client);

    return;
  }
  /* at this point: client is Listening, and error is ERROR_SUCCESS,
     ERROR_PIPE_CONNECTED, or ERROR_NO_DATA. */

  accept_relay_client(relay, position);
}

static fn
start_relay_body_write(substitution_relay &relay,
                       usize               position,
                       DWORD               byte_count) wontthrow -> void
{
  let      &client     = relay.clients[position];
  let const overlapped = prepare_relay_operation(
      client.transfer, relay_operation_kind::Transfer, position);
  let const was_started =
      WriteFile(relay.body, client.bytes, byte_count, nullptr, overlapped);
  if (note_relay_operation(client.transfer, was_started)) return;

  relay.is_body_finished = true;
  close_relay_client(client);
}

static fn
finish_relay_client_read(substitution_relay &relay,
                         usize               position,
                         DWORD               byte_count,
                         DWORD               error) wontthrow -> void
{
  let &client = relay.clients[position];
  if (client.state == relay_client_state::Closing) return;

  if (error != ERROR_SUCCESS) {
    close_relay_client(client);

    return;
  }

  if (relay.is_command_writes || byte_count == 0) {
    start_relay_client_read(relay, position);

    return;
  }

  if (relay.is_body_finished) {
    close_relay_client(client);

    return;
  }

  /* at this point: client is not Closing, error is ERROR_SUCCESS,
     byte_count is nonzero, relay.is_command_writes is false, and the body
     is open. */
  client.held_byte_count = byte_count;
}

static fn
relay_input_is_blocked(const substitution_relay &relay, u64 sequence) wontthrow
    -> bool
{
  for (let const &client : relay.clients) {
    if (client.state != relay_client_state::Connected ||
        client.sequence >= sequence)
    {
      continue;
    }

    if (client.held_byte_count > 0) return true;

    DWORD available_byte_count = 0;
    if (PeekNamedPipe(client.pipe, nullptr, 0, nullptr, &available_byte_count,
                      nullptr) == FALSE ||
        available_byte_count > 0)
    {
      return true;
    }
  }

  return false;
}

static fn
forward_relay_input(substitution_relay &relay) wontthrow -> void
{
  while (!relay.is_body_finished) {
    usize oldest = SUBSTITUTION_RELAY_CLIENT_COUNT;

    for (usize position = 0; position < SUBSTITUTION_RELAY_CLIENT_COUNT;
         position++)
    {
      let const &client = relay.clients[position];
      if (client.state != relay_client_state::Connected ||
          client.held_byte_count == 0)
      {
        continue;
      }

      if (oldest == SUBSTITUTION_RELAY_CLIENT_COUNT ||
          client.sequence < relay.clients[oldest].sequence)
      {
        oldest = position;
      }
    }

    if (oldest == SUBSTITUTION_RELAY_CLIENT_COUNT) return;

    let &client = relay.clients[oldest];
    if (relay_input_is_blocked(relay, client.sequence)) return;

    let const byte_count   = client.held_byte_count;
    client.held_byte_count = 0;
    start_relay_body_write(relay, oldest, byte_count);
  }
}

static fn
start_relay_offer(substitution_relay &relay, usize position) wontthrow -> void
{
  let      &client     = relay.clients[position];
  let const overlapped = prepare_relay_operation(
      client.transfer, relay_operation_kind::Transfer, position);
  client.offer_position = relay.head;
  let const was_started = WriteFile(
      client.pipe, relay.ring + relay.head % SUBSTITUTION_RELAY_RING_BYTES, 1,
      nullptr, overlapped);
  if (note_relay_operation(client.transfer, was_started)) {
    client.state              = relay_client_state::Offering;
    relay.offering_client     = position;
    relay.was_offer_withdrawn = false;
    relay.offer_turn_end_ms =
        GetTickCount64() + SUBSTITUTION_RELAY_OFFER_TURN_MS;

    return;
  }

  close_relay_client(client);
}

static fn
has_other_connected_relay_client(const substitution_relay &relay,
                                 usize                     position) wontthrow -> bool
{
  for (usize other = 0; other < SUBSTITUTION_RELAY_CLIENT_COUNT; other++) {
    if (other != position &&
        relay.clients[other].state == relay_client_state::Connected)
    {
      return true;
    }
  }

  return false;
}

static fn
should_withdraw_relay_offer(const substitution_relay &relay) wontthrow -> bool
{
  return relay.offering_client != SUBSTITUTION_RELAY_CLIENT_COUNT &&
         !relay.was_offer_withdrawn &&
         has_other_connected_relay_client(relay, relay.offering_client);
}

static fn
rotate_relay_offer(substitution_relay &relay) wontthrow -> void
{
  if (!should_withdraw_relay_offer(relay) ||
      GetTickCount64() < relay.offer_turn_end_ms)
  {
    return;
  }

  let &client               = relay.clients[relay.offering_client];
  relay.was_offer_withdrawn = true;
  CancelIoEx(client.pipe, &client.transfer.overlapped);
}

static fn
start_next_relay_offer(substitution_relay &relay) wontthrow -> void
{
  for (usize step = 0; step < SUBSTITUTION_RELAY_CLIENT_COUNT; step++) {
    let const position =
        (relay.next_offer_client + step) % SUBSTITUTION_RELAY_CLIENT_COUNT;
    if (relay.clients[position].state != relay_client_state::Connected)
      continue;

    relay.next_offer_client = (position + 1) % SUBSTITUTION_RELAY_CLIENT_COUNT;
    start_relay_offer(relay, position);
    if (relay.offering_client != SUBSTITUTION_RELAY_CLIENT_COUNT) return;
  }
}

static fn
finish_relay_offer(substitution_relay &relay,
                   usize               position,
                   DWORD               error) wontthrow -> void
{
  let      &client       = relay.clients[position];
  let const was_offering = client.state == relay_client_state::Offering;
  if (was_offering) client.state = relay_client_state::Connected;
  if (relay.offering_client == position)
    relay.offering_client = SUBSTITUTION_RELAY_CLIENT_COUNT;

  if (error != ERROR_SUCCESS) {
    if (error != ERROR_OPERATION_ABORTED) close_relay_client(client);

    return;
  }

  if (relay.active_client != SUBSTITUTION_RELAY_CLIENT_COUNT ||
      relay.head != client.offer_position)
  {
    return;
  }
  /* at this point: error is ERROR_SUCCESS, no relay client is active, and
     relay.head equals client.offer_position. */

  relay.head++;
  relay.posted = relay.head;
  if (!was_offering) return;

  client.state            = relay_client_state::Active;
  relay.active_client     = position;
  relay.is_bulk           = false;
  relay.has_active_failed = false;
}

static fn
finish_relay_transfer(substitution_relay &relay,
                      usize               position,
                      DWORD               error) wontthrow -> void
{
  if (relay.is_command_writes) {
    finish_relay_offer(relay, position, error);

    return;
  }

  let &client = relay.clients[position];
  if (error != ERROR_SUCCESS) {
    relay.is_body_finished = true;
    close_relay_client(client);

    return;
  }

  if (client.state != relay_client_state::Connected) return;

  start_relay_client_read(relay, position);
}

static fn
retire_relay_writes(substitution_relay &relay) wontthrow -> void
{
  while (relay.write_count > 0) {
    let &write = relay.writes[relay.oldest_write];
    if (!write.is_done) return;

    /* e.g. head = 1000. write 1000-3000 succeeds, write 3000-4000 fails after
       300 bytes, and write 4000-5000 succeeds.
         1000-3000: head = 3000
         3000-4000: head = 3000 + 300 = 3300, has_active_failed is set
         4000-5000: head stays 3300 because has_active_failed is set */
    if (!relay.has_active_failed) {
      relay.head = write.did_succeed
                       ? write.end
                       : write.start + write.transferred_byte_count;
    }
    if (!write.did_succeed) relay.has_active_failed = true;
    relay.oldest_write =
        (relay.oldest_write + 1) % SUBSTITUTION_RELAY_WRITE_COUNT;
    relay.write_count--;
  }
}

static fn
finish_relay_write(substitution_relay &relay,
                   usize               slot,
                   DWORD               byte_count,
                   DWORD               error) wontthrow -> void
{
  let &write        = relay.writes[slot];
  write.is_done     = true;
  write.did_succeed = error == ERROR_SUCCESS;
  write.transferred_byte_count =
      byte_count < write.end - write.start
          ? byte_count
          : static_cast<DWORD>(write.end - write.start);
  if (!write.did_succeed &&
      relay.active_client != SUBSTITUTION_RELAY_CLIENT_COUNT)
  {
    close_relay_client(relay.clients[relay.active_client]);
  }

  retire_relay_writes(relay);
}

static fn
next_relay_write_length(const substitution_relay &relay) wontthrow -> DWORD
{
  /* e.g. posted = 260000, tail = 270000, is_bulk = false, and the first newline
     is at ring offset 260100.
       start = 260000 % 262144 = 260000; byte_count = 270000 - 260000 = 10000
       wrap limit 262144 - 260000 = 2144, so byte_count = 2144
       chunk limit 65536 does not apply to byte_count 2144
       memchr() finds the newline 100 bytes past line_start, so it returns
     101 */
  let const start      = relay.posted % SUBSTITUTION_RELAY_RING_BYTES;
  let       byte_count = relay.tail - relay.posted;
  if (byte_count > SUBSTITUTION_RELAY_RING_BYTES - start)
    byte_count = SUBSTITUTION_RELAY_RING_BYTES - start;
  if (byte_count > SUBSTITUTION_RELAY_CHUNK_BYTES)
    byte_count = SUBSTITUTION_RELAY_CHUNK_BYTES;
  if (relay.is_bulk) return static_cast<DWORD>(byte_count);

  let const line_start = relay.ring + start;
  let const newline    = static_cast<const char *>(
      memchr(line_start, '\n', static_cast<usize>(byte_count)));
  if (newline == nullptr) return static_cast<DWORD>(byte_count);

  return static_cast<DWORD>(newline - line_start + 1);
}

static fn
start_relay_writes(substitution_relay &relay) wontthrow -> void
{
  if (relay.active_client == SUBSTITUTION_RELAY_CLIENT_COUNT) return;

  let &client = relay.clients[relay.active_client];

  while (client.state == relay_client_state::Active &&
         relay.write_count < SUBSTITUTION_RELAY_WRITE_COUNT &&
         relay.posted < relay.tail)
  {
    let const byte_count = next_relay_write_length(relay);
    let const slot       = (relay.oldest_write + relay.write_count) %
                     SUBSTITUTION_RELAY_WRITE_COUNT;
    let      &write      = relay.writes[slot];
    let const overlapped = prepare_relay_operation(
        write.operation, relay_operation_kind::Write, slot);
    write.start                  = relay.posted;
    write.end                    = relay.posted + byte_count;
    write.transferred_byte_count = 0;
    write.is_done                = false;
    write.did_succeed            = false;
    let const was_started        = WriteFile(
        client.pipe, relay.ring + relay.posted % SUBSTITUTION_RELAY_RING_BYTES,
        byte_count, nullptr, overlapped);
    if (!note_relay_operation(write.operation, was_started)) {
      close_relay_client(client);

      return;
    }

    if (write.operation.was_immediate && byte_count > 1) {
      relay.is_bulk = true;
    }

    relay.write_count++;
    relay.posted = write.end;
  }
}

static fn
start_relay_body_read(substitution_relay &relay) wontthrow -> void
{
  if (relay.is_body_finished || relay.body_read.is_pending) {
    return;
  }

  let const used_byte_count = relay.tail - relay.head;
  if (used_byte_count >= SUBSTITUTION_RELAY_RING_BYTES) return;

  let const start      = relay.tail % SUBSTITUTION_RELAY_RING_BYTES;
  let       byte_count = SUBSTITUTION_RELAY_RING_BYTES - used_byte_count;
  if (byte_count > SUBSTITUTION_RELAY_RING_BYTES - start)
    byte_count = SUBSTITUTION_RELAY_RING_BYTES - start;
  let const overlapped = prepare_relay_operation(
      relay.body_read, relay_operation_kind::BodyRead, 0);
  let const was_started =
      ReadFile(relay.body, relay.ring + start, static_cast<DWORD>(byte_count),
               nullptr, overlapped);
  if (!note_relay_operation(relay.body_read, was_started)) {
    relay.is_body_finished = true;
  }
}

static fn
finish_relay_body_read(substitution_relay &relay,
                       DWORD               byte_count,
                       DWORD               error) wontthrow -> void
{
  if (error != ERROR_SUCCESS) {
    relay.is_body_finished = true;

    return;
  }

  relay.tail += byte_count;
}

static fn
finish_relay_operation(substitution_relay &relay,
                       relay_operation    &operation,
                       DWORD               byte_count,
                       DWORD               error) wontthrow -> void
{
  operation.is_pending = false;
  switch (operation.kind) {
  case relay_operation_kind::Connect:
    finish_relay_connect(relay, operation.owner, error);
    break;
  case relay_operation_kind::Read:
    finish_relay_client_read(relay, operation.owner, byte_count, error);
    break;
  case relay_operation_kind::Transfer:
    finish_relay_transfer(relay, operation.owner, error);
    break;
  case relay_operation_kind::Write:
    finish_relay_write(relay, operation.owner, byte_count, error);
    break;
  case relay_operation_kind::BodyRead:
    finish_relay_body_read(relay, byte_count, error);
    break;
  }
}

static fn
close_connected_relay_clients(substitution_relay &relay) wontthrow -> void
{
  for (let &client : relay.clients) {
    if (client.state == relay_client_state::Connected ||
        client.state == relay_client_state::Offering ||
        client.state == relay_client_state::Active)
    {
      close_relay_client(client);
    }
  }
}

static fn
advance_relay_output(substitution_relay &relay) wontthrow -> void
{
  start_relay_body_read(relay);
  if (relay.is_body_finished && !relay.body_read.is_pending &&
      relay.head == relay.tail)
  {
    close_connected_relay_clients(relay);

    return;
  }

  start_relay_writes(relay);
  if (relay.active_client != SUBSTITUTION_RELAY_CLIENT_COUNT ||
      relay.head == relay.tail)
  {
    return;
  }

  if (relay.offering_client != SUBSTITUTION_RELAY_CLIENT_COUNT) {
    rotate_relay_offer(relay);

    return;
  }

  start_next_relay_offer(relay);
}

static fn
get_relay_wait_ms(const substitution_relay &relay) wontthrow -> DWORD
{
  if (!relay.is_command_writes || !should_withdraw_relay_offer(relay)) {
    return INFINITE;
  }

  let const now_ms = GetTickCount64();
  if (now_ms >= relay.offer_turn_end_ms) return 0;

  return static_cast<DWORD>(relay.offer_turn_end_ms - now_ms);
}

static fn
relay_is_finished(substitution_relay &relay) wontthrow -> bool
{
  if (!relay.is_finishing) return false;

  for (let const &client : relay.clients)
    if (client.state != relay_client_state::Closed) return false;

  if (relay.body_read.is_pending) {
    CancelIoEx(relay.body, &relay.body_read.overlapped);

    return false;
  }

  return true;
}

static fn
signal_relay_listeners_closed(substitution_relay &relay) wontthrow -> void
{
  if (relay.listeners_closed == nullptr) return;

  SetEvent(relay.listeners_closed);
  relay.listeners_closed = nullptr;
}

static fn
note_relay_listeners_closed(substitution_relay &relay) wontthrow -> void
{
  if (!relay.is_finishing) return;

  for (let const &client : relay.clients) {
    if (client.state == relay_client_state::Idle ||
        client.state == relay_client_state::Listening)
    {
      return;
    }
  }

  signal_relay_listeners_closed(relay);
}

static fn
advance_substitution_relay(substitution_relay &relay) wontthrow -> bool
{
  reap_relay_clients(relay);
  ensure_relay_listeners(relay);
  if (relay.is_command_writes) {
    advance_relay_output(relay);
  } else {
    forward_relay_input(relay);
    if (relay.is_body_finished) close_connected_relay_clients(relay);
  }
  reap_relay_clients(relay);
  note_relay_listeners_closed(relay);

  return !relay_is_finished(relay);
}

static fn
destroy_substitution_relay(substitution_relay *relay) wontthrow -> void
{
  for (let &client : relay->clients)
    if (client.pipe != INVALID_HANDLE_VALUE) CloseHandle(client.pipe);

  if (relay->body != INVALID_HANDLE_VALUE) CloseHandle(relay->body);
  if (relay->port != nullptr) CloseHandle(relay->port);
  relay->~substitution_relay();
  os::free_aligned(relay);
}

static fn
run_substitution_relay(opaque *context) wontthrow -> void
{
  let &relay = *static_cast<substitution_relay *>(context);

  while (advance_substitution_relay(relay)) {
    DWORD       byte_count   = 0;
    ULONG_PTR   key          = 0;
    OVERLAPPED *overlapped   = nullptr;
    let const   was_dequeued = GetQueuedCompletionStatus(
        relay.port, &byte_count, &key, &overlapped, get_relay_wait_ms(relay));
    let const error = was_dequeued != FALSE ? ERROR_SUCCESS : GetLastError();
    if (overlapped != nullptr) {
      finish_relay_operation(relay,
                             *reinterpret_cast<relay_operation *>(overlapped),
                             byte_count, error);
      continue;
    }

    if (error == WAIT_TIMEOUT) continue;

    if (was_dequeued == FALSE) {
      signal_relay_listeners_closed(relay);

      return;
    }

    if (key == SUBSTITUTION_RELAY_FINISH_KEY) start_relay_finish(relay);
  }

  destroy_substitution_relay(&relay);
}

/* memory: os::allocate_aligned() storage for one substitution_relay, about
           512 KiB: 64 clients with 4096 byte buffers and a 262144 byte ring.
           the caller frees it when launch fails. otherwise the relay worker
           thread frees it with destroy_substitution_relay() after finishing.
   time:   constant. placement new initializes the fixed-size client and write
           arrays. */
static fn
create_substitution_relay(bool is_command_writes) throws
    -> substitution_relay *
{
  let const storage = os::allocate_aligned(sizeof(substitution_relay),
                                           alignof(substitution_relay));
  if (storage == nullptr)
    throw Error{"Unable to allocate the process substitution relay"};

  let const relay          = new (storage) substitution_relay;
  relay->is_command_writes = is_command_writes;

  return relay;
}

static constexpr const char *RELAY_CREATE_ERROR =
    "Unable to create the process substitution pipe: ";
static constexpr const char *RELAY_CONNECT_ERROR =
    "Unable to connect the process substitution pipe: ";

wontreturn static fn
throw_relay_error(const char *message) throws -> void
{
  throw Error{message + last_system_error_message()};
}

fn
launch_process_substitution(
    const process_substitution_options &options) throws
    -> process_substitution_launch
{
  let const is_command_writes =
      options.direction == process_substitution_direction::CommandWrites;
  let       path      = make_internal_pipe_path();
  let const body_path = make_internal_pipe_path();
  let       relay     = create_substitution_relay(is_command_writes);
  defer {
    if (relay != nullptr) destroy_substitution_relay(relay);
  };

  if (!copy_relay_pipe_name(path.view(), relay->path) ||
      !copy_relay_pipe_name(body_path.view(), relay->body_path))
  {
    throw Error{"Unable to build the name of the process substitution pipe"};
  }

  relay->port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
  if (relay->port == nullptr) throw_relay_error(RELAY_CREATE_ERROR);

  for (usize position = 0; position < SUBSTITUTION_RELAY_SPARE_LISTENER_COUNT;
       position++)
  {
    let &client = relay->clients[position];
    client.pipe = create_relay_instance(*relay, position == 0);
    if (client.pipe == INVALID_HANDLE_VALUE)
      throw_relay_error(RELAY_CREATE_ERROR);

    client.state = relay_client_state::Idle;
  }

  relay->body = create_private_pipe(
      relay->body_path,
      (is_command_writes ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND) |
          FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
      1, SUBSTITUTION_RELAY_BODY_BYTES, SUBSTITUTION_RELAY_BODY_BYTES);
  if (relay->body == INVALID_HANDLE_VALUE)
    throw_relay_error(RELAY_CREATE_ERROR);

  if (CreateIoCompletionPort(relay->body, relay->port, 0, 0) == nullptr) {
    throw_relay_error(RELAY_CREATE_ERROR);
  }

  SECURITY_ATTRIBUTES attributes{};
  attributes.nLength        = sizeof(attributes);
  attributes.bInheritHandle = FALSE;
  let const child_end =
      CreateFileW(relay->body_path,
                  is_command_writes ? GENERIC_WRITE | FILE_READ_ATTRIBUTES
                                    : GENERIC_READ | FILE_WRITE_ATTRIBUTES,
                  0, &attributes, OPEN_EXISTING, 0, nullptr);
  if (child_end == INVALID_HANDLE_VALUE) throw_relay_error(RELAY_CONNECT_ERROR);

  Maybe<process> child = None;
  try {
    child = spawn_subshell_stage(
        options.source, is_command_writes ? None : Maybe<descriptor>{child_end},
        is_command_writes ? Maybe<descriptor>{child_end} : None, None,
        options.should_trace_sources, options.evaluator,
        process_group_mode::Inherit);
  } catch (...) {
    CloseHandle(child_end);
    throw;
  }

  CloseHandle(child_end);
  if (!child.has_value())
    throw Error{"Unable to run the process substitution because the inner "
                "shell could not be spawned: " +
                last_system_error_message()};

  let const worker = start_thread(run_substitution_relay, relay);
  if (!worker.has_value()) {
    TerminateProcess(*child, 1);
    WaitForSingleObject(*child, INFINITE);
    record_child_process_usage(*child);
    CloseHandle(*child);
    throw Error{"Unable to start the process substitution relay"};
  }

  /* at this point: child is a spawned process, and worker is a
     started thread. */
  relay->worker = *worker;
  let launch    = process_substitution_launch{
         .path        = steal(path),
         .retained_fd = KOSH_INVALID_FD,
         .child       = *child,
         .cleanup     = relay,
  };
  relay = nullptr;

  return launch;
}

/* this call consumes cleanup. the worker retains relay storage and destroys it
   after finishing. closing its thread handle does not join it. with an event
   and a posted finish request, the caller waits up to 5000 ms for listener
   closure, not worker completion. */
fn
finish_process_substitution(opaque *cleanup) wontthrow -> void
{
  if (cleanup == nullptr) return;

  let const relay            = static_cast<substitution_relay *>(cleanup);
  let const worker           = relay->worker;
  let const listeners_closed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  relay->listeners_closed    = listeners_closed;
  let const was_posted       = PostQueuedCompletionStatus(
      relay->port, 0, SUBSTITUTION_RELAY_FINISH_KEY, nullptr);
  if (was_posted == FALSE) relay->listeners_closed = nullptr;

  if (listeners_closed != nullptr) {
    let const did_close =
        was_posted == FALSE ||
        WaitForSingleObject(listeners_closed,
                            SUBSTITUTION_RELAY_FINISH_WAIT_MS) == WAIT_OBJECT_0;
    if (did_close) CloseHandle(listeners_closed);
  }
  CloseHandle(worker.handle);
}

fn
release_finished_process_substitution(opaque *cleanup) wontthrow -> bool
{
  finish_process_substitution(cleanup);

  return true;
}

static fn
spawn_subshell_stage(StringView                   source,
                     Maybe<descriptor>            in_fd,
                     Maybe<descriptor>            out_fd,
                     Maybe<descriptor>            err_fd,
                     bool                         should_trace_sources,
                     const child_evaluator_state &evaluator,
                     process_group_mode           process_group) throws
    -> Maybe<process>
{
  let const bootstrap  = evaluator.bootstrap;
  let const mood       = evaluator.mood;
  let const shell_name = evaluator.shell_name;

  let const module_path = current_executable_path();
  if (!module_path.has_value()) return koshka::None;

  if (bootstrap != nullptr &&
      !SubshellTransportHeader::from_bootstrap(*bootstrap).has_value())
  {
    let const state_byte_count = static_cast<u64>(bootstrap->payload.count()) +
                                 bootstrap->source_origin.count() +
                                 bootstrap->processes.count() * sizeof(u64);
    throw Error{
        "The shell state is " +
        String::from(state_byte_count, heap_allocator()) +
        " bytes, more than the " +
        String::from(
            static_cast<u64>(SubshellTransportHeader::MAXIMUM_TRANSPORT_LENGTH),
            heap_allocator()) +
        " bytes a Windows child shell can receive"};
  }

  let arguments = ArrayList<String>{heap_allocator()};
  arguments.push_managed(module_path->view());
  arguments.push_managed(StringView{"--privileged"});
  if (mood != mimic_mood::Default) {
    arguments.push_managed(StringView{"--mood"});
    arguments.push_managed(mood_name(mood));
  }
  arguments.push_managed(StringView{"--no-diagnostics"});
  if (!should_trace_sources) arguments.push_managed(StringView{"--no-traces"});
  arguments.push_managed(StringView{"-c"});
  arguments.push_managed(StringView{"--"});
  arguments.push_managed(source);
  if (!shell_name.is_empty()) arguments.push_managed(shell_name);
  let const command_line = make_os_args(arguments);

  ScopedEnvironment child_environment;
  evaluator.inherited.apply_to(child_environment);
  child_environment.set(
      internal::PARENT_PROCESS_ID,
      String::from(GetCurrentProcessId(), heap_allocator()).view());

  STARTUPINFOW startup_info{};
  startup_info.cb         = sizeof(startup_info);
  startup_info.dwFlags    = STARTF_USESTDHANDLES;
  startup_info.hStdInput  = in_fd ? *in_fd : GetStdHandle(STD_INPUT_HANDLE);
  startup_info.hStdOutput = out_fd ? *out_fd : GetStdHandle(STD_OUTPUT_HANDLE);
  startup_info.hStdError  = err_fd ? *err_fd : GetStdHandle(STD_ERROR_HANDLE);
  HANDLE null_handle      = INVALID_HANDLE_VALUE;
  defer {
    if (null_handle != INVALID_HANDLE_VALUE) CloseHandle(null_handle);
  };
  if (!ensure_valid_standard_handles(startup_info, null_handle)) return None;

  let       bootstrap_pipe_path = String{heap_allocator()};
  let const has_bootstrap       = bootstrap != nullptr;
  if (has_bootstrap) {
    bootstrap_pipe_path = make_internal_pipe_path();
    child_environment.set(internal::STATE_NAMED_PIPE,
                          bootstrap_pipe_path.view());
  }

  PROCESS_INFORMATION process_info{};
  let const creation_flags   = process_group == process_group_mode::Inherit
                                   ? static_cast<DWORD>(0)
                                   : CREATE_NEW_PROCESS_GROUP;
  HANDLE inherited_handles[] = {startup_info.hStdInput, startup_info.hStdOutput,
                                startup_info.hStdError};
  if (!create_process_utf8(module_path->view(), command_line.view(), {},
                           creation_flags, nullptr, startup_info,
                           inherited_handles, 3, process_info))
  {
    return koshka::None;
  }
  CloseHandle(process_info.hThread);
  bool should_terminate_child = has_bootstrap;
  defer {
    if (!should_terminate_child) return;
    TerminateProcess(process_info.hProcess, 1);
    WaitForSingleObject(process_info.hProcess, INFINITE);
    record_child_process_usage(process_info.hProcess);
    CloseHandle(process_info.hProcess);
  };
  if (has_bootstrap) {
    let const transport =
        make_subshell_transport(*bootstrap, process_info.hProcess);
    if (!transport.has_value() ||
        !send_internal_pipe(bootstrap_pipe_path.view(), transport->view(),
                            process_info.hProcess))
    {
      return koshka::None;
    }
  }
  should_terminate_child = false;
  /* at this point: process_info.hProcess is the spawned child that the caller
     owns, and the defer does not close it. */

  return process_info.hProcess;
}

fn
try_fork_compound_stage(const fork_compound_stage_options &options)
    -> Maybe<process>
{
  unused(options);

  return koshka::None;
}

fn
try_fork_job_process() -> Maybe<process>
{
  return koshka::None;
}

fn
can_fork_evaluator() wontthrow -> bool
{
  return false;
}

fn
launch_compound_stage(const compound_stage_options &options) throws
    -> compound_stage_launch
{
  unused(options.diagnostic_source);
  if (options.source.is_empty())
    throw ErrorWithLocation{
        steal(options.location),
        "A compound command in a pipeline is not supported on this platform"};

  unused(options.process_group_id);
  Maybe<process> child = None;
  try {
    child = spawn_subshell_stage(options.source, options.in_fd, options.out_fd,
                                 options.err_fd, true, options.evaluator,
                                 options.process_group);
  } catch (const Error &error) {
    throw ErrorWithLocation{steal(options.location),
                            error.message().clone_to(heap_allocator())};
  }
  if (!child.has_value())
    throw ErrorWithLocation{steal(options.location),
                            "Could not spawn the compound pipeline stage"};

  return compound_stage_launch{
      .child                 = *child,
      .should_evaluate_child = false,
  };
}

wontreturn fn
exit_process_immediately(i32 status) wontthrow -> void
{
  ExitProcess(static_cast<UINT>(status));
  unreachable("ExitProcess returned while exiting immediately");
}

fn
replace_process(ExecContext &&ec) -> void
{
  LOG(Debug, "running '%s' to completion in place of an exec",
      ec.program_path().c_str());
  process child = execute_program(
      ec, program_execution_options{.fallback = script_fallback_policy::Allow});
  if (child == KOSH_INVALID_PROCESS) {
    redirect_self(ec);
    ec.close_fds();

    return;
  }

  i32 status = wait_and_monitor_process(child);
  ExitProcess(static_cast<UINT>(status));
  unreachable("ExitProcess returned after process replacement");
}

fn
redirect_self(const ExecContext &ec) -> void
{
  if (ec.in_fd) replace_descriptor(0, *ec.in_fd);

  ec.apply_output_routing(
      [&]() {
        if (ec.out_fd) replace_descriptor(1, *ec.out_fd);
      },
      [&]() {
        if (ec.err_fd) replace_descriptor(2, *ec.err_fd);
      },
      [&]() { replace_descriptor(2, GetStdHandle(STD_OUTPUT_HANDLE)); },
      [&]() { replace_descriptor(1, GetStdHandle(STD_ERROR_HANDLE)); });

  ec.apply_nonstandard_routing(
      [&](os::descriptor file_fd, i32 target_fd) {
        replace_descriptor(target_fd, file_fd);
      },
      [&](i32 dup_from_fd, i32 target_fd) {
        replace_descriptor(target_fd, descriptor_for_shell_fd(dup_from_fd));
      },
      [&](i32 target_fd) { close_shell_fd(target_fd); });
}

fn
make_pipe() wontthrow -> Maybe<pipe_ends>
{
  SECURITY_ATTRIBUTES attributes{};

  attributes.nLength              = sizeof(SECURITY_ATTRIBUTES);
  attributes.bInheritHandle       = FALSE;
  attributes.lpSecurityDescriptor = nullptr; /* NOLINT */

  HANDLE in  = INVALID_HANDLE_VALUE;
  HANDLE out = INVALID_HANDLE_VALUE;

  if (CreatePipe(&in, &out, &attributes, 0) == 0) {
    if (in != INVALID_HANDLE_VALUE) close_fd(in);
    if (out != INVALID_HANDLE_VALUE) close_fd(out);

    return koshka::None;
  }

  return pipe_ends{in, out};
}

struct thread_start_context
{
  void (*entry)(opaque *);
  opaque *context;
};

fn
thread_trampoline(LPVOID raw_context) -> DWORD
{
  let const start   = static_cast<thread_start_context *>(raw_context);
  let const entry   = start->entry;
  let const context = start->context;
  os::free_aligned(start);
  entry(context);

  return 0;
}

fn
start_thread(void (*entry)(opaque *), opaque *context)
    wontthrow -> Maybe<thread>
{
  let const storage = os::allocate_aligned(sizeof(thread_start_context),
                                           alignof(thread_start_context));
  if (storage == nullptr) return koshka::None;
  let const start = new (storage) thread_start_context{entry, context};
  HANDLE    handle =
      CreateThread(nullptr, 0, thread_trampoline, start, 0, nullptr);
  if (handle == nullptr) {
    os::free_aligned(start);

    return koshka::None;
  }

  return thread{handle};
}

fn
join_thread(thread t) wontthrow -> void
{
  WaitForSingleObject(t.handle, INFINITE);
  CloseHandle(t.handle);
}

static fn
imports_posix_runtime(process child) wontthrow -> bool
{
  wchar_t image_path[32768];
  DWORD   length = sizeof(image_path) / sizeof(*image_path);
  if (!QueryFullProcessImageNameW(child, 0, image_path, &length)) {
    constexpr wchar_t prefix[]      = L"\\\\?\\GLOBALROOT";
    constexpr DWORD   prefix_length = countof(prefix) - 1;
    length                          = countof(image_path) - prefix_length;
    if (!QueryFullProcessImageNameW(child, PROCESS_NAME_NATIVE,
                                    image_path + prefix_length, &length))
      return false;
    __builtin_memcpy(image_path, prefix, prefix_length * sizeof(wchar_t));
  }
  let const image =
      CreateFileW(image_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (image == INVALID_HANDLE_VALUE) return false;
  defer { CloseHandle(image); };

  LARGE_INTEGER file_size;
  if (!GetFileSizeEx(image, &file_size) || file_size.QuadPart <= 0 ||
      static_cast<u64>(file_size.QuadPart) > SIZE_MAX)
  {
    return false;
  }
  let const size = static_cast<usize>(file_size.QuadPart);
  let const mapping =
      CreateFileMappingW(image, nullptr, PAGE_READONLY, 0, 0, nullptr);
  if (mapping == nullptr) return false;
  defer { CloseHandle(mapping); };
  let const bytes = static_cast<const u8 *>(
      MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, size));
  if (bytes == nullptr) return false;
  defer { UnmapViewOfFile(bytes); };

  let const do_read = [&](u64 offset, auto &value) {
    if (offset > size || sizeof(value) > size - offset) return false;
    __builtin_memcpy(&value, bytes + offset, sizeof(value));

    return true;
  };
  IMAGE_DOS_HEADER dos;
  if (!do_read(0, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
      dos.e_lfanew < 0)
  {
    return false;
  }
  let const         pe = static_cast<u64>(dos.e_lfanew);
  DWORD             signature;
  IMAGE_FILE_HEADER header;
  if (!do_read(pe, signature) || signature != IMAGE_NT_SIGNATURE ||
      !do_read(pe + sizeof(signature), header))
  {
    return false;
  }

  let const optional = pe + sizeof(signature) + sizeof(header);
  WORD      magic;
  if (!do_read(optional, magic)) return false;
  usize directory_offset;
  if (magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC)
    directory_offset = offsetof(IMAGE_OPTIONAL_HEADER32, DataDirectory);
  else if (magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC)
    directory_offset = offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory);
  else
    return false;

  IMAGE_DATA_DIRECTORY imports;
  DWORD                directory_count;
  directory_offset += IMAGE_DIRECTORY_ENTRY_IMPORT * sizeof(imports);
  if (header.SizeOfOptionalHeader < directory_offset + sizeof(imports) ||
      !do_read(optional + directory_offset - sizeof(imports) - sizeof(DWORD),
               directory_count) ||
      directory_count <= IMAGE_DIRECTORY_ENTRY_IMPORT ||
      !do_read(optional + directory_offset, imports) ||
      imports.VirtualAddress == 0)
  {
    return false;
  }

  let const sections  = optional + header.SizeOfOptionalHeader;
  let const do_locate = [&](DWORD rva, usize byte_count) -> const u8 * {
    for (usize index = 0; index < header.NumberOfSections; index++) {
      IMAGE_SECTION_HEADER section;
      if (!do_read(sections + index * sizeof(section), section)) return nullptr;
      if (rva < section.VirtualAddress) continue;
      let const delta = rva - section.VirtualAddress;
      if (delta > section.SizeOfRawData ||
          byte_count > section.SizeOfRawData - delta)
      {
        continue;
      }
      let const offset = static_cast<u64>(section.PointerToRawData) + delta;
      if (offset > size || byte_count > size - offset) return nullptr;

      return bytes + offset;
    }

    return nullptr;
  };
  let const table = do_locate(imports.VirtualAddress, imports.Size);
  if (table == nullptr) return false;
  for (usize index = 0; index < imports.Size / sizeof(IMAGE_IMPORT_DESCRIPTOR);
       index++)
  {
    IMAGE_IMPORT_DESCRIPTOR entry;
    __builtin_memcpy(&entry, table + index * sizeof(entry), sizeof(entry));
    if (entry.Name == 0) break;
    for (let const name : {"msys-2.0.dll", "cygwin1.dll"}) {
      let const length = strlen(name) + 1;
      let const text =
          reinterpret_cast<const char *>(do_locate(entry.Name, length));
      if (text != nullptr && _strnicmp(text, name, length) == 0) return true;
    }
  }

  return false;
}

static fn
child_exit_status(process              child,
                  DWORD                code,
                  process_termination *termination_out) wontthrow -> i32
{
  /* MSYS and Cygwin swap the bytes of the wait status for a native parent.
     A native program can return the same DWORD as an ordinary exit code. */
  let const signal_number = static_cast<i32>((code >> 8) & 0x7f);
  if ((code & ~0xff00u) != 0 || signal_number == 0 || signal_number > 64 ||
      !imports_posix_runtime(child))
  {
    return static_cast<i32>(code);
  }

  if (termination_out != nullptr) {
    termination_out->signal_number = signal_number;
    termination_out->did_dump_core = (code & 0x8000u) != 0;
  }

  return 128 + signal_number;
}

fn
wait_and_monitor_process(process              p,
                         bool                *was_stopped,
                         process_termination *termination_out) throws
    -> i32
{
  unused(was_stopped);
  if (termination_out != nullptr) *termination_out = {};
  defer { CloseHandle(p); };
  if (WaitForSingleObject(p, INFINITE) != WAIT_OBJECT_0)
    throw Error{"Could not wait for the process to finish: " +
                last_system_error_message()};
  record_child_process_usage(p);
  note_child_reaped();

  DWORD code = -1;
  if (GetExitCodeProcess(p, &code) == 0)
    throw Error{"Could not read the process exit code: " +
                last_system_error_message()};

  return child_exit_status(p, code, termination_out);
}

fn
wait_for_child_state_change() wontthrow -> void
{}

fn
reap_process_quietly(process p) -> i32
{
  return wait_and_monitor_process(p);
}

fn
reap_unowned_children() wontthrow -> void
{}

fn
forget_spawned_child(i64 process_id) wontthrow -> bool
{
  unused(process_id);

  return false;
}

fn
wait_for_every_child() wontthrow -> void
{}

fn
poll_process(process              p,
             i32                 &status_out,
             process_termination *termination_out) wontthrow -> process_state
{
  if (termination_out != nullptr) *termination_out = {};
  let const wait_result = WaitForSingleObject(p, 0);
  if (wait_result == WAIT_TIMEOUT) return process_state::Running;
  if (wait_result != WAIT_OBJECT_0) {
    LOG(Info, "polling a child process failed, so its status is lost");
    status_out = 127;
    CloseHandle(p);

    return process_state::Lost;
  }
  /* at this point: wait_result is WAIT_OBJECT_0, so p has exited and
     p is still open. */
  record_child_process_usage(p);
  note_child_reaped();

  DWORD code = 0;
  if (!GetExitCodeProcess(p, &code)) {
    status_out = 127;
    CloseHandle(p);

    return process_state::Lost;
  }

  status_out = child_exit_status(p, code, termination_out);
  CloseHandle(p);

  return process_state::Exited;
}

fn
process_is_running(process p) wontthrow -> bool
{
  return signal_process(p, 0) || last_system_error_is_permission_denied();
}

fn
signal_process(process p, i32 signal_number) wontthrow -> bool
{
  if (signal_number == 0) {
    if (process_is_group_reference(p)) {
      let const has_members = process_group_has_members(p);
      if (!has_members) SetLastError(ERROR_NOT_FOUND);

      return has_members;
    }
    if (!process_is_pid_reference(p)) {
      let const wait_result = WaitForSingleObject(p, 0);
      if (wait_result == WAIT_TIMEOUT) return true;
      if (wait_result == WAIT_OBJECT_0) SetLastError(ERROR_NOT_FOUND);

      return false;
    }

    let const target = OpenProcess(SYNCHRONIZE, FALSE, pid_from_reference(p));
    if (target == nullptr) return false;
    let const wait_result = WaitForSingleObject(target, 0);
    CloseHandle(target);
    if (wait_result == WAIT_TIMEOUT) return true;
    if (wait_result == WAIT_OBJECT_0) SetLastError(ERROR_NOT_FOUND);

    return false;
  }

  if (process_is_pid_reference(p) &&
      pid_from_reference(p) == GetCurrentProcessId() && signal_number == SIGINT)
  {
    return raise(SIGINT) == 0;
  }

  if (!is_process_signal_supported(signal_number)) {
    SetLastError(ERROR_NOT_SUPPORTED);

    return false;
  }
  /* at this point: signal_number is 9 or 15, the only non-zero signals
     that is_process_signal_supported() accepts. */
  let const exit_status = static_cast<UINT>(128 + signal_number);

  if (process_is_group_reference(p)) {
    let const process_handle = process_from_group_reference(p);
    char      job_name[64];
    if (!timeout_job_name(process_handle, job_name)) return false;
    let const job = OpenJobObjectA(JOB_OBJECT_TERMINATE, FALSE, job_name);
    if (job == nullptr) return false;
    let const did_terminate = TerminateJobObject(job, exit_status) != FALSE;
    CloseHandle(job);

    return did_terminate;
  }

  if (!process_is_pid_reference(p))
    return TerminateProcess(p, exit_status) != 0;

  let const target =
      OpenProcess(PROCESS_TERMINATE, FALSE, pid_from_reference(p));
  if (target == nullptr) return false;
  let const did_terminate = TerminateProcess(target, exit_status) != 0;
  CloseHandle(target);

  return did_terminate;
}

fn
process_group_has_members(process group) wontthrow -> bool
{
  if (!process_is_group_reference(group)) return false;

  let const process_handle = process_from_group_reference(group);
  char      job_name[64];
  if (!timeout_job_name(process_handle, job_name)) return false;

  let const job = OpenJobObjectA(JOB_OBJECT_QUERY, FALSE, job_name);
  if (job == nullptr) return false;

  JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
  let const                              did_query =
      QueryInformationJobObject(job, JobObjectBasicAccountingInformation,
                                &accounting, sizeof(accounting), nullptr);
  CloseHandle(job);

  return did_query != FALSE && accounting.ActiveProcesses > 0;
}

fn
is_process_signal_supported(i32 signal_number) wontthrow -> bool
{
  return signal_number == 0 || signal_number == 9 || signal_number == 15;
}

fn
process_from_pid(i64 pid) wontthrow -> process
{
  if (pid <= 0 || static_cast<u64>(pid) > UINT32_MAX) {
    return nullptr;
  }
  let const encoded = (static_cast<uintptr_t>(pid) << 2u) | PID_REFERENCE_TAG;

  return reinterpret_cast<process>(encoded);
}

static const utils::signal_pair SIGNAL_PAIRS[] = {
    {9,  "KILL"},
    {15, "TERM"},
};

fn
signal_number_from_name(StringView name) throws -> Maybe<i32>
{
  return utils::find_signal_number(SIGNAL_PAIRS, countof(SIGNAL_PAIRS), name);
}

fn
signal_name_from_number(i32 number) throws -> Maybe<String>
{
  return utils::find_signal_name(SIGNAL_PAIRS, countof(SIGNAL_PAIRS), number);
}

fn
signal_description_from_number(i32 number) throws -> String
{
  return "Unknown signal " + String::from(number, heap_allocator());
}

fn
signal_names() throws -> const ArrayList<StringView> &
{
  static ArrayList<StringView> names =
      utils::collect_signal_names(SIGNAL_PAIRS, countof(SIGNAL_PAIRS));

  return names;
}

static fn
append_windows_quoted_arg(String &out, StringView arg) -> void
{
  bool should_quote_arg = arg.count() == 0;

  for (usize i = 0; i < arg.count() && !should_quote_arg; i++) {
    const char c = arg[i];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '"') {
      should_quote_arg = true;
    }
  }

  if (!should_quote_arg) {
    out.append(arg);

    return;
  }

  out += '"';

  /* e.g. arg = a b\"c\ (characters: a, space, b, backslash, quote, c,
       backslash). a, space, b, and c are copied as they are. the backslash
       before the quote is a run of 1, written as 2 * 1 + 1 = 3 backslashes
       followed by the quote. the trailing run of 1 backslash is written as
       2 * 1 = 2 backslashes. the loop writes a b\\\"c\\ and the quotes added
       before and after the loop give "a b\\\"c\\". */
  for (usize i = 0; i < arg.count();) {
    usize backslash_count = 0;

    while (i < arg.count() && arg[i] == '\\') {
      i++;
      backslash_count++;
    }

    if (i == arg.count()) {
      for (usize k = 0; k < backslash_count * 2; k++)
        out += '\\';

      break;
    }
    if (arg[i] == '"') {
      for (usize k = 0; k < backslash_count * 2 + 1; k++)
        out += '\\';

      out += '"';
      i++;
    } else {
      for (usize k = 0; k < backslash_count; k++)
        out += '\\';

      out += arg[i];
      i++;
    }
  }

  out += '"';
}

fn
make_os_args(const ArrayList<String> &args) -> os_args
{
  ASSERT(args.count() > 0);

  String command_line{heap_allocator()};
  append_windows_quoted_arg(command_line, args[0].view());

  for (usize i = 1; i < args.count(); i++) {
    command_line += ' ';
    append_windows_quoted_arg(command_line, args[i].view());
  }

  return command_line;
}

cold fn
c_library_error_message(i32 error_number) throws -> String
{
  return String{heap_allocator(), strerror(error_number)};
}

cold fn
last_system_error_message() throws -> String
{
  LPWSTR    errno_text{};
  let const win_errno = GetLastError();
  if (win_errno == ERROR_FILE_NOT_FOUND || win_errno == ERROR_PATH_NOT_FOUND) {
    return String{heap_allocator(), "No such file or directory"};
  }

  let const ret = FormatMessageW(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
          FORMAT_MESSAGE_IGNORE_INSERTS,
      nullptr, win_errno, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
      reinterpret_cast<LPWSTR>(&errno_text), 0, nullptr); /* NOLINT */

  if (ret == 0) {
    return String::from(win_errno, heap_allocator()) +
           StringView{" (Error message could not be processed due to "
                      "a FormatMessage() failure)"};
  }
  defer { LocalFree(errno_text); };

  let converted =
      wide_to_utf8(errno_text, static_cast<usize>(ret), heap_allocator());
  if (!converted.has_value()) {
    return String::from(win_errno, heap_allocator()) +
           StringView{" (Error message could not be converted to UTF-8)"};
  }
  /* at this point: converted holds the UTF-8 message, and errno_text is
     freed by the defer when this function returns. */
  let view = converted->view();

  while (view.length > 0) {
    let const last_byte = view[view.length - 1];
    if (last_byte != '.' && last_byte != ' ' && last_byte != '\r' &&
        last_byte != '\n')
    {
      break;
    }
    view = view.substring_of_length(0, view.length - 1);
  }

  String err{heap_allocator()};

  for (usize i = 0; i < view.length; i++) {
    if (view[i] == '%' && i + 1 < view.length && view[i + 1] >= '0' &&
        view[i + 1] <= '9')
    {
      err += err.is_empty() ? StringView{"Input"} : StringView{"input"};
      i++;
      continue;
    }
    let const byte = view[i];
    err.push(err.is_empty() && byte >= 'a' && byte <= 'z'
                 ? static_cast<char>(byte - 'a' + 'A')
                 : byte);
  }

  return err;
}

fn
get_last_system_error_number() wontthrow -> i32
{
  return static_cast<i32>(GetLastError());
}

fn
last_system_error_is_missing_file() wontthrow -> bool
{
  let const error = GetLastError();

  return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

fn
last_system_error_is_permission_denied() wontthrow -> bool
{
  return GetLastError() == ERROR_ACCESS_DENIED;
}

fn
last_system_error_is_descriptor_quota() wontthrow -> bool
{
  return GetLastError() == ERROR_TOO_MANY_OPEN_FILES;
}

fn
last_system_error_is_lock_held() wontthrow -> bool
{
  let const error = GetLastError();

  return error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION;
}

fn
set_last_system_error(i32 error_number) wontthrow -> void
{
  SetLastError(static_cast<DWORD>(error_number));
}

static fn
handle_interrupt(int s) -> void
{
  unused(s);
  INTERRUPT_REQUESTED = 1;
  signal(SIGINT, handle_interrupt);
}

fn
set_default_signal_handlers(signal_profile profile) throws -> void
{
  let const is_interactive = profile == signal_profile::Interactive;
  if ((is_interactive && signal(SIGTERM, SIG_IGN) == SIG_ERR) ||
      signal(SIGINT, handle_interrupt) == SIG_ERR)
  {
    throw Error{"Could not install the signal handlers: " +
                last_system_error_message()};
  }
}

static fn
handle_trapped_signal(int signal_number) -> void
{
  if (is_trappable_signal(signal_number))
    PENDING_SIGNAL_FLAGS[signal_number] = 1;
  SIGNAL_PENDING = 1;
  signal(signal_number, handle_trapped_signal);
}

fn
set_trap_handler(i32 signal_number) -> void
{
  if (!is_trappable_signal(signal_number)) return;
  signal(signal_number, handle_trapped_signal);
}

fn
set_trap_ignore(i32 signal_number) -> void
{
  if (!is_trappable_signal(signal_number)) return;
  signal(signal_number, SIG_IGN);
}

fn
get_entry_ignored_signals() wontthrow -> u64
{
  return 0;
}

fn
is_stack_nearly_exhausted() wontthrow -> bool
{
  constexpr ULONG_PTR reserve_byte_count = 128 * 1024;

  ULONG_PTR stack_low  = 0;
  ULONG_PTR stack_high = 0;

  GetCurrentThreadStackLimits(&stack_low, &stack_high);

  let const quarter_byte_count = (stack_high - stack_low) / 4;
  let const reserve            = reserve_byte_count < quarter_byte_count
                                     ? reserve_byte_count
                                     : quarter_byte_count;
  char      marker             = 0;

  return reinterpret_cast<ULONG_PTR>(&marker) < stack_low + reserve;
}

fn
clear_trap_handler(i32 signal_number) -> void
{
  if (!is_trappable_signal(signal_number)) return;
  if (signal_number == SIGINT)
    signal(signal_number, handle_interrupt);
  else
    signal(signal_number, SIG_DFL);
}

fn
is_parent_outside_session() wontthrow -> bool
{
  return false;
}

fn
hold_fatal_signals_for_exit_trap() throws -> void
{}

fn
release_fatal_signals_from_exit_trap() throws -> void
{}

fn
ignore_stop_key() wontthrow -> bool
{
  return false;
}

fn
restore_stop_key() wontthrow -> void
{}

fn
set_exit_trap_running(bool is_running) wontthrow -> bool
{
  unused(is_running);

  return false;
}

fn
is_termination_signal_held() wontthrow -> bool
{
  return false;
}

fn
finish_termination_signal() wontthrow -> void
{}

fn
monotonic_nanos() wontthrow -> u64
{
  static const LARGE_INTEGER frequency = [] {
    LARGE_INTEGER value{};
    QueryPerformanceFrequency(&value);

    return value;
  }();
  LARGE_INTEGER counter;
  if (frequency.QuadPart == 0) return 0;
  if (QueryPerformanceCounter(&counter) == 0) return 0;
  /* at this point: frequency is nonzero, so the division below is defined,
     and counter holds the count from QueryPerformanceCounter(). */
  const u64 whole_seconds = counter.QuadPart / frequency.QuadPart;
  const u64 remainder     = counter.QuadPart % frequency.QuadPart;

  return whole_seconds * 1000000000ULL +
         (remainder * 1000000000ULL) / static_cast<u64>(frequency.QuadPart);
}

static fn
query_parent_process_id() wontthrow -> i64
{
  let const snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return 0;
  defer { CloseHandle(snapshot); };

  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (Process32FirstW(snapshot, &entry) == FALSE) return 0;
  /* at this point: snapshot is a valid handle that the defer closes,
     and entry holds the first process record. */

  let const process_id = GetCurrentProcessId();

  do {
    if (entry.th32ProcessID == process_id)
      return static_cast<i64>(entry.th32ParentProcessID);
  } while (Process32NextW(snapshot, &entry) != FALSE);

  return 0;
}

fn
get_parent_process_id() wontthrow -> i64
{
  static const i64 parent_process_id = query_parent_process_id();

  return parent_process_id;
}

fn
get_real_user_id() wontthrow -> i64
{
  return 0;
}

fn
get_effective_user_id() wontthrow -> i64
{
  return 0;
}

fn
is_running_secure() wontthrow -> bool
{
  return false;
}

fn
get_real_group_id() wontthrow -> i64
{
  return 0;
}

fn
get_effective_group_id() wontthrow -> i64
{
  return 0;
}

fn
get_supplementary_group_ids(Allocator allocator) throws
    -> ArrayList<u32>
{
  let groups = ArrayList<u32>{allocator};
  groups.push(0);

  return groups;
}

fn
get_user_primary_group_id(u32 user_id) wontthrow -> Maybe<u32>
{
  if (user_id != 0) return None;

  return static_cast<u32>(get_real_group_id());
}

fn
get_user_group_ids(u32 user_id, Allocator allocator) throws
    -> Maybe<ArrayList<u32>>
{
  if (user_id != 0) return None;

  return get_supplementary_group_ids(allocator);
}

fn
take_spawn_failure_status() wontthrow -> Maybe<i32>
{
  let const status = SPAWN_FAILURE_STATUS;

  SPAWN_FAILURE_STATUS = None;

  return status;
}

/* Windows process ids are multiples of 4, so 4n + 1 is never one. */
fn
placeholder_process_id() wontthrow -> i64
{
  static i64 next_index = 0;

  return 4 * next_index++ + 1;
}

fn
machine_type() throws -> String
{
  SYSTEM_INFO information{};
  GetNativeSystemInfo(&information);
  switch (information.wProcessorArchitecture) {
  case PROCESSOR_ARCHITECTURE_AMD64: return String{heap_allocator(), "x86_64"};
  case PROCESSOR_ARCHITECTURE_ARM64: return String{heap_allocator(), "arm64"};
  case PROCESSOR_ARCHITECTURE_INTEL: return String{heap_allocator(), "i686"};
  case PROCESSOR_ARCHITECTURE_ARM:   return String{heap_allocator(), "arm"};
  default:                           return String{heap_allocator(), "unknown"};
  }
}

fn
executable_system_name() throws -> String
{
  return String{heap_allocator(), "Windows"};
}

static fn
windows_version() wontthrow -> OSVERSIONINFOW
{
  static const OSVERSIONINFOW version = [] {
    OSVERSIONINFOW information{};
    information.dwOSVersionInfoSize = sizeof(information);
    using rtl_get_version_fn        = LONG(WINAPI *)(OSVERSIONINFOW *);
    let const address =
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    rtl_get_version_fn get_version = nullptr;
    static_assert(sizeof(get_version) == sizeof(address));
    __builtin_memcpy(&get_version, &address, sizeof(get_version));
    if (get_version != nullptr && get_version(&information) != 0) {
      information.dwMajorVersion = 0;
    }

    return information;
  }();

  return version;
}

fn
system_release_name() throws -> String
{
  let const version = windows_version();
  if (version.dwMajorVersion == 0) return String{heap_allocator(), "unknown"};

  return String::from(version.dwMajorVersion, heap_allocator()) + "." +
         String::from(version.dwMinorVersion, heap_allocator()) + "." +
         String::from(version.dwBuildNumber, heap_allocator());
}

fn
system_version_name() throws -> String
{
  let const version = windows_version();
  if (version.dwMajorVersion == 0) return String{heap_allocator(), "unknown"};

  return String::from(version.dwBuildNumber, heap_allocator());
}

fn
machine_target_name() throws -> String
{
  return machine_type() + "-pc-msys";
}

fn
ostype_name() wontthrow -> StringView
{
  return "msys";
}

fn
executable_machine_name() throws -> String
{
#if K_ARCH_IS K_ARM64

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
  FILETIME file_time;
  GetSystemTimePreciseAsFileTime(&file_time);
  let const ticks              = filetime_ticks(file_time);
  const u64 epoch_offset_100ns = 116444736000000000ULL;
  if (ticks < epoch_offset_100ns) return 0;

  return (ticks - epoch_offset_100ns) / 10ULL;
}

fn
format_time(StringView format,
            i64        epoch,
            time_zone  zone,
            i64       *out_offset_seconds) throws -> Maybe<String>
{
  const time_t when = static_cast<time_t>(epoch);
  struct tm    broken_down{};
  let const    status = zone == time_zone::Utc ? gmtime_s(&broken_down, &when)
                                               : localtime_s(&broken_down, &when);

  if (status != 0) return None;
  if (out_offset_seconds != nullptr) {
    *out_offset_seconds =
        zone == time_zone::Utc ? 0 : -static_cast<i64>(_timezone);
    if (zone == time_zone::Local && broken_down.tm_isdst > 0) {
      *out_offset_seconds -= _dstbias;
    }
  }

  let const format_string = String{heap_allocator(), format};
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
  result.user_seconds = static_cast<double>(InterlockedCompareExchange64(
                            &CHILD_USER_TICKS, 0, 0)) /
                        10000000.0;
  result.system_seconds = static_cast<double>(InterlockedCompareExchange64(
                              &CHILD_SYSTEM_TICKS, 0, 0)) /
                          10000000.0;

  return result;
}

fn
exchange_command_peak_rss_byte_count(u64 next_byte_count) wontthrow -> u64
{
  return static_cast<u64>(InterlockedExchange64(
      &CHILD_PEAK_RSS_BYTES, static_cast<LONG64>(next_byte_count)));
}

fn
mark_own_memory() wontthrow -> own_memory_mark
{
  own_memory_mark         mark{};
  PROCESS_MEMORY_COUNTERS memory_counters{};

  memory_counters.cb = sizeof(memory_counters);
  if (GetProcessMemoryInfo(GetCurrentProcess(), &memory_counters,
                           sizeof(memory_counters)) != FALSE)
  {
    mark.current_byte_count = static_cast<u64>(memory_counters.WorkingSetSize);
    mark.peak_byte_count = static_cast<u64>(memory_counters.PeakWorkingSetSize);
  }

  return mark;
}

fn
read_process_cpu_times() wontthrow -> cpu_times
{
  cpu_times result{};
  FILETIME  creation_time{};
  FILETIME  exit_time{};
  FILETIME  kernel_time{};
  FILETIME  user_time{};
  if (GetProcessTimes(GetCurrentProcess(), &creation_time, &exit_time,
                      &kernel_time, &user_time) != FALSE)
  {
    result.self_user_seconds =
        static_cast<double>(filetime_ticks(user_time)) / 10000000.0;
    result.self_system_seconds =
        static_cast<double>(filetime_ticks(kernel_time)) / 10000000.0;
  }
  let const child_times       = read_child_cpu_times();
  result.child_user_seconds   = child_times.user_seconds;
  result.child_system_seconds = child_times.system_seconds;

  return result;
}

fn
read_malloc_heap_stats(malloc_heap_stats &stats) wontthrow -> bool
{
  unused(stats);

  return false;
}

static fn
run_measured_with_options(
    const ArrayList<String>               &argv,
    measured_output                        output,
    const windows_measured_launch_options &options) throws
    -> Maybe<measured_result>
{
  let const should_suppress_output = output == measured_output::Suppress;
  if (argv.is_empty()) return None;

  DWORD launch_error = ERROR_SUCCESS;
  defer {
    if (launch_error != ERROR_SUCCESS) SetLastError(launch_error);
  };

  measured_result result{};

  let const command_line = make_os_args(argv);

  STARTUPINFOW startup{};
  startup.cb         = sizeof(startup);
  startup.hStdInput  = options.input.value_or(GetStdHandle(STD_INPUT_HANDLE));
  startup.hStdOutput = options.output.value_or(GetStdHandle(STD_OUTPUT_HANDLE));
  startup.hStdError  = options.error.value_or(GetStdHandle(STD_ERROR_HANDLE));

  HANDLE null_handle = INVALID_HANDLE_VALUE;
  if (should_suppress_output) {
    SECURITY_ATTRIBUTES inherit_sa{};
    inherit_sa.nLength        = sizeof(inherit_sa);
    inherit_sa.bInheritHandle = TRUE;
    null_handle = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit_sa,
                              OPEN_EXISTING, 0, nullptr);
    if (null_handle == INVALID_HANDLE_VALUE) {
      launch_error = GetLastError();

      return None;
    }
    if (startup.hStdInput == nullptr ||
        startup.hStdInput == INVALID_HANDLE_VALUE)
    {
      startup.hStdInput = null_handle;
    }
    startup.hStdOutput = null_handle;
    startup.hStdError  = null_handle;
  }
  defer {
    if (null_handle != INVALID_HANDLE_VALUE) CloseHandle(null_handle);
  };

  PROCESS_INFORMATION process_info{};
  let const           is_standard_handle_set_valid =
      startup.hStdInput != nullptr &&
      startup.hStdInput != INVALID_HANDLE_VALUE &&
      startup.hStdOutput != nullptr &&
      startup.hStdOutput != INVALID_HANDLE_VALUE &&
      startup.hStdError != nullptr && startup.hStdError != INVALID_HANDLE_VALUE;
  let const should_use_standard_handles =
      is_standard_handle_set_valid &&
      (should_suppress_output || options.inherited_handle.has_value() ||
       options.input.has_value() || options.output.has_value() ||
       options.error.has_value());
  if (should_use_standard_handles) startup.dwFlags = STARTF_USESTDHANDLES;

  let const start_nanos         = monotonic_nanos();
  HANDLE    inherited_handles[] = {
      should_use_standard_handles ? startup.hStdInput : INVALID_HANDLE_VALUE,
      should_use_standard_handles ? startup.hStdOutput : INVALID_HANDLE_VALUE,
      should_use_standard_handles ? startup.hStdError : INVALID_HANDLE_VALUE,
      options.inherited_handle.value_or(INVALID_HANDLE_VALUE)};
  HANDLE job = nullptr;

  if (options.should_collect_resources)
    job = CreateJobObjectW(nullptr, nullptr);
  defer {
    if (job != nullptr) CloseHandle(job);
  };

  let const creation_flags =
      options.creation_flags | (job != nullptr ? CREATE_SUSPENDED : 0);

  if (!create_process_utf8({}, command_line.view(), {}, creation_flags, nullptr,
                           startup, inherited_handles, 4, process_info))
  {
    return None;
  }
  defer { CloseHandle(process_info.hProcess); };
  defer { CloseHandle(process_info.hThread); };

  if (job != nullptr) {
    if (AssignProcessToJobObject(job, process_info.hProcess) == FALSE) {
      CloseHandle(job);
      job = nullptr;
    }

    if (ResumeThread(process_info.hThread) == static_cast<DWORD>(-1)) {
      launch_error = GetLastError();
      TerminateProcess(process_info.hProcess, 1);

      return None;
    }
  }

  if (WaitForSingleObject(process_info.hProcess, INFINITE) != WAIT_OBJECT_0)
    return None;
  result.wall_nanos = monotonic_nanos() - start_nanos;
  read_process_accounting(process_info.hProcess, &result.resources, true);
  result.peak_rss_byte_count = result.resources.peak_rss_byte_count.value_or(0);

  DWORD exit_code = 0;
  if (GetExitCodeProcess(process_info.hProcess, &exit_code) == FALSE)
    return None;
  /* at this point: the process has exited, and exit_code holds the exit
     status of process_info.hProcess. */
  result.exit_status = static_cast<i64>(exit_code);

  if (options.should_collect_resources)
    read_process_io_usage(process_info.hProcess, result.resources);
  if (job != nullptr) fill_job_resource_usage(job, result.resources);

  ULONG64 cycle_count = 0;

  if (QueryProcessCycleTime(process_info.hProcess, &cycle_count) != FALSE) {
    if (options.should_collect_resources)
      result.resources.cpu_cycle_count = static_cast<u64>(cycle_count);
    if (cycle_count == 0) return result;
    result.perf.cpu_cycles      = static_cast<u64>(cycle_count);
    result.has_perf             = true;
    result.is_perf_process_only = true;
  }

  return result;
}

fn
run_traced(const ArrayList<String> &, measured_output) throws
    -> Maybe<traced_counts>
{
  return None;
}

fn
run_measured(const ArrayList<String> &argv,
             const Maybe<descriptor> &inherited_handle,
             measured_output          output,
             bool                     should_collect_resources,
             bool) throws -> Maybe<measured_result>
{
  windows_measured_launch_options options{};
  options.inherited_handle         = inherited_handle;
  options.should_collect_resources = should_collect_resources;

  return run_measured_with_options(argv, output, options);
}

fn
enumerate_processes(process_detail detail) throws
    -> ArrayList<process_entry>
{
  ArrayList<process_entry> processes{heap_allocator()};
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return processes;
  defer { CloseHandle(snapshot); };

  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (Process32FirstW(snapshot, &entry) == 0) return processes;

  /* at this point: snapshot is a valid toolhelp snapshot that stays open
     until return, and entry holds the first process record. */

  do {
    let name = wide_to_utf8(entry.szExeFile,
                            static_cast<usize>(lstrlenW(entry.szExeFile)),
                            heap_allocator());
    if (!name.has_value()) continue;

    process_entry process{};
    process.pid          = static_cast<i64>(entry.th32ProcessID);
    process.parent_pid   = static_cast<i64>(entry.th32ParentProcessID);
    process.name         = name.take();
    process.command_line = process.name.clone();

    if (detail == process_detail::ResourceStats) {
      process.thread_count = static_cast<u32>(entry.cntThreads);

      let handle = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ,
                               FALSE, entry.th32ProcessID);
      let const has_address_space_access = handle != nullptr;
      if (!has_address_space_access)
        handle =
            OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ,
                        FALSE, entry.th32ProcessID);
      if (handle != nullptr) {
        FILETIME creation_time{};
        FILETIME exit_time{};
        FILETIME kernel_time{};
        FILETIME user_time{};
        if (GetProcessTimes(handle, &creation_time, &exit_time, &kernel_time,
                            &user_time) != 0)
        {
          process.start_token = filetime_ticks(creation_time);
          process.cpu_milliseconds =
              (filetime_ticks(kernel_time) + filetime_ticks(user_time)) / 10000;
        }

        PROCESS_MEMORY_COUNTERS memory{};
        memory.cb = sizeof(memory);
        if (GetProcessMemoryInfo(handle, &memory, sizeof(memory)) != 0) {
          process.resident_kib     = memory.WorkingSetSize / 1024;
          process.page_fault_count = static_cast<u64>(memory.PageFaultCount);
        }

        uintptr_t                address = 0;
        MEMORY_BASIC_INFORMATION region{};
        while (has_address_space_access &&
               VirtualQueryEx(handle, reinterpret_cast<const void *>(address),
                              &region, sizeof(region)) == sizeof(region))
        {
          if (region.State != MEM_FREE)
            process.virtual_kib += region.RegionSize / 1024;
          let const next_address =
              reinterpret_cast<uintptr_t>(region.BaseAddress) +
              region.RegionSize;
          if (next_address <= address) break;
          address = next_address;
        }
        CloseHandle(handle);
      }
    }
    processes.push(steal(process));
  } while (Process32NextW(snapshot, &entry) != 0);

  return processes;
}

/* memory: the snapshot from enumerate_processes() is freed on return. the
           matched entries move into the returned list.
   time:   O(P) for enumerate_processes(), plus O(P * K) for K = pids.count(),
           because each entry runs one find() over pids. */
fn
describe_processes(const ArrayList<u32> &pids) throws
    -> ArrayList<process_entry>
{
  ArrayList<process_entry> described{heap_allocator()};
  if (pids.is_empty()) return described;

  let all = enumerate_processes(process_detail::ResourceStats);

  for (let &process : all) {
    if (pids.find(static_cast<u32>(process.pid)).has_value())
      described.push(steal(process));
  }

  return described;
}

fn
system_uptime_seconds() wontthrow -> Maybe<u64>
{
  return static_cast<u64>(GetTickCount64() / 1000);
}

fn
read_memory_status(MemoryStatus &status) wontthrow -> bool
{
  MEMORYSTATUSEX memory{};
  memory.dwLength = sizeof(memory);
  if (GlobalMemoryStatusEx(&memory) == 0) return false;

  status.total_kib        = memory.ullTotalPhys / 1024;
  status.free_kib         = memory.ullAvailPhys / 1024;
  status.available_kib    = status.free_kib;
  status.available_fields = static_cast<u32>(memory_status_field::Total) |
                            static_cast<u32>(memory_status_field::Available) |
                            static_cast<u32>(memory_status_field::Free);
  swap_status swap{};

  if (read_swap_status(swap)) {
    status.swap_total_kib = swap.total_byte_count / 1024;
    status.swap_free_kib  = swap.free_byte_count / 1024;
    status.available_fields |=
        static_cast<u32>(memory_status_field::SwapTotal) |
        static_cast<u32>(memory_status_field::SwapFree);
  }

  return true;
}

/* memory: none allocated.
   time:   one EnumPageFilesW() call. it invokes do_collect() once per page
           file, so the cost is O(F) for F page files. */
fn
read_swap_status(swap_status &status) wontthrow -> bool
{
  struct page_file_context
  {
    swap_status *status;
    u64          page_byte_count;
  };
  SYSTEM_INFO system{};
  GetSystemInfo(&system);
  page_file_context context{&status, system.dwPageSize};
  let const         do_collect = [](LPVOID                      raw_context,
                            PENUM_PAGE_FILE_INFORMATION information,
                            LPCWSTR                     name) -> BOOL {
    unused(name);
    let *context = static_cast<page_file_context *>(raw_context);
    context->status->total_byte_count +=
        static_cast<u64>(information->TotalSize) * context->page_byte_count;
    context->status->used_byte_count +=
        static_cast<u64>(information->TotalInUse) * context->page_byte_count;

    return TRUE;
  };
  if (EnumPageFilesW(do_collect, &context) == FALSE) return false;
  status.free_byte_count =
      status.total_byte_count > status.used_byte_count
          ? status.total_byte_count - status.used_byte_count
          : 0;

  return true;
}

/* memory: none.
   time:   one OpenProcess(). on success, one GetProcessIoCounters() and one
           CloseHandle(). no loops. */
fn
read_process_io_status(i64 pid, process_io_status &status) wontthrow -> bool
{
  if (pid < 0 || pid > UINT32_MAX) {
    return false;
  }
  let const process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                  static_cast<DWORD>(pid));
  if (process == nullptr) return false;
  defer { CloseHandle(process); };

  IO_COUNTERS counters{};
  if (GetProcessIoCounters(process, &counters) == FALSE) return false;

  /* at this point: process is an open handle closed on return, and counters
     holds the I/O totals of pid. */
  status.read_byte_count       = counters.ReadTransferCount;
  status.written_byte_count    = counters.WriteTransferCount;
  status.read_operation_count  = counters.ReadOperationCount;
  status.write_operation_count = counters.WriteOperationCount;
  status.has_operation_counts  = true;

  return true;
}

/* memory: reserve() on statuses and availability for N = process_ids.count()
           entries. no other allocation.
   time:   O(N) calls to read_process_io_status(). one entry is pushed for
           every id, including ids that cannot be opened. */
fn
read_process_io_statuses(const ArrayList<i64>         &process_ids,
                         ArrayList<process_io_status> &statuses,
                         ArrayList<u8>                &availability) throws -> void
{
  statuses.clear();
  availability.clear();
  statuses.reserve(process_ids.count());
  availability.reserve(process_ids.count());

  for (let const process_id : process_ids) {
    process_io_status status{};
    let const         is_available = read_process_io_status(process_id, status);
    statuses.push(status);
    availability.push(is_available ? 1 : 0);
  }
}

fn
read_system_activity_status(SystemActivityStatus &status) wontthrow -> bool
{
  FILETIME idle_time{};
  FILETIME kernel_time{};
  FILETIME user_time{};
  if (GetSystemTimes(&idle_time, &kernel_time, &user_time) != FALSE) {
    status.cpu_idle_units   = filetime_ticks(idle_time);
    let const kernel_units  = filetime_ticks(kernel_time);
    status.cpu_system_units = kernel_units > status.cpu_idle_units
                                  ? kernel_units - status.cpu_idle_units
                                  : 0;
    status.cpu_user_units   = filetime_ticks(user_time);
    status.available_fields |= static_cast<u32>(system_activity_field::Cpu);
  }

  return status.available_fields != 0;
}

static fn
hundred_nanosecond_units_to_nanoseconds(i64 units) wontthrow -> u64
{
  if (units <= 0) return 0;
  let const unsigned_units = static_cast<u64>(units);

  return unsigned_units > UINT64_MAX / 100 ? UINT64_MAX : unsigned_units * 100;
}

fn
read_disk_io_snapshot(Allocator allocator) throws -> disk_io_snapshot
{
  disk_io_snapshot snapshot{ArrayList<DiskIoStatus>{allocator},
                            monotonic_nanos()};
  constexpr u32    AVAILABLE = static_cast<u32>(disk_io_field::ReadBytes) |
                            static_cast<u32>(disk_io_field::WrittenBytes) |
                            static_cast<u32>(disk_io_field::ReadOperations) |
                            static_cast<u32>(disk_io_field::WriteOperations) |
                            static_cast<u32>(disk_io_field::ReadTime) |
                            static_cast<u32>(disk_io_field::WriteTime) |
                            static_cast<u32>(disk_io_field::IdleTime) |
                            static_cast<u32>(disk_io_field::QueueDepth);

  for (u32 disk_index = 0; disk_index < 64; disk_index++) {
    let path = String{allocator, "\\\\.\\PhysicalDrive"} +
               String::from(disk_index, allocator);
    let const wide_path = utf8_to_wide(path.view(), allocator);
    if (!wide_path.has_value()) continue;
    let const handle =
        CreateFileW(wide_path->begin(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) continue;
    defer { CloseHandle(handle); };

    DISK_PERFORMANCE performance{};
    DWORD            returned_byte_count = 0;
    if (DeviceIoControl(handle, IOCTL_DISK_PERFORMANCE, nullptr, 0,
                        &performance, sizeof(performance), &returned_byte_count,
                        nullptr) == FALSE ||
        returned_byte_count < sizeof(performance))
    {
      continue;
    }

    snapshot.disks.push(DiskIoStatus{
        String{allocator, "PhysicalDrive"}
        +
            String::from(disk_index, allocator),
        performance.BytesRead.QuadPart < 0
            ? 0
            : static_cast<u64>(performance.BytesRead.QuadPart),
        performance.BytesWritten.QuadPart < 0
            ? 0
            : static_cast<u64>(performance.BytesWritten.QuadPart),
        performance.ReadCount,
        performance.WriteCount,
        hundred_nanosecond_units_to_nanoseconds(performance.ReadTime.QuadPart),
        hundred_nanosecond_units_to_nanoseconds(performance.WriteTime.QuadPart),
        0,
        hundred_nanosecond_units_to_nanoseconds(performance.IdleTime.QuadPart),
        0,
        performance.QueueDepth,
        0,
        0,
        0,
        0,
        AVAILABLE,
    });
  }

  return snapshot;
}

fn
processor_model_name(Allocator allocator) throws -> Maybe<String>
{
  wchar_t   name_buffer[256]{};
  DWORD     name_byte_count = sizeof(name_buffer);
  let const status          = RegGetValueW(
      HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
      L"ProcessorNameString", RRF_RT_REG_SZ, nullptr, name_buffer,
      &name_byte_count);
  if (status != ERROR_SUCCESS) return None;

  return wide_to_utf8(name_buffer, static_cast<usize>(lstrlenW(name_buffer)),
                      allocator);
}

fn
has_process_open_file_listing() wontthrow -> bool
{
  return false;
}

fn
list_process_open_files(i64                      pid,
                        Allocator                allocator,
                        process_open_file_detail detail) throws
    -> ArrayList<process_open_file>
{
  unused(pid);
  unused(detail);

  return ArrayList<process_open_file>{allocator};
}

static fn
utf8_to_absolute_wide_path(StringView path, Allocator allocator) throws
    -> Maybe<ArrayList<wchar_t>>
{
  let wide_path = path_to_wide(path, allocator);
  if (!wide_path.has_value()) return None;

  let absolute_length =
      GetFullPathNameW(wide_path->begin(), 0, nullptr, nullptr);
  if (absolute_length == 0) return None;
  ArrayList<wchar_t> absolute_path{allocator};

  for (usize attempt_count = 0; attempt_count < 4; attempt_count++) {
    absolute_path.reserve(static_cast<usize>(absolute_length));
    let const written = GetFullPathNameW(wide_path->begin(), absolute_length,
                                         absolute_path.begin(), nullptr);
    if (written == 0) return None;
    if (written < absolute_length) return absolute_path;
    if (written == MAXDWORD) return None;
    absolute_length = written + 1;
  }

  SetLastError(ERROR_INSUFFICIENT_BUFFER);

  return None;
}

/* memory: all queries share one scratch image buffer. users gains one entry
           for each process that is not a duplicate within its query.
   time:   each query makes up to 9 RmGetList() calls and one OpenProcess()
           call per process. duplicate checks scan the earlier users from the
           same query and cost O(M^2) for M processes. */
fn
scan_process_file_users(const ArrayList<process_file_query> &queries,
                        ArrayList<process_file_user>        &users,
                        Allocator scratch) throws -> Maybe<u32>
{
  constexpr DWORD    MAXIMUM_IMAGE_PATH_LENGTH = 32768;
  ArrayList<wchar_t> image_path{scratch};

  for (let const &query : queries) {
    let wide_path = utf8_to_absolute_wide_path(query.path, scratch);
    if (!wide_path.has_value()) return query.query_position;

    DWORD   session_handle = 0;
    wchar_t session_key[CCH_RM_SESSION_KEY + 1]{};
    let     result = RmStartSession(&session_handle, 0, session_key);
    if (result != ERROR_SUCCESS) {
      SetLastError(result);

      return query.query_position;
    }
    defer { RmEndSession(session_handle); };

    LPCWSTR filenames[] = {wide_path->begin()};
    result = RmRegisterResources(session_handle, 1, filenames, 0, nullptr, 0,
                                 nullptr);
    if (result != ERROR_SUCCESS) {
      SetLastError(result);

      return query.query_position;
    }

    UINT  required_count = 0;
    UINT  process_count  = 0;
    DWORD reboot_reasons = 0;

    constexpr usize            LIST_ATTEMPT_COUNT = 9;
    ArrayList<RM_PROCESS_INFO> process_infos{scratch};

    for (usize attempt_count = 0; attempt_count < LIST_ATTEMPT_COUNT;
         attempt_count++)
    {
      result = RmGetList(session_handle, &required_count, &process_count,
                         process_infos.begin(), &reboot_reasons);
      if (result == ERROR_SUCCESS) break;
      if (result != ERROR_MORE_DATA || attempt_count + 1 == LIST_ATTEMPT_COUNT)
      {
        SetLastError(result);

        return query.query_position;
      }
      process_count = required_count + required_count / 2 + 16;
      process_infos.reserve(process_count);
    }

    /* at this point: result is ERROR_SUCCESS, session_handle has the query
       file registered, and the first process_count entries of process_infos
       hold the RmGetList() output. */
    let const query_user_start = users.count();

    /* e.g. pids = [4120, 812, 4120], users empty on entry, query_user_start = 0
       -> 4120 is pushed as users[0], 812 as users[1]; the second 4120 matches
          users[0] and is skipped, so users ends as [4120, 812] */
    for (UINT process_position = 0; process_position < process_count;
         process_position++)
    {
      let const pid =
          process_infos.begin()[process_position].Process.dwProcessId;
      bool is_duplicate = false;

      for (usize user_position = query_user_start;
           user_position < users.count(); user_position++)
      {
        let const &user = users[user_position];
        if (user.pid == pid) {
          is_duplicate = true;
          break;
        }
      }

      if (is_duplicate) continue;
      let       use_mask = static_cast<u8>(process_file_use::File);
      let const process =
          OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
      if (process != nullptr) {
        defer { CloseHandle(process); };
        image_path.reserve(MAXIMUM_IMAGE_PATH_LENGTH);
        DWORD image_path_length = MAXIMUM_IMAGE_PATH_LENGTH;
        if (QueryFullProcessImageNameW(process, 0, image_path.begin(),
                                       &image_path_length) != FALSE)
        {
          let image_path_utf8 =
              wide_to_utf8(image_path.begin(),
                           static_cast<usize>(image_path_length), scratch);
          file_status image_status{};
          if (image_path_utf8.has_value() &&
              stat_path_following(image_path_utf8->view(), image_status) &&
              image_status.device_id == query.device_id &&
              image_status.file_id == query.file_id)
          {
            use_mask |= static_cast<u8>(process_file_use::Executable);
          }
        }
      }
      users.push(process_file_user{pid, 0, query.query_position, use_mask});
    }
  }

  return None;
}

fn
process_file_query_is_supported(const file_status       &status,
                                process_file_match_scope scope)
    wontthrow -> bool
{
  return scope == process_file_match_scope::File &&
         file_type_letter(status.mode) != 'd';
}

fn
process_owner_name(u32 pid, u32 owner_id, Allocator allocator) throws
    -> Maybe<String>
{
  unused(owner_id);
  let const process =
      OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (process == nullptr) return None;
  defer { CloseHandle(process); };

  HANDLE token = nullptr;
  if (OpenProcessToken(process, TOKEN_QUERY, &token) == FALSE) return None;
  defer { CloseHandle(token); };

  DWORD token_byte_count = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &token_byte_count);
  if (token_byte_count == 0) return None;
  ArrayList<u8> token_buffer{allocator};
  token_buffer.reserve(token_byte_count);
  if (GetTokenInformation(token, TokenUser, token_buffer.begin(),
                          token_byte_count, &token_byte_count) == FALSE)
    return None;
  let const *token_user =
      reinterpret_cast<const TOKEN_USER *>(token_buffer.begin());

  DWORD        name_length   = 0;
  DWORD        domain_length = 0;
  SID_NAME_USE sid_type{};
  LookupAccountSidW(nullptr, token_user->User.Sid, nullptr, &name_length,
                    nullptr, &domain_length, &sid_type);
  if (name_length == 0) return None;
  ArrayList<wchar_t> name{allocator};
  ArrayList<wchar_t> domain{allocator};
  name.reserve(name_length);
  domain.reserve(domain_length == 0 ? 1 : domain_length);
  if (LookupAccountSidW(nullptr, token_user->User.Sid, name.begin(),
                        &name_length, domain.begin(), &domain_length,
                        &sid_type) == FALSE)
    return None;
  if (name_length > 0 && name.begin()[name_length - 1] == L'\0') {
    name_length--;
  }
  if (domain_length > 0 && domain.begin()[domain_length - 1] == L'\0') {
    domain_length--;
  }

  /* at this point: token_user points into token_buffer, which holds the
     TOKEN_USER from GetTokenInformation(). name and domain each hold their
     length in wchar_t, excluding any terminating null. */
  let user_name = wide_to_utf8(name.begin(), name_length, allocator);
  if (!user_name.has_value()) return None;
  if (domain_length == 0) return user_name;
  let domain_name = wide_to_utf8(domain.begin(), domain_length, allocator);
  if (!domain_name.has_value()) return None;
  let qualified_name = String{allocator, domain_name->view()};
  qualified_name += '\\';
  qualified_name += user_name->view();

  return qualified_name;
}

} /* namespace os */

} /* namespace koshka */
