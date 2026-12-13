/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file is the single platform translation unit. It selects and includes
 * the POSIX or Win32 source fragments so the build compiles one native backend.
 * It also implements shared process ownership, pending signal state,
 * descriptor and environment epochs, complete reads, regular expressions,
 * wide-integer division, file creation masks, and CRC32C dispatch.
 */

#include "Platform.hpp"

#include "../EvalVariablesInternal.hpp"

namespace koshka {
namespace os {

pure fn
goodcore_tools() wontthrow -> goodcore_platform_tools
{
#if K_PLATFORM_IS K_APPLE

  return {"otool", "lldb", goodcore_capture_mode::Lldb, true};
#elif K_PLATFORM_IS K_LINUX

  return {"ldd", "gcore", goodcore_capture_mode::Gcore, false};
#else

  return {{}, {}, goodcore_capture_mode::Unsupported, false};
#endif
}

pure fn
evildisk_tools() wontthrow -> evildisk_platform_tools
{
#if K_PLATFORM_IS K_APPLE

  return {"diskutil", "info"};
#else

  return {{}, {}};
#endif
}

fn
system_configuration(system_configuration_key key) wontthrow -> Maybe<i64>
{
  let const result = query_system_configuration(key);

  if (result.status != configuration_query_status::Value) return None;

  return result.value;
}

fn
path_configuration(StringView path, path_configuration_key key) wontthrow
    -> Maybe<i64>
{
  let const result = query_path_configuration(path, key);

  if (result.status != configuration_query_status::Value) return None;

  return result.value;
}

fn
path_is_older_than(StringView first, StringView second) wontthrow -> bool
{
  return path_is_newer_than(second, first);
}

fn
DirectoryCursor::collect(Allocator allocator) throws
    -> Maybe<ArrayList<Path::DirectoryChild>>
{
  if (!is_open()) return None;

  let  entries       = ArrayList<Path::DirectoryChild>{allocator};
  bool did_fail_read = false;

  while (let entry = next(allocator, &did_fail_read)) {
    entries.push(entry.take());
  }

  if (did_fail_read) return None;

  return entries;
}

pure fn
TerminalEchoGuard::did_succeed() const wontthrow -> bool
{
  return m_did_succeed;
}

static fn
is_trappable_signal(i32 signal_number) wontthrow -> bool;

static u64 ENVIRONMENT_EPOCH = 0;

pure fn
get_environment_epoch() wontthrow -> u64
{
  return ENVIRONMENT_EPOCH;
}

} /* namespace os */
} /* namespace koshka */

#if K_PLATFORM_IS K_POSIX
#include <sys/mman.h>
#endif

#if (K_ARCH_IS K_X86_64) && (K_PLATFORM_ISNT K_COSMO)
#include <immintrin.h>
#elif K_ARCH_IS K_ARM64
#include <arm_acle.h>
#if K_PLATFORM_IS K_LINUX
#include <sys/auxv.h>
#endif
#endif

#if defined KOSH_VENDORED_REGEX || defined KOSH_SEPARATE_SPAN_REGEX
#include "../../vendor/regex/span.h"

struct alignas(max_align_t) regex_allocation_header
{
  size_t allocation_length;
  size_t payload_length;
};

/* memory: allocates sizeof(regex_allocation_header) + length bytes from
           uncached_heap_allocator(). the caller frees the block with
           kosh_regex_release() or kosh_regex_reallocate().
   time:   one raw_alloc() call. */
extern "C" void *
kosh_regex_allocate(size_t length)
{
  if (length > SIZE_MAX - sizeof(regex_allocation_header)) return nullptr;

  let const allocation_length     = sizeof(regex_allocation_header) + length;
  regex_allocation_header *header = nullptr;

  try {
    header = static_cast<regex_allocation_header *>(
        koshka::uncached_heap_allocator().raw_alloc(
            allocation_length, alignof(regex_allocation_header)));
  } catch (...) {
    return nullptr;
  }

  if (header == nullptr) return nullptr;

  header->allocation_length = allocation_length;
  header->payload_length    = length;

  return header + 1;
}

extern "C" void *
kosh_regex_allocate_zeroed(size_t count, size_t length)
{
  if (length != 0 && count > SIZE_MAX / length) {
    return nullptr;
  }

  let const payload_length = count * length;
  let       pointer        = kosh_regex_allocate(payload_length);

  if (pointer != nullptr) memset(pointer, 0, payload_length);

  return pointer;
}

extern "C" void
kosh_regex_release(void *pointer)
{
  if (pointer == nullptr) return;

  let header = static_cast<regex_allocation_header *>(pointer) - 1;

  koshka::uncached_heap_allocator().raw_free(header, header->allocation_length,
                                             alignof(regex_allocation_header));
}

extern "C" void *
kosh_regex_reallocate(void *pointer, size_t length)
{
  if (pointer == nullptr) return kosh_regex_allocate(length);
  if (length == 0) {
    kosh_regex_release(pointer);

    return nullptr;
  }

  if (length > SIZE_MAX - sizeof(regex_allocation_header)) return nullptr;

  /* at this point: pointer is non-null, length is nonzero, and adding the
     header size to length does not overflow. */
  let       old_header = static_cast<regex_allocation_header *>(pointer) - 1;
  let const allocation_length = sizeof(regex_allocation_header) + length;

  try {
    let header = static_cast<regex_allocation_header *>(
        koshka::uncached_heap_allocator().raw_realloc(
            old_header, old_header->allocation_length, allocation_length,
            alignof(regex_allocation_header)));

    header->allocation_length = allocation_length;
    header->payload_length    = length;

    return header + 1;
  } catch (...) {
    return nullptr;
  }
}
#endif

#if K_PLATFORM_IS K_POSIX
/* clang-format off */
#include "PlatformPosixExtra.cpp"
#include "PlatformPosix.cpp"
#include "PlatformPosixFilesystem.cpp"
#include "PlatformPosixFilesystemExtra.cpp"
#include "PlatformPosixProcess.cpp"
/* clang-format on */
#elif K_PLATFORM_IS K_WIN32
#include "PlatformWin32.cpp"
#include "PlatformWin32Filesystem.cpp"
#include "PlatformWin32Process.cpp"
#else
#error Unsupported platform
#endif

namespace koshka {

static fn
should_color_catastrophic_failure() wontthrow -> bool
{
  if (!os::is_stdin_a_tty() || !os::is_stderr_a_tty()) return false;

#if K_PLATFORM_IS K_POSIX
  let const no_color = getenv("NO_COLOR");
  let const term     = getenv("TERM");

  return (no_color == nullptr || no_color[0] == '\0') &&
         (term == nullptr || strcmp(term, "dumb") != 0);
#elif K_PLATFORM_IS K_WIN32
  char environment_value[5];

  if (GetEnvironmentVariableA("NO_COLOR", environment_value,
                              sizeof(environment_value)) != 0)
  {
    return false;
  }

  if (GetEnvironmentVariableA("TERM", environment_value,
                              sizeof(environment_value)) == 4 &&
      memcmp(environment_value, "dumb", 4) == 0)
  {
    return false;
  }

  DWORD console_mode = 0;
  if (GetConsoleMode(KOSH_STDERR, &console_mode) == FALSE) return false;

  let const required_console_mode =
      ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING;

  return (console_mode & required_console_mode) == required_console_mode;
#endif
}

static fn
get_catastrophic_source_position(StringView file) wontthrow -> Maybe<usize>
{
  let source_position = Maybe<usize>{};

  for (usize position = 0; position + 4 <= file.length; position++) {
    if ((position == 0 || file.data[position - 1] == '/' ||
         file.data[position - 1] == '\\') &&
        memcmp(file.data + position, "src", 3) == 0 &&
        (file.data[position + 3] == '/' || file.data[position + 3] == '\\'))
    {
      source_position = position;
    }
  }

  return source_position;
}

cold wontreturn fn
report_catastrophic_guarantee_failure(const char *file,
                                      usize       file_byte_count,
                                      const char *line,
                                      usize       line_byte_count,
                                      const char *reason,
                                      usize       reason_byte_count) wontthrow -> void
{
#if K_PLATFORM_IS K_WIN32
  os::run_fatal_exit_hook();
#endif

  static constexpr StringView footer{".\nExiting after a catastrophic failure. "
                                     "Please report this to a developer.\n"};
  char                        buffer[4096];
  let const                   body_capacity   = sizeof(buffer) - footer.length;
  usize                       used_byte_count = 0;

  let const do_append = [&](StringView text) wontthrow {
    let const remaining_byte_count = body_capacity - used_byte_count;
    let const copied_byte_count =
        text.length < remaining_byte_count ? text.length : remaining_byte_count;

    if (copied_byte_count != 0)
      memcpy(buffer + used_byte_count, text.data, copied_byte_count);
    used_byte_count += copied_byte_count;
  };

  do_append(should_color_catastrophic_failure()
                ? "kosh: \x1b[1;91mfatal\x1b[0m: "
                : "kosh: fatal: ");

  let const source_position =
      get_catastrophic_source_position({file, file_byte_count});
  let const offset = source_position.value_or(0);

  if (!source_position.has_value()) do_append("src/");
  let const source_buffer_position = used_byte_count;
  do_append({file + offset, file_byte_count - offset});

  for (usize position = source_buffer_position; position < used_byte_count;
       position++)
  {
    if (buffer[position] == '\\') buffer[position] = '/';
  }

  do_append(":");
  do_append({line, line_byte_count});
  do_append(": ");

  if (reason_byte_count != 0 && reason[reason_byte_count - 1] == '.')
    reason_byte_count--;
  do_append({reason, reason_byte_count});
  memcpy(buffer + used_byte_count, footer.data, footer.length);
  used_byte_count += footer.length;

  os::write_catastrophic_failure(buffer, used_byte_count);
#if !defined NDEBUG
  t__debugtrap();
#else
  os::exit_process_immediately(1);
#endif
}

} /* namespace koshka */

/* the MSVC runtime has no libsupc++ or libc++abi handler variables, so it
   keeps its own terminate handler. */
#if K_COMPILER_ISNT K_MSVC
extern "C" fn
__cxa_current_exception_type() wontthrow -> opaque *;

static fn
write_terminate_text(koshka::StringView text) wontthrow -> void
{
  unused(koshka::os::write_all(KOSH_STDERR, text.data, text.length));
}

static fn
write_terminate_number(i64 value) wontthrow -> void
{
  char buffer[24];

  write_terminate_text(
      koshka::utils::int_to_text_into(value, buffer, sizeof(buffer)));
}

/* The C++ runtime's default terminate handlers demangle the type of the
   active exception, which links a demangler of about 115 KB. These
   definitions replace the default handler variables of libsupc++ and of
   libc++abi, so neither runtime object with the demangler is linked. The
   handler reports the escaped exception and the process state without
   allocating, then aborts. */
static fn
koshka_terminate() wontthrow -> void
{
  using namespace koshka;

  write_terminate_text("error: The shell stopped because an exception "
                       "reached no handler.\n");
  if (__cxa_current_exception_type() == nullptr) {
    write_terminate_text("note: No exception was active, so the runtime "
                         "called terminate directly.\n");
  } else {
    try {
      throw;
    } catch (const ErrorBase &error) {
      write_terminate_text("note: The exception is a shell error: ");
      write_terminate_text(error.message().view());
      write_terminate_text("\n");
    } catch (...) {
      write_terminate_text("note: The exception is not a shell error.\n");
    }
  }

  let const counts = os::get_process_launch_counts();

  write_terminate_text("note: Process ");
  write_terminate_number(os::get_current_process_id());
  write_terminate_text(", shell process ");
  write_terminate_number(os::get_shell_process_id());
  write_terminate_text(", parent process ");
  write_terminate_number(os::get_parent_process_id());
  write_terminate_text(os::is_child_process() ? ", in a forked child.\n"
                                              : ", in the shell itself.\n");
  write_terminate_text("note: The shell forked ");
  write_terminate_number(static_cast<i64>(counts.fork_count));
  write_terminate_text(" times and replaced a process image ");
  write_terminate_number(static_cast<i64>(counts.exec_count));
  write_terminate_text(" times.\n");
  write_terminate_text("note: Build " KOSH_BUILD_MODE
                       " at commit " KOSH_COMMIT_HASH ".\n");
  abort();
}

namespace __cxxabiv1 {
extern void (*__terminate_handler)();
void (*__terminate_handler)() = koshka_terminate;
} /* namespace __cxxabiv1 */

/* libc++abi keeps these three variables in one object, so all of them are
   defined here. A null new handler is the libc++abi default. */
extern "C"
{
extern void (*__cxa_terminate_handler)();
extern void (*__cxa_unexpected_handler)();
extern void (*__cxa_new_handler)();
void (*__cxa_terminate_handler)()  = koshka_terminate;
void (*__cxa_unexpected_handler)() = koshka_terminate;
void (*__cxa_new_handler)()        = nullptr;
}
#endif

namespace koshka {
namespace os {

cold fn
list_directory(StringView dir) throws -> Maybe<ArrayList<String>>
{
  return list_directory(dir, heap_allocator());
}

cold fn
list_directory(StringView dir, Allocator allocator) throws
    -> Maybe<ArrayList<String>>
{
  let entries = list_directory_typed(dir, allocator);

  if (!entries.has_value()) return None;

  let names = ArrayList<String>{allocator};

  names.reserve(entries->count());

  for (let &entry : *entries)
    names.push(steal(entry.name));

  LOG(All, "read %zu entries from the directory '%.*s'", names.count(),
      static_cast<int>(dir.length), dir.data);

  return names;
}

fn
environment_names() throws -> ArrayList<String>
{
  ArrayList<String> names{heap_allocator()};

  for_each_environment_name(&names, [](opaque *context, StringView name) {
    static_cast<ArrayList<String> *>(context)->push_managed(name);
  });

  return names;
}

SubshellBootstrap::SubshellBootstrap(SubshellBootstrap &&other) noexcept
    : payload(steal(other.payload)), source_origin(steal(other.source_origin)),
      processes(steal(other.processes)), source_length(other.source_length),
      evaluation_mode(other.evaluation_mode),
      is_process_owner(other.is_process_owner),
      should_use_command_string_status(other.should_use_command_string_status)
{
  other.source_length                    = 0;
  other.evaluation_mode                  = root_evaluation_mode::Normal;
  other.is_process_owner                 = false;
  other.should_use_command_string_status = false;
}

SubshellBootstrap::~SubshellBootstrap() { close_owned_processes(); }

fn
SubshellBootstrap::operator=(SubshellBootstrap &&other) noexcept
    -> SubshellBootstrap &
{
  if (this == &other) return *this;

  close_owned_processes();
  payload                          = steal(other.payload);
  source_origin                    = steal(other.source_origin);
  processes                        = steal(other.processes);
  source_length                    = other.source_length;
  evaluation_mode                  = other.evaluation_mode;
  is_process_owner                 = other.is_process_owner;
  should_use_command_string_status = other.should_use_command_string_status;
  other.source_length              = 0;
  other.evaluation_mode            = root_evaluation_mode::Normal;
  other.is_process_owner           = false;
  other.should_use_command_string_status = false;

  return *this;
}

ProgramCapture::ProgramCapture(ProgramCapture &&other) noexcept
    : m_child(other.m_child), m_output(other.m_output),
      m_deadline_nanos(other.m_deadline_nanos),
      m_captured(steal(other.m_captured)), m_exit_status(other.m_exit_status)
{
  other.m_child  = KOSH_INVALID_PROCESS;
  other.m_output = KOSH_INVALID_FD;
}

fn
ProgramCapture::operator=(ProgramCapture &&other) noexcept -> ProgramCapture &
{
  if (this == &other) return *this;

  abandon();
  m_child          = other.m_child;
  m_output         = other.m_output;
  m_deadline_nanos = other.m_deadline_nanos;
  m_captured       = steal(other.m_captured);
  m_exit_status    = other.m_exit_status;
  other.m_child    = KOSH_INVALID_PROCESS;
  other.m_output   = KOSH_INVALID_FD;

  return *this;
}

ProgramCapture::~ProgramCapture() { abandon(); }

fn
ProgramCapture::take_output() wontthrow -> String
{
  return steal(m_captured);
}

fn
capture_program_output(const ArrayList<String> &argv, u64 timeout_nanos)
    wontthrow
    -> Maybe<String>
{
  let capture = ProgramCapture::start(argv, timeout_nanos);

  if (!capture.has_value()) return None;

  loop {
    switch (capture->step()) {
    case ProgramCapture::State::Finished: return capture->take_output();
    case ProgramCapture::State::Failed:   return None;
    case ProgramCapture::State::Running:  capture->wait(timeout_nanos); break;
    }
  }
}

fn
program_exits_successfully(const ArrayList<String> &argv,
                           u64                      timeout_nanos) wontthrow -> bool
{
  let capture = ProgramCapture::start(argv, timeout_nanos);

  if (!capture.has_value()) return false;

  loop {
    switch (capture->step()) {
    case ProgramCapture::State::Finished:
      return capture->get_exit_status().value_or(-1) == 0;
    case ProgramCapture::State::Failed:  return false;
    case ProgramCapture::State::Running: capture->wait(timeout_nanos); break;
    }
  }
}

fn
ScopedEnvironment::set(StringView key, StringView value) throws -> void
{
  m_saved.reserve(m_saved.count() + 1);
  m_saved.push(saved_variable{
      String{heap_allocator(), key},
      get_environment_variable(key)
  });
  set_environment_variable(key, value);
}

ScopedEnvironment::~ScopedEnvironment()
{
  /* restores in reverse order, so a key set twice ends with the value saved
     before its first set(). */
  for (usize index = m_saved.count(); index > 0; index--) {
    let const &saved = m_saved[index - 1];

    try {
      if (saved.previous.has_value())
        set_environment_variable(saved.key.view(), saved.previous->view());
      else
        unset_environment_variable(saved.key.view());
    } catch (...) {}
  }
}

static fn
take_environment_variable(StringView key) throws -> Maybe<String>
{
  let text = get_environment_variable(key);

  if (text.has_value()) unset_environment_variable(key);

  return text;
}

fn
InheritedSubshellState::apply_to(ScopedEnvironment &environment) const throws -> void
{
  environment.set(internal::PREVIOUS_EXIT_STATUS,
                  String::from(previous_exit_status, heap_allocator()).view());
  environment.set(internal::SHELL_PROCESS_ID,
                  String::from(shell_process_id, heap_allocator()).view());
  environment.set(
      internal::SHELL_PARENT_PROCESS_ID,
      String::from(shell_parent_process_id, heap_allocator()).view());
  environment.set(internal::SUBSHELL_DEPTH,
                  String::from(subshell_depth, heap_allocator()).view());
}

fn
InheritedSubshellState::take_from_environment() throws
    -> Maybe<InheritedSubshellState>
{
  /* e.g. the four variables hold "2", "0", "1", and "3" for status, process
     id, parent process id, and depth. take_environment_variable() unsets each
     one and returns its text. the texts parse to 2, 0, 1, and 3. process id 0
     fails the > 0 check, so the result is None and the variables stay unset. */
  let const status_text =
      take_environment_variable(internal::PREVIOUS_EXIT_STATUS);
  let const process_id_text =
      take_environment_variable(internal::SHELL_PROCESS_ID);
  let const parent_process_id_text =
      take_environment_variable(internal::SHELL_PARENT_PROCESS_ID);
  let const depth_text = take_environment_variable(internal::SUBSHELL_DEPTH);

  if (!status_text.has_value() || !process_id_text.has_value() ||
      !parent_process_id_text.has_value() || !depth_text.has_value())
  {
    return None;
  }

  let const status            = status_text->view().to<i32>();
  let const process_id        = process_id_text->view().to<i64>();
  let const parent_process_id = parent_process_id_text->view().to<i64>();
  let const depth             = depth_text->view().to<u64>();

  if (status.is_error() || process_id.is_error() ||
      parent_process_id.is_error() || depth.is_error())
  {
    return None;
  }

  if (process_id.value() <= 0 || depth.value() > static_cast<u64>(SIZE_MAX)) {
    return None;
  }

  /* at this point: the four variables are unset, process_id is positive, and
     depth fits in usize. */

  return InheritedSubshellState{
      .previous_exit_status    = status.value(),
      .shell_process_id        = process_id.value(),
      .shell_parent_process_id = parent_process_id.value(),
      .subshell_depth          = static_cast<usize>(depth.value()),
  };
}

fn
InheritedSubshellState::clear_environment() throws -> void
{
  unset_environment_variable(internal::PREVIOUS_EXIT_STATUS);
  unset_environment_variable(internal::SHELL_PROCESS_ID);
  unset_environment_variable(internal::SHELL_PARENT_PROCESS_ID);
  unset_environment_variable(internal::SUBSHELL_DEPTH);
}

fn
SubshellBootstrap::release_process_ownership() wontthrow -> void
{
  is_process_owner = false;
}

fn
SubshellBootstrap::close_owned_processes() wontthrow -> void
{
  if (!is_process_owner) return;

  for (let const process : processes)
    close_process_reference(process);

  is_process_owner = false;
}

fn
divide_u128_by_u64(u64 high, u64 low, u64 divisor) wontthrow
    -> u128_division_result
{
  /* the high limb is the initial remainder. this bound excludes division
     by zero and ensures that the quotient fits in the low limb. */
  GUARANTEE(high < divisor);

#if (K_COMPILER_IS K_MSVC) && (K_ARCH_IS K_X86_64) && (K_COMPILER_ISNT K_CLANG)
  u64       remainder = 0;
  let const quotient  = _udiv128(high, low, divisor, &remainder);

  return {quotient, remainder};
#elif K_COMPILER_IS K_MSVC
  u64 quotient  = 0;
  u64 remainder = high;

  for (u32 bit_position = 64; bit_position > 0; bit_position--) {
    let const has_overflow = (remainder >> 63u) != 0;

    /* the carry represents bit 64 of the doubled remainder. subtraction
       restores a remainder below the divisor even when the shift wraps. */
    remainder = (remainder << 1u) | ((low >> (bit_position - 1)) & 1u);
    if (has_overflow || remainder >= divisor) {
      remainder -= divisor;
      quotient |= u64{1} << (bit_position - 1);
    }
  }

  return {quotient, remainder};
#else
  let const dividend = (static_cast<u128>(high) << 64u) | low;

  return {static_cast<u64>(dividend / divisor),
          static_cast<u64>(dividend % divisor)};
#endif
}

static fn
is_trappable_signal(i32 signal_number) wontthrow -> bool
{
  return signal_number > 0 && signal_number < SIGNAL_FLAG_COUNT;
}

fn
take_pending_signal() wontthrow -> i32
{
  for (i32 number = 1; number < SIGNAL_FLAG_COUNT; number++) {
    if (PENDING_SIGNAL_FLAGS[number] != 0) {
      PENDING_SIGNAL_FLAGS[number] = 0;

      return number;
    }
  }

  return 0;
}

fn
peek_pending_signal_besides_child() wontthrow -> i32
{
  if (is_termination_signal_held()) return TERMINATION_SIGNAL;

  for (i32 number = 1; number < SIGNAL_FLAG_COUNT; number++) {
    if (number == CHILD_SIGNAL_NUMBER) continue;

    if (PENDING_SIGNAL_FLAGS[number] != 0) return number;
  }

  return 0;
}

static u32  REAPED_CHILD_COUNT      = 0;
static bool DID_REAPED_CHILD_ARRIVE = false;

volatile sig_atomic_t CHILD_TRAP_ARMED = 0;

fn
finish_nested_command_peak(u64 outer_byte_count) wontthrow -> u64
{
  let const inner_byte_count = exchange_command_peak_rss_byte_count(0);

  exchange_command_peak_rss_byte_count(inner_byte_count > outer_byte_count
                                           ? inner_byte_count
                                           : outer_byte_count);

  return inner_byte_count;
}

fn
set_child_trap_armed(child_trap_arming arming) wontthrow -> void
{
  CHILD_TRAP_ARMED = arming == child_trap_arming::Armed ? 1 : 0;
}

fn
note_child_reaped() wontthrow -> void
{
  if (CHILD_TRAP_ARMED == 0) return;

  REAPED_CHILD_COUNT += 1;
  DID_REAPED_CHILD_ARRIVE = true;
  SIGNAL_PENDING          = 1;
}

fn
take_reaped_child_count() wontthrow -> u32
{
  let const reaped_count = REAPED_CHILD_COUNT;

  REAPED_CHILD_COUNT = 0;

  return reaped_count;
}

fn
has_reaped_child_arrival() wontthrow -> bool
{
  return DID_REAPED_CHILD_ARRIVE;
}

fn
clear_reaped_child_arrival() wontthrow -> void
{
  DID_REAPED_CHILD_ARRIVE = false;
}

fn
get_shell_process_id() wontthrow -> i64
{
  return static_cast<i64>(PARENT_SHELL_PID);
}

fn
set_shell_process_id(i64 pid) wontthrow -> void
{
  PARENT_SHELL_PID = static_cast<decltype(PARENT_SHELL_PID)>(pid);
}

fn
get_shell_parent_process_id() wontthrow -> i64
{
  return static_cast<i64>(PARENT_SHELL_PARENT_PID);
}

fn
set_shell_parent_process_id(i64 pid) wontthrow -> void
{
  PARENT_SHELL_PARENT_PID = static_cast<decltype(PARENT_SHELL_PARENT_PID)>(pid);
}

fn
get_file_creation_mask() wontthrow -> u32
{
  /* umask() has no read-only call, so the mask is set to 0 and restored. a
     file created by another thread during that window is created without the
     mask. */
  let const previous_mask = KOSH_UMASK(0);

  KOSH_UMASK(previous_mask);

  return static_cast<u32>(previous_mask);
}

fn
set_file_creation_mask(u32 mask) wontthrow -> void
{
  KOSH_UMASK(mask);
}

fn
descriptor_is_shell_fd(os::descriptor fd, i32 shell_fd) wontthrow -> bool
{
  return fd == descriptor_for_shell_fd(shell_fd);
}

/* position holds the [ of a bracket expression. the result is the first byte
   after it, or the end of the pattern when the bracket stays open. */
static fn
position_after_regex_bracket(StringView pattern, usize position) wontthrow
    -> usize
{
  position++;
  if (position < pattern.length && pattern[position] == '^') {
    position++;
  }

  if (position < pattern.length && pattern[position] == ']') {
    position++;
  }

  while (position < pattern.length && pattern[position] != ']') {
    let const kind =
        position + 1 < pattern.length ? pattern[position + 1] : '\0';

    if (pattern[position] != '[' || (kind != ':' && kind != '.' && kind != '='))
    {
      position++;
      continue;
    }

    position += 2;

    while (position + 1 < pattern.length &&
           (pattern[position] != kind || pattern[position + 1] != ']'))
    {
      position++;
    }

    position += 2;
  }

  return position < pattern.length ? position + 1 : pattern.length;
}

/* position starts after the opening brace. on success, it moves past the
   closing brace and the result estimates expansion size. parsed counts are
   clamped to MAX_REPEAT_BOUND, and an open upper bound uses minimum + 1. */
static fn
parse_regex_repeat_bound(StringView pattern,
                         usize     &position,
                         bool       is_extended) wontthrow -> Maybe<u64>
{
  static constexpr u64 MAX_REPEAT_BOUND = u64{1} << 20;

  u64   minimum   = 0;
  u64   maximum   = 0;
  bool  has_comma = false;
  bool  has_digit = false;
  usize cursor    = position;

  for (; cursor < pattern.length; cursor++) {
    let const byte = pattern[cursor];

    if (byte >= '0' && byte <= '9') {
      u64 &bound = has_comma ? maximum : minimum;

      bound = bound * 10 + static_cast<u64>(byte - '0');
      if (bound > MAX_REPEAT_BOUND) bound = MAX_REPEAT_BOUND;
      has_digit = true;
    } else if (byte == ',' && !has_comma) {
      has_comma = true;
    } else {
      break;
    }
  }

  if (!has_digit) return None;

  if (is_extended) {
    if (cursor == pattern.length || pattern[cursor] != '}') {
      return None;
    }

    cursor++;
  } else {
    if (cursor + 1 >= pattern.length || pattern[cursor] != '\\' ||
        pattern[cursor + 1] != '}')
    {
      return None;
    }

    cursor += 2;
  }

  position = cursor;

  /* an open bound repeats its minimum and then one more copy. */
  if (has_comma && maximum == 0) {
    return minimum + 1;
  }

  return maximum > minimum ? maximum : minimum;
}

/* libc expands {m,n} into m or n copies of its operand while it compiles, so a
   short pattern with nested bounds can exhaust memory before regcomp()
   returns, and it does not stop for a signal. the product of nested bounds is
   limited, which leaves bounds in sequence, one repeat of RE_DUP_MAX, and
   (a{255}){255} valid.
   memory: one group size per open group, freed on return.
   time:   one pass over pattern. */
static fn
is_regex_expansion_too_large(StringView pattern,
                             bool       is_extended) throws -> bool
{
  static constexpr u64 MAX_EXPANDED_SIZE = u64{1} << 16;

  ArrayList<u64> open_group_sizes{heap_allocator()};
  u64            group_size     = 0;
  u64            last_atom_size = 0;
  usize          position       = 0;

  let const do_add_atom = [&](u64 size) wontthrow {
    last_atom_size = size;
    group_size += size;
    if (group_size > MAX_EXPANDED_SIZE) group_size = MAX_EXPANDED_SIZE + 1;
  };

  let const do_open_group = [&]() throws {
    open_group_sizes.push(group_size);
    group_size     = 0;
    last_atom_size = 0;
  };

  let const do_close_group = [&]() wontthrow {
    let const closed_size = group_size;

    group_size = 0;
    if (!open_group_sizes.is_empty()) {
      group_size = open_group_sizes.back();
      open_group_sizes.pop_back();
    }

    do_add_atom(closed_size != 0 ? closed_size : 1);
  };

  let const do_is_bound_too_large = [&]() wontthrow -> bool {
    let const bound = parse_regex_repeat_bound(pattern, position, is_extended);

    if (!bound.has_value()) return false;

    /* a bound of zero or one adds no copies. */
    if (*bound < 2) return false;

    let const repeated_size = last_atom_size * *bound;

    if (repeated_size > MAX_EXPANDED_SIZE) return true;
    do_add_atom(repeated_size);

    return false;
  };

  while (position < pattern.length) {
    let const byte = pattern[position];

    if (byte == '[') {
      position = position_after_regex_bracket(pattern, position);
      do_add_atom(1);
    } else if (byte == '\\') {
      let const escaped =
          position + 1 < pattern.length ? pattern[position + 1] : '\0';

      position += 2;
      if (!is_extended && escaped == '(') {
        do_open_group();
      } else if (!is_extended && escaped == ')') {
        do_close_group();
      } else if (!is_extended && escaped == '{') {
        if (do_is_bound_too_large()) return true;
      } else {
        do_add_atom(1);
      }
    } else if (is_extended && byte == '(') {
      position++;
      do_open_group();
    } else if (is_extended && byte == ')') {
      position++;
      do_close_group();
    } else if (is_extended && byte == '{') {
      position++;
      if (do_is_bound_too_large()) return true;
    } else {
      position++;
      if (byte != '*' && byte != '+' && byte != '?' && byte != '|') {
        do_add_atom(1);
      }
    }
  }

  return false;
}

/* libc rejects a repeated * in a basic regular expression, and a** means a*.
   A star that opens the pattern or a group is a literal and stays. */
static fn
without_repeated_basic_stars(StringView pattern) throws -> String
{
  let   result   = String{heap_allocator()};
  bool  has_atom = false;
  bool  was_star = false;
  usize position = 0;

  while (position < pattern.length) {
    let const byte = pattern[position];

    if (byte == '*') {
      position++;
      if (was_star) continue;
      result += byte;
      was_star = has_atom;
      has_atom = true;
      continue;
    }

    was_star = false;

    if (byte == '[') {
      let const end = position_after_regex_bracket(pattern, position);

      result += pattern.substring_of_length(position, end - position);
      position = end;
      has_atom = true;
    } else if (byte == '\\' && position + 1 < pattern.length) {
      let const escaped = pattern[position + 1];

      result += pattern.substring_of_length(position, 2);
      position += 2;
      has_atom = escaped != '(' && escaped != '|';
    } else {
      result += byte;
      position++;
      has_atom = !(byte == '^' && position == 1);
    }
  }

  return result;
}

/* memory: the heap copy of pattern is freed on return. the expansion guard
           temporarily stores one size per open group in heap_allocator().
           on success, compiled.re holds the regcomp() allocation until
           free_regex() releases it.
   time:   one expansion-guard pass over pattern, then one regcomp() call if
           the guard accepts it. */
fn
compile_regex(StringView pattern, case_sensitivity sensitivity) throws
    -> Maybe<compiled_regex>
{
  let const is_case_insensitive = sensitivity == case_sensitivity::Insensitive;
  let const pattern_text        = String{heap_allocator(), pattern};
  int       compile_flags       = REG_EXTENDED;

  if (is_regex_expansion_too_large(pattern, true)) return None;
#if defined REG_ENHANCED
  compile_flags |= REG_ENHANCED;
#endif
  if (is_case_insensitive) compile_flags |= REG_ICASE;

  compiled_regex compiled{};

  if (regcomp(&compiled.re, pattern_text.c_str(), compile_flags) != 0)
    return None;

  return compiled;
}

fn
compile_basic_regex(StringView       pattern,
                    case_sensitivity sensitivity) throws
    -> Maybe<compiled_regex>
{
  let const is_case_insensitive = sensitivity == case_sensitivity::Insensitive;
  let const pattern_text        = without_repeated_basic_stars(pattern);
  int       compile_flags       = 0;

  if (is_regex_expansion_too_large(pattern, false)) return None;
#if defined REG_ENHANCED
  compile_flags |= REG_ENHANCED;
#endif
  if (is_case_insensitive) compile_flags |= REG_ICASE;

  compiled_regex compiled{};

  if (regcomp(&compiled.re, pattern_text.c_str(), compile_flags) != 0)
    return None;

  return compiled;
}

#if !defined REG_STARTEND
static fn
terminated_regex_subject(StringView subject, Allocator allocator) throws
    -> String
{
  let text = String{allocator};
  text.reserve(subject.length);
  while (let const nul = subject.find_character('\0')) {
    text.append(subject.substring_of_length(0, *nul));
    text.push('\n');
    subject = subject.substring(*nul + 1);
  }
  text.append(subject);
  return text;
}
#endif

fn
compile_word_regex(StringView       pattern,
                   case_sensitivity sensitivity,
                   bool             is_extended) throws -> Maybe<compiled_regex>
{
#if defined KOSH_SEPARATE_SPAN_REGEX
  if (is_regex_expansion_too_large(pattern, is_extended)) return None;
  let const text = is_extended ? String{heap_allocator(), pattern}
                               : without_repeated_basic_stars(pattern);
  compiled_regex compiled{};
  compiled.span_regex = kosh_compile_span_regex(
      text.c_str(), is_extended, sensitivity == case_sensitivity::Insensitive);
  if (compiled.span_regex == nullptr) return None;
  return compiled;
#else
  let compiled = is_extended ? compile_regex(pattern, sensitivity)
                             : compile_basic_regex(pattern, sensitivity);
#if (K_PLATFORM_IS K_ANDROID) && !defined KOSH_VENDORED_REGEX
  if (!compiled.has_value()) return None;
  /* The final capture records the start of the following character. Bionic's
     POSIX ERE has no backreferences; a BRE has them, so add its capture after
     the original groups. A terminal BRE $ only matches at the real end, where
     no retry is needed. */
  let text = String{heap_allocator()};
  if (is_extended) {
    text += '(';
    text += pattern;
    text += ")(.)";
  } else {
    text = without_repeated_basic_stars(pattern);
    text += "\\(.\\)";
  }
  regex_t followed{};
  int flags = is_extended ? REG_EXTENDED : 0;
  if (sensitivity == case_sensitivity::Insensitive) flags |= REG_ICASE;
  if (regcomp(&followed, text.c_str(), flags) != 0) {
    free_regex(*compiled);
    return None;
  }
  compiled->followed_by_character = followed;
#endif
  return compiled;
#endif
}

fn
find_regex_span(compiled_regex &compiled,
                StringView      subject,
                usize           start,
                usize           maximum_end) throws -> Maybe<regex_span>
{
  let const data = subject.is_empty() ? "" : subject.data;
#if defined KOSH_VENDORED_REGEX || defined KOSH_SEPARATE_SPAN_REGEX
  ptrdiff_t first = static_cast<ptrdiff_t>(start);
  ptrdiff_t last  = static_cast<ptrdiff_t>(maximum_end);
#if defined KOSH_SEPARATE_SPAN_REGEX
  let const regex = compiled.span_regex;
#else
  let const regex = &compiled.re;
#endif
  if (kosh_regexec_span(regex, data, subject.length, &first, &last) != 0)
    return None;
  return regex_span{first, last};
#elif K_PLATFORM_IS K_ANDROID
  let const is_retry = maximum_end < subject.length;
  /* On a retry match one extra character. It supplies the real right-hand
     context without letting the original expression consume past the cap.
     Start with the full data pointer so REG_NOTBOL retains the left context. */
  regmatch_t bounds{static_cast<regoff_t>(start),
                    static_cast<regoff_t>(maximum_end + is_retry)};
  let const flags = REG_STARTEND | (start != 0 ? REG_NOTBOL : 0) |
                    (is_retry ? REG_NOTEOL : 0);
  if (!is_retry) {
    if (regexec(&compiled.re, data, 1, &bounds, flags) != 0) return None;
    return regex_span{bounds.rm_so, bounds.rm_eo};
  }

  let const &regex = *compiled.followed_by_character;
  let const count  = regex.re_nsub + 1;
  regmatch_t local[3];
  let        extra   = ArrayList<regmatch_t>{heap_allocator()};
  let       *matches = local;
  if (count > 3) {
    extra.reserve(count);
    for (usize i = 0; i < count; i++)
      extra.push(regmatch_t{});
    matches = extra.begin();
  }
  matches[0] = bounds;
  if (regexec(&regex, data, count, matches, flags) != 0) return None;
  return regex_span{matches[0].rm_so, matches[count - 1].rm_so};
#else
  if (subject.length > INT_MAX) return None;
  let const length = static_cast<regoff_t>(subject.length);
  let const from   = static_cast<regoff_t>(start);
  if (maximum_end == subject.length) {
    regoff_t first = 0, last = 0;
    re_registers registers{1, &first, &last};
    compiled.re.regs_allocated = REGS_FIXED;
    if (re_search(&compiled.re, data, length, from, length - from,
                  &registers) < 0)
      return None;
    return regex_span{first, last};
  }

  /* GNU regex can step past stop in a multibyte or backreference transition.
     Lower the stop until the longest match fits the requested byte range. */
  for (regoff_t stop = static_cast<regoff_t>(maximum_end); stop >= from;
       stop--)
  {
    let const count = re_match_2(&compiled.re, data, length, "", 0, from,
                                 nullptr, stop);
    if (count < 0) return None;
    if (static_cast<usize>(count) <= maximum_end - start)
      return regex_span{from, static_cast<i64>(from) + count};
  }
  return None;
#endif
}

/* memory: matches, the report spans, and any error_message are allocated in
           options.scratch, which the caller owns. the ASan branch and the
           branch without REG_STARTEND also copy subject into options.scratch.
   time:   one regexec() call, plus O(re_nsub) work to build the spans. the
           NUL rewrite in the branch without REG_STARTEND scans each byte
           once. */
fn
execute_regex(compiled_regex                &compiled,
              const regex_execution_options &options) throws
    -> RegexExecutionReport
{
  let       report      = RegexExecutionReport{options.scratch};
  let const group_count = compiled.re.re_nsub + 1;
  let       matches     = ArrayList<regmatch_t>{options.scratch};

  matches.reserve(group_count);

  for (usize i = 0; i < group_count; i++)
    matches.push(regmatch_t{});

  int execute_flags =
      options.start_position == regex_start_position::NotBeginning ? REG_NOTBOL
                                                                   : 0;

#if defined REG_STARTEND
  matches[0].rm_so = 0;
  matches[0].rm_eo = static_cast<regoff_t>(options.subject.length);
  execute_flags |= REG_STARTEND;
#if defined KOSH_HAS_ADDRESS_SANITIZER
  let const subject_text = String{options.scratch, options.subject};
  let const subject_data = subject_text.c_str();
#else
  let const subject_data = options.subject.data;
#endif
#else
  let const subject_text =
      terminated_regex_subject(options.subject, options.scratch);
  let const subject_data = subject_text.c_str();
#endif

  const int match_result = regexec(&compiled.re, subject_data, group_count,
                                   matches.begin(), execute_flags);

  if (match_result == REG_NOMATCH) return report;

  if (match_result != 0) {
    char error_text[256];

    regerror(match_result, &compiled.re, error_text, sizeof(error_text));
    report.error_message = String{options.scratch, StringView{error_text}};
    report.result        = regex_match_result::Error;

    return report;
  }

  /* at this point: match_result is 0, so matches holds the offsets of
     group_count groups. */
  report.spans.reserve(group_count);

  for (usize i = 0; i < group_count; i++) {
    report.spans.push(regex_span{static_cast<i64>(matches[i].rm_so),
                                 static_cast<i64>(matches[i].rm_eo)});
  }

  report.result = regex_match_result::Matched;

  return report;
}

fn
free_regex(compiled_regex &compiled) wontthrow -> void
{
#if defined KOSH_SEPARATE_SPAN_REGEX
  if (compiled.span_regex != nullptr) {
    kosh_free_span_regex(compiled.span_regex);
    return;
  }
#elif (K_PLATFORM_IS K_ANDROID) && !defined KOSH_VENDORED_REGEX
  if (compiled.followed_by_character.has_value())
    regfree(&*compiled.followed_by_character);
#endif
  regfree(&compiled.re);
}

fn
regex_matches(compiled_regex &compiled, StringView subject) throws
    -> bool
{
#if defined REG_STARTEND
  regmatch_t bounds[1];

  bounds[0].rm_so = 0;
  bounds[0].rm_eo = static_cast<regoff_t>(subject.length);
#if defined KOSH_HAS_ADDRESS_SANITIZER
  const String null_terminated{heap_allocator(), subject};

  return regexec(&compiled.re, null_terminated.c_str(), 1, bounds,
                 REG_STARTEND) == 0;
#else

  return regexec(&compiled.re, subject.data, 1, bounds, REG_STARTEND) == 0;
#endif
#else
  let const null_terminated =
      terminated_regex_subject(subject, heap_allocator());

  return regexec(&compiled.re, null_terminated.c_str(), 0, nullptr, 0) == 0;
#endif
}

static u64 DESCRIPTOR_EPOCH = 0;

pure fn
get_descriptor_epoch() wontthrow -> u64
{
  return DESCRIPTOR_EPOCH;
}

fn
note_descriptor_rebound() wontthrow -> void
{
  DESCRIPTOR_EPOCH++;
}

/* memory: a 16384-byte stack buffer. contents grows by append() in allocator,
           and the caller owns the returned String.
   time:   O(n) bytes appended for n bytes read, with at least one read_fd()
           call per 16384 bytes plus one call that returns 0. */
fn
read_fd_to_string(os::descriptor fd, Allocator allocator) throws
    -> Maybe<String>
{
  let  contents = String{allocator};
  char buffer[16384];

  loop {
    let const read_byte_count = read_fd(fd, buffer, sizeof(buffer));

    if (!read_byte_count.has_value()) return None;
    if (*read_byte_count == 0) return Maybe<String>{steal(contents)};
    contents.append(StringView{buffer, *read_byte_count});
  }
}

} /* namespace os */
} /* namespace koshka */

namespace koshka {
namespace os {

namespace {

#if ((K_ARCH_IS K_X86_64) && (K_PLATFORM_ISNT K_COSMO)) || (K_ARCH_IS K_ARM64)
constexpr u32   CRC32C_POLYNOMIAL         = 0x82f63b78u;
constexpr usize CRC32C_LONG_BLOCK_LENGTH  = 8192;
constexpr usize CRC32C_SHORT_BLOCK_LENGTH = 256;

struct crc32c_shift_operator
{
  u32 columns[32];
};

struct crc32c_shift_table
{
  u32 entries[4][256];
};

consteval fn
apply_crc32c_shift_operator(const crc32c_shift_operator &shift, u32 value)
    -> u32
{
  u32 result = 0;

  for (usize bit = 0; bit < 32; bit++) {
    if (((value >> bit) & 1) != 0) result ^= shift.columns[bit];
  }

  return result;
}

consteval fn
make_crc32c_shift_table(usize byte_length) -> crc32c_shift_table
{
  let shift = crc32c_shift_operator{};

  /* each column is the new crc of one input bit after one zero byte. */
  for (usize bit = 0; bit < 32; bit++) {
    u32 value = u32{1} << bit;

    for (usize step = 0; step < 8; step++)
      value = (value >> 1) ^ ((value & 1) != 0 ? CRC32C_POLYNOMIAL : 0);

    shift.columns[bit] = value;
  }

  /* composing the operator with itself doubles its byte distance. */
  for (usize shifted_length = 1; shifted_length < byte_length;
       shifted_length *= 2)
  {
    let squared = crc32c_shift_operator{};

    for (usize bit = 0; bit < 32; bit++)
      squared.columns[bit] =
          apply_crc32c_shift_operator(shift, shift.columns[bit]);

    shift = squared;
  }

  let table = crc32c_shift_table{};

  /* the four byte positions contribute independently under xor. */
  for (usize byte_index = 0; byte_index < 4; byte_index++) {
    for (u32 byte = 0; byte < 256; byte++)
      table.entries[byte_index][byte] =
          apply_crc32c_shift_operator(shift, byte << (byte_index * 8));
  }

  return table;
}

constexpr crc32c_shift_table CRC32C_LONG_SHIFT_TABLE =
    make_crc32c_shift_table(CRC32C_LONG_BLOCK_LENGTH);
constexpr crc32c_shift_table CRC32C_SHORT_SHIFT_TABLE =
    make_crc32c_shift_table(CRC32C_SHORT_BLOCK_LENGTH);

pure alwaysinline fn
shift_crc32c(const crc32c_shift_table &table, u32 crc) wontthrow -> u32
{
  return table.entries[0][crc & 0xff] ^ table.entries[1][(crc >> 8) & 0xff] ^
         table.entries[2][(crc >> 16) & 0xff] ^ table.entries[3][crc >> 24];
}
#endif

#if (K_ARCH_IS K_X86_64) && (K_PLATFORM_ISNT K_COSMO)
#if K_COMPILER_IS K_CLANG
#define CRC32C_TARGETISA targetisa("crc32")
#else
#define CRC32C_TARGETISA targetisa("sse4.2")
#endif

struct Crc32cX86Instructions
{
  using accumulator = u64;

  CRC32C_TARGETISA static alwaysinline fn
  update_word(u64 crc, u64 word) wontthrow -> u64
  {
    return _mm_crc32_u64(crc, word);
  }

  CRC32C_TARGETISA static alwaysinline fn
  update_byte(u32 crc, u8 byte) wontthrow -> u32
  {
    return _mm_crc32_u8(crc, byte);
  }
};

fn
is_x86_sse42_available() wontthrow -> bool
{
  u32 eax = 1;
  u32 ebx;
  u32 ecx;
  u32 edx;

  __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
  unused(ebx);
  unused(edx);

  return (ecx & (1u << 20)) != 0;
}
#endif

#if K_ARCH_IS K_ARM64
#define CRC32C_TARGETISA targetisa("+crc")

struct Crc32cArmInstructions
{
  using accumulator = u32;

  CRC32C_TARGETISA static alwaysinline fn
  update_word(u32 crc, u64 word) wontthrow -> u32
  {
    return __crc32cd(crc, word);
  }

  CRC32C_TARGETISA static alwaysinline fn
  update_byte(u32 crc, u8 byte) wontthrow -> u32
  {
    return __crc32cb(crc, byte);
  }
};

fn
is_aarch64_crc32c_available() wontthrow -> bool
{
#if K_PLATFORM_IS K_LINUX
  let const crc32c_hardware_capability = 1UL << 7;

  return (getauxval(AT_HWCAP) & crc32c_hardware_capability) != 0;
#elif K_PLATFORM_IS K_APPLE
  int   is_available = 0;
  usize value_length = sizeof(is_available);

  if (sysctlbyname("hw.optional.armv8_crc32", &is_available, &value_length,
                   nullptr, 0) != 0)
    return false;

  return is_available != 0;
#elif (K_PLATFORM_IS K_WIN32) && defined PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE

  return IsProcessorFeaturePresent(PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE) !=
         FALSE;
#else

  return false;
#endif
}
#endif

#if defined CRC32C_TARGETISA
/* memory: none.
   time:   ceil(block_length / 8) iterations. each iteration makes three
           independent update_word() steps. two shift_crc32c() calls combine
           the three partial crcs. */
template <typename Instructions>
CRC32C_TARGETISA pure fn
crc32c_update_streams(u32                       crc,
                      const u8                 *data,
                      usize                     block_length,
                      const crc32c_shift_table &table) wontthrow -> u32
{
  typename Instructions::accumulator middle_crc = 0;
  typename Instructions::accumulator last_crc   = 0;
  typename Instructions::accumulator first_crc  = crc;

  for (usize offset = 0; offset < block_length; offset += 8) {
    u64 first_word;
    u64 middle_word;
    u64 last_word;

    __builtin_memcpy(&first_word, data + offset, 8);
    __builtin_memcpy(&middle_word, data + block_length + offset, 8);
    __builtin_memcpy(&last_word, data + 2 * block_length + offset, 8);

    first_crc  = Instructions::update_word(first_crc, first_word);
    middle_crc = Instructions::update_word(middle_crc, middle_word);
    last_crc   = Instructions::update_word(last_crc, last_word);
  }

  /* only the first stream includes the incoming crc. each shift accounts
     for the following block before its independently computed crc is added. */
  crc = shift_crc32c(table, static_cast<u32>(first_crc)) ^
        static_cast<u32>(middle_crc);

  return shift_crc32c(table, crc) ^ static_cast<u32>(last_crc);
}

template <typename Instructions>
CRC32C_TARGETISA pure fn
crc32c_update_hardware(u32 crc, const u8 *data, usize length) wontthrow -> u32
{
  while (length >= 3 * CRC32C_LONG_BLOCK_LENGTH) {
    crc = crc32c_update_streams<Instructions>(
        crc, data, CRC32C_LONG_BLOCK_LENGTH, CRC32C_LONG_SHIFT_TABLE);
    data += 3 * CRC32C_LONG_BLOCK_LENGTH;
    length -= 3 * CRC32C_LONG_BLOCK_LENGTH;
  }

  while (length >= 3 * CRC32C_SHORT_BLOCK_LENGTH) {
    crc = crc32c_update_streams<Instructions>(
        crc, data, CRC32C_SHORT_BLOCK_LENGTH, CRC32C_SHORT_SHIFT_TABLE);
    data += 3 * CRC32C_SHORT_BLOCK_LENGTH;
    length -= 3 * CRC32C_SHORT_BLOCK_LENGTH;
  }

  while (length >= 8) {
    u64 word;

    __builtin_memcpy(&word, data, 8);
    crc = static_cast<u32>(Instructions::update_word(crc, word));
    data += 8;
    length -= 8;
  }

  while (length-- > 0)
    crc = Instructions::update_byte(crc, *data++);

  return crc;
}
#endif

/* memory: none.
   time:   eight bit steps for each byte, so O(length) with a constant of 8. */
pure alwaysinline fn
crc32c_update_software(u32 crc, const u8 *data, usize length) wontthrow -> u32
{
  for (usize position = 0; position < length; position++) {
    crc ^= data[position];

    for (int bit = 0; bit < 8; bit++) {
      let const mix =
          static_cast<u32>(-static_cast<i32>(crc & 1)) & 0x82f63b78u;

      crc = (crc >> 1) ^ mix;
    }
  }

  return crc;
}

} /* namespace */

fn
crc32c_update(u32 crc, const void *data, usize length) wontthrow -> u32
{
  let const bytes = static_cast<const u8 *>(data);

#if (K_ARCH_IS K_X86_64) && (K_PLATFORM_ISNT K_COSMO)
  static let const has_sse42 = is_x86_sse42_available();

  if (has_sse42)
    return crc32c_update_hardware<Crc32cX86Instructions>(crc, bytes, length);
#elif K_ARCH_IS K_ARM64
  static let const has_crc32c = is_aarch64_crc32c_available();

  if (has_crc32c)
    return crc32c_update_hardware<Crc32cArmInstructions>(crc, bytes, length);
#endif

  return crc32c_update_software(crc, bytes, length);
}

/* memory: file data uses a mapping or a 65536-byte stack buffer. opening the
           file creates temporary path storage. the mapping is unmapped before
           return, and defer closes the descriptor.
   time:   O(file size) bytes hashed. the mmap path makes one fstat(), one
           mmap(), and one munmap() call. the read path makes at least one
           read() per 65536 bytes, plus one read() that returns 0. */
fn
crc32c_of_file(StringView path) throws -> Maybe<u32>
{
  let const file = open_file_descriptor(path, file_open_mode::Read);

  if (!file.has_value()) return None;
  defer { close_fd(*file); };

  u32 crc = 0xFFFFFFFF;

#if K_PLATFORM_IS K_POSIX
  struct stat info = {};

  if (::fstat(*file, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0) {
    let const byte_count = static_cast<usize>(info.st_size);
    void     *mapping =
        ::mmap(nullptr, byte_count, PROT_READ, MAP_PRIVATE, *file, 0);

    if (mapping != MAP_FAILED) {
      crc = crc32c_update(crc, mapping, byte_count);
      ::munmap(mapping, byte_count);

      return ~crc;
    }
  }
#endif

  /* at this point: *file has not been read, so its offset is 0 and the read
     loop hashes the file from its first byte. */
  char buffer[65536];

  loop {
    let const read_byte_count = read_fd(*file, buffer, sizeof(buffer));

    if (!read_byte_count.has_value()) return None;
    if (*read_byte_count == 0) break;
    crc = crc32c_update(crc, buffer, *read_byte_count);
  }

  return ~crc;
}

} /* namespace os */
} /* namespace koshka */
