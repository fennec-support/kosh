/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This routed POSIX source fragment keeps target-specific headers and
 * conditionals out of the common POSIX backend. It implements performance
 * counters, resource statistics, CPU affinity, executable path discovery,
 * process enumeration, kernel socket tables, file-user scans, and user and
 * group lookups, with fallbacks for missing facilities. It also implements the
 * FileWatcher through inotify and kqueue.
 */

#include "../base/Trace.hpp"
#include "../util/Utils.hpp"

#if K_PLATFORM_IS K_APPLE
#include <grp.h>
#include <pwd.h>
#define st_mtim st_mtimespec
#define st_atim st_atimespec
#define st_ctim st_ctimespec
#endif

#if K_PLATFORM_IS K_LINUX
#include <sys/inotify.h>
#include <sys/sysmacros.h>
#elif K_PLATFORM_IS(K_APPLE | K_FREEBSD)
#include <sys/event.h>
#endif

#if K_PLATFORM_IS K_LINUX
#include <utmp.h>
#else
#include <utmpx.h>
#endif

#if defined __GLIBC__
#if __GLIBC_PREREQ(2, 33)
#define KOSH_HAS_MALLINFO2 1
#pragma weak mallinfo2
#endif
#endif

namespace koshka {
namespace os {
namespace {

/* puts fd at target without close-on-exec. dup2() clears the flag on a
   distinct target, and a descriptor that already is target has the flag
   cleared in place. returns target, or -1 with errno set. */
fn
install_descriptor(int fd, int target) wontthrow -> int
{
  note_descriptor_rebound();

  if (fd != target) return ::dup2(fd, target);

  let const flags = ::fcntl(fd, F_GETFD);

  if (flags == -1) return -1;
  if ((flags & FD_CLOEXEC) == 0) return target;

  return ::fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC) == -1 ? -1 : target;
}

/* creates a pipe whose ends are close-on-exec. returns 0, or -1 with errno
   set. */
fn
create_private_pipe(int descriptors[2]) wontthrow -> int
{
#if K_PLATFORM_IS(K_LINUX | K_FREEBSD | K_NETBSD | K_OPENBSD | K_DRAGONFLY)

  return ::pipe2(descriptors, O_CLOEXEC);
#else
  if (::pipe(descriptors) != 0) return -1;

  for (usize end = 0; end < 2; end++) {
    if (::fcntl(descriptors[end], F_SETFD, FD_CLOEXEC) != 0) {
      let const saved_errno = errno;

      ::close(descriptors[0]);
      ::close(descriptors[1]);
      errno = saved_errno;

      return -1;
    }
  }

  return 0;
#endif
}

fn
open_current_directory_reference() wontthrow -> descriptor
{
#if K_PLATFORM_IS K_LINUX

  return ::open(".", O_PATH | O_DIRECTORY | O_CLOEXEC);
#else

  return ::open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#endif
}

#if K_PLATFORM_IS K_LINUX

class PlatformPerfSession
{
public:
  static constexpr usize PERF_EVENT_COUNT     = 5;
  static constexpr usize EXTENDED_EVENT_COUNT = 8;

  struct perf_event_spec
  {
    u32 type;
    u64 config;
  };

  int event_fds[PERF_EVENT_COUNT]{-1, -1, -1, -1, -1};
  int extended_fds[EXTENDED_EVENT_COUNT]{-1, -1, -1, -1, -1, -1, -1, -1};

  ~PlatformPerfSession()
  {
    for (let const event_fd : event_fds) {
      if (event_fd != -1) close(event_fd);
    }

    for (let const event_fd : extended_fds) {
      if (event_fd != -1) close(event_fd);
    }
  }

  static fn
  open_event(pid_t child_pid, perf_event_spec spec) wontthrow -> int
  {
    struct perf_event_attr attributes{};
    attributes.size           = sizeof(attributes);
    attributes.type           = spec.type;
    attributes.config         = spec.config;
    attributes.disabled       = 1;
    attributes.exclude_kernel = spec.type != PERF_TYPE_TRACEPOINT;
    attributes.exclude_hv     = 1;
    attributes.inherit        = 1;
    attributes.inherit_stat   = 1;
    attributes.enable_on_exec = 1;
    attributes.read_format =
        PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;

    return static_cast<int>(syscall(SYS_perf_event_open, &attributes, child_pid,
                                    -1, -1, PERF_FLAG_FD_CLOEXEC));
  }

  static fn
  read_scaled_event(int event_fd) wontthrow -> Maybe<u64>
  {
    struct perf_reading
    {
      u64 value;
      u64 enabled_nanos;
      u64 running_nanos;
    };

    if (event_fd == -1) return None;

    perf_reading reading{};
    ssize_t      read_count;

    do {
      read_count = read(event_fd, &reading, sizeof(reading));
    } while (read_count == -1 && errno == EINTR);

    if (read_count != static_cast<ssize_t>(sizeof(reading)) ||
        reading.running_nanos == 0 ||
        reading.running_nanos > reading.enabled_nanos)
    {
      return None;
    }

    /* at this point: reading holds one complete read of event_fd, and
       0 < running_nanos <= enabled_nanos. */
    if (reading.running_nanos == reading.enabled_nanos) return reading.value;

    /* the product of value and enabled_nanos can exceed u64, so the
       multiplication runs in u128. */
    let const scaled_value = static_cast<u128>(reading.value) *
                             reading.enabled_nanos / reading.running_nanos;

    if (scaled_value > UINT64_MAX) return None;

    return static_cast<u64>(scaled_value);
  }

  static fn
  read_syscall_tracepoint_id() wontthrow -> Maybe<u64>
  {
    static constexpr const char *PATHS[] = {
        "/sys/kernel/tracing/events/raw_syscalls/sys_enter/id",
        "/sys/kernel/debug/tracing/events/raw_syscalls/sys_enter/id",
    };

    for (let const path : PATHS) {
      let const descriptor = ::open(path, O_RDONLY | O_CLOEXEC);

      if (descriptor < 0) continue;

      char      buffer[32];
      let const length = ::read(descriptor, buffer, sizeof(buffer));

      ::close(descriptor);
      if (length <= 0) continue;

      /* at this point: length is positive, buffer holds length bytes of the
         file at path, and descriptor is closed. */
      usize digit_count = 0;

      while (digit_count < static_cast<usize>(length) &&
             buffer[digit_count] >= '0' && buffer[digit_count] <= '9')
        digit_count++;

      let const parsed = StringView{buffer, digit_count}.to<u64>();

      if (digit_count > 0 && !parsed.is_error()) {
        return parsed.value();
      }
    }

    return None;
  }

  fn
  prepare(pid_t child_pid, bool should_count_extended) wontthrow -> bool
  {
    constexpr perf_event_spec EVENT_SPECS[PERF_EVENT_COUNT] = {
        {PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES      },
        {PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS    },
        {PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_REFERENCES},
        {PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_MISSES    },
        {PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES   },
    };

    if (should_count_extended) {
      constexpr u64 READ_MISS =
          (static_cast<u64>(PERF_COUNT_HW_CACHE_OP_READ) << 8) |
          (static_cast<u64>(PERF_COUNT_HW_CACHE_RESULT_MISS) << 16);
      constexpr perf_event_spec EXTENDED_SPECS[EXTENDED_EVENT_COUNT - 1] = {
          {PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_INSTRUCTIONS    },
          {PERF_TYPE_HARDWARE, PERF_COUNT_HW_STALLED_CYCLES_FRONTEND},
          {PERF_TYPE_HARDWARE, PERF_COUNT_HW_STALLED_CYCLES_BACKEND },
          {PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_L1D | READ_MISS  },
          {PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_LL | READ_MISS   },
          {PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_DTLB | READ_MISS },
          {PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_ITLB | READ_MISS },
      };

      for (usize event_index = 0; event_index < countof(EXTENDED_SPECS);
           event_index++)
      {
        extended_fds[event_index] =
            open_event(child_pid, EXTENDED_SPECS[event_index]);
      }

      if (let const tracepoint_id = read_syscall_tracepoint_id()) {
        extended_fds[EXTENDED_EVENT_COUNT - 1] = open_event(
            child_pid, perf_event_spec{PERF_TYPE_TRACEPOINT, *tracepoint_id});
      }

      return false;
    }

    for (usize event_index = 0; event_index < PERF_EVENT_COUNT; event_index++) {
      event_fds[event_index] = open_event(child_pid, EVENT_SPECS[event_index]);
      if (event_fds[event_index] == -1) return false;
    }

    return true;
  }

  fn
  start() wontthrow -> bool
  {
    return true;
  }

  pure fn
  is_system_wide() const wontthrow -> bool
  {
    return false;
  }

  fn
  cancel() wontthrow -> void
  {}

  fn
  finish(perf_counts &counts) wontthrow -> bool
  {
    Maybe<u64> perf_counts::*destinations[PERF_EVENT_COUNT] = {
        &perf_counts::cpu_cycles, &perf_counts::instructions,
        &perf_counts::cache_references, &perf_counts::cache_misses,
        &perf_counts::branch_misses};

    for (usize event_index = 0; event_index < PERF_EVENT_COUNT; event_index++) {
      let const value = read_scaled_event(event_fds[event_index]);

      if (!value.has_value()) {
        counts = {};

        return false;
      }

      counts.*destinations[event_index] = *value;
    }

    return true;
  }

  fn
  finish_extended(process_resource_usage &resources) wontthrow -> void
  {
    Maybe<u64> process_resource_usage::*destinations[EXTENDED_EVENT_COUNT] = {
        &process_resource_usage::branch_count,
        &process_resource_usage::frontend_stall_cycle_count,
        &process_resource_usage::backend_stall_cycle_count,
        &process_resource_usage::l1d_read_miss_count,
        &process_resource_usage::llc_read_miss_count,
        &process_resource_usage::dtlb_read_miss_count,
        &process_resource_usage::itlb_read_miss_count,
        &process_resource_usage::syscall_count,
    };

    for (usize event_index = 0; event_index < EXTENDED_EVENT_COUNT;
         event_index++)
    {
      if (let const value = read_scaled_event(extended_fds[event_index]))
        resources.*destinations[event_index] = *value;
    }
  }
};

#elif (K_PLATFORM_IS K_APPLE) && (K_ARCH_IS K_ARM64)

struct kpep_db;
struct kpep_event;
struct kpep_config;

template <typename Function>
fn
load_platform_symbol(void *library, const char *name) wontthrow -> Function
{
  return reinterpret_cast<Function>(dlsym(library, name));
}

class PlatformPerfSession
{
public:
  static constexpr usize EVENT_COUNT       = 5;
  static constexpr usize MAX_COUNTER_COUNT = 32;

  using force_get_fn         = int (*)(int *);
  using force_set_fn         = int (*)(int);
  using get_counting_fn      = u32 (*)();
  using set_counting_fn      = int (*)(u32);
  using get_config_fn        = int (*)(u32, u64 *);
  using set_config_fn        = int (*)(u32, u64 *);
  using get_config_count_fn  = u32 (*)(u32);
  using get_counter_count_fn = u32 (*)(u32);
  using get_cpu_counters_fn  = int (*)(bool, u32, int *, u64 *);
  using db_create_fn         = int (*)(const char *, kpep_db **);
  using db_free_fn           = void (*)(kpep_db *);
  using db_event_fn          = int (*)(kpep_db *, const char *, kpep_event **);
  using config_create_fn     = int (*)(kpep_db *, kpep_config **);
  using config_free_fn       = void (*)(kpep_config *);
  using config_add_event_fn = int (*)(kpep_config *, kpep_event **, u32, u32 *);
  using config_force_counters_fn = int (*)(kpep_config *);
  using config_classes_fn        = int (*)(kpep_config *, u32 *);
  using config_count_fn          = int (*)(kpep_config *, usize *);
  using config_values_fn         = int (*)(kpep_config *, u64 *, usize);
  using config_map_fn            = int (*)(kpep_config *, usize *, usize);

  void                    *kperf_library{nullptr};
  void                    *kperfdata_library{nullptr};
  force_get_fn             force_get{nullptr};
  force_set_fn             force_set{nullptr};
  get_counting_fn          get_counting{nullptr};
  set_counting_fn          set_counting{nullptr};
  get_config_fn            get_config{nullptr};
  set_config_fn            set_config{nullptr};
  get_config_count_fn      get_config_count{nullptr};
  get_counter_count_fn     get_counter_count{nullptr};
  get_cpu_counters_fn      get_cpu_counters{nullptr};
  db_create_fn             db_create{nullptr};
  db_free_fn               db_free{nullptr};
  db_event_fn              db_event{nullptr};
  config_create_fn         config_create{nullptr};
  config_free_fn           config_free{nullptr};
  config_add_event_fn      config_add_event{nullptr};
  config_force_counters_fn config_force_counters{nullptr};
  config_classes_fn        config_classes{nullptr};
  config_count_fn          config_count{nullptr};
  config_values_fn         config_values{nullptr};
  config_map_fn            config_map{nullptr};
  u32                      counter_classes{0};
  u32                      counter_count{0};
  u32                      previous_counting_classes{0};
  u32                      previous_config_count{0};
  usize                    logical_cpu_count{0};
  usize                    counter_map[EVENT_COUNT]{};
  u64                      previous_config[MAX_COUNTER_COUNT]{};
  usize                    start_counter_count{0};
  u64                     *start_counters{nullptr};
  u64                     *end_counters{nullptr};
  bool                     has_acquired_force{false};
  bool                     has_changed_config{false};
  bool                     has_changed_counting{false};

  ~PlatformPerfSession()
  {
    restore();
    uncached_heap_allocator().free_array(start_counters, start_counter_count);
    uncached_heap_allocator().free_array(end_counters, start_counter_count);
    if (kperfdata_library != nullptr) dlclose(kperfdata_library);
    if (kperf_library != nullptr) dlclose(kperf_library);
  }

  fn
  load_libraries() wontthrow -> bool
  {
    kperf_library = dlopen(
        "/System/Library/PrivateFrameworks/kperf.framework/kperf", RTLD_LAZY);
    kperfdata_library = dlopen(
        "/System/Library/PrivateFrameworks/kperfdata.framework/kperfdata",
        RTLD_LAZY);
    if (kperf_library == nullptr || kperfdata_library == nullptr) {
      return false;
    }

    force_get    = load_platform_symbol<force_get_fn>(kperf_library,
                                                      "kpc_force_all_ctrs_get");
    force_set    = load_platform_symbol<force_set_fn>(kperf_library,
                                                      "kpc_force_all_ctrs_set");
    get_counting = load_platform_symbol<get_counting_fn>(kperf_library,
                                                         "kpc_get_counting");
    set_counting = load_platform_symbol<set_counting_fn>(kperf_library,
                                                         "kpc_set_counting");
    get_config =
        load_platform_symbol<get_config_fn>(kperf_library, "kpc_get_config");
    set_config =
        load_platform_symbol<set_config_fn>(kperf_library, "kpc_set_config");
    get_config_count = load_platform_symbol<get_config_count_fn>(
        kperf_library, "kpc_get_config_count");
    get_counter_count = load_platform_symbol<get_counter_count_fn>(
        kperf_library, "kpc_get_counter_count");
    get_cpu_counters = load_platform_symbol<get_cpu_counters_fn>(
        kperf_library, "kpc_get_cpu_counters");
    db_create =
        load_platform_symbol<db_create_fn>(kperfdata_library, "kpep_db_create");
    db_free =
        load_platform_symbol<db_free_fn>(kperfdata_library, "kpep_db_free");
    db_event =
        load_platform_symbol<db_event_fn>(kperfdata_library, "kpep_db_event");
    config_create = load_platform_symbol<config_create_fn>(
        kperfdata_library, "kpep_config_create");
    config_free      = load_platform_symbol<config_free_fn>(kperfdata_library,
                                                            "kpep_config_free");
    config_add_event = load_platform_symbol<config_add_event_fn>(
        kperfdata_library, "kpep_config_add_event");
    config_force_counters = load_platform_symbol<config_force_counters_fn>(
        kperfdata_library, "kpep_config_force_counters");
    config_classes = load_platform_symbol<config_classes_fn>(
        kperfdata_library, "kpep_config_kpc_classes");
    config_count = load_platform_symbol<config_count_fn>(
        kperfdata_library, "kpep_config_kpc_count");
    config_values = load_platform_symbol<config_values_fn>(kperfdata_library,
                                                           "kpep_config_kpc");
    config_map    = load_platform_symbol<config_map_fn>(kperfdata_library,
                                                        "kpep_config_kpc_map");

    return force_get != nullptr && force_set != nullptr &&
           get_counting != nullptr && set_counting != nullptr &&
           get_config != nullptr && set_config != nullptr &&
           get_config_count != nullptr && get_counter_count != nullptr &&
           get_cpu_counters != nullptr && db_create != nullptr &&
           db_free != nullptr && db_event != nullptr &&
           config_create != nullptr && config_free != nullptr &&
           config_add_event != nullptr && config_force_counters != nullptr &&
           config_classes != nullptr && config_count != nullptr &&
           config_values != nullptr && config_map != nullptr;
  }

  fn
  create_configuration(u64 (&configuration)[MAX_COUNTER_COUNT])
      wontthrow -> bool
  {
    constexpr const char *EVENT_NAMES[EVENT_COUNT][3] = {
        {"FIXED_CYCLES",           nullptr,             nullptr},
        {"FIXED_INSTRUCTIONS",     nullptr,             nullptr},
        {"ARM_L1D_CACHE",          "INST_LDST",         nullptr},
        {"ARM_L1D_CACHE_REFILL",   "L1D_CACHE_MISS_LD", nullptr},
        {"BRANCH_MISPRED_NONSPEC", "ARM_BR_MIS_PRED",   nullptr},
    };

    kpep_db     *database = nullptr;
    kpep_config *config   = nullptr;

    if (db_create(nullptr, &database) != 0 || database == nullptr) {
      return false;
    }

    let const do_cleanup = [&]() wontthrow {
      if (config != nullptr) config_free(config);
      db_free(database);
    };

    if (config_create(database, &config) != 0 || config == nullptr ||
        config_force_counters(config) != 0)
    {
      do_cleanup();

      return false;
    }

    /* at this point: database and config are non-null, config_force_counters()
       succeeded, and every later return calls do_cleanup(). */
    for (usize event_index = 0; event_index < EVENT_COUNT; event_index++) {
      kpep_event *event = nullptr;

      for (usize name_index = 0; name_index < 3; name_index++) {
        let const name = EVENT_NAMES[event_index][name_index];

        if (name == nullptr) break;
        if (db_event(database, name, &event) == 0) break;
      }

      if (event == nullptr || config_add_event(config, &event, 1, nullptr) != 0)
      {
        do_cleanup();

        return false;
      }
    }

    usize configuration_count = 0;
    usize complete_counter_map[MAX_COUNTER_COUNT]{};
    bool  did_succeed =
        config_classes(config, &counter_classes) == 0 &&
        config_count(config, &configuration_count) == 0 &&
        configuration_count <= MAX_COUNTER_COUNT &&
        config_values(config, configuration, sizeof(configuration)) == 0 &&
        config_map(config, complete_counter_map,
                   sizeof(complete_counter_map)) == 0;

    if (did_succeed) {
      for (usize event_index = 0; event_index < EVENT_COUNT; event_index++)
        counter_map[event_index] = complete_counter_map[event_index];
    }

    do_cleanup();

    return did_succeed;
  }

  fn
  prepare(pid_t, bool) wontthrow -> bool
  {
    if (!load_libraries()) return false;

    u64 configuration[MAX_COUNTER_COUNT]{};

    if (!create_configuration(configuration)) return false;

    int previous_force = 0;

    if (force_get(&previous_force) != 0 || previous_force != 0) {
      return false;
    }

    previous_counting_classes = get_counting();
    if (previous_counting_classes != 0) return false;

    if (force_set(1) != 0) return false;
    has_acquired_force = true;

    previous_config_count = get_config_count(counter_classes);
    if (previous_config_count > MAX_COUNTER_COUNT ||
        get_config(counter_classes, previous_config) != 0 ||
        set_config(counter_classes, configuration) != 0)
    {
      return false;
    }

    has_changed_config = true;
    if (set_counting(counter_classes) != 0) return false;
    has_changed_counting = true;

    counter_count = get_counter_count(counter_classes);

    int   cpu_count            = 0;
    usize cpu_count_byte_count = sizeof(cpu_count);

    if (counter_count == 0 ||
        sysctlbyname("hw.ncpu", &cpu_count, &cpu_count_byte_count, nullptr,
                     0) != 0 ||
        cpu_count <= 0 ||
        static_cast<usize>(cpu_count) > SIZE_MAX / counter_count)
    {
      return false;
    }

    logical_cpu_count   = static_cast<usize>(cpu_count);
    start_counter_count = logical_cpu_count * counter_count;
    if (start_counter_count > SIZE_MAX / sizeof(u64)) return false;

    start_counters = static_cast<u64 *>(uncached_heap_allocator().raw_alloc(
        start_counter_count * sizeof(u64), alignof(u64)));
    end_counters   = static_cast<u64 *>(uncached_heap_allocator().raw_alloc(
        start_counter_count * sizeof(u64), alignof(u64)));
    if (start_counters == nullptr || end_counters == nullptr) {
      return false;
    }

    memset(start_counters, 0, start_counter_count * sizeof(u64));
    memset(end_counters, 0, start_counter_count * sizeof(u64));

    for (usize event_index = 0; event_index < EVENT_COUNT; event_index++) {
      if (counter_map[event_index] >= counter_count) return false;
    }

    /* at this point: the force counters are acquired, counting is set on
       counter_classes, and start_counters and end_counters each hold
       start_counter_count zeroed values owned by this session. every
       counter_map entry is below counter_count. */
    return true;
  }

  fn
  start() const wontthrow -> bool
  {
    return get_cpu_counters(true, counter_classes, nullptr, start_counters) ==
           0;
  }

  fn
  cancel() wontthrow -> void
  {
    restore();
  }

  pure fn
  is_system_wide() const wontthrow -> bool
  {
    return true;
  }

  fn
  finish(perf_counts &counts) wontthrow -> bool
  {
    defer { restore(); };

    if (get_cpu_counters(true, counter_classes, nullptr, end_counters) != 0) {
      counts = {};

      return false;
    }

    Maybe<u64> perf_counts::*destinations[EVENT_COUNT] = {
        &perf_counts::cpu_cycles, &perf_counts::instructions,
        &perf_counts::cache_references, &perf_counts::cache_misses,
        &perf_counts::branch_misses};

    for (usize event_index = 0; event_index < EVENT_COUNT; event_index++) {
      u128 total = 0;

      for (usize cpu_index = 0; cpu_index < logical_cpu_count; cpu_index++) {
        let const counter_index =
            cpu_index * counter_count + counter_map[event_index];

        if (end_counters[counter_index] < start_counters[counter_index]) {
          counts = {};

          return false;
        }

        total += end_counters[counter_index] - start_counters[counter_index];
      }

      if (total > UINT64_MAX) {
        counts = {};

        return false;
      }

      /* at this point: total is the sum of end minus start over every cpu
         for this event, total fits in u64, and no end counter for this event
         is below its start counter. */
      counts.*destinations[event_index] = static_cast<u64>(total);
    }

    return true;
  }

  fn
  finish_extended(process_resource_usage &) wontthrow -> void
  {}

  fn
  restore() wontthrow -> void
  {
    if (!has_acquired_force) return;

    if (has_changed_counting) set_counting(0);
    if (has_changed_config) set_config(counter_classes, previous_config);
    if (has_changed_counting) set_counting(previous_counting_classes);
    force_set(0);
    has_acquired_force   = false;
    has_changed_config   = false;
    has_changed_counting = false;
  }
};

#else

class PlatformPerfSession
{
public:
  fn
  prepare(pid_t, bool) wontthrow -> bool
  {
    return false;
  }

  fn
  start() wontthrow -> bool
  {
    return false;
  }

  pure fn
  is_system_wide() const wontthrow -> bool
  {
    return false;
  }

  fn
  cancel() wontthrow -> void
  {}

  fn
  finish(perf_counts &) wontthrow -> bool
  {
    return false;
  }

  fn
  finish_extended(process_resource_usage &) wontthrow -> void
  {}
};

#endif

fn
platform_peak_rss_bytes(long peak_rss) wontthrow -> u64
{
#if K_PLATFORM_IS K_LINUX

  /* linux reports ru_maxrss in kibibytes, so the value scales by 1024. */
  return static_cast<u64>(peak_rss) * 1024ULL;
#else

  return static_cast<u64>(peak_rss);
#endif
}

} /* namespace */

static fn
passwd_field(StringView line, usize index) wontthrow -> StringView
{
  usize field_start_position = 0;
  usize field_index          = 0;

  for (usize i = 0; i <= line.length; i++) {
    if (i != line.length && line[i] != ':') {
      continue;
    }
    if (field_index == index)
      return line.substring_of_length(field_start_position,
                                      i - field_start_position);
    field_index++;
    field_start_position = i + 1;
  }

  return StringView{};
}

#if K_PLATFORM_IS K_APPLE
fn
uid_to_username(u32 uid) throws -> Maybe<String>
{
  struct passwd  entry{};
  struct passwd *result = nullptr;
  char           buffer[16384];

  LOG(Debug, "looking up the user name of user id %u", uid);
  if (getpwuid_r(static_cast<uid_t>(uid), &entry, buffer, sizeof(buffer),
                 &result) != 0 ||
      result == nullptr || result->pw_name == nullptr)
  {
    return None;
  }

  return String{heap_allocator(), result->pw_name};
}

fn
gid_to_groupname(u32 gid) throws -> Maybe<String>
{
  struct group  entry{};
  struct group *result = nullptr;
  char          buffer[16384];

  LOG(Debug, "looking up the group name of group id %u", gid);
  if (getgrgid_r(static_cast<gid_t>(gid), &entry, buffer, sizeof(buffer),
                 &result) != 0 ||
      result == nullptr || result->gr_name == nullptr)
  {
    return None;
  }

  return String{heap_allocator(), result->gr_name};
}

fn
username_to_uid(StringView username) throws -> Maybe<u32>
{
  let const      name = String{heap_allocator(), username};
  struct passwd  entry{};
  struct passwd *result = nullptr;
  char           buffer[16384];

  LOG(Debug, "looking up the user id of '%s'", name.c_str());
  if (getpwnam_r(name.c_str(), &entry, buffer, sizeof(buffer), &result) != 0 ||
      result == nullptr)
  {
    return None;
  }

  return static_cast<u32>(result->pw_uid);
}

fn
groupname_to_gid(StringView groupname) throws -> Maybe<u32>
{
  let const     name = String{heap_allocator(), groupname};
  struct group  entry{};
  struct group *result = nullptr;
  char          buffer[16384];

  LOG(Debug, "looking up the group id of '%s'", name.c_str());
  if (getgrnam_r(name.c_str(), &entry, buffer, sizeof(buffer), &result) != 0 ||
      result == nullptr)
  {
    return None;
  }

  return static_cast<u32>(result->gr_gid);
}

fn
get_login_user() throws -> Maybe<String>
{
  char name[256];

  if (getlogin_r(name, sizeof(name)) == 0) {
    return String{heap_allocator(), name};
  }

  LOG(Debug, "reading the login user from the real user id");

  return uid_to_username(static_cast<u32>(getuid()));
}

fn
get_user_primary_group_id(u32 user_id) wontthrow -> Maybe<u32>
{
  struct passwd  entry{};
  struct passwd *result = nullptr;
  char           buffer[16384];

  LOG(Debug, "looking up the primary group of user id %u", user_id);
  if (getpwuid_r(static_cast<uid_t>(user_id), &entry, buffer, sizeof(buffer),
                 &result) != 0 ||
      result == nullptr)
  {
    return None;
  }

  return static_cast<u32>(result->pw_gid);
}

fn
get_user_group_ids(u32 user_id, Allocator allocator) throws
    -> Maybe<ArrayList<u32>>
{
  struct passwd  entry{};
  struct passwd *result = nullptr;
  char           buffer[16384];

  LOG(Debug, "looking up the groups of user id %u", user_id);
  if (getpwuid_r(static_cast<uid_t>(user_id), &entry, buffer, sizeof(buffer),
                 &result) != 0 ||
      result == nullptr)
  {
    return None;
  }

  let native_groups = ArrayList<int>{allocator};
  int group_count   = 64;

  loop {
    native_groups.clear();
    for (int index = 0; index < group_count; index++)
      native_groups.push(0);

    int capacity = group_count;

    if (getgrouplist(result->pw_name, static_cast<int>(result->pw_gid),
                       native_groups.begin(), &capacity) >= 0)
    {
      group_count = capacity;
      break;
    }

    if (capacity <= group_count) return None;

    group_count = capacity;
  }

  let groups = ArrayList<u32>{allocator};

  for (int index = 0; index < group_count; index++)
    groups.push(static_cast<u32>(native_groups[static_cast<usize>(index)]));

  return groups;
}
#else
/* glibc looks up a user through NSS shared libraries, which a static binary
   does not have, so these lookups parse /etc/passwd and /etc/group. */
static fn
lookup_name_by_id(StringView database_path,
                  u32        wanted_id,
                  usize      id_field_index) throws -> Maybe<String>
{
  LOG(Debug, "looking up the name of id %u in %.*s", wanted_id,
      static_cast<int>(database_path.length), database_path.data);

  let const contents = Path{database_path}.read_entire_file();

  if (!contents) return None;

  let const wanted =
      String::from(static_cast<u64>(wanted_id), heap_allocator());

  for (let const &line : utils::split_lines(contents->view())) {
    if (passwd_field(line, id_field_index) != wanted.view()) continue;

    let const name = passwd_field(line, 0);

    if (!name.is_empty()) return String{heap_allocator(), name};
  }

  return None;
}

static fn
lookup_id_by_name(StringView database_path,
                  StringView wanted_name,
                  usize      id_field_index) throws -> Maybe<u32>
{
  LOG(Debug, "looking up the id of '%.*s' in %.*s",
      static_cast<int>(wanted_name.length), wanted_name.data,
      static_cast<int>(database_path.length), database_path.data);

  let const contents = Path{database_path}.read_entire_file();

  if (!contents) return None;

  for (let const &line : utils::split_lines(contents->view())) {
    if (passwd_field(line, 0) != wanted_name) continue;

    let const id = passwd_field(line, id_field_index).to<i64>();

    if (!id.is_error() && id.value() >= 0 && id.value() <= UINT32_MAX) {
      return static_cast<u32>(id.value());
    }
  }

  return None;
}

static fn
read_passwd_user(u32 user_id, String &name, u32 &group_id) throws
    -> bool
{
  LOG(Debug, "reading the passwd entry of user id %u from /etc/passwd",
      user_id);

  let const contents = Path{"/etc/passwd"}.read_entire_file();

  if (!contents) return false;

  let const wanted = String::from(static_cast<u64>(user_id), heap_allocator());

  for (let const &line : utils::split_lines(contents->view())) {
    if (passwd_field(line, 2) != wanted.view()) continue;

    let const parsed_group_id = passwd_field(line, 3).to<i64>();

    if (parsed_group_id.is_error() || parsed_group_id.value() < 0 ||
        parsed_group_id.value() > UINT32_MAX)
    {
      return false;
    }

    name     = String{heap_allocator(), passwd_field(line, 0)};
    group_id = static_cast<u32>(parsed_group_id.value());

    return true;
  }

  return false;
}

fn
uid_to_username(u32 uid) throws -> Maybe<String>
{
  return lookup_name_by_id("/etc/passwd", uid, 2);
}

fn
gid_to_groupname(u32 gid) throws -> Maybe<String>
{
  return lookup_name_by_id("/etc/group", gid, 2);
}

fn
username_to_uid(StringView username) throws -> Maybe<u32>
{
  return lookup_id_by_name("/etc/passwd", username, 2);
}

fn
groupname_to_gid(StringView groupname) throws -> Maybe<u32>
{
  return lookup_id_by_name("/etc/group", groupname, 2);
}

fn
get_login_user() throws -> Maybe<String>
{
  if (let const contents = Path{"/proc/self/loginuid"}.read_entire_file()) {
    let const login_uid = contents->view().trim_blanks().to<i64>();

    if (!login_uid.is_error() && login_uid.value() >= 0 &&
        login_uid.value() < UINT32_MAX)
    {
      LOG(Debug, "reading the login user from audit login uid %lld",
          static_cast<long long>(login_uid.value()));
      if (let name = uid_to_username(static_cast<u32>(login_uid.value())))
        return name;
    }
  }

  LOG(Debug, "reading the login user from the real user id");

  return uid_to_username(static_cast<u32>(getuid()));
}

fn
get_user_primary_group_id(u32 user_id) wontthrow -> Maybe<u32>
{
  try {
    let name     = String{heap_allocator()};
    u32 group_id = 0;

    if (!read_passwd_user(user_id, name, group_id)) return None;

    return group_id;
  } catch (...) {
    LOG(Info, "the passwd entry of user id %u could not be read", user_id);

    return None;
  }
}

fn
get_user_group_ids(u32 user_id, Allocator allocator) throws
    -> Maybe<ArrayList<u32>>
{
  let name             = String{heap_allocator()};
  u32 primary_group_id = 0;

  if (!read_passwd_user(user_id, name, primary_group_id)) return None;

  let groups = ArrayList<u32>{allocator};

  groups.push(primary_group_id);
  LOG(Debug, "collecting the groups that list '%s' from /etc/group",
      name.c_str());

  let const contents = Path{"/etc/group"}.read_entire_file();

  if (!contents) return groups;

  for (let const &line : utils::split_lines(contents->view())) {
    let members   = passwd_field(line, 3);
    let is_member = false;

    while (!members.is_empty()) {
      let const comma = members.find_character(',');
      let const member =
          comma.has_value() ? members.substring_of_length(0, *comma) : members;

      if (member == name.view()) {
        is_member = true;
        break;
      }

      members =
          comma.has_value() ? members.substring(*comma + 1) : StringView{};
    }

    if (!is_member) continue;

    let const group_id = passwd_field(line, 2).to<i64>();

    if (group_id.is_error() || group_id.value() < 0 ||
        group_id.value() > UINT32_MAX)
    {
      continue;
    }

    let const id = static_cast<u32>(group_id.value());

    if (!groups.find(id).has_value()) groups.push(id);
  }

  return groups;
}
#endif

static fn
selected_session_kind(int type, u32 record_mask) wontthrow
    -> Maybe<session_record_kind>
{
  session_record_kind kind;

  switch (type) {
  case USER_PROCESS:  kind = session_record_kind::User; break;
  case BOOT_TIME:     kind = session_record_kind::Boot; break;
  case DEAD_PROCESS:  kind = session_record_kind::Dead; break;
  case LOGIN_PROCESS: kind = session_record_kind::Login; break;
  case INIT_PROCESS:  kind = session_record_kind::Init; break;
#ifdef RUN_LVL
  case RUN_LVL: kind = session_record_kind::RunLevel; break;
#endif
  case NEW_TIME: kind = session_record_kind::TimeChange; break;
  default:       return None;
  }

  if ((record_mask & (1u << static_cast<u8>(kind))) == 0) return None;

  return kind;
}

static fn
read_session_terminal_status(user_session &session, time_t now)
    wontthrow -> void
{
  let line = session.terminal.view();

  if (line.starts_with("/dev/")) line = line.substring(5);
  if (line.is_empty() || line.data[0] == '/') {
    return;
  }

  for (usize offset = 0; offset < line.length;) {
    if (line.next_line(offset, '/') == "..") return;
  }

  constexpr char prefix[] = "/dev/";
  char           path[PATH_MAX];
  if (line.length > sizeof(path) - sizeof(prefix)) return;
  memcpy(path, prefix, sizeof(prefix) - 1);
  memcpy(path + sizeof(prefix) - 1, line.data, line.length);
  path[sizeof(prefix) - 1 + line.length] = '\0';

  struct stat info{};
  if (::stat(path, &info) != 0 || !S_ISCHR(info.st_mode)) {
    return;
  }

  session.message_status = (info.st_mode & S_IWGRP) != 0 ? '+' : '-';
  if (info.st_atime > 0 && now >= info.st_atime) {
    session.idle_seconds = static_cast<i64>(now - info.st_atime);
  }
}

fn
logged_in_users(u32 record_mask, bool include_terminal_status) throws
    -> ArrayList<user_session>
{
  let       result = ArrayList<user_session>{heap_allocator()};
  let const now    = include_terminal_status ? ::time(nullptr) : time_t{-1};

#if K_PLATFORM_IS K_LINUX
#if K_ARCH_IS K_ARM64
  static constexpr usize UTMP_RECORD_BYTE_COUNT = 400;
  static constexpr usize UTMP_TIME_OFFSET       = 344;
  using utmp_seconds                            = i64;
#else
  static constexpr usize UTMP_RECORD_BYTE_COUNT = 384;
  static constexpr usize UTMP_TIME_OFFSET       = 340;
  using utmp_seconds                            = i32;
#endif
  static constexpr usize UTMP_PID_OFFSET      = 4;
  static constexpr usize UTMP_LINE_OFFSET     = 8;
  static constexpr usize UTMP_LINE_BYTE_COUNT = 32;
  static constexpr usize UTMP_USER_OFFSET     = 44;
  static constexpr usize UTMP_USER_BYTE_COUNT = 32;

  let contents = Path{"/run/utmp"}.read_entire_file();

  if (!contents.has_value()) {
    LOG(Info, "reading /run/utmp failed, so no session is listed");

    return result;
  }

  let const records = contents->view();

  for (usize offset = 0; offset + UTMP_RECORD_BYTE_COUNT <= records.length;
       offset += UTMP_RECORD_BYTE_COUNT)
  {
    i16          type          = 0;
    i32          session_pid   = 0;
    utmp_seconds login_seconds = 0;

    memcpy(&type, records.data + offset, sizeof(type));
    let const kind = selected_session_kind(type, record_mask);
    if (!kind.has_value()) continue;

    memcpy(&session_pid, records.data + offset + UTMP_PID_OFFSET,
           sizeof(session_pid));
    memcpy(&login_seconds, records.data + offset + UTMP_TIME_OFFSET,
           sizeof(login_seconds));

    let const *user = records.data + offset + UTMP_USER_OFFSET;
    let const *line = records.data + offset + UTMP_LINE_OFFSET;

    if (*kind == session_record_kind::User) {
      if (user[0] == '\0') continue;
      if (session_pid > 0 && ::kill(session_pid, 0) != 0 && errno == ESRCH) {
        LOG(Debug, "skipping the utmp record of the exited pid %d",
            session_pid);
        continue;
      }
    }

    result.push(user_session{
        String{heap_allocator(),
               StringView{user, strnlen(user, UTMP_USER_BYTE_COUNT)}},
        String{heap_allocator(),
               StringView{line, strnlen(line, UTMP_LINE_BYTE_COUNT)}},
        static_cast<i64>(login_seconds),
        *kind,
        session_pid,
    });
  }

#else
  setutxent();
  defer { endutxent(); };

  const struct utmpx *entry;

  while ((entry = getutxent()) != nullptr) {
    let const kind = selected_session_kind(entry->ut_type, record_mask);
    if (!kind.has_value() ||
        (*kind == session_record_kind::User && entry->ut_user[0] == '\0'))
    {
      continue;
    }
    let const user_length = strnlen(entry->ut_user, sizeof(entry->ut_user));
    let const line_length = strnlen(entry->ut_line, sizeof(entry->ut_line));

    result.push(user_session{
        String{heap_allocator(), StringView{entry->ut_user, user_length}},
        String{heap_allocator(), StringView{entry->ut_line, line_length}},
        static_cast<i64>(entry->ut_tv.tv_sec),
        *kind,
        static_cast<i32>(entry->ut_pid),
    });
  }
#endif

  if (include_terminal_status) {
    for (let &session : result) {
      if (session.kind == session_record_kind::User) {
        read_session_terminal_status(session, now);
      }
    }
  }

  return result;
}

/* memory: one CPU_ALLOC() set per attempt, released with CPU_FREE() before the
           next attempt, so at most one set is live. linux only.
   time:   at most 8 sched_getaffinity() calls. each attempt is O(capacity)
           for CPU_ZERO_S() and CPU_COUNT_S(), and the capacity doubles after
           an EINVAL. */
fn
affinity_processor_count(usize online_count, usize configured_count) wontthrow
    -> usize
{
#if K_PLATFORM_IS K_LINUX
  usize affinity_capacity = configured_count;

  if (affinity_capacity < CPU_SETSIZE) affinity_capacity = CPU_SETSIZE;

  for (usize attempt_count = 0; attempt_count < 8; attempt_count++) {
    let const  affinity_byte_count = CPU_ALLOC_SIZE(affinity_capacity);
    cpu_set_t *affinity            = CPU_ALLOC(affinity_capacity);

    if (affinity == nullptr) break;
    CPU_ZERO_S(affinity_byte_count, affinity);
    let const affinity_result =
        sched_getaffinity(0, affinity_byte_count, affinity);
    let const affinity_error = errno;

    if (affinity_result == 0) {
      let const affinity_count = CPU_COUNT_S(affinity_byte_count, affinity);

      CPU_FREE(affinity);
      if (affinity_count > 0) return static_cast<usize>(affinity_count);
      break;
    }

    CPU_FREE(affinity);
    if (affinity_error != EINVAL) break;
    affinity_capacity *= 2;
  }
#else
  unused(configured_count);
#endif

  return online_count;
}

fn
current_executable_path() wontthrow -> Maybe<String>
{
#if K_PLATFORM_IS K_APPLE
  u32 capacity = 0;

  _NSGetExecutablePath(nullptr, &capacity);
  if (capacity == 0) return koshka::None;

  ArrayList<char> buffer{heap_allocator()};

  buffer.reserve(capacity);
  if (_NSGetExecutablePath(buffer.begin(), &capacity) != 0) return koshka::None;

  /* at this point: buffer holds the NUL-terminated executable path. */

  let const raw_path = StringView{buffer.begin()};

  if (let const canonical = canonical_path(Path{raw_path}); canonical)
    return String{heap_allocator(), canonical->text()};

  return String{heap_allocator(), raw_path};
#else
  let const raw_path = read_symlink("/proc/self/exe", heap_allocator());

  if (!raw_path.has_value()) return None;

  if (let const canonical = canonical_path(Path{raw_path->view()}); canonical)
    return String{canonical->text()};

  return raw_path;
#endif
}

#if K_PLATFORM_IS K_APPLE

static fn
process_state_letter(char state) wontthrow -> char
{
  switch (state) {
  case SIDL:   return 'I';
  case SRUN:   return 'R';
  case SSLEEP: return 'S';
  case SSTOP:  return 'T';
  case SZOMB:  return 'Z';
  default:     return '?';
  }
}

/* memory: the returned list and its strings come from heap_allocator(), and
           the caller owns them. the kinfo_proc records buffer is released when
           the function returns.
   time:   O(P) for P records from one sysctl() listing, retried up to 8 times
           while the buffer is too small. with ResourceStats, each record adds
           proc_pidpath() and proc_pidinfo() calls. */
fn
enumerate_processes(process_detail detail) throws
    -> ArrayList<process_entry>
{
  let const should_include_resource_stats =
      detail == process_detail::ResourceStats;
  ArrayList<process_entry> processes{heap_allocator()};
  int             name_mib[4]        = {CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0};
  constexpr usize LIST_ATTEMPT_COUNT = 8;
  ArrayList<struct kinfo_proc> records{heap_allocator()};
  usize                        byte_count = 0;
  bool                         did_list   = false;

  for (usize attempt_count = 0; attempt_count < LIST_ATTEMPT_COUNT;
       attempt_count++)
  {
    if (::sysctl(name_mib, 4, nullptr, &byte_count, nullptr, 0) != 0)
      return processes;

    let const record_count = byte_count / sizeof(struct kinfo_proc);

    records.reserve(record_count + record_count / 2 + 16);
    byte_count = records.capacity() * sizeof(struct kinfo_proc);
    if (::sysctl(name_mib, 4, records.begin(), &byte_count, nullptr, 0) == 0) {
      did_list = true;
      break;
    }

    if (errno != ENOMEM) return processes;
  }

  if (!did_list) return processes;
  /* at this point: records holds byte_count bytes of kinfo_proc records
     from the successful sysctl() call. */

  let const entry_count = byte_count / sizeof(struct kinfo_proc);

  for (usize entry_index = 0; entry_index < entry_count; entry_index++) {
    let const    &record = records.begin()[entry_index];
    process_entry process{};

    process.pid        = static_cast<i64>(record.kp_proc.p_pid);
    process.parent_pid = static_cast<i64>(record.kp_eproc.e_ppid);
    process.name =
        String{process.name.allocator(), StringView{record.kp_proc.p_comm}};
    process.owner_id   = static_cast<u32>(record.kp_eproc.e_ucred.cr_uid);
    process.state      = process_state_letter(record.kp_proc.p_stat);
    process.session_id = static_cast<i64>(::getsid(record.kp_proc.p_pid));
    process.start_token =
        static_cast<u64>(record.kp_proc.p_starttime.tv_sec) * 1000000 +
        static_cast<u64>(record.kp_proc.p_starttime.tv_usec);

    if (should_include_resource_stats) {
      char path_buffer[PROC_PIDPATHINFO_MAXSIZE];

      if (::proc_pidpath(record.kp_proc.p_pid, path_buffer,
                         sizeof(path_buffer)) > 0)
        process.command_line =
            String{process.command_line.allocator(), StringView{path_buffer}};

      struct proc_taskinfo task_info{};

      if (::proc_pidinfo(record.kp_proc.p_pid, PROC_PIDTASKINFO, 0, &task_info,
                         sizeof(task_info)) ==
          static_cast<int>(sizeof(task_info)))
      {
        process.resident_kib =
            static_cast<u64>(task_info.pti_resident_size) / 1024;
        process.virtual_kib =
            static_cast<u64>(task_info.pti_virtual_size) / 1024;
        process.cpu_milliseconds =
            static_cast<u64>(task_info.pti_total_user +
                             task_info.pti_total_system) /
            1000000;
        if (task_info.pti_threadnum >= 0)
          process.thread_count = static_cast<u32>(task_info.pti_threadnum);
        if (task_info.pti_faults >= 0)
          process.page_fault_count = static_cast<u64>(task_info.pti_faults);
      }
    }

    if (process.command_line.is_empty())
      process.command_line = "[" + process.name + "]";

    processes.push(steal(process));
  }

  return processes;
}

#elif K_PLATFORM_IS K_LINUX

static fn
format_proc_pid_path(char (&path)[64],
                     i64         process_id,
                     const char *suffix) wontthrow -> bool
{
  let const path_length = snprintf(path, sizeof(path), "/proc/%lld%s",
                                   static_cast<long long>(process_id), suffix);

  return path_length > 0 && static_cast<usize>(path_length) < sizeof(path);
}

static donteliminate fn
nth_space_field(StringView text, usize index) wontthrow -> StringView
{
  usize field    = 0;
  usize position = 0;

  while (position < text.length) {
    while (position < text.length &&
           (text[position] == ' ' || text[position] == '\n'))
    {
      position++;
    }

    if (position >= text.length) break;

    let const start_position = position;

    while (position < text.length && text[position] != ' ' &&
           text[position] != '\n')
    {
      position++;
    }

    if (field == index)
      return text.substring_of_length(start_position,
                                      position - start_position);
    field++;
  }

  return StringView{};
}

static fn
leading_digits(StringView line, usize offset) wontthrow -> StringView
{
  while (offset < line.length && (line[offset] == ' ' || line[offset] == '\t'))
  {
    offset++;
  }

  usize digit_end_position = offset;

  while (digit_end_position < line.length && line[digit_end_position] >= '0' &&
         line[digit_end_position] <= '9')
  {
    digit_end_position++;
  }

  return line.substring_of_length(offset, digit_end_position - offset);
}

static fn
linux_process_real_uid(StringView process_directory,
                       i64       *parent_pid_out = nullptr) throws
    -> Maybe<u32>
{
  let const status =
      Path{(String{heap_allocator(), process_directory} + "/status").view()}
          .read_entire_file();

  if (!status.has_value()) return None;

  let const text                = status->view();
  usize     line_start_position = 0;

  for (usize position = 0; position <= text.length; position++) {
    if (position != text.length && text[position] != '\n') {
      continue;
    }
    let const line = text.substring_of_length(line_start_position,
                                              position - line_start_position);

    line_start_position = position + 1;

    if (parent_pid_out != nullptr && line.length > 5 &&
        line.substring_of_length(0, 5) == StringView{"PPid:"})
    {
      if (let const parsed = leading_digits(line, 5).to<i64>();
          !parsed.is_error())
        *parent_pid_out = parsed.value();
      continue;
    }

    if (line.length < 5 ||
        line.substring_of_length(0, 5) != StringView{"Uid:\t"})
    {
      continue;
    }

    /* at this point: line starts with the Uid: field, so the digits after it
       are the real uid. */
    let const uid = leading_digits(line, 4).to<u32>();

    return uid.is_error() ? Maybe<u32>{None} : Maybe<u32>{uid.value()};
  }

  return None;
}

/* memory: the returned list and the strings in its entries come from
           heap_allocator(), and the caller owns them. each /proc read is
           released at the end of its pid iteration unless moved into an entry.
   time:   O(P) for P numeric entries in /proc. each pid costs reads of comm,
           status, cmdline, and stat, plus statm when the detail is
           ResourceStats. the cmdline normalization adds O(L) per pid for L
           bytes of cmdline. */
fn
enumerate_processes(process_detail detail) throws
    -> ArrayList<process_entry>
{
  let const should_include_resource_stats =
      detail == process_detail::ResourceStats;
  ArrayList<process_entry> processes{heap_allocator()};
  DIR                     *proc_directory = ::opendir("/proc");

  if (proc_directory == nullptr) return processes;
  defer { ::closedir(proc_directory); };

  for (struct dirent *entry = ::readdir(proc_directory); entry != nullptr;
       entry                = ::readdir(proc_directory))
  {
    StringView name{entry->d_name};

    if (name.is_empty() || !name.is_all_decimal_digits()) {
      continue;
    }

    let const parsed_pid = name.to<i64>();
    if (parsed_pid.is_error()) continue;

    char process_directory[64];
    char process_file[64];

    if (!format_proc_pid_path(process_directory, parsed_pid.value(), "") ||
        !format_proc_pid_path(process_file, parsed_pid.value(), "/comm"))
    {
      continue;
    }

    let command_name = Path{process_file}.read_entire_file();

    if (!command_name.has_value()) continue;
    /* at this point: parsed_pid is a valid pid, process_directory and
       process_file hold its /proc paths, and command_name holds its comm. */
    command_name->strip_trailing_newlines();

    process_entry process{};

    process.pid  = parsed_pid.value();
    process.name = steal(*command_name);

    if (let const uid =
            linux_process_real_uid(process_directory, &process.parent_pid))
      process.owner_id = *uid;

    unused(format_proc_pid_path(process_file, parsed_pid.value(), "/cmdline"));
    if (let command_line = Path{process_file}.read_entire_file();
        command_line.has_value() && !command_line->is_empty())
    {
      let normalized_command_line = String{heap_allocator()};

      normalized_command_line.reserve(command_line->count());

      for (usize position = 0; position < command_line->count(); position++) {
        let const byte = command_line->view()[position];

        if (byte != '\0')
          normalized_command_line.push(byte);
        else if (position + 1 < command_line->count())
          normalized_command_line.push(' ');
      }

      process.command_line = steal(normalized_command_line);
    }

    if (process.command_line.is_empty())
      process.command_line = "[" + process.name + "]";

    unused(format_proc_pid_path(process_file, parsed_pid.value(), "/stat"));
    if (let stat = Path{process_file}.read_entire_file(); stat.has_value()) {
      let const text        = stat->view();
      let const command_end = text.find_last_character(')');

      if (command_end.has_value() && *command_end + 1 < text.length) {
        let const fields = text.substring(*command_end + 1);
        let const state  = nth_space_field(fields, 0);

        if (!state.is_empty()) process.state = state[0];

        if (let const session = nth_space_field(fields, 3).to<i64>();
            !session.is_error())
        {
          process.session_id = session.value();
        }

        if (let const start_ticks = nth_space_field(fields, 19).to<i64>();
            !start_ticks.is_error() && start_ticks.value() >= 0)
        {
          process.start_token = static_cast<u64>(start_ticks.value());
        }

        if (should_include_resource_stats) {
          let const thread_count      = nth_space_field(fields, 17).to<u32>();
          let const minor_fault_count = nth_space_field(fields, 7).to<u64>();
          let const major_fault_count = nth_space_field(fields, 9).to<u64>();

          if (!thread_count.is_error())
            process.thread_count = thread_count.value();
          if (!minor_fault_count.is_error() && !major_fault_count.is_error()) {
            process.page_fault_count =
                minor_fault_count.value() + major_fault_count.value();
          }

          u64 cpu_tick_count = 0;

          if (let const user_ticks = nth_space_field(fields, 11).to<i64>();
              !user_ticks.is_error())
            cpu_tick_count += static_cast<u64>(user_ticks.value());
          if (let const system_ticks = nth_space_field(fields, 12).to<i64>();
              !system_ticks.is_error())
            cpu_tick_count += static_cast<u64>(system_ticks.value());

          let const ticks_per_second = ::sysconf(_SC_CLK_TCK);

          if (ticks_per_second > 0)
            process.cpu_milliseconds =
                static_cast<u64>(static_cast<u128>(cpu_tick_count) * 1000 /
                                 static_cast<u64>(ticks_per_second));
        }
      }
    }

    if (should_include_resource_stats) {
      unused(format_proc_pid_path(process_file, parsed_pid.value(), "/statm"));
      if (let statm = Path{process_file}.read_entire_file(); statm.has_value())
      {
        let const page_kib = static_cast<u64>(sysconf(_SC_PAGESIZE)) / 1024;

        if (let const size = nth_space_field(statm->view(), 0).to<i64>();
            !size.is_error())
          process.virtual_kib = static_cast<u64>(size.value()) * page_kib;
        if (let const resident = nth_space_field(statm->view(), 1).to<i64>();
            !resident.is_error())
          process.resident_kib = static_cast<u64>(resident.value()) * page_kib;
      }
    }

    processes.push(steal(process));
  }

  return processes;
}

#else

fn
enumerate_processes(process_detail) throws -> ArrayList<process_entry>
{
  return ArrayList<process_entry>{heap_allocator()};
}

#endif

#if K_PLATFORM_IS K_LINUX

/* memory: described is heap_allocator() memory owned by the caller. the
           strings in each entry move out of their /proc read buffers.
   time:   O(N) for N pids, with reads of comm, status, and stat per pid. */
fn
describe_processes(const ArrayList<u32> &pids) throws
    -> ArrayList<process_entry>
{
  ArrayList<process_entry> described{heap_allocator()};

  for (let const pid : pids) {
    char process_directory[64];
    char process_file[64];

    if (!format_proc_pid_path(process_directory, pid, "") ||
        !format_proc_pid_path(process_file, pid, "/comm"))
    {
      continue;
    }

    let command_name = Path{process_file}.read_entire_file();

    if (!command_name.has_value()) continue;
    /* at this point: process_directory and process_file hold the /proc paths
       of pid, and command_name holds its comm. */
    command_name->strip_trailing_newlines();

    process_entry process{};

    process.pid  = static_cast<i64>(pid);
    process.name = steal(*command_name);
    if (let const uid = linux_process_real_uid(process_directory))
      process.owner_id = *uid;

    unused(format_proc_pid_path(process_file, pid, "/stat"));
    if (let stat = Path{process_file}.read_entire_file(); stat.has_value()) {
      let const text        = stat->view();
      let const command_end = text.find_last_character(')');

      if (command_end.has_value() && *command_end + 1 < text.length) {
        let const fields = text.substring(*command_end + 1);

        if (let const start_ticks = nth_space_field(fields, 19).to<i64>();
            !start_ticks.is_error() && start_ticks.value() >= 0)
        {
          process.start_token = static_cast<u64>(start_ticks.value());
        }
      }
    }

    described.push(steal(process));
  }

  return described;
}

#else

fn
describe_processes(const ArrayList<u32> &pids) throws
    -> ArrayList<process_entry>
{
  ArrayList<process_entry> described{heap_allocator()};

  if (pids.is_empty()) return described;

  let const sorted_pids = pids.make_sorted(sort_order::ascending);
  let       all         = enumerate_processes(process_detail::Basic);

  for (let &process : all) {
    if (sorted_pids.find(static_cast<u32>(process.pid)).has_value())
      described.push(steal(process));
  }

  return described;
}

#endif

#if K_PLATFORM_IS K_LINUX
static fn
cached_stat_at(int directory_fd, const char *path, struct stat &status)
    wontthrow
    -> bool
{
#if defined STATX_INO
  struct statx extended{};

  if (::statx(directory_fd, path, AT_STATX_DONT_SYNC | AT_NO_AUTOMOUNT,
              STATX_INO, &extended) != 0)
  {
    return false;
  }

  status.st_dev = makedev(extended.stx_dev_major, extended.stx_dev_minor);
  status.st_ino = extended.stx_ino;

  return true;
#else
  return ::fstatat(directory_fd, path, &status, 0) == 0;
#endif
}
#endif

/* memory: use_masks holds one byte per query in scratch, which the caller
           owns. users grows by one entry for each matching process and query.
   time:   linux: O(P * (F + M) * Q) for P processes, F descriptors, M maps
           lines, and Q queries, because each stat() result is compared with
           every query. macos: O(Q * P * (F + R)) for R regions per process. */
fn
scan_process_file_users(const ArrayList<process_file_query> &queries,
                        ArrayList<process_file_user>        &users,
                        Allocator scratch) throws -> Maybe<u32>
{
#if K_PLATFORM_IS K_APPLE
  unused(scratch);

  let const do_matches_vnode = [](const process_file_query &query,
                                  const struct vinfo_stat  &status) {
    if (query.should_match_device)
      return query.device_id == static_cast<u64>(status.vst_dev);

    return query.device_id == static_cast<u64>(status.vst_dev) &&
           query.file_id == static_cast<u64>(status.vst_ino);
  };

  let const do_matches_status = [](const process_file_query &query,
                                   const struct stat        &status) {
    if (query.should_match_device)
      return query.device_id == static_cast<u64>(status.st_dev);

    return query.device_id == static_cast<u64>(status.st_dev) &&
           query.file_id == static_cast<u64>(status.st_ino);
  };

  let const filesystems = mounted_filesystems();

  for (let const &query : queries) {
    let path = String{heap_allocator(), query.path};

    if (query.should_match_device)
      for (let const &filesystem : filesystems) {
        struct stat mounted_status{};

        if (::stat(filesystem.target.c_str(), &mounted_status) == 0 &&
            query.device_id == static_cast<u64>(mounted_status.st_dev))
        {
          path = filesystem.target.clone();
          break;
        }
      }

    let const flags =
        query.should_match_device ? PROC_LISTPIDSPATH_PATH_IS_VOLUME : 0;
    let byte_count =
        ::proc_listpidspath(PROC_ALL_PIDS, 0, path.c_str(), flags, nullptr, 0);

    if (byte_count < 0) return query.query_position;
    if (byte_count == 0) continue;

    ArrayList<pid_t> pids{heap_allocator()};

    pids.reserve(static_cast<usize>(byte_count) / sizeof(pid_t));
    byte_count = ::proc_listpidspath(PROC_ALL_PIDS, 0, path.c_str(), flags,
                                     pids.begin(), byte_count);
    if (byte_count < 0) return query.query_position;

    let const pid_count = static_cast<usize>(byte_count) / sizeof(pid_t);

    for (usize pid_position = 0; pid_position < pid_count; pid_position++) {
      let const pid = pids.begin()[pid_position];

      if (pid <= 0) continue;

      struct proc_bsdinfo process_info{};

      if (::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &process_info,
                         sizeof(process_info)) != sizeof(process_info))
        continue;

      u8                        use_mask = 0;
      struct proc_vnodepathinfo vnode_paths{};

      if (::proc_pidinfo(pid, PROC_PIDVNODEPATHINFO, 0, &vnode_paths,
                         sizeof(vnode_paths)) == sizeof(vnode_paths))
      {
        if (do_matches_vnode(query, vnode_paths.pvi_cdir.vip_vi.vi_stat))
          use_mask |= static_cast<u8>(process_file_use::Cwd);
        if (do_matches_vnode(query, vnode_paths.pvi_rdir.vip_vi.vi_stat))
          use_mask |= static_cast<u8>(process_file_use::Root);
      }

      char executable_path[PROC_PIDPATHINFO_MAXSIZE];

      if (::proc_pidpath(pid, executable_path, sizeof(executable_path)) > 0) {
        struct stat executable_status{};

        if (::stat(executable_path, &executable_status) == 0 &&
            do_matches_status(query, executable_status))
        {
          use_mask |= static_cast<u8>(process_file_use::Executable);
        }
      }

      let descriptor_byte_count =
          ::proc_pidinfo(pid, PROC_PIDLISTFDS, 0, nullptr, 0);

      if (descriptor_byte_count > 0) {
        ArrayList<struct proc_fdinfo> descriptors{heap_allocator()};

        descriptors.reserve(static_cast<usize>(descriptor_byte_count) /
                            sizeof(struct proc_fdinfo));
        descriptor_byte_count =
            ::proc_pidinfo(pid, PROC_PIDLISTFDS, 0, descriptors.begin(),
                           descriptor_byte_count);
        if (descriptor_byte_count > 0) {
          let const descriptor_count =
              static_cast<usize>(descriptor_byte_count) /
              sizeof(struct proc_fdinfo);

          for (usize descriptor_position = 0;
               descriptor_position < descriptor_count; descriptor_position++)
          {
            let const &descriptor = descriptors.begin()[descriptor_position];

            if (descriptor.proc_fdtype != PROX_FDTYPE_VNODE) continue;
            struct vnode_fdinfowithpath vnode{};

            if (::proc_pidfdinfo(pid, descriptor.proc_fd,
                                 PROC_PIDFDVNODEPATHINFO, &vnode,
                                 sizeof(vnode)) != sizeof(vnode))
              continue;
            if (do_matches_vnode(query, vnode.pvip.vip_vi.vi_stat)) {
              use_mask |= static_cast<u8>(process_file_use::File);
              break;
            }
          }
        }
      }

      u64 region_address = 0;

      loop {
        struct proc_regionwithpathinfo region{};

        if (::proc_pidinfo(pid, PROC_PIDREGIONPATHINFO, region_address, &region,
                           sizeof(region)) != sizeof(region))
          break;
        if (do_matches_vnode(query, region.prp_vip.vip_vi.vi_stat)) {
          use_mask |= static_cast<u8>(process_file_use::Mapped);
          break;
        }

        let const next_address =
            region.prp_prinfo.pri_address + region.prp_prinfo.pri_size;

        if (next_address <= region_address) break;
        region_address = next_address;
      }

      if (use_mask != 0)
        users.push(process_file_user{static_cast<u32>(pid),
                                     static_cast<u32>(process_info.pbi_ruid),
                                     query.query_position, use_mask});
    }
  }

  return None;
#elif K_PLATFORM_IS K_LINUX
  DIR *proc_directory = ::opendir("/proc");

  if (proc_directory == nullptr) return queries[0].query_position;
  defer { ::closedir(proc_directory); };

  let const do_matches = [](const process_file_query &query,
                            const struct stat        &status) {
    if (query.should_match_device)
      return query.device_id == static_cast<u64>(status.st_dev);

    return query.device_id == static_cast<u64>(status.st_dev) &&
           query.file_id == static_cast<u64>(status.st_ino);
  };

  let const do_apply_status = [&](ArrayList<u8>     &use_masks,
                                  const struct stat &status,
                                  process_file_use   use) {
    for (usize query_position = 0; query_position < queries.count();
         query_position++)
      if (do_matches(queries[query_position], status))
        use_masks[query_position] |= static_cast<u8>(use);
  };

  ArrayList<u8> use_masks{scratch};

  use_masks.reserve(queries.count());

  for (usize query_position = 0; query_position < queries.count();
       query_position++)
    use_masks.push(0);

  for (struct dirent *entry = ::readdir(proc_directory); entry != nullptr;
       entry                = ::readdir(proc_directory))
  {
    let const name = StringView{entry->d_name};

    if (name.is_empty() || !name.is_all_decimal_digits()) {
      continue;
    }

    let const parsed_pid = name.to<u32>();

    if (parsed_pid.is_error()) continue;

    char      process_path[64];
    let const process_path_length =
        snprintf(process_path, sizeof(process_path), "/proc/%s", entry->d_name);

    if (process_path_length <= 0 ||
        static_cast<usize>(process_path_length) >= sizeof(process_path))
    {
      continue;
    }

    let const process_user_id = linux_process_real_uid(process_path);

    if (!process_user_id.has_value()) continue;

    /* at this point: process_user_id holds the real uid of parsed_pid, read
       from the status file under process_path. */
    memset(use_masks.begin(), 0, use_masks.count() * sizeof(u8));

    struct named_reference
    {
      StringView       name;
      process_file_use use;
    };
    const named_reference references[] = {
        {"root", process_file_use::Root      },
        {"cwd",  process_file_use::Cwd       },
        {"exe",  process_file_use::Executable},
    };

    for (let const &reference : references) {
      char      reference_path[80];
      let const length = snprintf(
          reference_path, sizeof(reference_path), "%s/%.*s", process_path,
          static_cast<int>(reference.name.length), reference.name.data);

      if (length <= 0 || static_cast<usize>(length) >= sizeof(reference_path)) {
        continue;
      }

      struct stat reference_status{};

      if (cached_stat_at(AT_FDCWD, reference_path, reference_status))
        do_apply_status(use_masks, reference_status, reference.use);
    }

    char      descriptor_path[80];
    let const descriptor_path_length = snprintf(
        descriptor_path, sizeof(descriptor_path), "%s/fd", process_path);

    if (descriptor_path_length > 0 &&
        static_cast<usize>(descriptor_path_length) < sizeof(descriptor_path))
    {
      if (DIR *descriptor_directory = ::opendir(descriptor_path);
          descriptor_directory != nullptr)
      {
        defer { ::closedir(descriptor_directory); };
        let const descriptor_directory_fd = ::dirfd(descriptor_directory);

        for (struct dirent *descriptor = ::readdir(descriptor_directory);
             descriptor != nullptr;
             descriptor = ::readdir(descriptor_directory))
        {
          if (descriptor->d_name[0] == '.') continue;

          struct stat descriptor_status{};

          if (cached_stat_at(descriptor_directory_fd, descriptor->d_name,
                             descriptor_status))
            do_apply_status(use_masks, descriptor_status,
                            process_file_use::File);
        }
      }
    }

    char      maps_path[80];
    let const maps_path_length =
        snprintf(maps_path, sizeof(maps_path), "%s/maps", process_path);

    if (maps_path_length > 0 &&
        static_cast<usize>(maps_path_length) < sizeof(maps_path))
    {
      if (FILE *maps = fopen(maps_path, "r"); maps != nullptr) {
        defer { fclose(maps); };

        char line[4096];

        while (fgets(line, sizeof(line), maps) != nullptr) {
          char *field = line;

          for (usize field_position = 0; field_position < 3; field_position++) {
            while (*field != '\0' && *field != ' ') {
              field++;
            }

            while (*field == ' ')
              field++;
          }

          char     *end      = nullptr;
          let const major_id = strtoull(field, &end, 16);

          if (end == field || *end != ':') {
            continue;
          }

          field = end + 1;

          let const minor_id = strtoull(field, &end, 16);

          if (end == field || *end != ' ') {
            continue;
          }

          field = end;

          while (*field == ' ')
            field++;

          let const file_id = strtoull(field, &end, 10);

          if (end == field || file_id == 0) {
            continue;
          }

          struct stat mapped_status{};

          mapped_status.st_dev = makedev(major_id, minor_id);
          mapped_status.st_ino = static_cast<ino_t>(file_id);
          do_apply_status(use_masks, mapped_status, process_file_use::Mapped);
        }
      }
    }

    for (usize query_position = 0; query_position < queries.count();
         query_position++)
    {
      if (use_masks[query_position] == 0) continue;
      users.push(process_file_user{parsed_pid.value(), *process_user_id,
                                   queries[query_position].query_position,
                                   use_masks[query_position]});
    }
  }

  return None;
#else
  unused(scratch);
  unused(queries);
  unused(users);
  errno = ENOTSUP;

  return queries[0].query_position;
#endif
}

fn
process_file_query_is_supported(const file_status       &status,
                                process_file_match_scope scope)
    wontthrow -> bool
{
  unused(status);
  unused(scope);

  return true;
}

fn
process_owner_name(u32 pid, u32 owner_id, Allocator allocator) throws
    -> Maybe<String>
{
  unused(pid);
  if (let const name = uid_to_username(owner_id))
    return String{allocator, name->view()};
  if (owner_id == get_real_user_id()) {
    if (let const name = get_current_user())
      return String{allocator, name->view()};
  }

  return None;
}

fn
read_malloc_heap_stats(malloc_heap_stats &stats) wontthrow -> bool
{
#if defined __GLIBC__
#if defined KOSH_HAS_MALLINFO2
  if (mallinfo2 != nullptr) {
    let const info = mallinfo2();

    stats.in_use_byte_count = static_cast<usize>(info.uordblks);
    stats.arena_byte_count  = static_cast<usize>(info.arena);
    stats.mapped_byte_count = static_cast<usize>(info.hblkhd);
  } else
#endif
  {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    let const info = mallinfo();
#pragma GCC diagnostic pop

    stats.in_use_byte_count =
        info.uordblks < 0 ? 0 : static_cast<usize>(info.uordblks);
    stats.arena_byte_count =
        info.arena < 0 ? 0 : static_cast<usize>(info.arena);
    stats.mapped_byte_count =
        info.hblkhd < 0 ? 0 : static_cast<usize>(info.hblkhd);
  }

  return true;
#elif K_PLATFORM_IS K_APPLE
  malloc_statistics_t default_zone_stats{};

  malloc_zone_statistics(malloc_default_zone(), &default_zone_stats);
  stats.in_use_byte_count = default_zone_stats.size_in_use;
  stats.arena_byte_count  = default_zone_stats.size_allocated;
  stats.mapped_byte_count = default_zone_stats.max_size_in_use;

  return true;
#else
  unused(stats);

  return false;
#endif
}

#if K_PLATFORM_IS K_LINUX

static fn
read_small_file(const char *path, char *buffer, usize capacity)
    wontthrow -> usize
{
  let const file_fd = ::open(path, O_RDONLY | O_CLOEXEC);

  if (file_fd < 0) return 0;
  defer { ::close(file_fd); };

  usize total_byte_count = 0;

  while (total_byte_count + 1 < capacity) {
    let const read_byte_count = ::read(file_fd, buffer + total_byte_count,
                                       capacity - 1 - total_byte_count);

    if (read_byte_count <= 0) break;

    total_byte_count += static_cast<usize>(read_byte_count);
  }

  buffer[total_byte_count] = '\0';

  return total_byte_count;
}

static fn
each_line(StringView text, usize &position) wontthrow -> StringView
{
  let const start_position = position;

  while (position < text.length && text[position] != '\n') {
    position++;
  }

  let const line =
      text.substring_of_length(start_position, position - start_position);

  if (position < text.length) position++;

  return line;
}

/* e.g. word "18446744073709551616" (2^64, 20 digits). the 19th digit 1 is
   accepted because 184467440737095516 does not exceed (UINT64_MAX - 1) / 10,
   which is 1844674407370955161, and parsed becomes 1844674407370955161. the
   20th digit 6 is rejected because parsed exceeds (UINT64_MAX - 6) / 10, which
   is 1844674407370955160, so the result is None. */
static fn
parse_decimal_word(StringView word) wontthrow -> Maybe<u64>
{
  if (word.is_empty()) return None;

  u64 parsed = 0;

  for (usize index = 0; index < word.length; index++) {
    let const character = word[index];

    if (character < '0' || character > '9') {
      return None;
    }

    let const digit = static_cast<u64>(character - '0');

    if (parsed > (UINT64_MAX - digit) / 10) {
      return None;
    }

    parsed = parsed * 10 + digit;
  }

  /* at this point: word is non-empty, every character is an ASCII digit,
     and parsed is the value of word, which fits in u64. */
  return parsed;
}

struct tcp_counter_field
{
  StringView name;
  u64 TcpStatistics:: *field;
  tcp_statistics_field capability;
};

template <usize FieldCount>
static fn
read_tcp_counter_rows(StringView text,
                      StringView prefix,
                      const tcp_counter_field (&fields)[FieldCount],
                      TcpStatistics &statistics) wontthrow -> bool
{
  let        has_statistics = false;
  StringView header;
  usize      position = 0;

  while (position < text.length) {
    let const line = each_line(text, position);

    if (!line.starts_with(prefix)) continue;
    if (header.is_empty()) {
      header = line.substring(prefix.length);
      continue;
    }

    /* at this point: line starts with prefix, and header holds the text after
       prefix. */
    usize name_position  = 0;
    usize value_position = prefix.length;

    while (name_position < header.length && value_position < line.length) {
      let const name         = header.next_ascii_whitespace_word(name_position);
      let const value_word   = line.next_ascii_whitespace_word(value_position);
      let const parsed_value = parse_decimal_word(value_word);

      if (!parsed_value.has_value()) continue;

      for (let const &known : fields) {
        if (name != known.name) continue;
        statistics.*known.field = *parsed_value;
        statistics.available_fields |= static_cast<u32>(known.capability);
        has_statistics = true;
        break;
      }
    }

    break;
  }

  return has_statistics;
}

static fn
parse_decimal_words(StringView text, u64 *values, usize value_capacity)
    wontthrow
    -> usize
{
  usize value_count = 0;
  usize position    = 0;

  while (position < text.length && value_count < value_capacity) {
    let const word = text.next_ascii_whitespace_word(position);

    if (word.is_empty()) continue;

    let const parsed = parse_decimal_word(word);

    if (!parsed.has_value()) break;
    /* at this point: parsed holds a value, and value_count is below
       value_capacity, so values[value_count] is in range. */
    values[value_count] = *parsed;
    value_count++;
  }

  return value_count;
}

static fn
read_pressure_totals(const char *path,
                     u64        &some_microseconds,
                     u64        &full_microseconds,
                     bool       &has_some,
                     bool       &has_full) wontthrow -> void
{
  has_some = false;
  has_full = false;

  char      buffer[512];
  let const length = read_small_file(path, buffer, sizeof(buffer));

  if (length == 0) return;

  let const text     = StringView{buffer, length};
  usize     position = 0;

  while (position < text.length) {
    let const line           = each_line(text, position);
    let const total_position = line.find_substring("total=");

    if (!total_position.has_value()) continue;
    let const total_microseconds =
        leading_digits(line, *total_position + 6).to<u64>();

    if (total_microseconds.is_error()) continue;

    if (line.starts_with("some ")) {
      some_microseconds = total_microseconds.value();
      has_some          = true;
    } else if (line.starts_with("full ")) {
      full_microseconds = total_microseconds.value();
      has_full          = true;
    }
  }
}

#endif

fn
read_system_activity_status(SystemActivityStatus &status) wontthrow -> bool
{
#if K_PLATFORM_IS K_APPLE
  let const                 host_port = mach_host_self();
  host_cpu_load_info_data_t cpu{};
  mach_msg_type_number_t cpu_count = HOST_CPU_LOAD_INFO_COUNT;

  defer { mach_port_deallocate(mach_task_self(), host_port); };

  if (host_statistics(host_port, HOST_CPU_LOAD_INFO,
                      reinterpret_cast<host_info_t>(&cpu),
                      &cpu_count) == KERN_SUCCESS)
  {
    status.cpu_user_units = static_cast<u64>(cpu.cpu_ticks[CPU_STATE_USER]) +
                            cpu.cpu_ticks[CPU_STATE_NICE];
    status.cpu_system_units = cpu.cpu_ticks[CPU_STATE_SYSTEM];
    status.cpu_idle_units   = cpu.cpu_ticks[CPU_STATE_IDLE];
    status.available_fields |= static_cast<u32>(system_activity_field::Cpu);
  }

  vm_size_t page_byte_count = 4096;

  unused(host_page_size(host_port, &page_byte_count));

  vm_statistics64_data_t vm{};
  mach_msg_type_number_t vm_count = HOST_VM_INFO64_COUNT;

  if (host_statistics64(host_port, HOST_VM_INFO64,
                        reinterpret_cast<host_info64_t>(&vm),
                        &vm_count) == KERN_SUCCESS)
  {
    status.page_input_byte_count =
        vm.pageins * static_cast<u64>(page_byte_count);
    status.page_output_byte_count =
        vm.pageouts * static_cast<u64>(page_byte_count);
    status.page_fault_count = vm.faults;
    status.available_fields |=
        static_cast<u32>(system_activity_field::PageInput) |
        static_cast<u32>(system_activity_field::PageOutput) |
        static_cast<u32>(system_activity_field::Faults);
  }

  return status.available_fields != 0;
#elif K_PLATFORM_IS K_LINUX
  status.has_isolation_probes = true;

  char      stat_buffer[65536];
  let const stat_length =
      read_small_file("/proc/stat", stat_buffer, sizeof(stat_buffer));

  if (stat_length != 0) {
    let const text     = StringView{stat_buffer, stat_length};
    usize     position = 0;

    while (position < text.length) {
      let const line = each_line(text, position);

      if (line.starts_with("cpu ")) {
        u64       values[10]{};
        let const value_count =
            parse_decimal_words(line.substring(4), values, countof(values));

        if (value_count >= 4) {
          status.cpu_user_units   = values[0] + values[1];
          status.cpu_system_units = values[2];
          status.cpu_idle_units   = values[3];
          if (value_count > 4) {
            status.cpu_wait_units = values[4];
            status.available_fields |=
                static_cast<u32>(system_activity_field::CpuWait);
          }
          if (value_count > 6) {
            status.cpu_system_units += values[5] + values[6];
          }
          if (value_count > 7) {
            status.cpu_stolen_units = values[7];
            status.available_fields |=
                static_cast<u32>(system_activity_field::CpuStolen);
          }
          status.available_fields |=
              static_cast<u32>(system_activity_field::Cpu);
        }
      } else {
        struct stat_scalar_field
        {
          StringView name;
          u64 SystemActivityStatus::*value;
          system_activity_field      availability;
        };
        static constexpr stat_scalar_field STAT_SCALAR_FIELDS[] = {
            {"intr ",          &SystemActivityStatus::interrupt_count,
             system_activity_field::Interrupts      },
            {"ctxt ",          &SystemActivityStatus::context_switch_count,
             system_activity_field::ContextSwitches },
            {"processes ",     &SystemActivityStatus::process_creation_count,
             system_activity_field::ProcessCreations},
            {"softirq ",       &SystemActivityStatus::soft_interrupt_count,
             system_activity_field::SoftInterrupts  },
            {"procs_running ", &SystemActivityStatus::runnable_process_count,
             system_activity_field::Runnable        },
            {"procs_blocked ", &SystemActivityStatus::blocked_process_count,
             system_activity_field::Blocked         },
        };

        for (let const &field : STAT_SCALAR_FIELDS) {
          if (!line.starts_with(field.name)) continue;
          let const value = leading_digits(line, field.name.length).to<u64>();

          if (!value.is_error()) {
            status.*(field.value) = value.value();
            status.available_fields |= static_cast<u32>(field.availability);
          }

          break;
        }
      }
    }
  }

  char      vm_buffer[32768];
  let const vm_length =
      read_small_file("/proc/vmstat", vm_buffer, sizeof(vm_buffer));

  if (vm_length != 0) {
    let const text     = StringView{vm_buffer, vm_length};
    usize     position = 0;

    while (position < text.length) {
      let const line = each_line(text, position);
      struct vm_field
      {
        StringView name;
        u64 SystemActivityStatus::*field;
        u64                        multiplier;
        system_activity_field      capability;
        bool                       is_additive;
      };
      static constexpr vm_field FIELDS[] = {
          {"pgpgin ",             &SystemActivityStatus::page_input_byte_count,  1024,
           system_activity_field::PageInput,       false},
          {"pgpgout ",            &SystemActivityStatus::page_output_byte_count, 1024,
           system_activity_field::PageOutput,      false},
          {"pgfault ",            &SystemActivityStatus::page_fault_count,       1,
           system_activity_field::Faults,          false},
          {"pgmajfault ",         &SystemActivityStatus::major_page_fault_count, 1,
           system_activity_field::MajorFaults,     false},
          {"pgscan_kswapd ",      &SystemActivityStatus::page_scan_count,        1,
           system_activity_field::PageScan,        true },
          {"pgscan_direct ",      &SystemActivityStatus::page_scan_count,        1,
           system_activity_field::PageScan,        true },
          {"pgscan_khugepaged ",  &SystemActivityStatus::page_scan_count,        1,
           system_activity_field::PageScan,        true },
          {"pgscan_proactive ",   &SystemActivityStatus::page_scan_count,        1,
           system_activity_field::PageScan,        true },
          {"pgsteal_kswapd ",     &SystemActivityStatus::page_steal_count,       1,
           system_activity_field::PageSteal,       true },
          {"pgsteal_direct ",     &SystemActivityStatus::page_steal_count,       1,
           system_activity_field::PageSteal,       true },
          {"pgsteal_khugepaged ", &SystemActivityStatus::page_steal_count,       1,
           system_activity_field::PageSteal,       true },
          {"pgsteal_proactive ",  &SystemActivityStatus::page_steal_count,       1,
           system_activity_field::PageSteal,       true },
          {"compact_stall ",      &SystemActivityStatus::compaction_stall_count, 1,
           system_activity_field::CompactionStall, false},
          {"nr_dirty ",           &SystemActivityStatus::dirty_page_count,       1,
           system_activity_field::DirtyPages,      false},
          {"nr_writeback ",       &SystemActivityStatus::writeback_page_count,   1,
           system_activity_field::WritebackPages,  false},
          {"oom_kill ",           &SystemActivityStatus::oom_kill_count,         1,
           system_activity_field::OomKills,        false},
      };

      if (line.starts_with("allocstall_") || line.starts_with("allocstall ")) {
        let const space_position = line.find_character(' ');

        if (space_position.has_value()) {
          let const value = leading_digits(line, *space_position + 1).to<u64>();

          if (!value.is_error()) {
            status.direct_reclaim_count =
                status.direct_reclaim_count > UINT64_MAX - value.value()
                    ? UINT64_MAX
                    : status.direct_reclaim_count + value.value();
            status.available_fields |=
                static_cast<u32>(system_activity_field::DirectReclaim);
          }
        }

        continue;
      }

      for (let const &known : FIELDS) {
        if (!line.starts_with(known.name)) continue;
        let const value = leading_digits(line, known.name.length).to<u64>();

        if (!value.is_error()) {
          let const scaled = value.value() > UINT64_MAX / known.multiplier
                                 ? UINT64_MAX
                                 : value.value() * known.multiplier;

          if (known.is_additive) {
            status.*known.field = status.*known.field > UINT64_MAX - scaled
                                      ? UINT64_MAX
                                      : status.*known.field + scaled;
          } else {
            status.*known.field = scaled;
          }
          status.available_fields |= static_cast<u32>(known.capability);
        }

        break;
      }
    }
  }

  bool has_some = false;
  bool has_full = false;

  read_pressure_totals("/proc/pressure/cpu", status.cpu_some_stall_microseconds,
                       status.cpu_full_stall_microseconds, has_some, has_full);
  if (has_some) {
    status.available_fields |=
        static_cast<u32>(system_activity_field::CpuSomeStall);
  }

  if (has_full) {
    status.available_fields |=
        static_cast<u32>(system_activity_field::CpuFullStall);
  }

  read_pressure_totals(
      "/proc/pressure/memory", status.memory_some_stall_microseconds,
      status.memory_full_stall_microseconds, has_some, has_full);
  if (has_some) {
    status.available_fields |=
        static_cast<u32>(system_activity_field::MemorySomeStall);
  }

  if (has_full) {
    status.available_fields |=
        static_cast<u32>(system_activity_field::MemoryFullStall);
  }

  read_pressure_totals("/proc/pressure/io", status.io_some_stall_microseconds,
                       status.io_full_stall_microseconds, has_some, has_full);
  if (has_some) {
    status.available_fields |=
        static_cast<u32>(system_activity_field::IoSomeStall);
  }

  if (has_full) {
    status.available_fields |=
        static_cast<u32>(system_activity_field::IoFullStall);
  }

  if (DIR *namespace_directory = ::opendir("/proc/self/ns");
      namespace_directory != nullptr)
  {
    defer { ::closedir(namespace_directory); };

    errno = 0;

    u64  namespace_count = 0;
    bool is_bounded      = true;

    for (struct dirent *entry    = ::readdir(namespace_directory);
         entry != nullptr; entry = ::readdir(namespace_directory))
    {
      if (entry->d_name[0] == '.') continue;
      if (namespace_count == 64) {
        is_bounded = false;
        break;
      }

      namespace_count++;
    }

    if (is_bounded && errno == 0) {
      status.namespace_count = namespace_count;
      status.available_fields |=
          static_cast<u32>(system_activity_field::NamespaceCount);
    }
  }

  if (let const cgroup_fd = ::open("/proc/self/cgroup", O_RDONLY | O_CLOEXEC);
      cgroup_fd >= 0)
  {
    defer { ::close(cgroup_fd); };

    char  cgroup_buffer[8192];
    usize cgroup_length     = 0;
    bool  has_complete_read = false;

    while (cgroup_length < sizeof(cgroup_buffer)) {
      let const read_length = ::read(cgroup_fd, cgroup_buffer + cgroup_length,
                                     sizeof(cgroup_buffer) - cgroup_length);

      if (read_length > 0) {
        cgroup_length += static_cast<usize>(read_length);
        continue;
      }

      if (read_length == 0) {
        has_complete_read = true;
        break;
      }

      if (errno != EINTR) break;
    }

    if (has_complete_read && cgroup_length > 0 &&
        cgroup_buffer[cgroup_length - 1] == '\n')
    {
      let const text             = StringView{cgroup_buffer, cgroup_length};
      usize     position         = 0;
      u64       membership_count = 0;
      bool      is_valid         = true;

      while (position < text.length) {
        let const line        = each_line(text, position);
        let const first_colon = line.find_character(':');

        if (!first_colon.has_value() ||
            !line.substring(*first_colon + 1).find_character(':').has_value() ||
            membership_count == 64)
        {
          is_valid = false;
          break;
        }

        membership_count++;
      }

      if (is_valid) {
        status.cgroup_membership_count = membership_count;
        status.available_fields |=
            static_cast<u32>(system_activity_field::CgroupMembershipCount);
      }
    }
  }

  return status.available_fields != 0;
#else
  unused(status);

  return false;
#endif
}

fn
read_network_interface_statistics() throws
    -> ArrayList<NetworkInterfaceStatisticsEntry>
{
  let result = ArrayList<NetworkInterfaceStatisticsEntry>{heap_allocator()};
#if K_PLATFORM_IS K_APPLE
  int   name_mib[6] = {CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST2, 0};
  usize byte_count  = 0;

  if (::sysctl(name_mib, 6, nullptr, &byte_count, nullptr, 0) != 0) {
    return result;
  }

  let storage = ArrayList<u8>{heap_allocator()};

  storage.reserve(byte_count);
  if (::sysctl(name_mib, 6, storage.begin(), &byte_count, nullptr, 0) != 0) {
    return result;
  }

  usize position = 0;

  while (position + sizeof(if_msghdr) <= byte_count) {
    let const *header =
        reinterpret_cast<const if_msghdr *>(storage.begin() + position);

    if (header->ifm_msglen == 0 || position + header->ifm_msglen > byte_count) {
      break;
    }

    if (header->ifm_type == RTM_IFINFO2 &&
        header->ifm_msglen >= sizeof(if_msghdr2))
    {
      let const *info        = reinterpret_cast<const if_msghdr2 *>(header);
      int        data_mib[6] = {CTL_NET,      PF_LINK,         NETLINK_GENERIC,
                                IFMIB_IFDATA, info->ifm_index, IFDATA_GENERAL};
      struct ifmibdata data{};
      usize            data_length = sizeof(data);

      if (::sysctl(data_mib, 6, &data, &data_length, nullptr, 0) == 0 &&
          data_length >= sizeof(data))
      {
        u32 available_fields =
            static_cast<u32>(network_statistics_field::ReceiveBytes) |
            static_cast<u32>(network_statistics_field::TransmitBytes) |
            static_cast<u32>(network_statistics_field::ReceivePackets) |
            static_cast<u32>(network_statistics_field::TransmitPackets) |
            static_cast<u32>(network_statistics_field::ReceiveErrors) |
            static_cast<u32>(network_statistics_field::TransmitErrors) |
            static_cast<u32>(network_statistics_field::TransmitDrops) |
            static_cast<u32>(network_statistics_field::TransmitQueueLength) |
            static_cast<u32>(network_statistics_field::TransmitQueueLimit);

        if (data.ifmd_data.ifi_baudrate != 0) {
          available_fields |=
              static_cast<u32>(network_statistics_field::ReceiveLinkSpeed) |
              static_cast<u32>(network_statistics_field::TransmitLinkSpeed);
        }

        result.push(NetworkInterfaceStatisticsEntry{
            String{heap_allocator(), data.ifmd_name},
            data.ifmd_data.ifi_ibytes,
            data.ifmd_data.ifi_obytes,
            data.ifmd_data.ifi_ipackets,
            data.ifmd_data.ifi_opackets,
            data.ifmd_data.ifi_ierrors,
            data.ifmd_data.ifi_oerrors,
            0,
            data.ifmd_snd_drops,
            data.ifmd_data.ifi_baudrate,
            data.ifmd_data.ifi_baudrate,
            data.ifmd_snd_len,
            data.ifmd_snd_maxlen,
            available_fields,
        });
      }
    }

    position += header->ifm_msglen;
  }

#elif K_PLATFORM_IS K_LINUX
  let const contents = Path{"/proc/net/dev"}.read_entire_file();

  if (!contents.has_value()) return result;

  let const text     = contents->view();
  usize     position = 0;

  while (position < text.length) {
    let const line           = each_line(text, position);
    let const colon_position = line.find_character(':');

    if (!colon_position.has_value()) continue;

    u64 values[16]{};

    if (parse_decimal_words(line.substring(*colon_position + 1), values,
                            countof(values)) < countof(values))
    {
      continue;
    }

    constexpr u32 AVAILABLE =
        static_cast<u32>(network_statistics_field::ReceiveBytes) |
        static_cast<u32>(network_statistics_field::TransmitBytes) |
        static_cast<u32>(network_statistics_field::ReceivePackets) |
        static_cast<u32>(network_statistics_field::TransmitPackets) |
        static_cast<u32>(network_statistics_field::ReceiveErrors) |
        static_cast<u32>(network_statistics_field::TransmitErrors) |
        static_cast<u32>(network_statistics_field::ReceiveDrops) |
        static_cast<u32>(network_statistics_field::TransmitDrops);

    result.push(NetworkInterfaceStatisticsEntry{
        String{heap_allocator(),
               line.substring_of_length(0, *colon_position).trim_blanks()},
        values[0],
        values[8],
        values[1],
        values[9],
        values[2],
        values[10],
        values[3],
        values[11],
        0,
        0,
        0,
        0,
        AVAILABLE,
    });
  }
#endif

  return result;
}

#if K_PLATFORM_IS K_LINUX

static fn
append_kernel_socket_table(
    StringView                      table_path,
    kernel_socket_kind              kind,
    ArrayList<kernel_socket_entry> &result) throws -> void
{
  let const contents = Path{table_path}.read_entire_file();

  if (!contents.has_value()) return;

  let const text       = contents->view();
  let const header_end = text.find_character('\n');

  if (!header_end.has_value()) return;

  /* at this point: contents holds the table text, and header_end holds the
     newline that ends the header row. */
  usize position = *header_end + 1;

  while (position < text.length) {
    let line = text.next_line(position);

    while (!line.is_empty() && line[line.length - 1] == ' ') {
      line = line.substring_of_length(0, line.length - 1);
    }

    let const separator = line.find_last_character(' ');

    if (!separator.has_value()) continue;

    let const inode = line.substring(*separator + 1).to<u64>();

    if (inode.is_error()) continue;

    result.push(kernel_socket_entry{inode.value(), kind});
  }
}

#endif

fn
kernel_sockets() throws -> ArrayList<kernel_socket_entry>
{
  let result = ArrayList<kernel_socket_entry>{heap_allocator()};
#if K_PLATFORM_IS K_LINUX
  append_kernel_socket_table("/proc/net/netlink", kernel_socket_kind::Netlink,
                             result);
  append_kernel_socket_table("/proc/net/packet", kernel_socket_kind::Packet,
                             result);
#endif

  return result;
}

fn
read_tcp_statistics(TcpStatistics &statistics) wontthrow -> bool
{
#if K_PLATFORM_IS K_APPLE
  int            name_mib[4] = {CTL_NET, PF_INET, IPPROTO_TCP, TCPCTL_STATS};
  struct tcpstat native{};
  usize          native_length = sizeof(native);

  if (::sysctl(name_mib, 4, &native, &native_length, nullptr, 0) != 0 ||
      native_length < sizeof(native))
  {
    return false;
  }

  statistics.active_open_count           = native.tcps_connattempt;
  statistics.passive_open_count          = native.tcps_accepts;
  statistics.received_segment_count      = native.tcps_rcvtotal;
  statistics.sent_segment_count          = native.tcps_sndtotal;
  statistics.retransmitted_segment_count = native.tcps_sndrexmitpack;
  statistics.input_error_count = static_cast<u64>(native.tcps_rcvbadsum) +
                                 native.tcps_rcvbadoff + native.tcps_rcvshort;
  statistics.connection_drop_count =
      static_cast<u64>(native.tcps_conndrops) + native.tcps_drops;
  statistics.receive_memory_drop_count = native.tcps_rcvmemdrop;
  statistics.listen_drop_count         = native.tcps_listendrop;
  statistics.retransmit_timeout_count  = native.tcps_rexmttimeo;
  statistics.available_fields =
      static_cast<u32>(tcp_statistics_field::ActiveOpens) |
      static_cast<u32>(tcp_statistics_field::PassiveOpens) |
      static_cast<u32>(tcp_statistics_field::ReceivedSegments) |
      static_cast<u32>(tcp_statistics_field::SentSegments) |
      static_cast<u32>(tcp_statistics_field::RetransmittedSegments) |
      static_cast<u32>(tcp_statistics_field::InputErrors) |
      static_cast<u32>(tcp_statistics_field::ConnectionDrops) |
      static_cast<u32>(tcp_statistics_field::ReceiveMemoryDrops) |
      static_cast<u32>(tcp_statistics_field::ListenDrops) |
      static_cast<u32>(tcp_statistics_field::RetransmitTimeouts);

  return true;
#elif K_PLATFORM_IS K_LINUX
  char      buffer[32768];
  let const length = read_small_file("/proc/net/snmp", buffer, sizeof(buffer));

  if (length == 0) return false;

  static constexpr tcp_counter_field SNMP_FIELDS[] = {
      {"ActiveOpens",  &TcpStatistics::active_open_count,
       tcp_statistics_field::ActiveOpens          },
      {"PassiveOpens", &TcpStatistics::passive_open_count,
       tcp_statistics_field::PassiveOpens         },
      {"InSegs",       &TcpStatistics::received_segment_count,
       tcp_statistics_field::ReceivedSegments     },
      {"OutSegs",      &TcpStatistics::sent_segment_count,
       tcp_statistics_field::SentSegments         },
      {"RetransSegs",  &TcpStatistics::retransmitted_segment_count,
       tcp_statistics_field::RetransmittedSegments},
      {"InErrs",       &TcpStatistics::input_error_count,
       tcp_statistics_field::InputErrors          },
      {"AttemptFails", &TcpStatistics::attempt_failure_count,
       tcp_statistics_field::AttemptFailures      },
      {"EstabResets",  &TcpStatistics::established_reset_count,
       tcp_statistics_field::EstablishedResets    },
      {"CurrEstab",    &TcpStatistics::current_established_count,
       tcp_statistics_field::CurrentEstablished   },
      {"OutRsts",      &TcpStatistics::sent_reset_count,
       tcp_statistics_field::SentResets           },
  };
  let has_statistics = read_tcp_counter_rows(StringView{buffer, length},
                                             "Tcp:", SNMP_FIELDS, statistics);

  char      netstat_buffer[65536];
  let const netstat_length = read_small_file(
      "/proc/net/netstat", netstat_buffer, sizeof(netstat_buffer));

  if (netstat_length == 0) return has_statistics;

  /* at this point: buffer holds the non-empty /proc/net/snmp text, and
     netstat_buffer holds the non-empty /proc/net/netstat text. */
  static constexpr tcp_counter_field NETSTAT_FIELDS[] = {
      {"ListenOverflows", &TcpStatistics::listen_overflow_count,
       tcp_statistics_field::ListenOverflows           },
      {"ListenDrops",     &TcpStatistics::listen_drop_count,
       tcp_statistics_field::ListenDrops               },
      {"TCPTimeouts",     &TcpStatistics::retransmit_timeout_count,
       tcp_statistics_field::RetransmitTimeouts        },
      {"TCPSynRetrans",   &TcpStatistics::syn_retransmit_count,
       tcp_statistics_field::SynRetransmits            },
      {"TCPFastRetrans",  &TcpStatistics::fast_retransmit_count,
       tcp_statistics_field::FastRetransmits           },
      {"TCPSpuriousRTOs", &TcpStatistics::spurious_retransmit_timeout_count,
       tcp_statistics_field::SpuriousRetransmitTimeouts},
      {"TCPRcvQDrop",     &TcpStatistics::receive_queue_drop_count,
       tcp_statistics_field::ReceiveQueueDrops         },
      {"TCPBacklogDrop",  &TcpStatistics::backlog_drop_count,
       tcp_statistics_field::BacklogDrops              },
      {"TCPReqQFullDrop", &TcpStatistics::request_queue_full_drop_count,
       tcp_statistics_field::RequestQueueFullDrops     },
      {"TCPRetransFail",  &TcpStatistics::retransmit_failure_count,
       tcp_statistics_field::RetransmitFailures        },
  };

  has_statistics |=
      read_tcp_counter_rows(StringView{netstat_buffer, netstat_length},
                            "TcpExt:", NETSTAT_FIELDS, statistics);

  return has_statistics;
#else
  unused(statistics);

  return false;
#endif
}

fn
read_disk_io_snapshot(Allocator allocator) throws -> disk_io_snapshot
{
  disk_io_snapshot snapshot{ArrayList<DiskIoStatus>{allocator},
                            monotonic_nanos()};
#if K_PLATFORM_IS K_APPLE
  let const *matching = IOServiceMatching(kIOBlockStorageDriverClass);

  if (matching == nullptr) return snapshot;
  io_iterator_t iterator = IO_OBJECT_NULL;

  if (IOServiceGetMatchingServices(MACH_PORT_NULL, matching, &iterator) !=
      KERN_SUCCESS)
  {
    return snapshot;
  }
  /* at this point: iterator holds a valid service iterator, and the defer
     that follows releases it on return. */
  defer { IOObjectRelease(iterator); };

  let const do_read_number = [](CFDictionaryRef dictionary, const char *key,
                                u64 &value) wontthrow -> bool {
    let const key_text = CFStringCreateWithCString(kCFAllocatorDefault, key,
                                                   kCFStringEncodingUTF8);

    if (key_text == nullptr) return false;

    defer { CFRelease(key_text); };

    let const raw = CFDictionaryGetValue(dictionary, key_text);

    if (raw == nullptr || CFGetTypeID(raw) != CFNumberGetTypeID()) {
      return false;
    }

    i64 signed_value = 0;

    if (!CFNumberGetValue(static_cast<CFNumberRef>(raw), kCFNumberSInt64Type,
                          &signed_value) ||
        signed_value < 0)
    {
      return false;
    }

    value = static_cast<u64>(signed_value);

    return true;
  };

  io_object_t service = IO_OBJECT_NULL;

  while ((service = IOIteratorNext(iterator)) != IO_OBJECT_NULL) {
    defer { IOObjectRelease(service); };

    let const raw_statistics = IORegistryEntryCreateCFProperty(
        service, CFSTR(kIOBlockStorageDriverStatisticsKey), kCFAllocatorDefault,
        0);

    if (raw_statistics == nullptr ||
        CFGetTypeID(raw_statistics) != CFDictionaryGetTypeID())
    {
      if (raw_statistics != nullptr) CFRelease(raw_statistics);
      continue;
    }

    defer { CFRelease(raw_statistics); };

    let const dictionary = static_cast<CFDictionaryRef>(raw_statistics);

    char      name_buffer[256]{};
    let const raw_name = IORegistryEntrySearchCFProperty(
        service, kIOServicePlane, CFSTR("BSD Name"), kCFAllocatorDefault,
        kIORegistryIterateRecursively);

    if (raw_name != nullptr) {
      if (CFGetTypeID(raw_name) == CFStringGetTypeID()) {
        unused(CFStringGetCString(static_cast<CFStringRef>(raw_name),
                                  name_buffer, sizeof(name_buffer),
                                  kCFStringEncodingUTF8));
      }
      CFRelease(raw_name);
    }

    if (name_buffer[0] == '\0') {
      io_name_t fallback_name{};

      if (IORegistryEntryGetName(service, fallback_name) != KERN_SUCCESS) {
        continue;
      }

      snprintf(name_buffer, sizeof(name_buffer), "%s", fallback_name);
    }

    DiskIoStatus status{};

    status.name = String{allocator, name_buffer};

    struct disk_field
    {
      const char *name;
      u64 DiskIoStatus::*field;
      disk_io_field      capability;
    };
    static constexpr disk_field FIELDS[] = {
        {kIOBlockStorageDriverStatisticsBytesReadKey,
         &DiskIoStatus::read_byte_count,        disk_io_field::ReadBytes      },
        {kIOBlockStorageDriverStatisticsBytesWrittenKey,
         &DiskIoStatus::written_byte_count,     disk_io_field::WrittenBytes   },
        {kIOBlockStorageDriverStatisticsReadsKey,
         &DiskIoStatus::read_operation_count,   disk_io_field::ReadOperations },
        {kIOBlockStorageDriverStatisticsWritesKey,
         &DiskIoStatus::write_operation_count,  disk_io_field::WriteOperations},
        {kIOBlockStorageDriverStatisticsTotalReadTimeKey,
         &DiskIoStatus::read_time_nanoseconds,  disk_io_field::ReadTime       },
        {kIOBlockStorageDriverStatisticsTotalWriteTimeKey,
         &DiskIoStatus::write_time_nanoseconds, disk_io_field::WriteTime      },
        {kIOBlockStorageDriverStatisticsReadErrorsKey,
         &DiskIoStatus::read_error_count,       disk_io_field::ReadErrors     },
        {kIOBlockStorageDriverStatisticsWriteErrorsKey,
         &DiskIoStatus::write_error_count,      disk_io_field::WriteErrors    },
        {kIOBlockStorageDriverStatisticsReadRetriesKey,
         &DiskIoStatus::read_retry_count,       disk_io_field::ReadRetries    },
        {kIOBlockStorageDriverStatisticsWriteRetriesKey,
         &DiskIoStatus::write_retry_count,      disk_io_field::WriteRetries   },
    };

    for (let const &field : FIELDS) {
      if (do_read_number(dictionary, field.name, status.*field.field)) {
        status.available_fields |= static_cast<u32>(field.capability);
      }
    }

    if (status.available_fields != 0) snapshot.disks.push(steal(status));
  }

#elif K_PLATFORM_IS K_LINUX
  let const contents = Path{"/proc/diskstats"}.read_entire_file();

  if (!contents.has_value()) return snapshot;

  let const text     = contents->view();
  usize     position = 0;

  while (position < text.length) {
    let const line          = each_line(text, position);
    usize     word_position = 0;

    unused(line.next_ascii_whitespace_word(word_position));
    unused(line.next_ascii_whitespace_word(word_position));

    let const name = line.next_ascii_whitespace_word(word_position);

    if (name.is_empty()) continue;

    u64       values[17]{};
    let const value_count = parse_decimal_words(line.substring(word_position),
                                                values, countof(values));

    if (value_count < 11) continue;

    /* at this point: name is non-empty, and values[0] through values[10] hold
       parsed fields from the line. */
    let const do_scale = [](u64 value, u64 multiplier) wontthrow -> Maybe<u64> {
      if (value > UINT64_MAX / multiplier) return None;

      return value * multiplier;
    };

    let const read_byte_count          = do_scale(values[2], 512);
    let const written_byte_count       = do_scale(values[6], 512);
    let const read_time_nanos          = do_scale(values[3], 1000000);
    let const write_time_nanos         = do_scale(values[7], 1000000);
    let const busy_time_nanos          = do_scale(values[9], 1000000);
    let const weighted_busy_time_nanos = do_scale(values[10], 1000000);
    u32 available_fields = static_cast<u32>(disk_io_field::ReadOperations) |
                           static_cast<u32>(disk_io_field::WriteOperations) |
                           static_cast<u32>(disk_io_field::QueueDepth);

    if (read_byte_count.has_value())
      available_fields |= static_cast<u32>(disk_io_field::ReadBytes);
    if (written_byte_count.has_value())
      available_fields |= static_cast<u32>(disk_io_field::WrittenBytes);
    if (read_time_nanos.has_value())
      available_fields |= static_cast<u32>(disk_io_field::ReadTime);
    if (write_time_nanos.has_value())
      available_fields |= static_cast<u32>(disk_io_field::WriteTime);
    if (busy_time_nanos.has_value())
      available_fields |= static_cast<u32>(disk_io_field::BusyTime);
    if (weighted_busy_time_nanos.has_value()) {
      available_fields |= static_cast<u32>(disk_io_field::WeightedBusyTime);
    }

    snapshot.disks.push(DiskIoStatus{
        String{allocator, name},
        read_byte_count.value_or(0),
        written_byte_count.value_or(0),
        values[0],
        values[4],
        read_time_nanos.value_or(0),
        write_time_nanos.value_or(0),
        busy_time_nanos.value_or(0),
        0,
        weighted_busy_time_nanos.value_or(0),
        values[8],
        0,
        0,
        0,
        0,
        available_fields,
    });
  }
#endif

  return snapshot;
}

fn
system_uptime_seconds() wontthrow -> Maybe<u64>
{
#if K_PLATFORM_IS K_APPLE
  struct timeval boot_time{};
  usize          boot_time_byte_count = sizeof(boot_time);
  int            name_mib[2]          = {CTL_KERN, KERN_BOOTTIME};

  if (::sysctl(name_mib, 2, &boot_time, &boot_time_byte_count, nullptr, 0) != 0)
    return None;
  if (boot_time.tv_sec <= 0) return None;

  let const now = ::time(nullptr);

  if (now <= boot_time.tv_sec) return None;

  return static_cast<u64>(now - boot_time.tv_sec);
#elif K_PLATFORM_IS K_LINUX
  char buffer[128];

  if (read_small_file("/proc/uptime", buffer, sizeof(buffer)) == 0) return None;

  return static_cast<u64>(strtoull(buffer, nullptr, 10));
#else

  return None;
#endif
}

fn
read_memory_status(MemoryStatus &status) wontthrow -> bool
{
#if K_PLATFORM_IS K_APPLE
  u64   memory_byte_count        = 0;
  usize memory_result_byte_count = sizeof(memory_byte_count);

  if (::sysctlbyname("hw.memsize", &memory_byte_count,
                     &memory_result_byte_count, nullptr, 0) != 0)
    return false;
  status.total_kib = memory_byte_count / 1024;
  status.available_fields |= static_cast<u32>(memory_status_field::Total);

  let const host_port = mach_host_self();
  vm_size_t page_byte_count = 0;

  defer { mach_port_deallocate(mach_task_self(), host_port); };

  if (host_page_size(host_port, &page_byte_count) != KERN_SUCCESS ||
      page_byte_count < 1024)
  {
    page_byte_count = 4096;
  }

  vm_statistics64_data_t vm_stats{};
  mach_msg_type_number_t vm_stats_count = HOST_VM_INFO64_COUNT;

  if (host_statistics64(host_port, HOST_VM_INFO64,
                        reinterpret_cast<host_info64_t>(&vm_stats),
                        &vm_stats_count) == KERN_SUCCESS)
  {
    let const page_kib = static_cast<u64>(page_byte_count) / 1024;

    status.free_kib      = static_cast<u64>(vm_stats.free_count) * page_kib;
    status.available_kib = (static_cast<u64>(vm_stats.free_count) +
                            static_cast<u64>(vm_stats.inactive_count) +
                            static_cast<u64>(vm_stats.purgeable_count)) *
                           page_kib;
    status.available_fields |= static_cast<u32>(memory_status_field::Free) |
                               static_cast<u32>(memory_status_field::Available);
  }

  struct xsw_usage swap{};
  usize            swap_length = sizeof(swap);

  if (::sysctlbyname("vm.swapusage", &swap, &swap_length, nullptr, 0) == 0) {
    status.swap_total_kib = swap.xsu_total / 1024;
    status.swap_free_kib  = swap.xsu_avail / 1024;
    status.available_fields |=
        static_cast<u32>(memory_status_field::SwapTotal) |
        static_cast<u32>(memory_status_field::SwapFree);
  }

  return true;
#elif K_PLATFORM_IS K_LINUX
  struct meminfo_field
  {
    StringView name;
    u64 MemoryStatus:: *field;
    memory_status_field availability;
  };

  static constexpr meminfo_field MEMINFO_FIELDS[] = {
      {"MemTotal",        &MemoryStatus::total_kib,             memory_status_field::Total   },
      {"MemFree",         &MemoryStatus::free_kib,              memory_status_field::Free    },
      {"MemAvailable",    &MemoryStatus::available_kib,
       memory_status_field::Available                                                        },
      {"SwapTotal",       &MemoryStatus::swap_total_kib,
       memory_status_field::SwapTotal                                                        },
      {"SwapFree",        &MemoryStatus::swap_free_kib,         memory_status_field::SwapFree},
      {"Buffers",         &MemoryStatus::buffer_kib,            memory_status_field::Buffers },
      {"Cached",          &MemoryStatus::cached_kib,            memory_status_field::Cached  },
      {"SReclaimable",    &MemoryStatus::reclaimable_slab_kib,
       memory_status_field::ReclaimableSlab                                                  },
      {"Shmem",           &MemoryStatus::shared_kib,            memory_status_field::Shared  },
      {"Slab",            &MemoryStatus::slab_kib,              memory_status_field::Slab    },
      {"Active",          &MemoryStatus::active_kib,            memory_status_field::Active  },
      {"Inactive",        &MemoryStatus::inactive_kib,          memory_status_field::Inactive},
      {"CommitLimit",     &MemoryStatus::commit_limit_kib,
       memory_status_field::CommitLimit                                                      },
      {"Committed_AS",    &MemoryStatus::committed_kib,
       memory_status_field::Committed                                                        },
      {"HugePages_Total", &MemoryStatus::huge_page_total_count,
       memory_status_field::HugePagesTotal                                                   },
      {"HugePages_Free",  &MemoryStatus::huge_page_free_count,
       memory_status_field::HugePagesFree                                                    },
  };

  char      buffer[8192];
  let const length = read_small_file("/proc/meminfo", buffer, sizeof(buffer));

  if (length == 0) return false;

  let const text     = StringView{buffer, length};
  usize     position = 0;

  while (position < text.length) {
    let const line           = each_line(text, position);
    let const colon_position = line.find_character(':');

    if (!colon_position.has_value()) continue;

    let const name = line.substring_of_length(0, *colon_position);

    for (let const &known : MEMINFO_FIELDS) {
      if (name != known.name) continue;

      if (let const parsed =
              leading_digits(line, *colon_position + 1).to<u64>();
          !parsed.is_error())
      {
        status.*known.field = parsed.value();
        status.available_fields |= static_cast<u32>(known.availability);
      }

      break;
    }
  }

  if (!status.has_field(memory_status_field::Available) &&
      status.has_field(memory_status_field::Free))
  {
    status.available_kib = status.free_kib;
  }

  return status.has_field(memory_status_field::Total);
#else
  unused(status);

  return false;
#endif
}

fn
read_swap_status(swap_status &status) wontthrow -> bool
{
#if K_PLATFORM_IS K_APPLE
  struct xsw_usage swap{};
  usize            swap_length = sizeof(swap);

  if (::sysctlbyname("vm.swapusage", &swap, &swap_length, nullptr, 0) != 0) {
    return false;
  }

  status.total_byte_count     = swap.xsu_total;
  status.used_byte_count      = swap.xsu_used;
  status.free_byte_count      = swap.xsu_avail;
  status.has_encryption_state = true;
  status.is_encrypted         = swap.xsu_encrypted != 0;

  let const host_port = mach_host_self();
  vm_size_t page_byte_count = 4096;

  defer { mach_port_deallocate(mach_task_self(), host_port); };

  unused(host_page_size(host_port, &page_byte_count));

  vm_statistics64_data_t vm_stats{};
  mach_msg_type_number_t vm_stats_count = HOST_VM_INFO64_COUNT;

  if (host_statistics64(host_port, HOST_VM_INFO64,
                        reinterpret_cast<host_info64_t>(&vm_stats),
                        &vm_stats_count) == KERN_SUCCESS)
  {
    status.input_byte_count =
        static_cast<u64>(vm_stats.swapins) * page_byte_count;
    status.output_byte_count =
        static_cast<u64>(vm_stats.swapouts) * page_byte_count;
    status.has_activity = true;
  }

  return true;
#elif K_PLATFORM_IS K_LINUX
  MemoryStatus memory{};

  if (!read_memory_status(memory)) return false;
  if (!memory.has_field(memory_status_field::SwapTotal) ||
      !memory.has_field(memory_status_field::SwapFree))
  {
    return false;
  }

  /* at this point: memory has the SwapTotal and SwapFree fields, so
     memory.swap_total_kib and memory.swap_free_kib are set. */
  status.total_byte_count = memory.swap_total_kib * 1024;
  status.free_byte_count  = memory.swap_free_kib * 1024;
  status.used_byte_count =
      status.total_byte_count > status.free_byte_count
          ? status.total_byte_count - status.free_byte_count
          : 0;

  char      buffer[16384];
  let const length = read_small_file("/proc/vmstat", buffer, sizeof(buffer));

  if (length == 0) return true;

  u64       input_page_count  = 0;
  u64       output_page_count = 0;
  let const text              = StringView{buffer, length};
  usize     position          = 0;

  while (position < text.length) {
    let const line = each_line(text, position);

    if (line.starts_with("pswpin ")) {
      if (let const parsed = leading_digits(line, 7).to<u64>();
          !parsed.is_error())
        input_page_count = parsed.value();
    } else if (line.starts_with("pswpout ")) {
      if (let const parsed = leading_digits(line, 8).to<u64>();
          !parsed.is_error())
        output_page_count = parsed.value();
    }
  }

  let const page_byte_count = ::sysconf(_SC_PAGESIZE);

  if (page_byte_count > 0) {
    status.input_byte_count =
        input_page_count * static_cast<u64>(page_byte_count);
    status.output_byte_count =
        output_page_count * static_cast<u64>(page_byte_count);
    status.has_activity = true;
  }

  return true;
#else
  unused(status);

  return false;
#endif
}

#if K_PLATFORM_IS K_LINUX
static fn
parse_linux_process_io_status(StringView         text,
                              process_io_status &status) wontthrow -> void
{
  struct io_field
  {
    StringView name;
    u64 process_io_status::*field;
  };
  static constexpr io_field FIELDS[] = {
      {"read_bytes:",  &process_io_status::read_byte_count      },
      {"write_bytes:", &process_io_status::written_byte_count   },
      {"syscr:",       &process_io_status::read_operation_count },
      {"syscw:",       &process_io_status::write_operation_count},
  };

  usize position = 0;

  while (position < text.length) {
    let const line = each_line(text, position);

    for (let const &known : FIELDS) {
      if (!line.starts_with(known.name)) continue;
      if (let const parsed = leading_digits(line, known.name.length).to<u64>();
          !parsed.is_error())
        status.*known.field = parsed.value();
      if (known.name == "syscr:" || known.name == "syscw:") {
        status.has_operation_counts = true;
      }

      break;
    }
  }
}
#endif

fn
read_process_io_status(i64 pid, process_io_status &status) wontthrow -> bool
{
#if K_PLATFORM_IS K_APPLE
  rusage_info_v2 usage{};

  if (::proc_pid_rusage(static_cast<int>(pid), RUSAGE_INFO_V2,
                        reinterpret_cast<rusage_info_t *>(&usage)) != 0)
  {
    return false;
  }

  status.read_byte_count    = usage.ri_diskio_bytesread;
  status.written_byte_count = usage.ri_diskio_byteswritten;

  return true;
#elif K_PLATFORM_IS K_LINUX
  char path[64];

  if (!format_proc_pid_path(path, pid, "/io")) return false;

  char      buffer[2048];
  let const length = read_small_file(path, buffer, sizeof(buffer));

  if (length == 0) return false;

  /* at this point: buffer holds length non-zero bytes read from the io file
     at path, and path was formatted for pid. */
  parse_linux_process_io_status(StringView{buffer, length}, status);

  return true;
#else
  unused(pid);
  unused(status);

  return false;
#endif
}

/* memory: statuses and availability hold one entry per process_ids element
           and belong to the caller. the Linux branch takes batch and results
           from statuses.allocator() and frees them on return. probes holds 64
           descriptors with 2 KiB buffers, about 128 KiB on the stack.
   time:   Linux opens one descriptor per pid and closes each after its batch
           read, so at most 64 descriptors are open. the work is O(P) opens and
           reads for P process_ids. other platforms call
           read_process_io_status() once per pid. */
fn
read_process_io_statuses(const ArrayList<i64>         &process_ids,
                         ArrayList<process_io_status> &statuses,
                         ArrayList<u8>                &availability) throws -> void
{
  statuses.clear();
  availability.clear();
  statuses.reserve(process_ids.count());
  availability.reserve(process_ids.count());

  for (usize index = 0; index < process_ids.count(); index++) {
    statuses.push({});
    availability.push(0);
  }

#if K_PLATFORM_IS K_LINUX
  constexpr usize PROCESS_IO_BATCH_COUNT = 64;
  struct process_io_probe
  {
    descriptor fd{KOSH_INVALID_FD};
    usize      process_position{0};
    char       bytes[2048]{};
  };

  process_io_probe probes[PROCESS_IO_BATCH_COUNT]{};
  usize            probe_count = 0;
  let              batch       = Batch{statuses.allocator()};
  let              results     = ArrayList<batch_result>{statuses.allocator()};

  batch.reserve(PROCESS_IO_BATCH_COUNT);
  results.reserve(PROCESS_IO_BATCH_COUNT);

  let const do_flush_probes = [&]() throws -> void {
    batch.clear();

    for (usize index = 0; index < probe_count; index++) {
      batch.add(BatchOperation::read(probes[index].fd, probes[index].bytes,
                                     sizeof(probes[index].bytes)));
    }

    batch.execute(results);

    for (usize index = 0; index < probe_count; index++) {
      let const &result = results[index];

      if (result.error_number == 0 && result.transferred_byte_count != 0) {
        let const process_position = probes[index].process_position;

        parse_linux_process_io_status(
            StringView{probes[index].bytes, result.transferred_byte_count},
            statuses[process_position]);
        availability[process_position] = 1;
      }

      unused(close_fd(probes[index].fd));
    }

    probe_count = 0;
  };

  for (usize process_position = 0; process_position < process_ids.count();
       process_position++)
  {
    char path[64];

    if (!format_proc_pid_path(path, process_ids[process_position], "/io")) {
      continue;
    }

    let const opened = open_file_descriptor(path, file_open_mode::Read);

    if (!opened.has_value()) continue;

    probes[probe_count].fd               = *opened;
    probes[probe_count].process_position = process_position;
    probe_count++;
    if (probe_count == PROCESS_IO_BATCH_COUNT) do_flush_probes();
  }

  if (probe_count != 0) do_flush_probes();
#else

  for (usize index = 0; index < process_ids.count(); index++) {
    availability[index] =
        read_process_io_status(process_ids[index], statuses[index]) ? 1 : 0;
  }
#endif
}

fn
processor_model_name(Allocator allocator) throws -> Maybe<String>
{
#if K_PLATFORM_IS K_APPLE
  usize name_length = 0;

  if (::sysctlbyname("machdep.cpu.brand_string", nullptr, &name_length, nullptr,
                     0) != 0 ||
      name_length == 0)
  {
    return None;
  }

  ArrayList<char> buffer{allocator};

  buffer.reserve(name_length + 1);
  if (::sysctlbyname("machdep.cpu.brand_string", buffer.begin(), &name_length,
                     nullptr, 0) != 0)
    return None;

  buffer.begin()[name_length] = '\0';

  return String{allocator, StringView{buffer.begin()}};
#elif K_PLATFORM_IS K_LINUX
  static constexpr StringView KNOWN_KEYS[] = {
      "model name", "Model name", "Hardware", "cpu model", "Processor"};
  char      buffer[16384];
  let const length = read_small_file("/proc/cpuinfo", buffer, sizeof(buffer));

  if (length == 0) return None;

  let const text     = StringView{buffer, length};
  usize     position = 0;

  while (position < text.length) {
    let const line           = each_line(text, position);
    let const colon_position = line.find_character(':');

    if (!colon_position.has_value()) continue;

    let name = line.substring_of_length(0, *colon_position);

    while (!name.is_empty() &&
           (name[name.length - 1] == ' ' || name[name.length - 1] == '\t'))
    {
      name = name.substring_of_length(0, name.length - 1);
    }

    bool is_known = false;

    for (let const &known : KNOWN_KEYS) {
      if (name != known) continue;

      is_known = true;
      break;
    }

    if (!is_known) continue;

    let value = line.substring(*colon_position + 1);

    while (!value.is_empty() && (value[0] == ' ' || value[0] == '\t')) {
      value = value.substring(1);
    }

    if (value.is_empty()) continue;

    return String{allocator, value};
  }

  return None;
#else
  unused(allocator);

  return None;
#endif
}

#if K_PLATFORM_IS(K_APPLE | K_LINUX)

static pure fn
open_flags_access(int open_flags) wontthrow -> char
{
  switch (open_flags & O_ACCMODE) {
  case O_RDONLY: return 'r';
  case O_WRONLY: return 'w';
  default:       break;
  }

  return 'u';
}

#endif

fn
has_process_open_file_listing() wontthrow -> bool
{
#if K_PLATFORM_IS(K_APPLE | K_LINUX)

  return true;
#else

  return false;
#endif
}

fn
list_process_open_files(i64                      pid,
                        Allocator                allocator,
                        process_open_file_detail detail) throws
    -> ArrayList<process_open_file>
{
  ArrayList<process_open_file> files{allocator};

  let const do_push = [&files,
                       allocator](StringView path, i64 descriptor_number,
                                  u64 size, u64 file_id, u64 offset, u32 mode,
                                  process_file_use use, char access,
                                  bool is_deleted) throws -> void {
    if (path.is_empty()) return;

    files.push(process_open_file{
        String{allocator, path},
        descriptor_number, size, file_id, offset, mode,
        use, access, is_deleted, false
    });
  };

#if K_PLATFORM_IS K_APPLE
  if (detail == process_open_file_detail::IncludeMappings) {
    files.push(process_open_file{
        String{allocator, "[inaccessible]"},
        -1, 0, 0, 0, 0,
        process_file_use::Mapped, 'u', false, true
    });
  }

  let const                 process_id = static_cast<pid_t>(pid);
  struct proc_vnodepathinfo vnode_paths{};

  if (::proc_pidinfo(process_id, PROC_PIDVNODEPATHINFO, 0, &vnode_paths,
                     sizeof(vnode_paths)) == sizeof(vnode_paths))
  {
    do_push(StringView{vnode_paths.pvi_cdir.vip_path}, -1, 0,
            static_cast<u64>(vnode_paths.pvi_cdir.vip_vi.vi_stat.vst_ino), 0,
            vnode_paths.pvi_cdir.vip_vi.vi_stat.vst_mode, process_file_use::Cwd,
            'r', false);
    do_push(StringView{vnode_paths.pvi_rdir.vip_path}, -1, 0,
            static_cast<u64>(vnode_paths.pvi_rdir.vip_vi.vi_stat.vst_ino), 0,
            vnode_paths.pvi_rdir.vip_vi.vi_stat.vst_mode,
            process_file_use::Root, 'r', false);
  }

  char executable_path[PROC_PIDPATHINFO_MAXSIZE];

  if (::proc_pidpath(process_id, executable_path, sizeof(executable_path)) > 0)
    do_push(StringView{executable_path}, -1, 0, 0, 0, 0,
            process_file_use::Executable, 'r', false);

  let descriptor_byte_count =
      ::proc_pidinfo(process_id, PROC_PIDLISTFDS, 0, nullptr, 0);

  if (descriptor_byte_count <= 0) return files;

  ArrayList<struct proc_fdinfo> descriptors{allocator};

  descriptors.reserve(static_cast<usize>(descriptor_byte_count) /
                      sizeof(struct proc_fdinfo));
  descriptor_byte_count =
      ::proc_pidinfo(process_id, PROC_PIDLISTFDS, 0, descriptors.begin(),
                     descriptor_byte_count);
  if (descriptor_byte_count <= 0) return files;

  let const descriptor_count =
      static_cast<usize>(descriptor_byte_count) / sizeof(struct proc_fdinfo);

  for (usize descriptor_position = 0; descriptor_position < descriptor_count;
       descriptor_position++)
  {
    let const &descriptor        = descriptors.begin()[descriptor_position];
    let const  descriptor_number = static_cast<i64>(descriptor.proc_fd);

    switch (descriptor.proc_fdtype) {
    case PROX_FDTYPE_VNODE: {
      struct vnode_fdinfowithpath vnode{};

      if (::proc_pidfdinfo(process_id, descriptor.proc_fd,
                           PROC_PIDFDVNODEPATHINFO, &vnode,
                           sizeof(vnode)) != sizeof(vnode))
        break;

      do_push(StringView{vnode.pvip.vip_path}, descriptor_number,
              static_cast<u64>(vnode.pvip.vip_vi.vi_stat.vst_size),
              static_cast<u64>(vnode.pvip.vip_vi.vi_stat.vst_ino), 0,
              vnode.pvip.vip_vi.vi_stat.vst_mode, process_file_use::File,
              open_flags_access(vnode.pfi.fi_openflags), false);
      break;
    }

    case PROX_FDTYPE_SOCKET:
      do_push("[socket]", descriptor_number, 0, 0, 0, 0, process_file_use::File,
              'u', false);
      break;

    case PROX_FDTYPE_PIPE:
      do_push("[pipe]", descriptor_number, 0, 0, 0, 0, process_file_use::File,
              'u', false);
      break;

    default:
      do_push("[other]", descriptor_number, 0, 0, 0, 0, process_file_use::File,
              'u', false);
      break;
    }
  }

  return files;
#elif K_PLATFORM_IS K_LINUX
  char process_path[64];

  if (!format_proc_pid_path(process_path, pid, "")) return files;

  struct named_reference
  {
    StringView       name;
    process_file_use use;
  };

  static constexpr named_reference REFERENCES[] = {
      {"cwd",  process_file_use::Cwd       },
      {"root", process_file_use::Root      },
      {"exe",  process_file_use::Executable},
  };

  for (let const &reference : REFERENCES) {
    let const reference_path = String{heap_allocator(), process_path} + "/" +
                               String{heap_allocator(), reference.name};
    let const target = read_symlink(reference_path.view(), allocator);

    if (!target.has_value()) continue;

    constexpr StringView DELETED_SUFFIX = " (deleted)";
    let                  path           = target->view();
    let const            is_deleted =
        path.length >= DELETED_SUFFIX.length &&
        path.substring(path.length - DELETED_SUFFIX.length) == DELETED_SUFFIX;

    if (is_deleted)
      path = path.substring_of_length(0, path.length - DELETED_SUFFIX.length);
    do_push(path, -1, 0, 0, 0, 0, reference.use, 'r', is_deleted);
  }

  if (detail == process_open_file_detail::IncludeMappings) {
    bool did_read_mappings = false;
    let  maps_path         = String{allocator, process_path};

    maps_path += "/maps";
    if (let maps_descriptor =
            open_file_descriptor(maps_path.view(), file_open_mode::Read);
        maps_descriptor.has_value())
    {
      defer { close_fd(*maps_descriptor); };

      if (let maps = read_fd_to_string(*maps_descriptor, allocator);
          maps.has_value())
      {
        did_read_mappings   = true;
        usize line_position = 0;

        while (line_position < maps->length()) {
          let const line           = each_line(maps->view(), line_position);
          usize     field_position = 0;
          u64       file_id        = 0;
          bool      is_valid       = true;

          for (usize field_index = 0; field_index < 5; field_index++) {
            while (
                field_position < line.length &&
                (line[field_position] == ' ' || line[field_position] == '\t'))
            {
              field_position++;
            }

            let const field_start = field_position;

            while (field_position < line.length &&
                   line[field_position] != ' ' && line[field_position] != '\t')
            {
              field_position++;
            }

            if (field_start == field_position) {
              is_valid = false;
              break;
            }

            if (field_index == 4) {
              let const parsed =
                  line.substring_of_length(field_start,
                                           field_position - field_start)
                      .to<u64>();

              if (parsed.is_error()) {
                is_valid = false;
                break;
              }
              file_id = parsed.value();
            }
          }

          if (!is_valid) continue;

          while (field_position < line.length &&
                 (line[field_position] == ' ' || line[field_position] == '\t'))
          {
            field_position++;
          }

          if (field_position == line.length) continue;

          let path = line.substring(field_position);

          if (path[0] == '[') continue;

          constexpr StringView DELETED_SUFFIX = " (deleted)";
          let const            is_deleted =
              path.length >= DELETED_SUFFIX.length &&
              path.substring(path.length - DELETED_SUFFIX.length) ==
                  DELETED_SUFFIX;

          if (is_deleted)
            path = path.substring_of_length(0, path.length -
                                                   DELETED_SUFFIX.length);

          bool is_duplicate = false;

          for (let const &file : files) {
            if (file.use == process_file_use::Mapped &&
                file.file_id == file_id && file.path.view() == path)
            {
              is_duplicate = true;
              break;
            }
          }

          if (is_duplicate) continue;

          do_push(path, -1, 0, file_id, 0, 0, process_file_use::Mapped, 'r',
                  is_deleted);
        }
      }
    }

    if (!did_read_mappings) {
      files.push(process_open_file{
          String{allocator, "[inaccessible]"},
          -1, 0, 0, 0, 0,
          process_file_use::Mapped, 'u', false, true
      });
    }
  }

  let const descriptor_root = String{heap_allocator(), process_path} + "/fd";
  DIR      *descriptor_directory = ::opendir(descriptor_root.c_str());

  if (descriptor_directory == nullptr) {
    if (errno == EACCES || errno == EPERM) {
      files.push(process_open_file{
          String{allocator, "[inaccessible]"},
          -1, 0, 0, 0, 0,
          process_file_use::File, 'u', false, true
      });
    }

    return files;
  }

  /* at this point: descriptor_directory is an open DIR for
     descriptor_root, and the defer below closes it on return. */
  defer { ::closedir(descriptor_directory); };

  let const descriptor_directory_fd = ::dirfd(descriptor_directory);

  for (struct dirent *entry = ::readdir(descriptor_directory); entry != nullptr;
       entry                = ::readdir(descriptor_directory))
  {
    let const name = StringView{entry->d_name};

    if (name.is_empty() || !name.is_all_decimal_digits()) {
      continue;
    }

    let const parsed_number = name.to<i64>();

    if (parsed_number.is_error()) continue;

    let const link_path =
        descriptor_root + "/" + String{heap_allocator(), name};
    let const target = read_symlink(link_path.view(), allocator);

    if (!target.has_value()) continue;

    struct stat descriptor_status{};
    u64         size    = 0;
    u64         file_id = 0;

    if (::fstatat(descriptor_directory_fd, entry->d_name, &descriptor_status,
                  0) == 0)
    {
      size    = static_cast<u64>(descriptor_status.st_size);
      file_id = static_cast<u64>(descriptor_status.st_ino);
    }

    char  access = 'u';
    u64   offset = 0;
    char  info_buffer[512];
    usize info_length = 0;

    if (detail != process_open_file_detail::PathsOnly) {
      let const info_path = String{heap_allocator(), process_path} +
                            "/fdinfo/" + String{heap_allocator(), name};

      info_length =
          read_small_file(info_path.c_str(), info_buffer, sizeof(info_buffer));
    }

    if (info_length != 0) {
      let const info_text     = StringView{info_buffer};
      usize     info_position = 0;

      while (info_position < info_text.length) {
        let const line = each_line(info_text, info_position);

        if (line.length >= 4 &&
            line.substring_of_length(0, 4) == StringView{"pos:"})
        {
          let const parsed = line.substring(4).to<u64>();

          if (!parsed.is_error()) offset = parsed.value();
          continue;
        }

        if (line.length < 6 ||
            line.substring_of_length(0, 6) != StringView{"flags:"})
        {
          continue;
        }

        let const flags = strtol(line.data + 6, nullptr, 8);

        access = open_flags_access(static_cast<int>(flags));

        break;
      }
    }

    let const deleted_suffix = StringView{" (deleted)"};
    let const is_deleted =
        target->view().length >= deleted_suffix.length &&
        target->view().substring(target->view().length -
                                 deleted_suffix.length) == deleted_suffix;
    let const mode = descriptor_status.st_mode;

    do_push(target->view(), parsed_number.value(), size, file_id, offset, mode,
            process_file_use::File, access, is_deleted);
  }

  return files;
#else
  unused(pid);
  unused(detail);

  return files;
#endif
}

constexpr f64 FILE_WATCHER_SLICE_SECONDS = 0.1;

/* fills child_ids with the process ids of every child of this process, zombies
   included, and returns false when the system cannot list them. */
static fn
list_child_process_ids(ArrayList<pid_t> &child_ids) throws -> bool
{
#if K_PLATFORM_IS K_LINUX
  let path = String{heap_allocator(), "/proc/self/task/"};

  path.append(String::from(static_cast<i64>(getpid()), heap_allocator()));
  path.append("/children");

  let const contents = Path{path.view()}.read_entire_file();

  if (!contents.has_value()) return false;

  let const text     = contents->view();
  usize     position = 0;

  loop {
    let const word = text.next_ascii_whitespace_word(position);

    if (word.is_empty()) break;

    let const parsed = word.to<i64>();

    if (!parsed.is_error()) child_ids.push(static_cast<pid_t>(parsed.value()));
  }

  return true;
#else
  unused(child_ids);

  return false;
#endif
}

fn
FileWatcher::reports_child_changes() const wontthrow -> bool
{
#if K_PLATFORM_IS K_LINUX
  return m_descriptor != KOSH_INVALID_FD && !m_has_failed_watch;
#else
  return false;
#endif
}

FileWatcher::FileWatcher() wontthrow
{
#if K_PLATFORM_IS K_LINUX
  m_descriptor = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
#elif K_PLATFORM_IS(K_APPLE | K_FREEBSD)
  m_descriptor = kqueue();
  if (m_descriptor != KOSH_INVALID_FD) fcntl(m_descriptor, F_SETFD, FD_CLOEXEC);
#endif
}

FileWatcher::~FileWatcher()
{
  for (let const watched : m_watched_descriptors) {
    if (watched != KOSH_INVALID_FD) close_fd(watched);
  }

  if (m_descriptor != KOSH_INVALID_FD) close_fd(m_descriptor);
}

/* memory: no heap allocation on Linux. the two paths sit in PATH_MAX stack
           buffers. BSD and macOS copy a new path into m_watched_paths, which
           owns the copy until the watcher is destroyed.
   time:   two inotify_add_watch() calls on Linux. BSD and macOS scan
           m_watched_paths in O(W) for W watched paths, then one open() and
           one kevent() per side. */
fn
FileWatcher::watch(StringView path) wontthrow -> void
{
#if K_PLATFORM_IS(K_LINUX | K_APPLE | K_FREEBSD)
  if (m_descriptor == KOSH_INVALID_FD || path.length == 0 ||
      path.length >= PATH_MAX)
  {
    return;
  }

  /* at this point: m_descriptor is valid, and path is non-empty and shorter
     than PATH_MAX, so the copies below fit in the PATH_MAX buffers. */

  char file_path[PATH_MAX];

  memcpy(file_path, path.data, path.length);
  file_path[path.length] = '\0';

  char      directory_path[PATH_MAX];
  let const slash = path.find_last_character('/');

  if (!slash.has_value()) {
    directory_path[0] = '.';
    directory_path[1] = '\0';
  } else {
    let const directory_length = *slash == 0 ? usize{1} : *slash;

    memcpy(directory_path, path.data, directory_length);
    directory_path[directory_length] = '\0';
  }

#if K_PLATFORM_IS K_LINUX
  if (inotify_add_watch(m_descriptor, file_path,
                        IN_MASK_ADD | IN_MODIFY | IN_ATTRIB | IN_DELETE_SELF |
                            IN_MOVE_SELF | IN_CREATE | IN_DELETE |
                            IN_MOVED_FROM | IN_MOVED_TO) < 0)
  {
    LOG(Info, "watching '%s' failed: %s", file_path, strerror(errno));
    if (errno != ENOENT && errno != ENOTDIR) m_has_failed_watch = true;
  }

  struct stat watched_status{};
  let const   is_directory =
      stat(file_path, &watched_status) == 0 && S_ISDIR(watched_status.st_mode);
  let const entry_mask = is_directory ? 0u : IN_MODIFY | IN_ATTRIB;

  if (inotify_add_watch(m_descriptor, directory_path,
                        IN_MASK_ADD | entry_mask | IN_CREATE | IN_DELETE |
                            IN_MOVED_FROM | IN_MOVED_TO) < 0)
  {
    m_has_failed_watch = true;
    LOG(Info, "watching '%s' failed: %s", directory_path, strerror(errno));
  }
#else
  usize slot = 0;

  while (slot < m_watched_paths.count() && m_watched_paths[slot].view() != path)
  {
    slot++;
  }

  if (slot == m_watched_paths.count()) {
    m_watched_paths.push_managed(path);
    m_watched_descriptors.push(KOSH_INVALID_FD);
    m_watched_descriptors.push(KOSH_INVALID_FD);
  }

  const char *const watched_paths[2] = {file_path, directory_path};

  for (usize side = 0; side < 2; side++) {
    let &stored = m_watched_descriptors[slot * 2 + side];

    if (stored != KOSH_INVALID_FD) {
      close_fd(stored);
      stored = KOSH_INVALID_FD;
    }

#if K_PLATFORM_IS K_APPLE
    let const watched = open(watched_paths[side], O_EVTONLY | O_CLOEXEC);
#else
    let const watched = open(watched_paths[side], O_RDONLY | O_CLOEXEC);
#endif

    if (watched == KOSH_INVALID_FD) continue;

    struct kevent change;

    EV_SET(&change, static_cast<uintptr_t>(watched), EVFILT_VNODE,
           EV_ADD | EV_CLEAR,
           NOTE_WRITE | NOTE_EXTEND | NOTE_DELETE | NOTE_RENAME | NOTE_ATTRIB |
               NOTE_LINK | NOTE_REVOKE,
           0, nullptr);

    if (kevent(m_descriptor, &change, 1, nullptr, 0, nullptr) != 0) {
      close_fd(watched);
      continue;
    }

    stored = watched;
  }
#endif
#else
  unused(path);
#endif
}

/* memory: no heap allocation. the Linux read buffer is a 4096-byte stack
           array.
   time:   each wait lasts at most FILE_WATCHER_SLICE_SECONDS. Linux
           delegates polling to wait_for_fd_readable() and drains queued events
           with repeated 4096-byte read() calls before returning true. BSD and
           macOS return after kevent() reports an event. */
fn
FileWatcher::wait(f64 timeout_seconds) wontthrow -> bool
{
  f64 remaining_seconds = timeout_seconds;

  while (remaining_seconds > 0.0 && !INTERRUPT_REQUESTED) {
    let const slice_seconds = remaining_seconds < FILE_WATCHER_SLICE_SECONDS
                                  ? remaining_seconds
                                  : FILE_WATCHER_SLICE_SECONDS;

    remaining_seconds -= slice_seconds;
    if (m_descriptor == KOSH_INVALID_FD) {
      sleep_for_seconds(slice_seconds);
      continue;
    }

    /* at this point: m_descriptor is valid, and slice_seconds is positive and
       at most FILE_WATCHER_SLICE_SECONDS, since remaining_seconds was positive
       when the loop condition held. */
#if K_PLATFORM_IS K_LINUX
    if (wait_for_fd_readable(m_descriptor,
                             static_cast<i64>(slice_seconds * 1e9) + 1) <= 0)
    {
      continue;
    }

    char events[4096];

    while (read(m_descriptor, events, sizeof(events)) > 0) {}

    return true;
#elif K_PLATFORM_IS(K_APPLE | K_FREEBSD)
    struct timespec timeout;

    timeout.tv_sec  = static_cast<time_t>(slice_seconds);
    timeout.tv_nsec = static_cast<long>(
        (slice_seconds - static_cast<f64>(timeout.tv_sec)) * 1e9);

    struct kevent event;

    if (kevent(m_descriptor, nullptr, 0, &event, 1, &timeout) > 0) return true;
#else
    sleep_for_seconds(slice_seconds);
#endif
  }

  return false;
}

} /* namespace os */
} /* namespace koshka */
