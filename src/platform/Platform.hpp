/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file declares the shared operating-system interface and selects the
 * native types used by its POSIX and Win32 implementations. This boundary
 * keeps platform headers and value conventions out of shell subsystems.
 */

#ifndef K_PLATFORM_DETECTION_HPP
#define K_PLATFORM_DETECTION_HPP

#define K_X86_64 0b1
#define K_ARM64  0b10
#define K_X86    0b100
#define K_ARM    0b1000

#if defined __x86_64__ || defined __amd64__ || defined _M_X64
#define K_ARCH_SUPPORT_VECTOR K_X86_64
#elif defined __aarch64__ || defined __arm64__ || defined _M_ARM64
#define K_ARCH_SUPPORT_VECTOR K_ARM64
#elif defined __i386__ || defined _M_IX86
#define K_ARCH_SUPPORT_VECTOR K_X86
#elif defined __arm__ || defined _M_ARM
#define K_ARCH_SUPPORT_VECTOR K_ARM
#else
#define K_ARCH_SUPPORT_VECTOR 0
#endif

#define K_ARCH_IS   (K_ARCH_SUPPORT_VECTOR) &
#define K_ARCH_ISNT (~K_ARCH_SUPPORT_VECTOR) &

#define K_CLANG   0b1
#define K_GCC     0b10
#define K_MSVC    0b100
#define K_COSMOCC 0b1000

#if defined __clang__
#define K_COMPILER_FRONTEND_VECTOR K_CLANG
#elif defined __GNUC__
#define K_COMPILER_FRONTEND_VECTOR K_GCC
#else
#define K_COMPILER_FRONTEND_VECTOR 0
#endif

#if defined _MSC_VER
#define K_COMPILER_ABI_VECTOR K_MSVC
#else
#define K_COMPILER_ABI_VECTOR 0
#endif

#if defined __COSMOCC__
#define K_COMPILER_DRIVER_VECTOR K_COSMOCC
#else
#define K_COMPILER_DRIVER_VECTOR 0
#endif

#define K_COMPILER_SUPPORT_VECTOR                                              \
  (K_COMPILER_FRONTEND_VECTOR | K_COMPILER_ABI_VECTOR |                        \
   K_COMPILER_DRIVER_VECTOR)
#define K_COMPILER_IS   (K_COMPILER_SUPPORT_VECTOR) &
#define K_COMPILER_ISNT (~K_COMPILER_SUPPORT_VECTOR) &

#define K_POSIX     0b1
#define K_WIN32     0b10
#define K_COSMO     0b100
#define K_LINUX     0b1000
#define K_ANDROID   0b10000
#define K_APPLE     0b100000
#define K_BSD       0b1000000
#define K_FREEBSD   0b10000000
#define K_OPENBSD   0b100000000
#define K_NETBSD    0b1000000000
#define K_DRAGONFLY 0b10000000000

#if defined __COSMOPOLITAN__
#if defined __linux__
#define K_PLATFORM_SUPPORT_VECTOR (K_POSIX | K_COSMO | K_LINUX)
#else
#define K_PLATFORM_SUPPORT_VECTOR (K_POSIX | K_COSMO)
#endif
#elif defined __ANDROID__
#define K_PLATFORM_SUPPORT_VECTOR (K_POSIX | K_LINUX | K_ANDROID)
#elif defined __linux__
#define K_PLATFORM_SUPPORT_VECTOR (K_POSIX | K_LINUX)
#elif defined __APPLE__
#define K_PLATFORM_SUPPORT_VECTOR (K_POSIX | K_APPLE)
#elif defined __FreeBSD__
#define K_PLATFORM_SUPPORT_VECTOR (K_POSIX | K_BSD | K_FREEBSD)
#elif defined __OpenBSD__
#define K_PLATFORM_SUPPORT_VECTOR (K_POSIX | K_BSD | K_OPENBSD)
#elif defined __NetBSD__
#define K_PLATFORM_SUPPORT_VECTOR (K_POSIX | K_BSD | K_NETBSD)
#elif defined __DragonFly__
#define K_PLATFORM_SUPPORT_VECTOR (K_POSIX | K_BSD | K_DRAGONFLY)
#elif defined BSD
#define K_PLATFORM_SUPPORT_VECTOR (K_POSIX | K_BSD)
#elif defined _WIN32
#define K_PLATFORM_SUPPORT_VECTOR (K_WIN32)
#else
#error Unsupported platform
#endif

#define K_PLATFORM_IS   (K_PLATFORM_SUPPORT_VECTOR) &
#define K_PLATFORM_ISNT (~K_PLATFORM_SUPPORT_VECTOR) &

#endif

#if !defined K_PLATFORM_DETECTION_ONLY && !defined K_PLATFORM_HPP
#define K_PLATFORM_HPP

#include "../base/Common.hpp"

/* clang-format off */
#if K_PLATFORM_IS K_POSIX
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#if defined KOSH_VENDORED_REGEX
#include "../../vendor/regex/regex.h"
#else
#include <regex.h>
#endif
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#if defined CEOF
#undef CEOF
#endif
#if K_PLATFORM_IS K_LINUX
#include <linux/perf_event.h>
#include <sched.h>
#include <sys/ptrace.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#endif
#if defined __GLIBC__
#include <malloc.h>
#endif
#if K_PLATFORM_IS K_APPLE
#pragma push_macro("cold")
#undef cold
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/storage/IOBlockStorageDriver.h>
#pragma pop_macro("cold")
#include <dlfcn.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <malloc/malloc.h>
#include <net/if.h>
#include <net/if_mib.h>
#include <net/route.h>
#include <sys/socketvar.h>

#include <netinet/tcp_var.h>
#include <sys/proc.h>
#include <sys/proc_info.h>
#include <sys/sysctl.h>
#endif
#if defined KOSH_HAS_ADDRESS_SANITIZER
extern "C" void __lsan_disable(void);
extern "C" void __lsan_enable(void);
#endif
#if K_PLATFORM_IS K_COSMO
#include <libc/dce.h>
#include <libc/runtime/runtime.h>
#endif
#elif K_PLATFORM_IS K_WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define NOATOM
#define NOCLIPBOARD
#define NOCOLOR
#define NOCOMM
#define NODEFERWINDOWPOS
#define NODRAWTEXT
#define NOGDI
#define NOGDICAPMASKS
#define NOHELP
#define NOICONS
#define NOKANJI
#define NOKEYSTATES
#define NOMB
#define NOMCX
#define NOMENUS
#define NOMETAFILE
#define NOOPENFILE
#define NOPROFILER
#define NORASTEROPS
#define NOSERVICE
#define NOSHOWWINDOW
#define NOSOUND
#define NOSYSCOMMANDS
#define NOSYSMETRICS
#define NOTEXTMETRIC
#define NOVIRTUALKEYCODES
#define NOWH
#define NOWINOFFSETS
#define NOWINSTYLES
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#ifndef WC_ERR_INVALID_CHARS
#define WC_ERR_INVALID_CHARS 0x00000080
#endif
#include <winioctl.h>
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <direct.h>
#include <io.h>
#include <malloc.h>
#include <psapi.h>
#include <restartmanager.h>
#include <sys/stat.h>
#include <tlhelp32.h>
#include "../../vendor/regex/regex.h"
#endif
/* clang-format on */

#if defined SIGPIPE
#define KOSH_BROKEN_PIPE_EXIT_STATUS (128 + SIGPIPE)
#else
#define KOSH_BROKEN_PIPE_EXIT_STATUS 141
#endif

#if K_PLATFORM_IS K_POSIX
extern char **environ;
#endif

namespace koshka::os {

hot alwaysinline fn
pack_little_endian_bytes(u64 *words, const char *bytes, usize count) wontthrow
    -> void
{
#if defined __BYTE_ORDER__ && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  __builtin_memcpy(reinterpret_cast<char *>(words), bytes, count);
#else

  for (usize index = 0; index < count; index++)
    words[index / 8] |= static_cast<u64>(static_cast<u8>(bytes[index]))
                        << (8 * (index % 8));
#endif
}

hot alwaysinline fn
read_native_endian_bytes(const char *bytes, usize count) wontthrow -> u64
{
  u64 value = 0;
#if defined __BYTE_ORDER__ && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  __builtin_memcpy(&value, bytes, count);
#else

  for (usize index = 0; index < count; index++)
    value = (value << 8) | static_cast<u8>(bytes[index]);
#endif

  return value;
}

} /* namespace koshka::os */

#include "../base/ArrayList.hpp"
#include "../base/Maybe.hpp"
#include "../base/Path.hpp"
#include "../base/String.hpp"

namespace koshka {

class ExecContext;
class Flag;
class FlagList;
enum class mimic_mood : u8;

namespace os {

enum class goodcore_capture_mode : u8
{
  Unsupported,
  Lldb,
  Gcore,
};

struct goodcore_platform_tools
{
  StringView            dependency_program;
  StringView            debugger_program;
  goodcore_capture_mode capture_mode;
  bool                  is_library_flag_dependency;
};

pure fn
goodcore_tools() wontthrow -> goodcore_platform_tools;

struct evildisk_platform_tools
{
  StringView smart_fallback_program;
  StringView smart_fallback_subcommand;
};

pure fn
evildisk_tools() wontthrow -> evildisk_platform_tools;

enum class process_detail : u8
{
  Basic,
  ResourceStats,
};

enum class case_sensitivity : u8
{
  Sensitive,
  Insensitive,
};

enum class signal_profile : u8
{
  NonInteractive,
  Interactive,
};

enum class measured_output : u8
{
  Inherit,
  Suppress,
};

enum class priority_target : u8
{
  Process,
  ProcessGroup,
  User,
};

enum class script_fallback_policy : u8
{
  Reject,
  Allow,
};

enum class process_group_mode : u8
{
  Inherit,
  New,
  NewBackground,
  Join,
  NewLeaderOwned,
};

pure constexpr fn
background_process_group_mode(i64 process_group_id) wontthrow
    -> process_group_mode
{
#if K_PLATFORM_IS K_WIN32
  unused(process_group_id);

  return process_group_mode::NewBackground;
#else

  return process_group_id == 0 ? process_group_mode::NewBackground
                               : process_group_mode::Join;
#endif
}

enum class terminal_handoff : u8
{
  Keep,
  BeforeStart,
};

#if K_PLATFORM_IS K_WIN32
constexpr char PATH_DELIMITER                        = ';';
constexpr bool IS_EMPTY_PATH_ENTRY_CURRENT_DIRECTORY = false;
constexpr char DIRECTORY_SEPARATOR                   = '\\';
constexpr bool IS_BACKSLASH_A_SEPARATOR              = true;
constexpr bool HAS_WINDOWS_FILENAME_RULES            = true;
/* whether the system runs the POSIX install scripts of assimilate and lets a
   user make symbolic links. */
constexpr bool  HAS_POSIX_INSTALL_TOOLS               = false;
constexpr usize HISTORY_RECORD_MAX_DECODED_BYTE_COUNT = 65535;
constexpr bool  IS_ENVIRONMENT_CASE_SENSITIVE         = false;
constexpr usize ENVIRONMENT_VALUE_MAX_UNIT_COUNT      = 32766;
constexpr bool  IS_FILESYSTEM_CASE_SENSITIVE          = false;
constexpr bool  HAS_CHILD_STATE_CHANGE_WAIT           = false;
constexpr bool  IS_DEFAULT_LOCALE_UTF8                = false;

using process    = HANDLE;
using descriptor = HANDLE;
using os_args    = String;

#define KOSH_INVALID_FD      INVALID_HANDLE_VALUE
#define KOSH_INVALID_PROCESS INVALID_HANDLE_VALUE

#define KOSH_STDIN  GetStdHandle(STD_INPUT_HANDLE)
#define KOSH_STDOUT GetStdHandle(STD_OUTPUT_HANDLE)
#define KOSH_STDERR GetStdHandle(STD_ERROR_HANDLE)

#elif K_PLATFORM_IS K_POSIX
constexpr char  PATH_DELIMITER                        = ':';
constexpr bool  IS_EMPTY_PATH_ENTRY_CURRENT_DIRECTORY = true;
constexpr char  DIRECTORY_SEPARATOR                   = '/';
constexpr bool  IS_BACKSLASH_A_SEPARATOR              = false;
constexpr bool  HAS_WINDOWS_FILENAME_RULES            = false;
constexpr bool  HAS_POSIX_INSTALL_TOOLS               = true;
constexpr usize HISTORY_RECORD_MAX_DECODED_BYTE_COUNT = 65535;
constexpr bool  IS_ENVIRONMENT_CASE_SENSITIVE         = true;
constexpr usize ENVIRONMENT_VALUE_MAX_UNIT_COUNT      = SIZE_MAX;
constexpr bool  IS_FILESYSTEM_CASE_SENSITIVE          = true;
constexpr bool  HAS_CHILD_STATE_CHANGE_WAIT           = true;
#if (K_PLATFORM_IS K_LINUX) && !defined __GLIBC__
constexpr bool IS_DEFAULT_LOCALE_UTF8 = true;
#else
constexpr bool IS_DEFAULT_LOCALE_UTF8 = false;
#endif

using process    = pid_t;
using descriptor = int;
using os_args    = ArrayList<const char *>;

#define KOSH_INVALID_FD      -1
#define KOSH_INVALID_PROCESS -1

#define KOSH_STDIN  STDIN_FILENO
#define KOSH_STDOUT STDOUT_FILENO
#define KOSH_STDERR STDERR_FILENO
#endif

enum class terminal_echo_mode : u8
{
  Keep,
  Disable,
};

class TerminalEchoGuard
{
public:
  TerminalEchoGuard(descriptor input, terminal_echo_mode mode) wontthrow;
  ~TerminalEchoGuard();

  TerminalEchoGuard(const TerminalEchoGuard &)                = delete;
  fn
  operator=(const TerminalEchoGuard &) -> TerminalEchoGuard & = delete;

  mustuse fn
  did_succeed() const wontthrow -> bool;

private:
  descriptor m_input{KOSH_INVALID_FD};
#if K_PLATFORM_IS K_WIN32
  DWORD m_original_mode{0};
#else
  termios m_original_mode{};
#endif
  bool m_should_restore{false};
  bool m_did_succeed{true};
};

class TerminalRawInputGuard
{
public:
  explicit TerminalRawInputGuard(descriptor input) wontthrow;
  ~TerminalRawInputGuard();

  TerminalRawInputGuard(const TerminalRawInputGuard &)                = delete;
  fn
  operator=(const TerminalRawInputGuard &) -> TerminalRawInputGuard & = delete;

  mustuse fn
  is_active() const wontthrow -> bool;
  /* switches an active guard between raw input and the original mode, so a
     child process can read cooked input in between. */
  fn
  set_is_raw(bool is_raw) wontthrow -> void;

private:
  descriptor m_input{KOSH_INVALID_FD};
#if K_PLATFORM_IS K_WIN32
  DWORD m_original_mode{0};
#else
  termios m_original_mode{};
#endif
  bool m_should_restore{false};
};

enum class program_extension : u8
{
  None,
  Exe,
  Com,
  Scr,
  Bat,
};

struct program_name_info
{
  program_extension extension{program_extension::None};
  usize             stem_length{0};
};

struct program_suffix
{
  program_extension extension{program_extension::None};
  u32               packed_name{0};
  StringView        text{};
};

inline constexpr program_suffix WINDOWS_PROGRAM_SUFFIXES[] = {
    {program_extension::None, 0,                                     StringView{"", 0}},
    {program_extension::Exe,
     static_cast<u32>('e') << 16 | static_cast<u32>('x') << 8 | 'e',
     StringView{".exe", 4}                                                            },
    {program_extension::Com,
     static_cast<u32>('c') << 16 | static_cast<u32>('o') << 8 | 'm',
     StringView{".com", 4}                                                            },
    {program_extension::Scr,
     static_cast<u32>('s') << 16 | static_cast<u32>('c') << 8 | 'r',
     StringView{".scr", 4}                                                            },
    {program_extension::Bat,
     static_cast<u32>('b') << 16 | static_cast<u32>('a') << 8 | 't',
     StringView{".bat", 4}                                                            },
};

inline constexpr program_suffix POSIX_PROGRAM_SUFFIXES[] = {
    {program_extension::None, 0, StringView{"", 0}}
};

class ProgramSuffixList
{
public:
  template <usize suffix_count>
  constexpr ProgramSuffixList(const program_suffix (&data)[suffix_count])
      : m_data(data), m_count(suffix_count)
  {}

  pure constexpr fn
  count() const wontthrow -> usize
  {
    return m_count;
  }

  pure constexpr fn
  operator[](usize position) const wontthrow -> const program_suffix &
  {
    return m_data[position];
  }

  pure constexpr fn
  begin() const wontthrow -> const program_suffix *
  {
    return m_data;
  }

  pure constexpr fn
  end() const wontthrow -> const program_suffix *
  {
    return m_data + m_count;
  }

private:
  const program_suffix *m_data{nullptr};
  usize                 m_count{0};
};

inline fn
normalize_windows_program_name(String &program_name) throws
    -> program_name_info
{
  /* e.g. program_name is "Tool.EXE" */
  program_name.lowercase_ascii();

  /* -> program_name is "tool.exe" */
  let const         length    = program_name.length();
  program_extension extension = program_extension::None;

  /* -> length is 8 and program_name[4] is '.' */
  if (length >= 4 && program_name[length - 4] == '.') {
    let const packed_suffix = static_cast<u32>(program_name[length - 3]) << 16 |
                              static_cast<u32>(program_name[length - 2]) << 8 |
                              static_cast<u32>(program_name[length - 1]);

    /* -> packed_suffix is 0x657865, the packed "exe" */
    for (let const &suffix : WINDOWS_PROGRAM_SUFFIXES) {
      if (suffix.packed_name == packed_suffix) {
        extension = suffix.extension;
        break;
      }
    }
  }

  /* -> extension is Exe, so the return value is {Exe, 4} */
  return {extension,
          extension == program_extension::None ? length : length - 4};
}

struct pipe_ends
{
  descriptor in{KOSH_INVALID_FD};
  descriptor out{KOSH_INVALID_FD};
};

fn
make_pipe() wontthrow -> Maybe<pipe_ends>;

struct thread
{
#if K_PLATFORM_IS K_WIN32
  HANDLE handle{nullptr};
#elif K_PLATFORM_IS K_POSIX
  void *handle{nullptr};
#endif
};

fn
start_thread(void (*entry)(opaque *), opaque *context)
    wontthrow -> Maybe<thread>;

fn
join_thread(thread t) wontthrow -> void;

enum class file_open_mode : u8
{
  Truncate,
  TruncateNoClobber,
  Append,
  /* append, and on POSIX create a missing file with mode 0600. Windows opens
     it as Append. */
  AppendPrivate,
  Read,
  Write,
  ReadWrite,
  ReadNonblocking,
};

fn
open_file_descriptor(StringView path, file_open_mode mode) throws
    -> Maybe<descriptor>;
fn
open_file_descriptor_until_signal(StringView     path,
                                  file_open_mode mode,
                                  bool          &did_signal_arrive) throws
    -> Maybe<descriptor>;
enum class lock_inheritance : u8
{
  Private,
  Inherited,
};

enum class lock_wait : u8
{
  Blocking,
  Immediate,
};

fn
acquire_process_lock(StringView       path,
                     lock_inheritance inheritance = lock_inheritance::Private,
                     lock_wait        wait        = lock_wait::Blocking) throws
    -> Maybe<descriptor>;
fn
release_process_lock(descriptor lock) wontthrow -> void;

fn
write_to_temp_file(StringView content) throws -> Maybe<descriptor>;
fn
write_to_named_temp_file(const Path &directory,
                         StringView  prefix,
                         StringView  content) throws -> Maybe<Path>;
/* writes contents to a new file beside target, gives it group_id when one is
   given and POSIX supports it, gives it mode, flushes it, and renames it over
   target, then flushes the directory. POSIX keeps the file descriptor and the
   directory descriptor until the rename. failures before a successful rename
   throw and discard the temporary file. a directory flush failure after the
   rename is logged without throwing. a group that cannot be set is a failure
   only when the group and other bits of mode differ. */
fn
replace_file_beside(const Path &target,
                    StringView  name_prefix,
                    StringView  contents,
                    u32         mode,
                    Maybe<u32>  group_id = None) throws -> void;
fn
make_temp_directory(const Path &directory, StringView prefix) throws
    -> Maybe<Path>;

fn
get_file_creation_mask() wontthrow -> u32;
fn
set_file_creation_mask(u32 mask) wontthrow -> void;

fn
make_os_args(const ArrayList<String> &args) throws -> os_args;

fn
last_system_error_message() throws -> String;
/* the text of the C library error number error_number. On POSIX, errors
   that the C libraries word differently take the wording of glibc and macOS. */
fn
c_library_error_message(i32 error_number) throws -> String;
fn
get_last_system_error_number() wontthrow -> i32;
fn
last_system_error_is_missing_file() wontthrow -> bool;
fn
last_system_error_is_permission_denied() wontthrow -> bool;
fn
last_system_error_is_descriptor_quota() wontthrow -> bool;
fn
last_system_error_is_lock_held() wontthrow -> bool;
fn
set_last_system_error(i32 error_number) wontthrow -> void;

struct process_termination
{
  i32  signal_number{0};
  bool did_dump_core{false};
};

fn
wait_and_monitor_process(
    process              p,
    bool                *was_stopped     = nullptr,
    process_termination *termination_out = nullptr) throws -> i32;
#if K_PLATFORM_IS K_POSIX
fn
wait_and_monitor_pipeline_child(const ArrayList<process> &children,
                                usize                    &changed_position,
                                bool                     &was_stopped,
                                process_termination      &termination) throws
    -> i32;
#endif
fn
wait_for_child_state_change() wontthrow -> void;

fn
reap_process_quietly(process p) throws -> i32;

enum class process_state : u8
{
  Running,
  Exited,
  Lost,
  Stopped,
  Unchanged,
};

fn
poll_process(process              p,
             i32                 &status_out,
             process_termination *termination_out = nullptr) wontthrow
    -> process_state;

fn
signal_process(process p, i32 signal_number) wontthrow -> bool;
/* reports whether no process in this session is the parent of this process,
   which leaves a stopped shell with nothing to continue it. */
fn
is_parent_outside_session() wontthrow -> bool;
fn
process_is_running(process p) wontthrow -> bool;
fn
process_group_has_members(process group) wontthrow -> bool;
fn
is_process_signal_supported(i32 signal_number) wontthrow -> bool;

fn
signal_number_from_name(StringView name) throws -> Maybe<i32>;

fn
signal_name_from_number(i32 number) throws -> Maybe<String>;

fn
signal_description_from_number(i32 number) throws -> String;

fn
signal_names() throws -> const ArrayList<StringView> &;

fn
process_from_pid(i64 pid) wontthrow -> process;

struct process_entry
{
  i64        pid{0};
  i64        parent_pid{0};
  String     name{heap_allocator()};
  String     command_line{heap_allocator()};
  u64        virtual_kib{0};
  u64        resident_kib{0};
  u64        cpu_milliseconds{0};
  u64        start_token{0};
  i64        session_id{-1};
  u32        owner_id{0};
  char       state{'?'};
  Maybe<u32> thread_count;
  Maybe<u64> page_fault_count;
};

static_assert(sizeof(usize) != 8 || sizeof(process_entry) == 200);

fn
enumerate_processes(process_detail detail = process_detail::Basic)
    throws -> ArrayList<process_entry>;

fn
describe_processes(const ArrayList<u32> &pids) throws
    -> ArrayList<process_entry>;

enum class process_file_use : u8
{
  Cwd        = 1u << 0u,
  Root       = 1u << 1u,
  Executable = 1u << 2u,
  Mapped     = 1u << 3u,
  File       = 1u << 4u,
};

struct process_file_query
{
  StringView path;
  u64        device_id;
  u64        file_id;
  u32        query_position;
  bool       should_match_device;
};

struct process_file_user
{
  u32 pid;
  u32 owner_id;
  u32 query_position;
  u8  use_mask;
};

fn
scan_process_file_users(const ArrayList<process_file_query> &queries,
                        ArrayList<process_file_user>        &users,
                        Allocator scratch) throws -> Maybe<u32>;
fn
process_owner_name(u32 pid, u32 owner_id, Allocator allocator) throws
    -> Maybe<String>;

struct process_open_file
{
  String           path{heap_allocator()};
  i64              descriptor_number{-1};
  u64              size{0};
  u64              file_id{0};
  u64              offset{0};
  u32              mode{0};
  process_file_use use{process_file_use::File};
  char             access{'u'};
  bool             is_deleted{false};
  bool             is_inaccessible{false};
};

enum class process_open_file_detail : u8
{
  Basic,
  IncludeMappings,
  PathsOnly,
};

fn
has_process_open_file_listing() wontthrow -> bool;
fn
list_process_open_files(i64                      pid,
                        Allocator                allocator,
                        process_open_file_detail detail =
                            process_open_file_detail::Basic) throws
    -> ArrayList<process_open_file>;

fn
make_directory(StringView path, u32 mode) wontthrow -> bool;
fn
set_file_mode(StringView path, u32 mode) wontthrow -> bool;
enum class symlink_follow_mode : u8
{
  Follow,
  NoFollow,
};
fn
create_hard_link(StringView target, StringView link_path) wontthrow -> bool;
fn
make_fifo(StringView path, u32 mode) wontthrow -> bool;
fn
make_device_node(StringView path,
                 u32        mode,
                 u32        major_number,
                 u32        minor_number) wontthrow -> bool;
fn
touch_file_times(StringView path) wontthrow -> bool;

struct file_time_values
{
  i64 access_time{0};
  u32 access_nanoseconds{0};
  i64 modification_time{0};
  u32 modification_nanoseconds{0};
};

fn
set_file_times(StringView path, const file_time_values &times)
    wontthrow -> bool;
fn
remove_directory(StringView path) wontthrow -> bool;
fn
remove_file(StringView path) wontthrow -> bool;

struct file_status;

enum class tree_removal_failure : u8
{
  Remove,
  ReadDirectory,
  Replaced,
};

enum class tree_removal_choice : u8
{
  Proceed,
  Keep,
  Fail,
};

struct tree_removal_entry
{
  StringView         path;
  const file_status *status{nullptr};
  bool               is_write_protected{false};
  bool               is_empty_directory{false};
};

struct tree_removal_hooks
{
  void *context{nullptr};
  tree_removal_choice (*should_enter_directory)(
      void *context, const tree_removal_entry &entry){nullptr};
  tree_removal_choice (*should_remove)(void                     *context,
                                       const tree_removal_entry &entry){
      nullptr};
  void (*report_removed)(void                     *context,
                         const tree_removal_entry &entry){nullptr};
  void (*report_failure)(void                *context,
                         tree_removal_failure failure,
                         StringView           path,
                         StringView           reason){nullptr};
};

fn
remove_tree(StringView                path,
            Allocator                 allocator,
            const tree_removal_hooks *hooks = nullptr) throws -> bool;
enum class tree_walk_failure : u8
{
  Access,
  ReadDirectory,
  Loop,
};

/* an entry is addressed through its parent directory descriptor and its name
   in that directory, so a parent replaced by a symlink during the walk cannot
   redirect a change. A command-line operand has the working directory as its
   parent. Windows has no descriptors and addresses the entry by path. */
struct tree_walk_entry
{
  int                parent_descriptor{-1};
  const char        *name{nullptr};
  StringView         path;
  const file_status *status{nullptr};
  bool               is_operand{false};
  bool               is_other_file_system{false};
};

struct tree_walk_options
{
  bool is_recursive{false};
  bool is_one_file_system{false};
  bool should_follow_operands{false};
  bool should_follow_nested{false};
  bool should_descend_after_failure{false};
};

/* the walk visits each entry before its children. The entry status does not
   follow a symlink, and a visit that returns false makes the walk fail. */
struct tree_walk_hooks
{
  void *context{nullptr};
  bool (*visit)(void *context, const tree_walk_entry &entry){nullptr};
  void (*report_failure)(void *context, StringView message){nullptr};
};

/* memory: the returned String is owned by the caller.
   time:   linear in the lengths of path and reason. */
inline fn
describe_tree_walk_failure(tree_walk_failure failure,
                           StringView        path,
                           StringView        reason) throws -> String
{
  switch (failure) {
  case tree_walk_failure::ReadDirectory:
    return "cannot read directory '" + path + "': " + reason;
  case tree_walk_failure::Loop:
    return "recursive directory loop at '" + path + "'";
  case tree_walk_failure::Access: break;
  }

  return "cannot access '" + path + "': " + reason;
}

fn
walk_tree(StringView               path,
          const tree_walk_options &options,
          const tree_walk_hooks   &hooks) throws -> bool;
/* an operand follows a symlink. Any other entry does not. */
fn
set_tree_entry_mode(const tree_walk_entry &entry, u32 mode) wontthrow -> bool;
fn
set_tree_entry_owner(const tree_walk_entry &entry,
                     i64                    owner_id,
                     i64                    group_id,
                     symlink_follow_mode    follow_mode) wontthrow -> bool;
fn
rename_path(StringView from, StringView to) wontthrow -> bool;
fn
create_symlink(StringView target,
               StringView link_path,
               StringView final_link_path = {}) wontthrow -> bool;
fn
read_symlink(StringView path, Allocator allocator) wontthrow -> Maybe<String>;

struct filesystem_status
{
  u64  block_byte_count{0};
  u64  fundamental_block_byte_count{0};
  u64  total_blocks{0};
  u64  free_blocks{0};
  u64  available_blocks{0};
  u64  total_files{0};
  u64  free_files{0};
  u64  name_max{0};
  u64  filesystem_id{0};
  u64  type_id{0};
  char type_name[16]{};
};

struct mounted_filesystem
{
  String source{heap_allocator()};
  String target{heap_allocator()};
  String type{heap_allocator()};
  String options{heap_allocator()};
  String volume_name{heap_allocator()};
  String volume_uuid{heap_allocator()};
};

fn
stat_filesystem(StringView path, filesystem_status &status) wontthrow -> bool;
fn
mounted_filesystems() throws -> ArrayList<mounted_filesystem>;
fn
find_mounted_filesystem(
    StringView                           path,
    const ArrayList<mounted_filesystem> &filesystems) throws
    -> Maybe<usize>;

struct filesystem_error_counters
{
  u64 read_count{0};
  u64 write_count{0};
  u64 flush_count{0};
  u64 corruption_count{0};
  u64 generation_count{0};
};

enum class filesystem_integrity_kind : u8
{
  BtrfsDeviceErrorCounters,
  Ext4RecordedErrors,
  NtfsDirtyFlag,
};

struct filesystem_integrity_evidence
{
  filesystem_integrity_kind kind;
  filesystem_error_counters counters{};
  u64                       recorded_error_count{0};
  bool                      is_dirty{false};
};

fn
read_filesystem_integrity_evidence(StringView path) throws
    -> Maybe<filesystem_integrity_evidence>;
fn
read_filesystem_integrity_evidence(
    const mounted_filesystem &filesystem) throws
    -> Maybe<filesystem_integrity_evidence>;

enum class filesystem_verification_result : u8
{
  Passed,
  Failed,
  Interrupted,
  TimedOut,
  Unsupported,
  Unavailable,
};

fn
verify_filesystem_integrity(StringView path,
                            u64        timeout_nanoseconds) throws
    -> filesystem_verification_result;

fn
sync_filesystems() wontthrow -> bool;

enum class sync_mode : u8
{
  All,
  DataOnly,
  Filesystem,
};

fn
sync_path(StringView path, sync_mode mode) wontthrow -> bool;

enum class memory_status_field : u32
{
  Total           = 1u << 0,
  Available       = 1u << 1,
  Free            = 1u << 2,
  SwapTotal       = 1u << 3,
  SwapFree        = 1u << 4,
  Buffers         = 1u << 5,
  Cached          = 1u << 6,
  ReclaimableSlab = 1u << 7,
  Shared          = 1u << 8,
  Slab            = 1u << 9,
  Active          = 1u << 10,
  Inactive        = 1u << 11,
  CommitLimit     = 1u << 12,
  Committed       = 1u << 13,
  HugePagesTotal  = 1u << 14,
  HugePagesFree   = 1u << 15,
};

struct MemoryStatus
{
  u64 total_kib{0};
  u64 available_kib{0};
  u64 free_kib{0};
  u64 swap_total_kib{0};
  u64 swap_free_kib{0};
  u64 buffer_kib{0};
  u64 cached_kib{0};
  u64 reclaimable_slab_kib{0};
  u64 shared_kib{0};
  u64 slab_kib{0};
  u64 active_kib{0};
  u64 inactive_kib{0};
  u64 commit_limit_kib{0};
  u64 committed_kib{0};
  u64 huge_page_total_count{0};
  u64 huge_page_free_count{0};
  u32 available_fields{0};

  pure fn
  has_field(memory_status_field field) const wontthrow -> bool
  {
    return (available_fields & static_cast<u32>(field)) != 0;
  }
};

fn
read_memory_status(MemoryStatus &status) wontthrow -> bool;

struct swap_status
{
  u64  total_byte_count{0};
  u64  used_byte_count{0};
  u64  free_byte_count{0};
  u64  input_byte_count{0};
  u64  output_byte_count{0};
  bool has_activity{false};
  bool has_encryption_state{false};
  bool is_encrypted{false};
};

fn
read_swap_status(swap_status &status) wontthrow -> bool;

struct process_io_status
{
  u64  read_byte_count{0};
  u64  written_byte_count{0};
  u64  read_operation_count{0};
  u64  write_operation_count{0};
  bool has_operation_counts{false};
};

fn
read_process_io_status(i64 pid, process_io_status &status) wontthrow -> bool;
fn
read_process_io_statuses(const ArrayList<i64>         &process_ids,
                         ArrayList<process_io_status> &statuses,
                         ArrayList<u8>                &availability) throws -> void;

enum class system_activity_field : u32
{
  Cpu                   = 1u << 0,
  CpuWait               = 1u << 1,
  CpuStolen             = 1u << 2,
  PageInput             = 1u << 3,
  PageOutput            = 1u << 4,
  Faults                = 1u << 5,
  MajorFaults           = 1u << 6,
  Runnable              = 1u << 7,
  Blocked               = 1u << 8,
  CpuSomeStall          = 1u << 9,
  CpuFullStall          = 1u << 10,
  MemorySomeStall       = 1u << 11,
  MemoryFullStall       = 1u << 12,
  IoSomeStall           = 1u << 13,
  IoFullStall           = 1u << 14,
  PageScan              = 1u << 15,
  PageSteal             = 1u << 16,
  DirectReclaim         = 1u << 17,
  CompactionStall       = 1u << 18,
  DirtyPages            = 1u << 19,
  WritebackPages        = 1u << 20,
  OomKills              = 1u << 21,
  Interrupts            = 1u << 22,
  ContextSwitches       = 1u << 23,
  ProcessCreations      = 1u << 24,
  SoftInterrupts        = 1u << 25,
  NamespaceCount        = 1u << 26,
  CgroupMembershipCount = 1u << 27,
};

struct SystemActivityStatus
{
  u64  cpu_user_units{0};
  u64  cpu_system_units{0};
  u64  cpu_idle_units{0};
  u64  cpu_wait_units{0};
  u64  cpu_stolen_units{0};
  u64  page_input_byte_count{0};
  u64  page_output_byte_count{0};
  u64  page_fault_count{0};
  u64  major_page_fault_count{0};
  u64  runnable_process_count{0};
  u64  blocked_process_count{0};
  u64  cpu_some_stall_microseconds{0};
  u64  cpu_full_stall_microseconds{0};
  u64  memory_some_stall_microseconds{0};
  u64  memory_full_stall_microseconds{0};
  u64  io_some_stall_microseconds{0};
  u64  io_full_stall_microseconds{0};
  u64  page_scan_count{0};
  u64  page_steal_count{0};
  u64  direct_reclaim_count{0};
  u64  compaction_stall_count{0};
  u64  dirty_page_count{0};
  u64  writeback_page_count{0};
  u64  oom_kill_count{0};
  u64  interrupt_count{0};
  u64  context_switch_count{0};
  u64  process_creation_count{0};
  u64  soft_interrupt_count{0};
  u64  namespace_count{0};
  u64  cgroup_membership_count{0};
  u32  available_fields{0};
  bool has_isolation_probes{false};

  pure fn
  has_field(system_activity_field field) const wontthrow -> bool
  {
    return (available_fields & static_cast<u32>(field)) != 0;
  }
};

fn
read_system_activity_status(SystemActivityStatus &status) wontthrow -> bool;

enum class disk_io_field : u32
{
  ReadBytes        = 1u << 0,
  WrittenBytes     = 1u << 1,
  ReadOperations   = 1u << 2,
  WriteOperations  = 1u << 3,
  ReadTime         = 1u << 4,
  WriteTime        = 1u << 5,
  BusyTime         = 1u << 6,
  IdleTime         = 1u << 7,
  WeightedBusyTime = 1u << 8,
  QueueDepth       = 1u << 9,
  ReadErrors       = 1u << 10,
  WriteErrors      = 1u << 11,
  ReadRetries      = 1u << 12,
  WriteRetries     = 1u << 13,
};

struct DiskIoStatus
{
  String name{heap_allocator()};
  u64    read_byte_count{0};
  u64    written_byte_count{0};
  u64    read_operation_count{0};
  u64    write_operation_count{0};
  u64    read_time_nanoseconds{0};
  u64    write_time_nanoseconds{0};
  u64    busy_time_nanoseconds{0};
  u64    idle_time_nanoseconds{0};
  u64    weighted_busy_time_nanoseconds{0};
  u64    queue_depth{0};
  u64    read_error_count{0};
  u64    write_error_count{0};
  u64    read_retry_count{0};
  u64    write_retry_count{0};
  u32    available_fields{0};

  pure fn
  has_field(disk_io_field field) const wontthrow -> bool
  {
    return (available_fields & static_cast<u32>(field)) != 0;
  }
};

struct disk_io_snapshot
{
  ArrayList<DiskIoStatus> disks{heap_allocator()};
  u64                     sampled_at_nanoseconds{0};
};

fn
read_disk_io_snapshot(Allocator allocator) throws -> disk_io_snapshot;

fn
system_uptime_seconds() wontthrow -> Maybe<u64>;

fn
processor_model_name(Allocator allocator) throws -> Maybe<String>;

struct u128_division_result
{
  u64 quotient{0};
  u64 remainder{0};
};

fn
divide_u128_by_u64(u64 high, u64 low, u64 divisor) wontthrow
    -> u128_division_result;

fn
current_executable_path() wontthrow -> Maybe<String>;

fn
crc32c_update(u32 crc, const void *data, usize length) wontthrow -> u32;

/* returns the finished CRC-32C of the file content, or None when the file
   cannot be read. */
fn
crc32c_of_file(StringView path) throws -> Maybe<u32>;

struct file_status
{
  u64  device_id{0};
  u64  special_device_id{0};
  u64  file_id{0};
  u64  link_count{0};
  u64  size{0};
  i64  access_time{0};
  i64  modification_time{0};
  i64  change_time{0};
  u64  blocks{0};
  u32  mode{0};
  u32  owner_id{0};
  u32  group_id{0};
  u32  access_nanoseconds{0};
  u32  modification_nanoseconds{0};
  u32  change_nanoseconds{0};
  bool has_file_identity{false};
};

static_assert(sizeof(usize) != 8 || sizeof(file_status) == 104);

struct directory_status_entry
{
  Path::DirectoryChild child;
  file_status          status{};
  bool                 has_status{false};
};

/* the caller owns directory when it has a value and closes it with
   close_fd(). */
struct directory_batch_listing
{
  Maybe<ArrayList<Path::DirectoryChild>> children;
  Maybe<descriptor>                      directory;
};

pure constexpr fn
file_status_matches(const file_status &expected,
                    const file_status &actual) wontthrow -> bool
{
  if (expected.has_file_identity && actual.has_file_identity &&
      (expected.device_id != actual.device_id ||
       expected.file_id != actual.file_id))
  {
    return false;
  }

  return expected.mode == actual.mode && expected.size == actual.size &&
         expected.modification_time == actual.modification_time &&
         expected.modification_nanoseconds == actual.modification_nanoseconds &&
         expected.change_time == actual.change_time &&
         expected.change_nanoseconds == actual.change_nanoseconds;
}

fn
stat_path(StringView path, file_status &status) wontthrow -> bool;
fn
stat_path_following(StringView path, file_status &status) wontthrow -> bool;
fn
stat_descriptor(os::descriptor fd, file_status &status) wontthrow -> bool;
/* cuts or extends the file open at fd to byte_count bytes. */
fn
truncate_descriptor(os::descriptor fd, u64 byte_count) wontthrow -> bool;

enum class process_file_match_scope : u8
{
  File,
  Filesystem,
};

fn
process_file_query_is_supported(const file_status       &status,
                                process_file_match_scope scope)
    wontthrow -> bool;

fn
format_mode_string(u32 mode) throws -> String;

fn
file_type_letter(u32 mode) wontthrow -> char;

pure fn
device_major(u64 device_id) wontthrow -> u32;
pure fn
device_minor(u64 device_id) wontthrow -> u32;

fn
uid_to_username(u32 uid) throws -> Maybe<String>;
fn
gid_to_groupname(u32 gid) throws -> Maybe<String>;
fn
username_to_uid(StringView username) throws -> Maybe<u32>;
fn
groupname_to_gid(StringView groupname) throws -> Maybe<u32>;

enum class system_configuration_key : u8
{
  AioListIoMax,
  AioMax,
  AioPriorityDeltaMax,
  ArgMax,
  AtExitMax,
  BcBaseMax,
  BcDimensionMax,
  BcScaleMax,
  BcStringMax,
  ChildMax,
  ClockTicks,
  CollationWeightsMax,
  DelayTimerMax,
  ExpressionNestMax,
  GroupBufferSizeMax,
  GroupsMax,
  HostNameMax,
  IoVectorMax,
  LineMax,
  LoginNameMax,
  MessageQueueOpenMax,
  MessageQueuePriorityMax,
  OpenMax,
  PageSize,
  PasswordBufferSizeMax,
  PasswordMax,
  PhysicalPages,
  PosixVersion,
  ProcessorConfigured,
  ProcessorOnline,
  RegexDupMax,
  RealtimeSignalMax,
  SemaphoreCountMax,
  SemaphoreValueMax,
  SignalQueueMax,
  StreamMax,
  SymbolicLinkLoopMax,
  ThreadCountMax,
  ThreadDestructorIterations,
  ThreadKeysMax,
  ThreadStackMin,
  TimerMax,
  TtyNameMax,
  TimeZoneNameMax,
  AdvisoryInfo,
  AsynchronousIo,
  Barriers,
  ClockSelection,
  CpuTime,
  DeviceControl,
  FileSync,
  IpV6,
  JobControl,
  MappedFiles,
  MemoryLock,
  MemoryLockRange,
  MemoryProtection,
  MessagePassing,
  MonotonicClock,
  Posix2CBind,
  Posix2CDev,
  Posix2CharTerminal,
  Posix2FortranRun,
  Posix2LocaleDefinition,
  Posix2SoftwareDevelopment,
  Posix2UserPortabilityUtilities,
  Posix2Version,
  PrioritizedIo,
  PriorityScheduling,
  RawSockets,
  ReaderWriterLocks,
  RealtimeSignals,
  RegularExpressions,
  SavedIds,
  Semaphores,
  SharedMemoryObjects,
  Shell,
  Spawn,
  SpinLocks,
  SporadicServer,
  SynchronizedIo,
  ThreadAttributeStackAddress,
  ThreadAttributeStackSize,
  ThreadCpuTime,
  ThreadPriorityInherit,
  ThreadPriorityProtect,
  ThreadPriorityScheduling,
  ThreadProcessShared,
  ThreadRobustPriorityInherit,
  ThreadRobustPriorityProtect,
  ThreadSafeFunctions,
  ThreadSporadicServer,
  Threads,
  Timeouts,
  Timers,
  TypedMemoryObjects,
  V7Ilp32Off32,
  V7Ilp32OffBig,
  V7Lp64Off64,
  V7LpBigOffBig,
  V8Ilp32Off32,
  V8Ilp32OffBig,
  V8Lp64Off64,
  V8LpBigOffBig,
  XOpenCrypt,
  XOpenEnhancedInternationalization,
  XOpenRealtime,
  XOpenRealtimeThreads,
  XOpenSharedMemory,
  XOpenUnix,
  XOpenUucp,
  XOpenVersion,
  Count,
};

enum class path_configuration_key : u8
{
  AllocationSizeMin,
  AsyncIo,
  ChownRestricted,
  DisableCharacter,
  FileSizeBits,
  LinkMax,
  MaxCanonical,
  MaxInput,
  NameMax,
  NoTrunc,
  PathMax,
  PipeBuffer,
  PriorityIo,
  RecommendedIncrementTransferSize,
  RecommendedMaxTransferSize,
  RecommendedMinTransferSize,
  RecommendedTransferAlignment,
  SymbolicLinkMax,
  SyncIo,
  TwoSymbolicLinks,
  Fallocate,
  TextDomainMax,
  TimestampResolution,
  Count,
};

enum class string_configuration_key : u8
{
  Path,
  V7Ilp32Off32CFlags,
  V7Ilp32Off32LdFlags,
  V7Ilp32Off32Libs,
  V7Ilp32OffBigCFlags,
  V7Ilp32OffBigLdFlags,
  V7Ilp32OffBigLibs,
  V7Lp64Off64CFlags,
  V7Lp64Off64LdFlags,
  V7Lp64Off64Libs,
  V7LpBigOffBigCFlags,
  V7LpBigOffBigLdFlags,
  V7LpBigOffBigLibs,
  V7ThreadsCFlags,
  V7ThreadsLdFlags,
  V7WidthRestrictedEnvironments,
  V7Environment,
  V8Ilp32Off32CFlags,
  V8Ilp32Off32LdFlags,
  V8Ilp32Off32Libs,
  V8Ilp32OffBigCFlags,
  V8Ilp32OffBigLdFlags,
  V8Ilp32OffBigLibs,
  V8Lp64Off64CFlags,
  V8Lp64Off64LdFlags,
  V8Lp64Off64Libs,
  V8LpBigOffBigCFlags,
  V8LpBigOffBigLdFlags,
  V8LpBigOffBigLibs,
  V8ThreadsCFlags,
  V8ThreadsLdFlags,
  V8WidthRestrictedEnvironments,
  V8Environment,
  Count,
};

enum class configuration_query_status : u8
{
  Value,
  Undefined,
  Error,
};

struct numeric_configuration_result
{
  configuration_query_status status{configuration_query_status::Undefined};
  i64                        value{0};
};

class StringConfigurationResult
{
public:
  explicit StringConfigurationResult(Allocator allocator) : value(allocator) {}

  configuration_query_status status{configuration_query_status::Undefined};
  String                     value;
};

fn
query_system_configuration(system_configuration_key key) wontthrow
    -> numeric_configuration_result;
fn
query_path_configuration(StringView path, path_configuration_key key) wontthrow
    -> numeric_configuration_result;
fn
query_string_configuration(string_configuration_key key,
                           Allocator                allocator) throws
    -> StringConfigurationResult;

fn
system_configuration(system_configuration_key key) wontthrow -> Maybe<i64>;
fn
path_configuration(StringView path, path_configuration_key key) wontthrow
    -> Maybe<i64>;
fn
path_component_length(StringView component) wontthrow -> Maybe<usize>;

fn
sleep_for_seconds(double seconds) wontthrow -> void;

extern const ProgramSuffixList PROGRAM_SUFFIXES;

fn
write_fd(os::descriptor fd, const opaque *buf, usize size) wontthrow
    -> Maybe<usize>;
/* memory: no allocation. buf and fd stay owned by the caller.
   time:   one write_fd() call per loop iteration. each call that returns a
           positive count advances the loop, so size bytes take one call when
           the descriptor accepts them all and more calls after short writes.
           a zero count or an error ends the loop with false. */
inline fn
write_all(os::descriptor fd, const opaque *buf, usize size) wontthrow -> bool
{
  usize written_byte_count = 0;

  while (written_byte_count < size) {
    let const result =
        write_fd(fd, static_cast<const u8 *>(buf) + written_byte_count,
                 size - written_byte_count);

    if (!result.has_value() || *result == 0) {
      return false;
    }

    written_byte_count += *result;
  }

  return true;
}

fn
write_to_numbered_fd(i64 fd_number, const opaque *buf, usize size) wontthrow
    -> Maybe<usize>;
fn
read_fd(os::descriptor fd, opaque *buf, usize size) wontthrow -> Maybe<usize>;
fn
descriptor_is_seekable(os::descriptor fd) wontthrow -> bool;
fn
regular_descriptor_file_size(os::descriptor fd) wontthrow -> Maybe<u64>;
fn
regular_file_byte_count(os::descriptor fd) wontthrow -> Maybe<u64>;
fn
rewind_descriptor(os::descriptor fd, usize byte_count) wontthrow -> bool;
fn
seek_descriptor_from_start(os::descriptor fd, u64 byte_offset)
    wontthrow -> bool;
fn
read_fd_to_string(os::descriptor fd, Allocator allocator) throws
    -> Maybe<String>;

fn
wait_for_fd_readable(os::descriptor fd, i64 timeout_nanos) wontthrow -> i32;

fn
close_fd(os::descriptor fd) wontthrow -> bool;

class DirectoryReference
{
public:
  DirectoryReference() = default;
  explicit DirectoryReference(descriptor descriptor) : m_descriptor(descriptor)
  {}
  DirectoryReference(const DirectoryReference &) = delete;
  DirectoryReference &
  operator=(const DirectoryReference &) = delete;
  DirectoryReference(DirectoryReference &&other) wontthrow
      : m_descriptor(other.take())
  {}

  DirectoryReference &
  operator=(DirectoryReference &&other) wontthrow
  {
    if (this == &other) return *this;
    if (is_valid()) close_fd(m_descriptor);
    m_descriptor = other.take();

    return *this;
  }

  ~DirectoryReference()
  {
    if (is_valid()) close_fd(m_descriptor);
  }

  pure fn
  is_valid() const wontthrow -> bool
  {
    return m_descriptor != KOSH_INVALID_FD;
  }

  pure fn
  get() const wontthrow -> descriptor
  {
    return m_descriptor;
  }

  fn
  take() wontthrow -> descriptor
  {
    let const result = m_descriptor;
    m_descriptor     = KOSH_INVALID_FD;

    return result;
  }

private:
  descriptor m_descriptor{KOSH_INVALID_FD};
};

class FileWatcher
{
public:
  FileWatcher() wontthrow;
  FileWatcher(const FileWatcher &) = delete;
  FileWatcher &
  operator=(const FileWatcher &) = delete;
  ~FileWatcher();

  fn
  watch(StringView path) wontthrow -> void;
  fn
  wait(f64 timeout_seconds) wontthrow -> bool;
  pure fn
  reports_child_changes() const wontthrow -> bool;

private:
  maybeunused descriptor m_descriptor{KOSH_INVALID_FD};
  maybeunused bool       m_has_failed_watch{false};
  ArrayList<descriptor>  m_watched_descriptors{heap_allocator()};
  ArrayList<String>      m_watched_paths{heap_allocator()};
};

pure fn
get_descriptor_epoch() wontthrow -> u64;
fn
note_descriptor_rebound() wontthrow -> void;

fn
redirect_stdout(os::descriptor target, int floor_fd) throws
    -> os::descriptor;
fn
restore_stdout(os::descriptor saved) wontthrow -> void;

/* returns the number at or above which a capture keeps its pipe ends and its
   copy of standard output, out of reach of a script. */
fn
get_capture_descriptor_floor() wontthrow -> int;

/* moves descriptor to floor_fd or above and closes the original. the original
   comes back when no number is free. */
fn
move_descriptor_out_of_reach(os::descriptor descriptor, int floor_fd) wontthrow
    -> os::descriptor;

/* points every other write end of the pipe of capture_pipe at the null device,
   so no shell descriptor outlives the reader of that pipe. */
fn
detach_descriptors_from_pipe(os::descriptor capture_pipe) wontthrow -> void;

struct saved_descriptor
{
  i32        shell_fd{-1};
  descriptor original{KOSH_INVALID_FD};
  descriptor saved{KOSH_INVALID_FD};
  bool       was_open{false};
  bool       is_dup2_ok{true};
};

fn
save_and_replace_descriptor(i32 shell_fd, os::descriptor target) wontthrow
    -> saved_descriptor;
fn
save_descriptor(i32 shell_fd) wontthrow -> saved_descriptor;

fn
save_and_replace_descriptor_out_of_reach(i32            shell_fd,
                                         os::descriptor target) wontthrow
    -> saved_descriptor;
fn
save_descriptor_out_of_reach(i32 shell_fd) wontthrow -> saved_descriptor;
fn
restore_descriptor(const saved_descriptor &saved) wontthrow -> void;

fn
descriptor_for_shell_fd(i32 shell_fd) wontthrow -> os::descriptor;

fn
duplicate_shell_fd(i32 shell_fd) wontthrow -> os::descriptor;
fn
duplicate_descriptor(os::descriptor source) wontthrow -> os::descriptor;

fn
move_descriptor_to_free_shell_fd(os::descriptor source, i32 floor_fd) wontthrow
    -> i32;
fn
descriptors_refer_to_same_file(os::descriptor first,
                               os::descriptor second) wontthrow -> bool;

enum class output_prepare_result : u8
{
  Ready,
  SameFile,
  Error,
};

fn
prepare_output_descriptor(descriptor input, descriptor output) wontthrow
    -> output_prepare_result;

fn
descriptor_is_shell_fd(os::descriptor fd, i32 shell_fd) wontthrow -> bool;

fn
collate_compare(const String &left, const String &right) wontthrow -> int;

fn
code_point_is_in_class(StringView class_name, u32 code_point) wontthrow -> bool;

class RegexUtf8Scope
{
public:
  explicit RegexUtf8Scope(bool is_enabled) wontthrow;
  ~RegexUtf8Scope();

  RegexUtf8Scope(const RegexUtf8Scope &)                = delete;
  fn
  operator=(const RegexUtf8Scope &) -> RegexUtf8Scope & = delete;

private:
  maybeunused opaque *m_previous{nullptr};
  maybeunused bool    m_is_active{false};
};

fn
code_point_to_upper(u32 code_point) wontthrow -> u32;
fn
code_point_to_lower(u32 code_point) wontthrow -> u32;

fn
locale_is_available(StringView locale_name) wontthrow -> bool;

class NumericLocaleScope
{
public:
  NumericLocaleScope(StringView locale_name, bool is_grouping) wontthrow
  {
    if (locale_name.is_empty() || locale_name == "C" || locale_name == "POSIX")
    {
      return;
    }

    activate(locale_name, is_grouping);
  }

  ~NumericLocaleScope()
  {
    if (m_is_active) deactivate();
  }

  NumericLocaleScope(const NumericLocaleScope &)                = delete;
  fn
  operator=(const NumericLocaleScope &) -> NumericLocaleScope & = delete;

  pure fn
  is_active() const wontthrow -> bool
  {
    return m_is_active;
  }

private:
  fn
  activate(StringView locale_name, bool is_grouping) wontthrow -> void;
  fn
  deactivate() wontthrow -> void;

  maybeunused opaque *m_previous{nullptr};
  bool                m_is_active{false};
};

struct regex_span
{
  i64 start{-1};
  i64 end{-1};
};

struct compiled_regex
{
  regex_t re{};
#if defined KOSH_SEPARATE_SPAN_REGEX
  void *span_regex{nullptr};
#elif (K_PLATFORM_IS K_ANDROID) && !defined KOSH_VENDORED_REGEX
  Maybe<regex_t> followed_by_character;
#endif
};

enum class regex_match_result : u8
{
  Matched,
  NoMatch,
  Error,
};

enum class regex_start_position : u8
{
  Beginning,
  NotBeginning,
};

struct regex_execution_options
{
  StringView           subject{};
  Allocator            scratch;
  regex_start_position start_position{regex_start_position::Beginning};
};

struct RegexExecutionReport
{
  explicit RegexExecutionReport(Allocator allocator)
      : spans(allocator), error_message(allocator)
  {}

  regex_match_result    result{regex_match_result::NoMatch};
  ArrayList<regex_span> spans;
  String                error_message;
};

fn
compile_regex(StringView pattern, case_sensitivity sensitivity) throws
    -> Maybe<compiled_regex>;
fn
compile_basic_regex(StringView       pattern,
                    case_sensitivity sensitivity) throws
    -> Maybe<compiled_regex>;

fn
compile_word_regex(StringView       pattern,
                   case_sensitivity sensitivity,
                   bool             is_extended) throws -> Maybe<compiled_regex>;

/* A shorter maximum end requests an alternative at the same start. */
fn
find_regex_span(compiled_regex &compiled,
                StringView      subject,
                usize           start,
                usize           maximum_end) throws -> Maybe<regex_span>;

fn
execute_regex(compiled_regex                &compiled,
              const regex_execution_options &options) throws
    -> RegexExecutionReport;

fn
free_regex(compiled_regex &compiled) wontthrow -> void;

fn
regex_matches(compiled_regex &compiled, StringView subject) throws
    -> bool;

pure fn
path_is_absolute(StringView path) wontthrow -> bool;
pure fn
path_is_drive_relative(StringView path) wontthrow -> bool;
fn
resolve_drive_relative_path(StringView path) throws -> Maybe<Path>;
fn
temp_directory_path() throws -> String;
fn
set_path_compatibility(bool should_map_dev_null,
                       bool should_map_slash_tmp) wontthrow -> void;
/* without job control, an asynchronous command starts with SIGINT and SIGQUIT
   ignored. */
fn
set_job_control_enabled(bool is_enabled) wontthrow -> void;
/* whether path is the null device, which a directory listing never holds. */
fn
is_null_device(StringView path) wontthrow -> bool;

enum class polyfilled_path_kind : u8
{
  None,
  Directory,
  Device,
};

fn
get_polyfilled_path_kind(StringView path) wontthrow -> polyfilled_path_kind;

cold fn
path_exists(StringView path) wontthrow -> bool;
cold fn
path_is_directory(StringView path) wontthrow -> bool;
fn
path_is_regular_file(StringView path) wontthrow -> bool;
fn
path_is_symbolic_link(StringView path) wontthrow -> bool;
fn
path_is_block_device(StringView path) wontthrow -> bool;
fn
path_is_character_device(StringView path) wontthrow -> bool;
fn
path_is_fifo(StringView path) wontthrow -> bool;
fn
path_is_socket(StringView path) wontthrow -> bool;
fn
path_has_setuid_bit(StringView path) wontthrow -> bool;
fn
path_has_setgid_bit(StringView path) wontthrow -> bool;
fn
path_has_sticky_bit(StringView path) wontthrow -> bool;
fn
path_is_owned_by_effective_user(StringView path) wontthrow -> bool;
fn
path_is_owned_by_effective_group(StringView path) wontthrow -> bool;
fn
path_file_size(StringView path) wontthrow -> Maybe<u64>;
fn
path_modification_time(StringView path) wontthrow -> Maybe<i64>;
fn
paths_are_same_file(StringView first, StringView second) wontthrow -> bool;
fn
paths_match_for_history(StringView first, StringView second) wontthrow -> bool;
fn
path_is_newer_than(StringView first, StringView second) wontthrow -> bool;
fn
path_is_older_than(StringView first, StringView second) wontthrow -> bool;
fn
path_is_readable(StringView path) wontthrow -> bool;
fn
path_is_writable(StringView path) wontthrow -> bool;
fn
path_is_executable(const Path &path) wontthrow -> bool;
cold fn
read_current_directory() throws -> Path;
fn
change_current_directory(StringView path) throws -> ErrorOr<ok>;
fn
reference_current_directory() wontthrow -> DirectoryReference;
fn
restore_current_directory(const DirectoryReference &reference)
    wontthrow -> bool;
cold fn
list_directory(StringView dir) throws -> Maybe<ArrayList<String>>;
cold fn
list_directory(StringView dir, Allocator allocator) throws
    -> Maybe<ArrayList<String>>;
cold fn
list_directory_typed(StringView dir, Allocator allocator) throws
    -> Maybe<ArrayList<Path::DirectoryChild>>;

/* DirectoryCursor owns one native directory stream. */
class DirectoryCursor
{
public:
  DirectoryCursor()                                       = default;
  DirectoryCursor(const DirectoryCursor &)                = delete;
  fn
  operator=(const DirectoryCursor &) -> DirectoryCursor & = delete;
  DirectoryCursor(DirectoryCursor &&other) wontthrow;
  fn
  operator=(DirectoryCursor &&other) wontthrow -> DirectoryCursor &;
  ~DirectoryCursor() { close(); }

  fn
  open(const Path &directory, bool should_follow_symlink = false) throws
      -> void;
  /* Each returned name uses allocator. At the end of the directory or after a
     native read failure, next() closes the stream and returns None. */
  fn
  next(Allocator allocator) throws -> Maybe<Path::DirectoryChild>;
  fn
  close() wontthrow -> void;
  pure fn
  is_open() const wontthrow -> bool;

private:
  friend fn
  list_directory_typed(StringView dir, Allocator allocator) throws
      -> Maybe<ArrayList<Path::DirectoryChild>>;
#if K_PLATFORM_IS K_LINUX
  friend fn
  list_directory_typed(descriptor directory, Allocator allocator) throws
      -> Maybe<ArrayList<Path::DirectoryChild>>;
#endif

  fn
  next(Allocator allocator, bool *did_fail_read) throws
      -> Maybe<Path::DirectoryChild>;
  fn
  collect(Allocator allocator) throws
      -> Maybe<ArrayList<Path::DirectoryChild>>;

#if K_PLATFORM_IS K_WIN32
  fn
  open_search_pattern(StringView pattern, Allocator allocator) throws
      -> void;

  HANDLE           m_handle{INVALID_HANDLE_VALUE};
  WIN32_FIND_DATAW m_entry{};
  bool             m_has_first_entry{false};
#else
  DIR *m_handle{nullptr};
#endif
};

cold fn
list_directory_for_batch(StringView dir, Allocator allocator) throws
    -> directory_batch_listing;
#if K_PLATFORM_IS K_LINUX
cold fn
list_directory_typed(descriptor directory, Allocator allocator) throws
    -> Maybe<ArrayList<Path::DirectoryChild>>;
#endif
cold fn
list_directory_status(StringView dir, Allocator allocator) throws
    -> Maybe<ArrayList<directory_status_entry>>;

struct cpu_times
{
  double self_user_seconds{0};
  double self_system_seconds{0};
  double child_user_seconds{0};
  double child_system_seconds{0};
};

fn
read_process_cpu_times() wontthrow -> cpu_times;

enum class resource_kind : u8
{
  CpuSeconds,
  FileBlocks,
  DataKbytes,
  StackKbytes,
  CoreBlocks,
  ResidentKbytes,
  LockedMemoryKbytes,
  Processes,
  OpenFiles,
  VirtualMemoryKbytes,
  FileLocks,
  RealtimePriority,
};

constexpr u64 RESOURCE_UNLIMITED = ~static_cast<u64>(0);

struct resource_limit
{
  u64 soft{RESOURCE_UNLIMITED};
  u64 hard{RESOURCE_UNLIMITED};
};

fn
get_resource_limit(resource_kind kind) wontthrow -> Maybe<resource_limit>;
fn
set_resource_limit(const resource_limit &limit, resource_kind kind) wontthrow
    -> bool;

fn
descriptor_from_fd_number(i64 fd_number) wontthrow -> os::descriptor;

fn
replace_descriptor(i32 shell_fd, os::descriptor target) wontthrow -> bool;
/* lets child processes inherit shell_fd when a redirection opened its file
   directly at shell_fd. POSIX clears close-on-exec, and Windows needs no
   change. */
fn
keep_shell_fd_for_children(i32 shell_fd) wontthrow -> bool;

fn
close_shell_fd(i32 shell_fd) wontthrow -> bool;

fn
allocate_free_shell_fd(i32 floor_fd) wontthrow -> i32;

fn
has_environment_variable(StringView key) throws -> bool;
fn
get_environment_variable(StringView key) throws -> Maybe<String>;
fn
set_environment_variable(StringView key, StringView value) throws
    -> void;
fn
unset_environment_variable(StringView key) throws -> void;
pure fn
get_environment_epoch() wontthrow -> u64;

pure inline fn
is_environment_value_storable(StringView value) wontthrow -> bool
{
  if (value.length <= ENVIRONMENT_VALUE_MAX_UNIT_COUNT) return true;

  usize unit_count = 0;

  /* counts UTF-16 code units, the unit that ENVIRONMENT_VALUE_MAX_UNIT_COUNT
     limits on Windows. a lead byte of 0xF0 or above starts a surrogate pair
     and counts two. */
  for (usize index = 0; index < value.length; index++) {
    let const byte = static_cast<u8>(value[index]);

    if ((byte & 0xC0) != 0x80) unit_count++;
    if (byte >= 0xF0) unit_count++;
  }

  return unit_count <= ENVIRONMENT_VALUE_MAX_UNIT_COUNT;
}

fn
get_environment_spelling(StringView key) throws -> String;
fn
signal_internal_diagnostic() wontthrow -> void;

using environment_name_callback = void (*)(opaque *, StringView);
fn
for_each_environment_name(opaque                   *context,
                          environment_name_callback callback) throws
    -> void;
fn
environment_names() throws -> ArrayList<String>;

fn
is_child_process() wontthrow -> bool;

fn
get_shell_process_id() wontthrow -> i64;
fn
set_shell_process_id(i64 pid) wontthrow -> void;
fn
get_current_process_id() wontthrow -> i64;
fn
get_current_session_id() wontthrow -> i64;
fn
get_shell_parent_process_id() wontthrow -> i64;
fn
set_shell_parent_process_id(i64 pid) wontthrow -> void;

fn
get_parent_process_id() wontthrow -> i64;
fn
get_real_user_id() wontthrow -> i64;
fn
get_effective_user_id() wontthrow -> i64;
fn
get_real_group_id() wontthrow -> i64;
fn
get_effective_group_id() wontthrow -> i64;
fn
get_supplementary_group_ids(Allocator allocator) throws
    -> ArrayList<u32>;
fn
get_user_primary_group_id(u32 user_id) wontthrow -> Maybe<u32>;
fn
get_user_group_ids(u32 user_id, Allocator allocator) throws
    -> Maybe<ArrayList<u32>>;
/* the status of the last program spawn that failed since the previous call,
   127 when the program was not found and 126 otherwise, and clears it. */
fn
take_spawn_failure_status() wontthrow -> Maybe<i32>;

/* a process id that no process of the system can hold, for a background
   command that failed before a process started. */
fn
placeholder_process_id() wontthrow -> i64;

fn
machine_type() throws -> String;
fn
executable_system_name() throws -> String;
fn
executable_machine_name() throws -> String;
fn
system_release_name() throws -> String;
fn
system_version_name() throws -> String;
fn
machine_target_name() throws -> String;
fn
ostype_name() wontthrow -> StringView;

fn
is_running_secure() wontthrow -> bool;
fn
drop_elevated_identity() wontthrow -> bool;

fn
reopen_terminal_as_stdin() wontthrow -> bool;
/* opens the controlling terminal for reading keys, or the console input on
   Windows. The caller closes the descriptor with close_fd. */
fn
open_terminal_input() wontthrow -> Maybe<descriptor>;
fn
open_terminal_output() wontthrow -> Maybe<descriptor>;
/* reads the keys waiting on terminal into buffer as the bytes a POSIX
   terminal sends, with the navigation keys of a Windows console as escape
   sequences. returns None at the end of input or on an error, and 0 when the
   waiting events held no key. */
fn
read_terminal_keys(descriptor terminal, char *buffer, usize size) wontthrow
    -> Maybe<usize>;

fn
process_id_of(process p) wontthrow -> i64;
fn
process_group_of(process p) throws -> process;
fn
close_process_reference(process p) wontthrow -> void;
fn
process_has_id(process p, i64 id) wontthrow -> bool;

fn
is_stdin_a_tty() wontthrow -> bool;
fn
is_stdout_a_tty() wontthrow -> bool;
fn
is_stderr_a_tty() wontthrow -> bool;
fn
is_fd_a_tty(descriptor fd) wontthrow -> bool;
fn
terminal_name(descriptor fd) throws -> Maybe<String>;
fn
shell_fd_is_a_tty(int shell_fd) wontthrow -> bool;

pure fn
is_directory_separator(char c) wontthrow -> bool;
pure inline fn
has_directory_separator(StringView path) wontthrow -> bool
{
#if K_PLATFORM_IS K_WIN32

  return path.find_character('/').has_value() ||
         path.find_character('\\').has_value();
#else

  return path.find_character('/').has_value();
#endif
}

pure fn
path_root_length(StringView path) wontthrow -> usize;

fn
normalize_program_name(String &program_name) throws
    -> program_name_info;

fn
get_current_user() throws -> Maybe<String>;

fn
get_login_user() throws -> Maybe<String>;

fn
get_hostname() throws -> Maybe<String>;

enum class network_address_family : u8
{
  IPv4,
  IPv6,
};

struct network_interface_address
{
  String                 interface_name{heap_allocator()};
  network_address_family family{network_address_family::IPv4};
  String                 address{heap_allocator()};
};

fn
network_interface_addresses() throws
    -> ArrayList<network_interface_address>;
fn
default_network_interface(Allocator allocator) throws -> Maybe<String>;

enum class network_statistics_field : u32
{
  ReceiveBytes        = 1u << 0,
  TransmitBytes       = 1u << 1,
  ReceivePackets      = 1u << 2,
  TransmitPackets     = 1u << 3,
  ReceiveErrors       = 1u << 4,
  TransmitErrors      = 1u << 5,
  ReceiveDrops        = 1u << 6,
  TransmitDrops       = 1u << 7,
  ReceiveLinkSpeed    = 1u << 8,
  TransmitLinkSpeed   = 1u << 9,
  TransmitQueueLength = 1u << 10,
  TransmitQueueLimit  = 1u << 11,
};

struct NetworkInterfaceStatisticsEntry
{
  String interface_name{heap_allocator()};
  u64    receive_byte_count{0};
  u64    transmit_byte_count{0};
  u64    receive_packet_count{0};
  u64    transmit_packet_count{0};
  u64    receive_error_count{0};
  u64    transmit_error_count{0};
  u64    receive_drop_count{0};
  u64    transmit_drop_count{0};
  u64    receive_link_bits_per_second{0};
  u64    transmit_link_bits_per_second{0};
  u64    transmit_queue_length{0};
  u64    transmit_queue_limit{0};
  u32    available_fields{0};

  pure fn
  has_field(network_statistics_field field) const wontthrow -> bool
  {
    return (available_fields & static_cast<u32>(field)) != 0;
  }
};

fn
read_network_interface_statistics() throws
    -> ArrayList<NetworkInterfaceStatisticsEntry>;

enum class tcp_statistics_field : u32
{
  ActiveOpens                = 1u << 0,
  PassiveOpens               = 1u << 1,
  ReceivedSegments           = 1u << 2,
  SentSegments               = 1u << 3,
  RetransmittedSegments      = 1u << 4,
  InputErrors                = 1u << 5,
  AttemptFailures            = 1u << 6,
  EstablishedResets          = 1u << 7,
  CurrentEstablished         = 1u << 8,
  SentResets                 = 1u << 9,
  ConnectionDrops            = 1u << 10,
  ReceiveMemoryDrops         = 1u << 11,
  ListenDrops                = 1u << 12,
  RetransmitTimeouts         = 1u << 13,
  ListenOverflows            = 1u << 14,
  SynRetransmits             = 1u << 15,
  FastRetransmits            = 1u << 16,
  SpuriousRetransmitTimeouts = 1u << 17,
  ReceiveQueueDrops          = 1u << 18,
  BacklogDrops               = 1u << 19,
  RequestQueueFullDrops      = 1u << 20,
  RetransmitFailures         = 1u << 21,
};

struct TcpStatistics
{
  u64 active_open_count{0};
  u64 passive_open_count{0};
  u64 received_segment_count{0};
  u64 sent_segment_count{0};
  u64 retransmitted_segment_count{0};
  u64 input_error_count{0};
  u64 attempt_failure_count{0};
  u64 established_reset_count{0};
  u64 current_established_count{0};
  u64 sent_reset_count{0};
  u64 connection_drop_count{0};
  u64 receive_memory_drop_count{0};
  u64 listen_drop_count{0};
  u64 retransmit_timeout_count{0};
  u64 listen_overflow_count{0};
  u64 syn_retransmit_count{0};
  u64 fast_retransmit_count{0};
  u64 spurious_retransmit_timeout_count{0};
  u64 receive_queue_drop_count{0};
  u64 backlog_drop_count{0};
  u64 request_queue_full_drop_count{0};
  u64 retransmit_failure_count{0};
  u32 available_fields{0};

  pure fn
  has_field(tcp_statistics_field field) const wontthrow -> bool
  {
    return (available_fields & static_cast<u32>(field)) != 0;
  }
};

fn
read_tcp_statistics(TcpStatistics &statistics) wontthrow -> bool;

enum class network_socket_protocol : u8
{
  Tcp,
  Udp,
  Unix,
};

enum class network_socket_process_mode : u8
{
  WithoutProcesses,
  WithProcesses,
};

enum class network_unix_socket_type : u8
{
  Stream,
  Datagram,
  SequentialPacket,
};

enum class network_socket_state : u8
{
  Unconnected,
  Listen,
  SynSent,
  SynReceived,
  Established,
  CloseWait,
  FinWait1,
  Closing,
  LastAck,
  FinWait2,
  TimeWait,
  Closed,
  Unknown,
};

struct network_socket_entry
{
  String                   local_address{heap_allocator()};
  String                   peer_address{heap_allocator()};
  u64                      identity{0};
  u64                      peer_identity{0};
  u64                      receive_queue_byte_count{0};
  u64                      send_queue_byte_count{0};
  u64                      owner_start_token{0};
  u32                      process_id{0};
  u16                      local_port{0};
  u16                      peer_port{0};
  network_socket_protocol  protocol{network_socket_protocol::Tcp};
  network_address_family   family{network_address_family::IPv4};
  network_socket_state     state{network_socket_state::Unknown};
  network_unix_socket_type unix_type{network_unix_socket_type::Stream};
  u32                      owner_id{0};
  bool                     has_owner_start_token{false};
  bool                     has_owner_id{false};
};

enum class kernel_socket_kind : u8
{
  Netlink,
  Packet,
};

struct kernel_socket_entry
{
  u64                identity{0};
  kernel_socket_kind kind{kernel_socket_kind::Netlink};
};

fn
kernel_sockets() throws -> ArrayList<kernel_socket_entry>;

fn
has_network_socket_listing() wontthrow -> bool;
fn
network_sockets(network_socket_process_mode process_mode) throws
    -> ArrayList<network_socket_entry>;

enum class session_record_kind : u8
{
  User,
  Boot,
  Dead,
  Login,
  Init,
  RunLevel,
  TimeChange,
};

struct user_session
{
  String              user{heap_allocator()};
  String              terminal{heap_allocator()};
  i64                 login_time{0};
  session_record_kind kind{session_record_kind::User};
  i32                 pid{0};
  char                message_status{'?'};
  Maybe<i64>          idle_seconds{};
};

fn
logged_in_users(u32  record_mask             = 1u,
                bool include_terminal_status = false) throws
    -> ArrayList<user_session>;

struct load_average
{
  f64 one_minute{0};
  f64 five_minutes{0};
  f64 fifteen_minutes{0};
};

fn
read_load_average() wontthrow -> Maybe<load_average>;

struct processor_counts
{
  usize online_count{1};
  usize configured_count{1};
};

fn
get_processor_counts() wontthrow -> processor_counts;

fn
get_home_directory() throws -> Maybe<Path>;
fn
get_system_koshconf_path() throws -> Maybe<Path>;

struct system_file_reading
{
  Maybe<String> contents;
  String        rejection{heap_allocator()};
};

fn
read_system_owned_file(const Path &path) throws -> system_file_reading;
/* create_system_template() installs a missing template without replacing any
   existing entry. it returns false if the entry exists and throws if it cannot
   install the template securely. */
fn
create_system_template(const Path &path, StringView contents) throws
    -> bool;

fn
get_home_for_user(StringView username) throws -> Maybe<Path>;

fn
enumerate_users() throws -> ArrayList<String>;

fn
enumerate_groups() throws -> ArrayList<String>;

fn
set_default_signal_handlers(signal_profile profile) throws -> void;

fn
install_fatal_exit_hook(void (*hook)()) throws -> void;

extern volatile sig_atomic_t INTERRUPT_REQUESTED;

extern volatile sig_atomic_t TERMINATION_SIGNAL;

extern volatile sig_atomic_t ORPHAN_REAP_PENDING;

fn
reap_unowned_children() wontthrow -> void;

fn
forget_spawned_child(i64 process_id) wontthrow -> bool;

fn
wait_for_every_child() wontthrow -> void;

extern volatile sig_atomic_t CHILD_STATE_CHANGED;

extern volatile sig_atomic_t SIGNAL_PENDING;

extern volatile sig_atomic_t CHILD_TRAP_ARMED;

enum class child_trap_arming : u8
{
  Disarmed,
  Armed,
};

fn
set_child_trap_armed(child_trap_arming arming) wontthrow -> void;

fn
set_trap_handler(i32 signal_number) throws -> void;

fn
set_trap_ignore(i32 signal_number) throws -> void;

constexpr i32 ENTRY_IGNORED_SIGNAL_LIMIT = 64;

fn
get_entry_ignored_signals() wontthrow -> u64;

/* reports whether the calling thread has used all but a reserve of its stack.
   Deep recursion checks it to fail with an error before a stack overflow. */
fn
is_stack_nearly_exhausted() wontthrow -> bool;

fn
clear_trap_handler(i32 signal_number) throws -> void;

/* on POSIX, SIGHUP, SIGTERM, SIGQUIT, SIGALRM, SIGUSR1, and SIGUSR2 are
   deferred when their disposition is SIG_DFL, so the EXIT trap can run before
   termination. a held termination signal ends a child wait. Windows makes no
   change. */
fn
hold_fatal_signals_for_exit_trap() throws -> void;

/* a command substitution has no job to stop, and a stopped command in it would
   keep the shell waiting for its output. returns whether the default action
   of the stop key was replaced. */
fn
ignore_stop_key() wontthrow -> bool;

fn
restore_stop_key() wontthrow -> void;

/* returns each signal the EXIT trap held to its default action. */
fn
release_fatal_signals_from_exit_trap() throws -> void;

/* a held signal leaves waits and captures of the EXIT trap action running,
   and a fatal signal during the action ends the shell at once. returns the
   previous state. */
fn
set_exit_trap_running(bool is_running) wontthrow -> bool;

fn
is_termination_signal_held() wontthrow -> bool;

/* ends the process through a signal the EXIT trap deferred. */
fn
finish_termination_signal() wontthrow -> void;

fn
take_pending_signal() wontthrow -> i32;

mustuse fn
peek_pending_signal_besides_child() wontthrow -> i32;

fn
note_child_reaped() wontthrow -> void;
mustuse fn
take_reaped_child_count() wontthrow -> u32;
mustuse fn
has_reaped_child_arrival() wontthrow -> bool;
fn
clear_reaped_child_arrival() wontthrow -> void;

fn
monotonic_nanos() wontthrow -> u64;

fn
realtime_microseconds() wontthrow -> u64;

fn
get_system_random_u32() throws -> u32;

inline fn
current_unix_seconds() wontthrow -> i64
{
  return static_cast<i64>(realtime_microseconds() / 1000000);
}

enum class time_zone : u8
{
  Local,
  Utc,
};

/* formats epoch with strftime. returns None when the conversion fails or a
   non-empty format produces no bytes within 8192 bytes. */
fn
format_time(StringView format,
            i64        epoch,
            time_zone  zone,
            i64       *out_offset_seconds = nullptr) throws -> Maybe<String>;

fn
format_local_time(StringView format, i64 epoch) throws -> String;

struct terminal_dimensions
{
  u32 columns{0};
  u32 rows{0};
};

fn
get_terminal_dimensions(descriptor output = KOSH_STDOUT) wontthrow
    -> Maybe<terminal_dimensions>;

fn
get_terminal_cursor_column(descriptor output = KOSH_STDOUT) wontthrow
    -> Maybe<u32>;

enum class terminal_settings_output_mode : u8
{
  Normal,
  Encoded,
  All,
};

fn
terminal_settings(descriptor                    terminal,
                  Allocator                     allocator,
                  terminal_settings_output_mode mode) throws
    -> Maybe<String>;

enum class terminal_settings_apply_kind : u8
{
  Success,
  InvalidSetting,
  SystemError,
};

struct terminal_settings_apply_result
{
  terminal_settings_apply_kind kind;
  usize                        setting_position;
};

fn
apply_terminal_settings(descriptor               terminal,
                        const ArrayList<String> &settings) wontthrow
    -> terminal_settings_apply_result;

struct child_cpu_times
{
  double user_seconds{0};
  double system_seconds{0};
};

fn
read_child_cpu_times() wontthrow -> child_cpu_times;

fn
exchange_command_peak_rss_byte_count(u64 next_byte_count) wontthrow -> u64;

fn
finish_nested_command_peak(u64 outer_byte_count) wontthrow -> u64;

struct own_memory_mark
{
  u64 current_byte_count{0};
  u64 peak_byte_count{0};
};

fn
mark_own_memory() wontthrow -> own_memory_mark;

struct malloc_heap_stats
{
  usize in_use_byte_count{0};
  usize arena_byte_count{0};
  usize mapped_byte_count{0};
};

fn
read_malloc_heap_stats(malloc_heap_stats &stats) wontthrow -> bool;

struct perf_counts
{
  Maybe<u64> cpu_cycles{};
  Maybe<u64> instructions{};
  Maybe<u64> cache_references{};
  Maybe<u64> cache_misses{};
  Maybe<u64> branch_misses{};
};

struct process_resource_usage
{
  Maybe<u64> user_nanos{};
  Maybe<u64> system_nanos{};
  Maybe<u64> peak_rss_byte_count{};
  Maybe<u64> voluntary_context_switch_count{};
  Maybe<u64> involuntary_context_switch_count{};
  Maybe<u64> minor_fault_count{};
  Maybe<u64> major_fault_count{};
  Maybe<u64> page_fault_count{};
  Maybe<u64> block_input_count{};
  Maybe<u64> block_output_count{};
  Maybe<u64> read_call_count{};
  Maybe<u64> write_call_count{};
  Maybe<u64> read_byte_count{};
  Maybe<u64> written_byte_count{};
  Maybe<u64> scheduler_wait_nanos{};
  Maybe<u64> time_slice_count{};
  Maybe<u64> cpu_cycle_count{};
  Maybe<u64> instruction_count{};
  Maybe<u64> wakeup_count{};
  Maybe<u64> energy_nanojoules{};
  Maybe<u64> page_in_count{};
  Maybe<u64> peak_commit_byte_count{};
  Maybe<u64> storage_read_byte_count{};
  Maybe<u64> storage_written_byte_count{};
  Maybe<u64> other_io_call_count{};
  Maybe<u64> cancelled_write_byte_count{};
  Maybe<u64> logical_write_byte_count{};
  Maybe<u64> cpu_migration_count{};
  Maybe<u64> max_scheduler_wait_nanos{};
  Maybe<u64> sleep_nanos{};
  Maybe<u64> block_nanos{};
  Maybe<u64> io_wait_nanos{};
  Maybe<u64> peak_footprint_byte_count{};
  Maybe<u64> process_count{};
  Maybe<u64> branch_count{};
  Maybe<u64> frontend_stall_cycle_count{};
  Maybe<u64> backend_stall_cycle_count{};
  Maybe<u64> l1d_read_miss_count{};
  Maybe<u64> llc_read_miss_count{};
  Maybe<u64> dtlb_read_miss_count{};
  Maybe<u64> itlb_read_miss_count{};
  Maybe<u64> syscall_count{};
};

fn
read_own_resource_usage() wontthrow -> process_resource_usage;

struct process_launch_counts
{
  u64 fork_count{0};
  u64 exec_count{0};
};

fn
get_process_launch_counts() wontthrow -> process_launch_counts;

struct measured_result
{
  u64                    wall_nanos{0};
  u64                    peak_rss_byte_count{0};
  i64                    exit_status{0};
  bool                   has_perf{false};
  bool                   is_perf_system_wide{false};
  bool                   is_perf_process_only{false};
  perf_counts            perf{};
  process_resource_usage resources{};
};

struct traced_counts
{
  u64 syscall_count{0};
  u64 thread_count{0};
  u64 process_count{0};
  u64 exec_count{0};
  u64 peak_task_count{0};
  u64 average_active_task_milli_count{0};
};

fn
run_traced(const ArrayList<String> &argv, measured_output output) throws
    -> Maybe<traced_counts>;

fn
run_measured(const ArrayList<String> &argv,
             const Maybe<descriptor> &inherited_handle = {},
             measured_output          output = measured_output::Inherit,
             bool                     should_collect_resources     = false,
             bool                     should_count_extended_events = false) throws
    -> Maybe<measured_result>;
fn
get_priority(i64 id, priority_target target) wontthrow -> Maybe<i32>;
fn
set_priority(i64 id, i32 priority, priority_target target) wontthrow -> bool;
fn
run_nice(const ArrayList<String> &argv, i32 increment) throws
    -> Maybe<i32>;

struct nohup_options
{
  descriptor input{KOSH_INVALID_FD};
  descriptor output{KOSH_INVALID_FD};
  descriptor error{KOSH_INVALID_FD};
  StringView home{};
};

fn
run_nohup(const ArrayList<String> &argv,
          const nohup_options     &options) throws -> Maybe<i32>;

struct system_log_options
{
  StringView tag{};
  StringView priority{};
  StringView message{};
  bool       should_include_pid{false};
  bool       should_copy_to_stderr{false};
};

fn
write_system_log(const system_log_options &options) wontthrow -> bool;

struct system_log_record
{
  i64        generated_time{0};
  StringView level;
  String     source{heap_allocator()};
  String     message{heap_allocator()};
};

fn
read_recent_system_log_records(StringView log_name,
                               usize      max_record_count,
                               Allocator  allocator) throws
    -> Maybe<ArrayList<system_log_record>>;

struct program_execution_options
{
  StringView             source{};
  i64                    process_group_id{0};
  script_fallback_policy fallback{script_fallback_policy::Reject};
  terminal_handoff       handoff{terminal_handoff::Keep};
  process_group_mode     process_group{process_group_mode::Inherit};
};

fn
execute_program(ExecContext                     &ec,
                const program_execution_options &options = {}) throws
    -> process;

fn
shell_has_controlling_terminal() wontthrow -> bool;

/* picks standard input, standard error, or the controlling terminal device,
   in that order, for job control and returns whether one belongs to the
   session of the shell. */
fn
open_job_control_terminal() wontthrow -> bool;

fn
canonical_path(const Path &path) wontthrow -> Maybe<Path>;
fn
path_from_file_id(StringView filesystem_path, u64 file_id) wontthrow
    -> Maybe<Path>;

fn
directory_is_trusted_for_exec(const Path &directory) wontthrow -> bool;

fn
capture_program_output(const ArrayList<String> &argv, u64 timeout_nanos)
    wontthrow
    -> Maybe<String>;

class ProgramCapture
{
public:
  enum class State : u8
  {
    Running,
    Finished,
    Failed,
  };

  static fn
  start(const ArrayList<String> &argv, u64 timeout_nanos) wontthrow
      -> Maybe<ProgramCapture>;

  ProgramCapture(ProgramCapture &&other) noexcept;
  fn
  operator=(ProgramCapture &&other) noexcept -> ProgramCapture &;
  ProgramCapture(const ProgramCapture &)                = delete;
  fn
  operator=(const ProgramCapture &) -> ProgramCapture & = delete;
  ~ProgramCapture();

  fn
  step() wontthrow -> State;
  fn
  wait(u64 wait_nanos) const wontthrow -> void;
  fn
  take_output() wontthrow -> String;

  pure fn
  get_exit_status() const wontthrow -> Maybe<i32>
  {
    return m_exit_status;
  }

private:
  ProgramCapture() = default;

  fn
  abandon() wontthrow -> void;

  process    m_child{KOSH_INVALID_PROCESS};
  descriptor m_output{KOSH_INVALID_FD};
  u64        m_deadline_nanos{0};
  String     m_captured{heap_allocator()};
  Maybe<i32> m_exit_status{};
};

fn
program_exits_successfully(const ArrayList<String> &argv,
                           u64                      timeout_nanos) wontthrow -> bool;

fn
give_controlling_terminal_to(process p) wontthrow -> void;
fn
give_controlling_terminal_to_process_group(i64 process_group_id) wontthrow
    -> void;
fn
reclaim_controlling_terminal() wontthrow -> void;

struct process_substitution_launch
{
  String            path{heap_allocator()};
  Maybe<descriptor> retained_fd{};
  Maybe<descriptor> child_close_fd{};
  process           child{KOSH_INVALID_PROCESS};
  opaque           *cleanup{nullptr};
  bool              should_evaluate_child{false};
};

enum class process_substitution_direction : u8
{
  CommandReads,
  CommandWrites,
};

struct SubshellBootstrap
{
  SubshellBootstrap() = default;
  SubshellBootstrap(SubshellBootstrap &&other) noexcept;
  ~SubshellBootstrap();

  fn
  operator=(SubshellBootstrap &&other) noexcept -> SubshellBootstrap &;
  SubshellBootstrap(const SubshellBootstrap &)                = delete;
  fn
  operator=(const SubshellBootstrap &) -> SubshellBootstrap & = delete;

  fn
  release_process_ownership() wontthrow -> void;

  String               payload{heap_allocator()};
  String               source_origin{heap_allocator()};
  ArrayList<process>   processes{heap_allocator()};
  u32                  source_length{0};
  root_evaluation_mode evaluation_mode{root_evaluation_mode::Normal};
  bool                 is_process_owner{false};
  bool                 should_use_command_string_status{false};

private:
  fn
  close_owned_processes() wontthrow -> void;
};

class ScopedEnvironment
{
public:
  ScopedEnvironment()                                         = default;
  ScopedEnvironment(const ScopedEnvironment &)                = delete;
  fn
  operator=(const ScopedEnvironment &) -> ScopedEnvironment & = delete;
  ~ScopedEnvironment();

  fn
  set(StringView key, StringView value) throws -> void;

private:
  struct saved_variable
  {
    String        key;
    Maybe<String> previous;
  };

  ArrayList<saved_variable> m_saved{heap_allocator()};
};

struct InheritedSubshellState
{
  i32   previous_exit_status{0};
  i64   shell_process_id{0};
  i64   shell_parent_process_id{0};
  usize subshell_depth{0};

  fn
  apply_to(ScopedEnvironment &environment) const throws -> void;

  static fn
  take_from_environment() throws -> Maybe<InheritedSubshellState>;
  static fn
  clear_environment() throws -> void;
};

struct child_evaluator_state
{
  const SubshellBootstrap *bootstrap{nullptr};
  StringView               shell_name{};
  InheritedSubshellState   inherited{};
  mimic_mood               mood{static_cast<mimic_mood>(0)};
};

struct process_substitution_options
{
  StringView                     source{};
  bool                           should_trace_sources{true};
  child_evaluator_state          evaluator{};
  process_substitution_direction direction{
      process_substitution_direction::CommandReads};
};

fn
launch_process_substitution(
    const process_substitution_options &options) throws
    -> process_substitution_launch;
fn
finish_process_substitution(opaque *cleanup) wontthrow -> void;
fn
release_finished_process_substitution(opaque *cleanup) wontthrow -> bool;

struct fork_compound_stage_options
{
  Maybe<descriptor>  in_fd{None};
  Maybe<descriptor>  out_fd{None};
  Maybe<descriptor>  err_fd{None};
  SourceLocation     location{};
  StringView         diagnostic_source{};
  i64                process_group_id{0};
  process_group_mode process_group{process_group_mode::Inherit};
  bool               should_defer_interrupt{true};
};

fn
try_fork_compound_stage(const fork_compound_stage_options &options)
    throws -> Maybe<process>;

fn
try_fork_job_process() throws -> Maybe<process>;
fn
can_fork_evaluator() wontthrow -> bool;

struct compound_stage_launch
{
  process child{KOSH_INVALID_PROCESS};
  bool    should_evaluate_child{false};
};

struct compound_stage_options
{
  StringView            source{};
  Maybe<descriptor>     in_fd{None};
  Maybe<descriptor>     out_fd{None};
  Maybe<descriptor>     err_fd{None};
  SourceLocation        location{};
  StringView            diagnostic_source{};
  i64                   process_group_id{0};
  child_evaluator_state evaluator{};
  process_group_mode    process_group{process_group_mode::Inherit};
};

fn
launch_compound_stage(const compound_stage_options &options) throws
    -> compound_stage_launch;

fn
register_platform_flags(FlagList &flags) throws -> void;
fn
initialize_platform_runtime() wontthrow -> void;
fn
take_subshell_bootstrap() wontthrow -> SubshellBootstrap;

wontreturn fn
exit_process_immediately(i32 status) wontthrow -> void;

fn
replace_process(ExecContext &&ec) throws -> void;

fn
redirect_self(const ExecContext &ec) throws -> void;

} /* namespace os */

} /* namespace koshka */

#include "PlatformBatch.hpp"

#endif
