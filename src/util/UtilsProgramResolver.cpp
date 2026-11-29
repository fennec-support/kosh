/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the shared PATH resolver and directory indexes. It
 * owns cached listings, directory identity aliases, remembered command paths,
 * completion indexes, PATH invalidation, and executable search. Command lookup
 * and completion share this unit because both consume the same directory
 * cache and ProgramResolver state.
 */

#include "../Builtin.hpp"
#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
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

struct cached_directory_listing
{
  u64                             device_id{0};
  u64                             file_id{0};
  i64                             modification_time{0};
  u32                             modification_nanoseconds{0};
  i64                             change_time{0};
  u32                             change_nanoseconds{0};
  u64                             size_byte_count{0};
  u64                             generation{0};
  usize                           alias_count{0};
  bool                            has_file_identity{false};
  bool                            is_sorted{false};
  ArrayList<Path::DirectoryChild> entries{heap_allocator()};
};

struct cached_directory_alias
{
  usize listing_position{0};
  u64   validation_epoch{0};
  u64   observed_generation{0};
};

static StringMap<cached_directory_alias> DIR_LISTING_ALIASES{heap_allocator()};
static StringMap<usize> DIR_LISTING_IDENTITIES{heap_allocator()};
static ArrayList<cached_directory_listing> DIR_LISTINGS{heap_allocator()};
static ArrayList<usize> FREE_DIR_LISTING_POSITIONS{heap_allocator()};
static u64              DIRECTORY_VALIDATION_EPOCH   = 0;
static u64              DIRECTORY_LISTING_GENERATION = 0;
#if !defined NDEBUG
static usize DEBUG_DIRECTORY_STAT_COUNT = 0;
static usize DEBUG_DIRECTORY_READ_COUNT = 0;
#endif

static fn
clear_directory_listing_cache() throws -> void
{
  DIR_LISTING_ALIASES.clear();
  DIR_LISTING_IDENTITIES.clear();
  DIR_LISTINGS.clear();
  FREE_DIR_LISTING_POSITIONS.clear();
}

fn
ProgramResolver::cache_resolved_path(StringView            name,
                                     const Path           &full_path,
                                     os::program_extension extension,
                                     ProgramPathKind       kind) throws
    -> void
{
  let &entry = mutable_execution_cache().get_or_create(name, CacheEntry{});

  for (usize position = 0; position < entry.paths.count(); position++) {
    let &cached = entry.paths[position];

    if (cached.extension != extension) continue;
    cached.path = full_path;
    if (kind == ProgramPathKind::Bare) entry.bare_path_position = position;

    return;
  }

  if (kind == ProgramPathKind::Bare) {
    entry.bare_path_position = entry.paths.count();
  }

  entry.paths.push({full_path, extension});
}

pure fn
ProgramResolver::find_cached_program_path(
    const CacheEntry     &entry,
    os::program_extension wanted_extension) const wontthrow -> const Path *
{
  if (wanted_extension == os::program_extension::None) {
    if (!entry.bare_path_position.has_value()) return nullptr;

    return &entry.paths[*entry.bare_path_position].path;
  }

  for (let const &cached : entry.paths) {
    if (cached.extension != wanted_extension) continue;

    return &cached.path;
  }

  return nullptr;
}

static fn
directory_identity_key(u64 device_id, u64 file_id) throws -> String
{
  let key = String{heap_allocator()};

  key.append(StringView{reinterpret_cast<const char *>(&device_id),
                        sizeof(device_id)});
  key.append(
      StringView{reinterpret_cast<const char *>(&file_id), sizeof(file_id)});

  return key;
}

static fn
release_directory_listing_alias(usize position) throws -> void
{
  let &listing = DIR_LISTINGS[position];

  ASSERT(listing.alias_count > 0);
  listing.alias_count--;
  if (listing.alias_count != 0) return;

  if (listing.has_file_identity) {
    let const key = directory_identity_key(listing.device_id, listing.file_id);

    DIR_LISTING_IDENTITIES.erase(key.view());
  }

  listing = cached_directory_listing{};
  FREE_DIR_LISTING_POSITIONS.push(position);
}

static fn
set_directory_listing_alias(StringView key, usize position) throws
    -> void
{
  let existing = DIR_LISTING_ALIASES.find(key);

  if (existing.has_value() && existing->listing_position == position) {
    existing->validation_epoch    = DIRECTORY_VALIDATION_EPOCH;
    existing->observed_generation = DIR_LISTINGS[position].generation;

    return;
  }

  if (existing.has_value())
    release_directory_listing_alias(existing->listing_position);
  DIR_LISTINGS[position].alias_count++;
  DIR_LISTING_ALIASES.set(
      key, cached_directory_alias{position, DIRECTORY_VALIDATION_EPOCH,
                                  DIR_LISTINGS[position].generation});
}

static fn
allocate_directory_listing_position() throws -> usize
{
  if (!FREE_DIR_LISTING_POSITIONS.is_empty()) {
    let const position = FREE_DIR_LISTING_POSITIONS.back();

    FREE_DIR_LISTING_POSITIONS.pop_back();

    return position;
  }

  let const position = DIR_LISTINGS.count();

  DIR_LISTINGS.push({});

  return position;
}

static pure fn
directory_entry_folded_name_is_less(StringView left, StringView right) wontthrow
    -> bool
{
  let const shared_length =
      left.length < right.length ? left.length : right.length;

  for (usize position = 0; position < shared_length; position++) {
    let const left_byte  = ascii_to_lower(left[position]);
    let const right_byte = ascii_to_lower(right[position]);

    if (left_byte != right_byte) return left_byte < right_byte;
  }

  return left.length < right.length;
}

static pure fn
directory_entry_name_is_less(StringView left, StringView right)
    wontthrow -> bool
{
  if (directory_entry_folded_name_is_less(left, right)) return true;
  if (directory_entry_folded_name_is_less(right, left)) return false;

  return left < right;
}

pure fn
directory_entry_name_lower_bound(const ArrayList<Path::DirectoryChild> &entries,
                                 StringView name) wontthrow -> usize
{
  usize lower = 0;
  usize upper = entries.count();

  while (lower < upper) {
    let const middle = lower + (upper - lower) / 2;

    if (directory_entry_folded_name_is_less(entries[middle].name.view(), name))
      lower = middle + 1;
    else
      upper = middle;
  }

  return lower;
}

pure fn
directory_entry_name_has_casefold_prefix(StringView name,
                                         StringView prefix) wontthrow -> bool
{
  return starts_with_ascii_ignoring_case(name, prefix);
}

static fn
apply_directory_listing_order(cached_directory_listing &listing,
                              directory_listing_order   order) throws
    -> const ArrayList<Path::DirectoryChild> *
{
  if (order == directory_listing_order::FoldedName && !listing.is_sorted) {
    listing.entries.sort([](const Path::DirectoryChild &left,
                            const Path::DirectoryChild &right) {
      return directory_entry_name_is_less(left.name.view(), right.name.view());
    });

    listing.is_sorted = true;
  }

  return &listing.entries;
}

static fn
read_directory_cached_after_status(const Path             &directory,
                                   const os::file_status  &status,
                                   bool                    has_status,
                                   directory_listing_order order) throws
    -> const ArrayList<Path::DirectoryChild> *
{
  let const key               = directory.view();
  let       physical_position = Maybe<usize>{};

  if (has_status && status.has_file_identity) {
    let const identity_key =
        directory_identity_key(status.device_id, status.file_id);

    if (let const position = DIR_LISTING_IDENTITIES.find(identity_key.view());
        position.has_value())
      physical_position = *position.value();
  }

  if (physical_position.has_value()) {
    let &cached = DIR_LISTINGS[*physical_position];

    if (cached.modification_time == status.modification_time &&
        cached.modification_nanoseconds == status.modification_nanoseconds &&
        cached.change_time == status.change_time &&
        cached.change_nanoseconds == status.change_nanoseconds &&
        cached.size_byte_count == status.size)
    {
      set_directory_listing_alias(key, *physical_position);

      return apply_directory_listing_order(cached, order);
    }
  }

#if !defined NDEBUG
  DEBUG_DIRECTORY_READ_COUNT++;
#endif
  let entries = Path::read_directory_typed(directory);

  if (!entries.has_value()) {
    if (let alias = DIR_LISTING_ALIASES.find(key); alias.has_value()) {
      let const position = alias->listing_position;
      DIR_LISTING_ALIASES.erase(key);
      release_directory_listing_alias(position);
    }
    return nullptr;
  }

  /* at this point: entries holds the listing of directory, and no cached
     listing matches the stat of directory. */
  usize unknown_count = 0;

  for (let const &child : *entries)
    if (child.kind == Path::EntryKind::Unknown) unknown_count++;

  if (unknown_count != 0) {
    constexpr usize UNKNOWN_STAT_WAVE_COUNT = 512;
    let const       wave_capacity = unknown_count < UNKNOWN_STAT_WAVE_COUNT
                                        ? unknown_count
                                        : UNKNOWN_STAT_WAVE_COUNT;
    let             unknown_paths = ArrayList<Path>{heap_allocator()};
    let unknown_statuses = ArrayList<os::file_status>{heap_allocator()};
    let unknown_indices  = ArrayList<usize>{heap_allocator()};
    let batch            = os::Batch{heap_allocator()};

    unknown_paths.reserve(wave_capacity);
    unknown_statuses.reserve(wave_capacity);
    unknown_indices.reserve(wave_capacity);
    batch.reserve(wave_capacity);

    let do_resolve_wave = [&]() {
      if (unknown_indices.is_empty()) return;

      batch.clear();

      for (usize index = 0; index < unknown_indices.count(); index++)
        batch.add(os::BatchOperation::stat(unknown_paths[index],
                                           unknown_statuses[index]));

      let const results = batch.execute();

      for (usize index = 0; index < unknown_indices.count(); index++) {
        let &kind = (*entries)[unknown_indices[index]].kind;

        if (results[index].error_number != 0) {
          kind = Path::EntryKind::Other;
          continue;
        }

        switch (os::file_type_letter(unknown_statuses[index].mode)) {
        case 'd': kind = Path::EntryKind::Directory; break;

        case '-': kind = Path::EntryKind::Regular; break;

        default: kind = Path::EntryKind::Other; break;
        }
      }

      batch.clear();
      unknown_paths.clear();
      unknown_statuses.clear();
      unknown_indices.clear();
    };

    for (usize index = 0; index < entries->count(); index++) {
      let const &child = (*entries)[index];

      if (child.kind != Path::EntryKind::Unknown) continue;

      let full_path = directory.clone();

      full_path.append(child.name.view());
      unknown_paths.push(steal(full_path));
      unknown_statuses.push({});
      unknown_indices.push(index);
      if (unknown_indices.count() == UNKNOWN_STAT_WAVE_COUNT) do_resolve_wave();
    }

    do_resolve_wave();
  }

  cached_directory_listing fresh{};

  fresh.device_id         = has_status ? status.device_id : 0;
  fresh.file_id           = has_status ? status.file_id : 0;
  fresh.modification_time = has_status ? status.modification_time : 0;
  fresh.modification_nanoseconds =
      has_status ? status.modification_nanoseconds : 0;
  fresh.change_time        = has_status ? status.change_time : 0;
  fresh.change_nanoseconds = has_status ? status.change_nanoseconds : 0;
  fresh.size_byte_count    = has_status ? status.size : 0;
  fresh.generation         = ++DIRECTORY_LISTING_GENERATION;
  fresh.has_file_identity  = has_status && status.has_file_identity;
  fresh.entries            = steal(*entries);
  if (physical_position.has_value()) {
    fresh.alias_count = DIR_LISTINGS[*physical_position].alias_count;
    DIR_LISTINGS[*physical_position] = steal(fresh);
  } else {
    physical_position                = allocate_directory_listing_position();
    DIR_LISTINGS[*physical_position] = steal(fresh);
    if (DIR_LISTINGS[*physical_position].has_file_identity) {
      let const identity_key =
          directory_identity_key(DIR_LISTINGS[*physical_position].device_id,
                                 DIR_LISTINGS[*physical_position].file_id);

      DIR_LISTING_IDENTITIES.set(identity_key.view(), *physical_position);
    }
  }

  set_directory_listing_alias(key, *physical_position);

  return apply_directory_listing_order(DIR_LISTINGS[*physical_position], order);
}

fn
read_directory_cached(const Path             &directory,
                      directory_validation    validation,
                      directory_listing_order order) throws
    -> const ArrayList<Path::DirectoryChild> *
{
  let const key   = directory.view();
  let       alias = DIR_LISTING_ALIASES.find(key);

  if (validation == directory_validation::IndexOnly) {
    if (!alias.has_value() ||
        alias->observed_generation !=
            DIR_LISTINGS[alias->listing_position].generation)
    {
      return nullptr;
    }

    return apply_directory_listing_order(DIR_LISTINGS[alias->listing_position],
                                         order);
  }

  if (validation == directory_validation::Cached && alias.has_value() &&
      alias->validation_epoch == DIRECTORY_VALIDATION_EPOCH &&
      alias->observed_generation ==
          DIR_LISTINGS[alias->listing_position].generation)
  {
    return apply_directory_listing_order(DIR_LISTINGS[alias->listing_position],
                                         order);
  }

#if !defined NDEBUG
  DEBUG_DIRECTORY_STAT_COUNT++;
#endif
  os::file_status status{};
  let const       has_status = os::stat_path_following(key, status);

  return read_directory_cached_after_status(directory, status, has_status,
                                            order);
}

fn
directory_entry_kind(const Path                 &directory,
                     const Path::DirectoryChild &entry) throws
    -> Path::EntryKind
{
  if (entry.kind != Path::EntryKind::Symlink) return entry.kind;

  let full_path = directory.clone();

  full_path.append(entry.name.view());

  if (full_path.is_directory()) return Path::EntryKind::Directory;
  if (full_path.is_regular_file()) return Path::EntryKind::Regular;

  return Path::EntryKind::Other;
}

fn
warm_directory_index(const Path &directory) throws -> void
{
  unused(read_directory_cached(directory, directory_validation::Validate,
                               directory_listing_order::FoldedName));
}

pure fn
directory_listing_generation(const Path &directory) wontthrow -> u64
{
  let const alias = DIR_LISTING_ALIASES.find(directory.view());

  if (!alias.has_value()) return 0;

  return DIR_LISTINGS[alias->listing_position].generation;
}

static fn
sort_and_deduplicate_names(ArrayList<String> names) throws
    -> SortedArrayList<String, ProgramNameComparator>
{
  let   sorted_names = steal(names).make_sorted(ProgramNameComparator{});
  usize unique_count = 0;

  /* e.g. sorted_names = [cat, cat, ls, ls, pwd]
          -> index 1 and index 3 are skipped, index 2 moves to 1, index 4 moves
             to 2, and truncate(3) keeps [cat, ls, pwd] */
  for (usize index = 0; index < sorted_names.count(); index++) {
    if (unique_count > 0 &&
        sorted_names[unique_count - 1].view() == sorted_names[index].view())
    {
      continue;
    }

    if (unique_count != index)
      sorted_names[unique_count] = steal(sorted_names[index]);
    unique_count++;
  }

  sorted_names.truncate(unique_count);

  return sorted_names;
}

static fn
begin_directory_validation_epoch() wontthrow -> void
{
  DIRECTORY_VALIDATION_EPOCH++;
}

ProgramResolver::ProgramResolver()
    : m_path(os::get_environment_variable("PATH"))
{}

ProgramResolver::ProgramResolver(Maybe<String> path) : m_path(steal(path)) {}

fn
ProgramResolver::mark_command_name_indexes_stale() throws -> void
{
  let &derived = mutable_derived();

  derived.validated_prefix.clear();
  derived.command_statuses.clear();
  m_is_command_name_list_valid     = false;
  m_command_names_validation_epoch = 0;
  m_prefix_validation_epoch        = 0;
}

fn
ProgramResolver::clear_command_name_indexes() throws -> void
{
  let &derived = mutable_derived();

  derived.command_names.clear();
  derived.regular_names.clear();
  mark_command_name_indexes_stale();
}

fn
ProgramResolver::mark_derived_indexes_stale() throws -> void
{
  mark_command_name_indexes_stale();
  mutable_derived().path_directory_generations.clear();
  m_is_path_generation_list_valid     = false;
  m_path_directories_validation_epoch = 0;
}

fn
ProgramResolver::clear_derived_indexes() throws -> void
{
  let &derived = mutable_derived();

  derived.command_names.clear();
  derived.regular_names.clear();
  mark_derived_indexes_stale();
}

fn
ProgramResolver::assign_path(Maybe<String> path) throws -> void
{
  if (m_path.has_value() == path.has_value() &&
      (!m_path.has_value() || m_path->view() == path->view()))
  {
    clear_execution_cache();

    return;
  }

  m_path                         = steal(path);
  m_is_path_directory_list_valid = false;
  m_invalidation_count++;
  clear_execution_cache();
}

fn
ProgramResolver::restore(ProgramResolver saved) throws -> void
{
  let const is_path_same =
      m_path.has_value() == saved.m_path.has_value() &&
      (!m_path.has_value() || m_path->view() == saved.m_path->view());

  if (!is_path_same || m_invalidation_count != saved.m_invalidation_count) {
    *this = steal(saved);

    return;
  }

  /* at this point: the indexes describe the same PATH and directories as at
     the save, so they stay valid. */
  m_execution_cache           = steal(saved.m_execution_cache);
  m_explicit_completion_depth = saved.m_explicit_completion_depth;
}

fn
ProgramResolver::invalidate() throws -> void
{
  m_invalidation_count++;
  clear_execution_cache();
  clear_derived_indexes();
  clear_directory_listing_cache();
}

fn
ProgramResolver::remember_path(StringView name, const Path &path) throws
    -> void
{
  cache_resolved_path(name, path, os::program_extension::None,
                      ProgramPathKind::Bare);
}

fn
ProgramResolver::find_remembered_path(StringView name) const wontthrow
    -> const Path *
{
  let const cached = execution_cache().find(name);

  if (!cached.has_value()) return nullptr;

  return find_cached_program_path(*cached.value(), os::program_extension::None);
}

fn
ProgramResolver::split_path_dirs(StringView path) throws
    -> ArrayList<String>
{
  let directories = ArrayList<String>{heap_allocator()};
  let current     = String{heap_allocator()};

  /* an empty entry becomes "." when os::IS_EMPTY_PATH_ENTRY_CURRENT_DIRECTORY
     is set and is dropped otherwise, so on Windows a trailing ';' cannot
     reach a planted program. */
  let const do_push_entry = [&]() throws {
    if (!current.is_empty()) {
      directories.push_managed(current.view());
    } else if (os::IS_EMPTY_PATH_ENTRY_CURRENT_DIRECTORY) {
      directories.push_managed(StringView{"."});
    }
  };

  /* e.g. path = "/bin::/usr/bin:" on posix
          -> ["/bin", ".", "/usr/bin", "."] */
  for (usize position = 0; position < path.length; position++) {
    let const byte = path[position];

    if (byte == os::PATH_DELIMITER) {
      do_push_entry();
      current.clear();
    } else {
      current.push(byte);
    }
  }

  do_push_entry();

  return directories;
}

fn
ProgramResolver::deduplicate_path_dirs(
    const ArrayList<String> &directories) throws -> ArrayList<String>
{
  let unique_directories = ArrayList<String>{heap_allocator()};

  unique_directories.reserve(directories.count());

  let seen = HashSet{heap_allocator()};

  for (let const &directory : directories)
    if (seen.add(directory.view()))
      unique_directories.push_managed(directory.view());

  return unique_directories;
}

fn
ProgramResolver::get_path_dirs() throws -> const ArrayList<String> &
{
  if (m_is_path_directory_list_valid) return derived().path_dirs;

  mutable_derived().path_dirs =
      split_path_dirs(m_path.has_value() ? m_path->view() : StringView{});

  let       index_path_dirs = deduplicate_path_dirs(derived().path_dirs);
  let const has_path_search_changed =
      derived().index_path_dirs != index_path_dirs;

  mutable_derived().index_path_dirs = steal(index_path_dirs);
  m_is_path_directory_list_valid    = true;
  if (has_path_search_changed) clear_derived_indexes();

  return derived().path_dirs;
}

fn
ProgramResolver::get_index_path_dirs() throws
    -> const ArrayList<String> &
{
  unused(get_path_dirs());

  return derived().index_path_dirs;
}

fn
ProgramResolver::working_directory_changed() throws -> void
{
  m_invalidation_count++;
  begin_directory_validation_epoch();

  for (let const &directory : get_index_path_dirs())
    if (!Path{directory.view()}.is_absolute()) {
      clear_execution_cache();
      mark_derived_indexes_stale();

      return;
    }
}

/* memory: the returned ArrayList<u64> is owned by the caller. the path, status,
           and batch buffers are freed on return.
   time:   one batched stat per directory, then one
           read_directory_cached_after_status() call per directory, which loads
           the directory unless its stat matches the cached listing. */
static fn
collect_directory_generations(const ArrayList<String> &directory_texts)
    throws -> ArrayList<u64>
{
  let directories = ArrayList<Path>{heap_allocator()};
  let statuses    = ArrayList<os::file_status>{heap_allocator()};
  let batch       = os::Batch{heap_allocator()};

  directories.reserve(directory_texts.count());
  statuses.reserve(directory_texts.count());
  batch.reserve(directory_texts.count());

  for (let const &directory_text : directory_texts) {
    directories.push(Path{directory_text.view()});
    statuses.push({});
  }

  for (usize index = 0; index < directories.count(); index++)
    batch.add(os::BatchOperation::stat(directories[index], statuses[index]));

  let const results = batch.execute();

  for (let const &result : results)
    if (result.error_number == EINTR)
      throw InterruptErrorWithLocation{SourceLocation{}};

#if !defined NDEBUG
  DEBUG_DIRECTORY_STAT_COUNT += results.count();
#endif
  let generations = ArrayList<u64>{heap_allocator()};

  generations.reserve(directories.count());

  for (usize index = 0; index < directories.count(); index++) {
    let const entries = read_directory_cached_after_status(
        directories[index], statuses[index], results[index].error_number == 0,
        directory_listing_order::Unsorted);

    generations.push(entries == nullptr
                         ? 0
                         : directory_listing_generation(directories[index]));
  }

  return generations;
}

fn
ProgramResolver::refresh_path_directory_generations() throws -> void
{
  mutable_derived().path_directory_generations =
      collect_directory_generations(get_index_path_dirs());
  m_is_path_generation_list_valid     = true;
  m_path_directories_validation_epoch = DIRECTORY_VALIDATION_EPOCH;
}

fn
ProgramResolver::probe_directory_entries(
    const Path                            &directory,
    const ArrayList<Path::DirectoryChild> &entries,
    DirectoryProbe                        &probe) throws -> void
{
  usize symlink_count = 0;

  for (let const &entry : entries)
    if (entry.kind == Path::EntryKind::Symlink) symlink_count++;

  let symlink_paths    = ArrayList<Path>{heap_allocator()};
  let symlink_statuses = ArrayList<os::file_status>{heap_allocator()};
  let symlink_batch    = os::Batch{heap_allocator()};

  symlink_paths.reserve(symlink_count);
  symlink_statuses.reserve(symlink_count);
  symlink_batch.reserve(symlink_count);

  for (let const &entry : entries) {
    if (entry.kind != Path::EntryKind::Symlink) continue;

    let full_path = directory.clone();

    full_path.append(entry.name.view());
    symlink_paths.push(steal(full_path));
    symlink_statuses.push({});
  }

  for (usize position = 0; position < symlink_count; position++)
    symlink_batch.add(os::BatchOperation::stat(symlink_paths[position],
                                               symlink_statuses[position]));

  let symlink_results = ArrayList<os::batch_result>{heap_allocator()};

  if (symlink_count != 0) symlink_batch.execute(symlink_results);

  probe.regular_entries.reserve(entries.count());
  probe.executable_entries.reserve(entries.count());

  usize symlink_position = 0;

  for (let const &entry : entries) {
    Maybe<Path> full_path;

    if (entry.kind == Path::EntryKind::Symlink) {
      let const position = symlink_position++;

      if (symlink_results[position].error_number != 0 ||
          os::file_type_letter(symlink_statuses[position].mode) != '-')
      {
        probe.regular_entries.push(false);
        probe.executable_entries.push(false);
        continue;
      }

      full_path = steal(symlink_paths[position]);
    } else if (entry.kind != Path::EntryKind::Regular) {
      probe.regular_entries.push(false);
      probe.executable_entries.push(false);
      continue;
    }

    /* at this point: entry is a regular file, or a symlink to one whose path
       is in full_path. */
    if (!full_path.has_value()) {
      full_path = directory.clone();
      full_path->append(entry.name.view());
    }

    probe.regular_entries.push(true);
    probe.executable_entries.push(full_path->is_executable());
  }
}

fn
ProgramResolver::rebuild_path_command_index(CompletionRefresh refresh)
    throws -> void
{
  if (refresh == CompletionRefresh::Fresh) {
    clear_derived_indexes();
    refresh_path_directory_generations();
  } else {
    ASSERT(m_is_path_generation_list_valid);
    clear_command_name_indexes();
  }

  let previous_probes = steal(mutable_derived().directory_probes);

  mutable_derived().directory_probes =
      ArrayList<DirectoryProbe>{heap_allocator()};
  if (refresh == CompletionRefresh::Fresh) previous_probes.clear();

  let command_names = ArrayList<String>{heap_allocator()};
  let regular_names = ArrayList<String>{heap_allocator()};

  for (let const &directory_text : get_index_path_dirs()) {
    let const directory = Path{directory_text.view()};
    let const entries =
        read_directory_cached(directory, directory_validation::Cached,
                              directory_listing_order::FoldedName);

    if (entries == nullptr) continue;

    let const generation      = directory_listing_generation(directory);
    let       is_listed_twice = false;

    for (let const &listed : derived().directory_probes)
      if (listed.generation == generation) is_listed_twice = true;

    if (is_listed_twice) continue;

    let probe = DirectoryProbe{};

    probe.directory  = directory_text.clone_to(probe.directory.allocator());
    probe.generation = generation;

    let was_reused = false;

    for (let &previous : previous_probes) {
      if (previous.generation != probe.generation ||
          previous.regular_entries.count() != entries->count() ||
          previous.directory.view() != probe.directory.view())
      {
        continue;
      }

      probe      = steal(previous);
      was_reused = true;
      break;
    }

    if (!was_reused) probe_directory_entries(directory, *entries, probe);

    for (usize position = 0; position < entries->count(); position++) {
      if (!probe.regular_entries[position]) continue;

      let const &entry           = (*entries)[position];
      let        normalized_name = entry.name.clone();
      let const  name_info       = os::normalize_program_name(normalized_name);
      let const  stem =
          normalized_name.substring_of_length(0, name_info.stem_length);

      regular_names.push_managed(normalized_name.view());
      if (stem.length != normalized_name.length())
        regular_names.push_managed(stem);

      if (!probe.executable_entries[position]) continue;
      if (stem.length != entry.name.length()) command_names.push_managed(stem);
      command_names.push(steal(normalized_name));
    }

    mutable_derived().directory_probes.push(steal(probe));
  }

  let &derived          = mutable_derived();
  derived.command_names = sort_and_deduplicate_names(steal(command_names));
  derived.regular_names = sort_and_deduplicate_names(steal(regular_names));
  m_is_command_name_list_valid        = true;
  m_command_names_validation_epoch    = DIRECTORY_VALIDATION_EPOCH;
  m_path_directories_validation_epoch = DIRECTORY_VALIDATION_EPOCH;
}

fn
ProgramResolver::initialize_path_map() throws -> void
{
  LOG(Info, "scanning %zu unique PATH directories to seed the program cache",
      get_index_path_dirs().count());
  rebuild_path_command_index(CompletionRefresh::Fresh);
}

fn
ProgramResolver::revalidate_for_prompt() throws -> void
{
  begin_directory_validation_epoch();
  let const did_change = validate_path_directory_generations();

  if (!did_change && m_is_command_name_list_valid) {
    return;
  }

  LOG(Info, "rebuilding the command index before the prompt");
  rebuild_path_command_index(CompletionRefresh::Cached);
}

fn
ProgramResolver::begin_explicit_completion(CompletionRefresh refresh)
    throws -> void
{
  if (m_explicit_completion_depth == 0) {
    switch (refresh) {
    case CompletionRefresh::Listings:
      begin_directory_validation_epoch();
      [[fallthrough]];
    case CompletionRefresh::Cached:
      m_path_directories_validation_epoch = DIRECTORY_VALIDATION_EPOCH;
      m_command_names_validation_epoch    = DIRECTORY_VALIDATION_EPOCH;
      m_prefix_validation_epoch           = DIRECTORY_VALIDATION_EPOCH;
      break;

    case CompletionRefresh::Fresh: begin_directory_validation_epoch(); break;
    }
  }

  m_explicit_completion_depth++;
}

fn
ProgramResolver::end_explicit_completion() wontthrow -> void
{
  ASSERT(m_explicit_completion_depth > 0);
  m_explicit_completion_depth--;
}

#if !defined NDEBUG
pure fn
debug_directory_stat_count() wontthrow -> usize
{
  return DEBUG_DIRECTORY_STAT_COUNT;
}

pure fn
debug_directory_read_count() wontthrow -> usize
{
  return DEBUG_DIRECTORY_READ_COUNT;
}
#endif

fn
ProgramResolver::validate_path_directory_generations() throws -> bool
{
  if (m_is_path_generation_list_valid &&
      m_path_directories_validation_epoch == DIRECTORY_VALIDATION_EPOCH)
  {
    return false;
  }

  bool did_change = !m_is_path_generation_list_valid ||
                    derived().path_directory_generations.count() !=
                        get_index_path_dirs().count();
  let observed_generations =
      collect_directory_generations(get_index_path_dirs());

  for (usize directory_position = 0;
       directory_position < observed_generations.count(); directory_position++)
  {
    if (directory_position >= derived().path_directory_generations.count() ||
        derived().path_directory_generations[directory_position] !=
            observed_generations[directory_position])
    {
      did_change = true;
    }
  }

  mutable_derived().path_directory_generations = steal(observed_generations);
  m_is_path_generation_list_valid              = true;
  m_path_directories_validation_epoch          = DIRECTORY_VALIDATION_EPOCH;

  return did_change;
}

fn
ProgramResolver::revalidate_command_prefix(StringView prefix) throws
    -> void
{
  clear_command_name_indexes();

  let command_names = ArrayList<String>{heap_allocator()};
  let regular_names = ArrayList<String>{heap_allocator()};

  for (let const &directory_text : get_index_path_dirs()) {
    let const directory = Path{directory_text.view()};
    let const entries =
        read_directory_cached(directory, directory_validation::Cached);

    if (entries == nullptr) continue;

    let symlink_paths    = ArrayList<Path>{heap_allocator()};
    let symlink_statuses = ArrayList<os::file_status>{heap_allocator()};
    let symlink_batch    = os::Batch{heap_allocator()};

    for (let const &entry : *entries) {
      if (entry.kind != Path::EntryKind::Symlink) continue;

      let       normalized_name = entry.name.clone();
      let const name_info       = os::normalize_program_name(normalized_name);
      let const stem =
          normalized_name.substring_of_length(0, name_info.stem_length);
      let const is_full_name_match =
          smart_case_prefix_matches(normalized_name.view(), prefix);
      let const is_stem_match = stem.length != normalized_name.length() &&
                                smart_case_prefix_matches(stem, prefix);

      if (!is_full_name_match && !is_stem_match) {
        continue;
      }

      let full_path = directory.clone();

      full_path.append(entry.name.view());
      symlink_paths.push(steal(full_path));
      symlink_statuses.push({});
    }

    symlink_batch.reserve(symlink_paths.count());

    for (usize position = 0; position < symlink_paths.count(); position++)
      symlink_batch.add(os::BatchOperation::stat(symlink_paths[position],
                                                 symlink_statuses[position]));

    let symlink_results = ArrayList<os::batch_result>{heap_allocator()};

    if (!symlink_paths.is_empty()) symlink_batch.execute(symlink_results);

    usize symlink_position = 0;

    for (let const &entry : *entries) {
      let       normalized_name = entry.name.clone();
      let const name_info       = os::normalize_program_name(normalized_name);
      let const stem =
          normalized_name.substring_of_length(0, name_info.stem_length);
      let const is_full_name_match =
          smart_case_prefix_matches(normalized_name.view(), prefix);
      let const is_stem_match = stem.length != normalized_name.length() &&
                                smart_case_prefix_matches(stem, prefix);

      if (!is_full_name_match && !is_stem_match) {
        continue;
      }

      Maybe<Path> full_path;

      if (entry.kind == Path::EntryKind::Symlink) {
        let const position = symlink_position++;

        if (symlink_results[position].error_number != 0 ||
            os::file_type_letter(symlink_statuses[position].mode) != '-')
        {
          continue;
        }

        full_path = steal(symlink_paths[position]);
      } else if (entry.kind != Path::EntryKind::Regular) {
        continue;
      }

      if (!full_path.has_value()) {
        full_path = directory.clone();
        full_path->append(entry.name.view());
      }

      if (is_stem_match) regular_names.push_managed(stem);
      if (is_full_name_match)
        regular_names.push_managed(normalized_name.view());

      if (!full_path->is_executable()) continue;
      if (is_stem_match) command_names.push_managed(stem);
      if (is_full_name_match) command_names.push(steal(normalized_name));
    }
  }

  let &derived          = mutable_derived();
  derived.command_names = sort_and_deduplicate_names(steal(command_names));
  derived.regular_names = sort_and_deduplicate_names(steal(regular_names));
  derived.validated_prefix =
      String{derived.validated_prefix.allocator(), prefix};
  m_prefix_validation_epoch = DIRECTORY_VALIDATION_EPOCH;
}

fn
ProgramResolver::prepare_complete_path_cache(
    StringView      validation_prefix,
    ValidationScope validation_scope) throws -> void
{
  if (!m_is_command_name_list_valid && !m_is_path_generation_list_valid &&
      m_explicit_completion_depth == 0)
  {
    return;
  }

  if (!m_is_command_name_list_valid) {
    if (validation_scope == ValidationScope::All ||
        validation_prefix.is_empty())
    {
      if (m_is_path_generation_list_valid &&
          m_path_directories_validation_epoch == DIRECTORY_VALIDATION_EPOCH)
      {
        rebuild_path_command_index(CompletionRefresh::Cached);
      } else {
        initialize_path_map();
      }

      return;
    }

    if (!m_is_path_generation_list_valid) {
      refresh_path_directory_generations();
      clear_execution_cache();
    } else if (m_path_directories_validation_epoch !=
               DIRECTORY_VALIDATION_EPOCH)
    {
      if (validate_path_directory_generations()) {
        clear_execution_cache();
        clear_command_name_indexes();
      }
    }

    if (!derived().validated_prefix.is_empty() &&
        m_prefix_validation_epoch == DIRECTORY_VALIDATION_EPOCH &&
        validation_prefix.starts_with(derived().validated_prefix.view()))
    {
      return;
    }

    revalidate_command_prefix(validation_prefix);

    return;
  }

  if (m_explicit_completion_depth == 0) return;
  if (m_command_names_validation_epoch == DIRECTORY_VALIDATION_EPOCH) return;

  if (validate_path_directory_generations()) clear_execution_cache();
  if (validation_scope == ValidationScope::Prefix &&
      !validation_prefix.is_empty())
  {
    revalidate_command_prefix(validation_prefix);

    return;
  }

  rebuild_path_command_index(CompletionRefresh::Cached);
}

fn
ProgramResolver::get_command_names(
    StringView      validation_prefix,
    ValidationScope validation_scope) throws
    -> const ArrayList<String> &
{
  prepare_complete_path_cache(validation_prefix, validation_scope);

  return derived().command_names;
}

fn
ProgramResolver::command_name_has_prefix(StringView prefix) throws
    -> bool
{
  let normalized_prefix = String{heap_allocator(), prefix};

  unused(os::normalize_program_name(normalized_prefix));
  prepare_complete_path_cache(normalized_prefix.view(),
                              ValidationScope::Prefix);

  let const normalized_prefix_view = normalized_prefix.view();

  if (token_has_uppercase(normalized_prefix_view)) {
    let const position =
        derived().command_names.lower_bound(normalized_prefix_view);

    if (position >= derived().command_names.count()) return false;

    return smart_case_prefix_matches(derived().command_names[position].view(),
                                     normalized_prefix_view);
  }

  for (let const &name : derived().command_names)
    if (smart_case_prefix_matches(name.view(), normalized_prefix_view, false))
      return true;

  return false;
}

pure fn
ProgramResolver::has_valid_command_names() const wontthrow -> bool
{
  return m_is_command_name_list_valid;
}

fn
ProgramResolver::get_status(StringView name, StatusLookup lookup) throws
    -> Status
{
  if (lookup == StatusLookup::Authoritative) {
    let const paths = search(name, SearchMode::First, Requirement::Execution,
                             CachePolicy::Bypass);

    if (paths.is_empty()) return Status::Missing;
    if (paths[0].is_executable()) return Status::Runnable;

    return Status::Blocked;
  }

  let normalized_name = String{heap_allocator(), name};

  unused(os::normalize_program_name(normalized_name));
  if (!m_is_command_name_list_valid && !normalized_name.is_empty()) {
    prepare_complete_path_cache(normalized_name.substring_of_length(0, 1),
                                ValidationScope::Prefix);
  }

  let const is_cached_runnable =
      derived().command_names.find(normalized_name.view()).has_value();
  let const is_cached_regular =
      derived().regular_names.find(normalized_name.view()).has_value();

  if (!is_cached_runnable && !is_cached_regular) {
    return Status::Missing;
  }

  if (m_statuses_validation_epoch != DIRECTORY_VALIDATION_EPOCH) {
    mutable_derived().command_statuses.clear();
    m_statuses_validation_epoch = DIRECTORY_VALIDATION_EPOCH;
  }

  /* at this point: normalized_name is a cached command or regular name, and
     derived().command_statuses holds only statuses of the current epoch. */
  if (let const known = derived().command_statuses.find(normalized_name.view());
      known.has_value())
    return *known.value();

  let const cached_status =
      is_cached_runnable ? Status::Runnable : Status::Blocked;
  let const paths = search(normalized_name.view(), SearchMode::First,
                           Requirement::Execution, CachePolicy::Bypass);
  let const current_status =
      paths.is_empty()
          ? Status::Missing
          : (paths[0].is_executable() ? Status::Runnable : Status::Blocked);

  if (current_status != cached_status) {
    mark_command_name_indexes_stale();
    mutable_derived().directory_probes.clear();
  }

  mutable_derived().command_statuses.set(normalized_name.view(),
                                         current_status);

  return current_status;
}

fn
ProgramResolver::resolve_along_path(
    StringView        program_name,
    SearchMode        search_mode,
    Requirement       requirement,
    CachePolicy       cache_policy,
    Maybe<StringView> path_override) throws -> ArrayList<Path>
{
  LOG(Debug, "statting candidates for '%.*s' along PATH%s",
      static_cast<int>(program_name.length), program_name.data,
      search_mode == SearchMode::All ? ", collecting every match" : "");

  let result = ArrayList<Path>{heap_allocator()};

  let       normalized_name = String{heap_allocator(), program_name};
  let const name_info       = os::normalize_program_name(normalized_name);
  let const key = normalized_name.substring_of_length(0, name_info.stem_length);
  let       blocked              = Maybe<CachedPath>{};
  let       override_directories = ArrayList<String>{heap_allocator()};
  const ArrayList<String> *directories;

  if (path_override.has_value()) {
    override_directories = split_path_dirs(*path_override);
    directories          = &override_directories;
  } else {
    directories = search_mode == SearchMode::All ? &get_path_dirs()
                                                 : &get_index_path_dirs();
  }

  if (search_mode == SearchMode::All) {
    let       candidate_paths    = ArrayList<Path>{heap_allocator()};
    let       candidate_statuses = ArrayList<os::file_status>{heap_allocator()};
    let       candidate_batch    = os::Batch{heap_allocator()};
    let const suffix_count = name_info.extension == os::program_extension::None
                                 ? os::PROGRAM_SUFFIXES.count()
                                 : 1;

    if (directories->count() <=
        ArrayList<Path>::MAXIMUM_ELEMENT_COUNT / suffix_count)
    {
      let const candidate_count = directories->count() * suffix_count;

      candidate_paths.reserve(candidate_count);
      candidate_statuses.reserve(candidate_count);
    }

    for (let const &dir_string : *directories) {
      let full_path = Path{dir_string.view()};

      full_path.append(program_name);
      if (name_info.extension != os::program_extension::None) {
        candidate_paths.push(steal(full_path));
        candidate_statuses.push({});
        continue;
      }

      for (let const &suffix : os::PROGRAM_SUFFIXES) {
        let candidate_path = full_path.clone();

        candidate_path.append_raw(suffix.text);
        candidate_paths.push(steal(candidate_path));
        candidate_statuses.push({});
      }
    }

    candidate_batch.reserve(candidate_paths.count());

    for (usize index = 0; index < candidate_paths.count(); index++)
      candidate_batch.add(os::BatchOperation::stat(candidate_paths[index],
                                                   candidate_statuses[index]));

    let const candidate_results = candidate_batch.execute();

    for (usize index = 0; index < candidate_paths.count(); index++) {
      if (candidate_results[index].error_number != 0 ||
          os::file_type_letter(candidate_statuses[index].mode) != '-')
      {
        continue;
      }

      if (requirement == Requirement::Regular ||
          candidate_paths[index].is_executable())
      {
        result.push(steal(candidate_paths[index]));
      }
    }

    return result;
  }

  let candidate_paths    = ArrayList<Path>{heap_allocator()};
  let candidate_statuses = ArrayList<os::file_status>{heap_allocator()};
  let candidate_batch    = os::Batch{heap_allocator()};
  let candidate_results  = ArrayList<os::batch_result>{heap_allocator()};

  for (let const &dir_string : *directories) {
    let full_path = Path{dir_string.view()};

    full_path.append(program_name);

    candidate_paths.clear();
    candidate_statuses.clear();
    candidate_batch.clear();

    if (name_info.extension == os::program_extension::None) {
      for (let const &suffix : os::PROGRAM_SUFFIXES) {
        let candidate_path = full_path.clone();

        candidate_path.append_raw(suffix.text);
        candidate_paths.push(steal(candidate_path));
        candidate_statuses.push({});
      }
    } else {
      candidate_paths.push(steal(full_path));
      candidate_statuses.push({});
    }

    candidate_batch.reserve(candidate_paths.count());

    for (usize index = 0; index < candidate_paths.count(); index++)
      candidate_batch.add(os::BatchOperation::stat(candidate_paths[index],
                                                   candidate_statuses[index]));

    candidate_batch.execute(candidate_results);

    for (usize index = 0; index < candidate_paths.count(); index++) {
      if (candidate_results[index].error_number != 0 ||
          os::file_type_letter(candidate_statuses[index].mode) != '-')
      {
        continue;
      }

      let const should_check_executable = requirement != Requirement::Regular ||
                                          cache_policy != CachePolicy::Bypass;
      let const is_runnable =
          should_check_executable && candidate_paths[index].is_executable();
      let const is_match  = requirement == Requirement::Regular || is_runnable;
      let const extension = name_info.extension == os::program_extension::None
                                ? os::PROGRAM_SUFFIXES[index].extension
                                : name_info.extension;

      if (is_match) {
        result.push(steal(candidate_paths[index]));
        if ((cache_policy == CachePolicy::Remember ||
             cache_policy == CachePolicy::RememberUnchecked) &&
            is_runnable)
        {
          cache_resolved_path(key, result.back(), extension,
                              name_info.extension == os::program_extension::None
                                  ? ProgramPathKind::Bare
                                  : ProgramPathKind::Full);
        }

        return result;
      }

      if (requirement == Requirement::Execution && !blocked.has_value()) {
        blocked = CachedPath{candidate_paths[index].clone(), extension};
      }
    }
  }

  if (search_mode == SearchMode::First && blocked.has_value()) {
    result.push(blocked->path);
  }

  return result;
}

fn
ProgramResolver::find_trusted(StringView  program_name,
                              Requirement requirement) throws
    -> Maybe<Path>
{
  let paths =
      search(program_name, SearchMode::First, requirement, CachePolicy::Bypass);

  if (paths.is_empty()) {
    LOG(Debug, "skipping '%.*s' because it is not on the path",
        static_cast<int>(program_name.length), program_name.data);

    return None;
  }

  if (!os::directory_is_trusted_for_exec(paths[0].parent())) {
    LOG(Debug, "skipping '%s' because its directory is not trusted",
        paths[0].c_str());

    return None;
  }

  if (let const target = os::canonical_path(paths[0]);
      !target.has_value() ||
      !os::directory_is_trusted_for_exec(target->parent()))
  {
    LOG(Debug,
        "skipping '%s' because the directory of its target is not "
        "trusted",
        paths[0].c_str());

    return None;
  }

  /* at this point: paths is not empty, and the directories of paths[0] and
     of its resolved target are trusted for execution. */
  return steal(paths[0]);
}

hot fn
ProgramResolver::search(StringView               program_name,
                        SearchMode               search_mode,
                        Requirement              requirement,
                        CachePolicy              cache_policy,
                        const Maybe<StringView> &path_override) throws
    -> ArrayList<Path>
{
  if (os::has_directory_separator(program_name)) {
    let       result    = ArrayList<Path>{heap_allocator()};
    let const candidate = Path{program_name};

    if (!candidate.is_regular_file()) return result;
    if (requirement != Requirement::Regular && !candidate.is_executable()) {
      return result;
    }

    result.push(candidate);

    return result;
  }

  if (search_mode == SearchMode::All || cache_policy == CachePolicy::Bypass ||
      path_override.has_value())
  {
    return resolve_along_path(program_name, search_mode, requirement,
                              CachePolicy::Bypass, path_override);
  }

  /* at this point: program_name has no directory separator, search_mode is
     First, cache_policy is not Bypass, and path_override has no value. */
  let       normalized_name = String{heap_allocator(), program_name};
  let const name_info       = os::normalize_program_name(normalized_name);
  let const stem =
      normalized_name.substring_of_length(0, name_info.stem_length);

  if (let const cached = execution_cache().find(stem); cached.has_value()) {
    let       result = ArrayList<Path>{heap_allocator()};
    let const path =
        find_cached_program_path(*cached.value(), name_info.extension);

    if (path != nullptr) {
      if (cache_policy != CachePolicy::RememberUnchecked &&
          (!path->is_regular_file() || !path->is_executable()))
      {
        mutable_execution_cache().erase(stem);

        return resolve_along_path(program_name, SearchMode::First, requirement,
                                  cache_policy, path_override);
      }

      result.push(*path);

      return result;
    }
  }

  return resolve_along_path(program_name, SearchMode::First, requirement,
                            cache_policy, path_override);
}

} /* namespace utils */

} /* namespace koshka */
