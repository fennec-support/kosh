/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the z builtin, which changes to a frequently visited
 * directory ranked by frecency.
 */

#include "../Builtin.hpp"
#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../ToiletlineHistory.hpp"
#include "../base/Path.hpp"
#include "../base/Trace.hpp"
#include "../platform/Platform.hpp"
#include "../util/Utils.hpp"

FLAG_LIST_DECL();

HELP_SYNOPSIS_DECL("[query ...]");

HELP_DESCRIPTION_DECL("This builtin changes to a frequently visited directory "
                      "ranked by frecency.");

FLAG(HELP, Bool, '\0', "help", "Display help.");

REGISTER_BUILTIN_FLAGS(Z);

namespace koshka {

namespace {

constexpr usize Z_FRECENCY_MAX = 500;

struct frecency_entry
{
  String path;
  i64    rank;
  i64    last_access;
};

struct FrecencyRankComparator
{
  pure fn
  operator()(const frecency_entry &left,
             const frecency_entry &right) const wontthrow -> bool
  {
    return left.rank > right.rank;
  }
};

static fn
frecency_store_path() throws -> Maybe<Path>
{
  if (let const override_path =
          os::get_environment_variable("KOSH_DIRECTORY_HISTORY");
      override_path.has_value() && !override_path->is_empty())
  {
    return Path{override_path->view()};
  }

  static let const home = os::get_home_directory();

  if (!home.has_value()) return None;

  /* at this point: KOSH_DIRECTORY_HISTORY is unset or empty, and home
     holds the home directory. */
  let path = home->clone();

  path.append(".kosh_directory_history");

  return path;
}

static fn
now_epoch_seconds() wontthrow -> i64
{
  return static_cast<i64>(time(nullptr));
}

static fn
recency_weight(i64 age_seconds) wontthrow -> double
{
  if (age_seconds < 3600) return 4.0;
  if (age_seconds < 86400) return 2.0;
  if (age_seconds < 604800) return 0.5;

  return 0.25;
}

static fn
read_frecency_store(Allocator allocator, const Maybe<Path> &path) throws
    -> ArrayList<frecency_entry>
{
  let entries = ArrayList<frecency_entry>{allocator};

  if (!path) return entries;

  let content = path->read_data_file();

  if (!content) return entries;

  /* at this point: path holds the store path, content holds the whole file,
     and entries is empty. */
  let const text       = content->view();
  usize     line_start = 0;

  for (usize i = 0; i <= text.length; i++) {
    if (i != text.length && text[i] != '\n') {
      continue;
    }

    let const line = text.substring_of_length(line_start, i - line_start);

    line_start = i + 1;
    if (line.is_empty()) continue;

    let const first_tab = line.find_character('\t');

    if (!first_tab) continue;

    let const after_path = line.substring(*first_tab + 1);
    let const second_tab = after_path.find_character('\t');

    if (!second_tab) continue;

    /* e.g. line = "/a/b\t3\t1700000000" gives first_tab = 4, after_path =
       "3\t1700000000", second_tab = 1, rank = 3, and last = 1700000000. */
    let const path_field = line.substring_of_length(0, *first_tab);
    let const rank_field = after_path.substring_of_length(0, *second_tab);
    let const time_field = after_path.substring(*second_tab + 1);
    /* -> path_field = "/a/b", rank_field = "3", time_field = "1700000000" */
    let const rank = rank_field.to<i64>();
    let const last = time_field.to<i64>();

    if (rank.is_error() || last.is_error() || rank.value() < 0 ||
        rank.value() == INT64_MAX || last.value() < 0)
    {
      continue;
    }

    entries.push(frecency_entry{
        String{allocator, path_field},
        rank.value(), last.value()
    });
  }

  return entries;
}

static fn
write_frecency_store(const Path                      &path,
                     const ArrayList<frecency_entry> &entries,
                     Allocator                        allocator) throws -> void
{
  let out = String{allocator};

  for (let const &entry : entries) {
    out.append(entry.path.view());
    out += '\t';
    out.append(String::from(entry.rank, allocator));
    out += '\t';
    out.append(String::from(entry.last_access, allocator));
    out += '\n';
  }

  unused(toiletline::write_history_file_atomically(
      path, ".kosh_directory_history_write", out.view()));
}

} /* namespace */

/* memory: the entries and candidates live in allocator. the file text is
           heap-owned and freed when read_frecency_store() returns.
   time:   O(n) to read the file, O(n log n) to sort the entries by score, and
           one Path::is_directory() call per entry that contains the query. */
fn
z_completion_candidates(StringView query, Allocator allocator) throws
    -> ArrayList<String>
{
  let       entries = read_frecency_store(allocator, frecency_store_path());
  let const now     = now_epoch_seconds();

  /* e.g. (rank, age in seconds): A (3, 100), B (5, 172800), C (1, 10).
     the scores are 3 * 4.0 = 12.0, 5 * 0.5 = 2.5, and 1 * 4.0 = 4.0, so the
     order is A, C, B. */
  entries.sort([now](const frecency_entry &left, const frecency_entry &right) {
    let const left_score =
        static_cast<double>(left.rank) * recency_weight(now - left.last_access);
    let const right_score = static_cast<double>(right.rank) *
                            recency_weight(now - right.last_access);

    if (left_score != right_score) return left_score > right_score;
    if (left.last_access != right.last_access)
      return left.last_access > right.last_access;

    return left.path.view() < right.path.view();
  });

  let       candidates   = ArrayList<String>{allocator};
  let const folded_query = query.to_lower_ascii(allocator);

  for (let const &entry : entries) {
    if (!utils::contains_case_insensitive_ascii(entry.path.view(),
                                                folded_query.view()))
    {
      continue;
    }

    let const directory = Path{entry.path.view()}.to_absolute();

    if (!directory.is_directory()) continue;
    candidates.push_managed(directory.c_str());
  }

  return candidates;
}

/* memory: the entries list and the trimmed copy live in allocator. the file
           text is heap-owned and freed when read_frecency_store() returns.
   time:   O(n) to read and parse the file, O(n) to find the directory, an
           O(n log n) sort only when n reaches Z_FRECENCY_MAX, and O(n) to
           write the file back. */
fn
record_directory_access(StringView directory,
                        Allocator  allocator) throws -> void
{
  if (directory.is_empty() || directory.find_character('\n').has_value() ||
      directory.find_character('\t').has_value())
  {
    return;
  }

  let const path = frecency_store_path();

  if (!path.has_value()) return;
  let const parent = path->parent_or_current();
  let       lock   = os::acquire_process_lock(parent.view());

  if (!lock.has_value()) return;
  defer { os::release_process_lock(lock.take()); };

  let       entries = read_frecency_store(allocator, path);
  let const now     = now_epoch_seconds();
  let       visited = Maybe<frecency_entry>{};

  for (usize i = 0; i < entries.count(); i++) {
    if (!os::paths_match_for_history(entries[i].path.view(), directory))
      continue;

    visited = steal(entries[i]);
    visited->rank += 1;
    visited->last_access = now;
    entries.remove(i);
    break;
  }

  if (!visited.has_value())
    visited = frecency_entry{
        String{allocator, directory},
        1, now
    };

  if (entries.count() >= Z_FRECENCY_MAX) {
    let strongest = steal(entries).make_sorted(FrecencyRankComparator{});

    strongest.truncate(Z_FRECENCY_MAX - 1);
    entries = steal(strongest);
  }

  entries.push(steal(*visited));
  write_frecency_store(*path, entries, allocator);
}

fn
Z::execute(ExecContext &ec, EvalContext &cxt) const throws -> i32
{
  let const operands = PARSE_BUILTIN_ARGS(ec);

  if (FLAG_HELP.is_enabled()) SHOW_BUILTIN_HELP_AND_RETURN(ec);

  let const do_change_directory =
      [&](StringView directory) throws -> i32 {
    let const status = run_cd_to_directory(cxt, ec, directory);

    if (status == 0 && !cxt.execution_store().shell_is_interactive()) {
      record_directory_access(directory, cxt.scratch_allocator());
    }

    return status;
  };

  if (operands.count() == 1) {
    let const home_directory = os::get_home_directory();

    if (!home_directory.has_value()) {
      throw ErrorWithLocationAndDetails{
          ec.source_location(), "Unable to determine the home directory",
          "Set `HOME` to a valid path"};
    }

    return do_change_directory(home_directory->text());
  }

  let query = String{cxt.scratch_allocator()};

  for (usize i = 1; i < operands.count(); i++) {
    if (i > 1) query += ' ';
    query.append(operands[i]);
  }

  if (operands.count() == 2) {
    let const literal_directory = Path{query.view()}.to_absolute();

    if (literal_directory.is_directory()) {
      let const status = do_change_directory(literal_directory.text());

      if (status != 0) return status;

      ec.print_to_stdout(literal_directory.text() + "\n");

      return 0;
    }
  }

  let const target =
      find_frecent_directory(query.view(), cxt.scratch_allocator());

  if (!target.has_value())
    throw make_error_for_arg(
        ec, 1, StringView{"No matching directory for '"} + query + "'");

  LOG(Info, "z changing directory to '%s'", target->c_str());

  let const status = do_change_directory(target->text());

  if (status != 0) return status;

  ec.print_to_stdout(target->text() + "\n");

  return 0;
}

fn
find_frecent_directory(StringView query, Allocator allocator) throws
    -> Maybe<Path>
{
  LOG(Debug, "z ranking the frecency store against query '%.*s'",
      static_cast<int>(query.length), query.data);

  let       entries = read_frecency_store(allocator, frecency_store_path());
  let const now     = now_epoch_seconds();

  let const folded_query = query.to_lower_ascii(allocator);

  let const do_match_tier = [&](StringView path) wontthrow -> i32 {
    if (utils::equals_ascii_ignoring_case(path, folded_query.view())) return 2;
    if (utils::equals_ascii_ignoring_case(Path::filename(path),
                                          folded_query.view()))
      return 1;

    return 0;
  };

  const frecency_entry *best       = nullptr;
  let                   best_score = -1.0;
  i32                   best_tier  = -1;

  for (let const &entry : entries) {
    if (!utils::contains_case_insensitive_ascii(entry.path.view(),
                                                folded_query.view()))
    {
      continue;
    }

    let const tier  = do_match_tier(entry.path.view());
    let const score = static_cast<double>(entry.rank) *
                      recency_weight(now - entry.last_access);

    /* only an entry that would win is checked for a live directory. */
    if (tier > best_tier || (tier == best_tier && score > best_score)) {
      if (!Path{entry.path.view()}.to_absolute().is_directory()) continue;

      best_tier  = tier;
      best_score = score;
      best       = &entry;
    }
  }

  if (best == nullptr) return None;

  /* at this point: best points to an entry whose path contains the query and
     is an existing directory. */
  return Path{best->path.view()}.to_absolute();
}

} /* namespace koshka */
