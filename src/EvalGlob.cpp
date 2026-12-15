/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements pathname expansion, recursive globstar traversal,
 * tolerant glob expansion, and tilde expansion. Segment masks distinguish
 * active pattern bytes from quoted or literal text. The split confines
 * filesystem traversal and pattern expansion outside general word expansion.
 */

#include "Errors.hpp"
#include "Eval.hpp"
#include "Expressions.hpp"
#include "Lexer.hpp"
#include "base/Arena.hpp"
#include "base/Debug.hpp"
#include "base/Path.hpp"
#include "base/Trace.hpp"
#include "platform/Platform.hpp"
#include "util/Utils.hpp"

namespace koshka {

namespace {

fn
name_matches_glob(StringView           glob,
                  StringView           filename,
                  const Bitset        &glob_active,
                  usize                mask_offset,
                  utils::extglob_mode  mode,
                  utils::glob_charset  charset,
                  Allocator            allocator,
                  os::case_sensitivity sensitivity) throws -> bool
{
  if (sensitivity == os::case_sensitivity::Sensitive)
    return utils::glob_matches(glob, filename, glob_active, mask_offset, mode,
                               charset);

  let const lowered_name =
      utils::lowercase_for_glob(filename, charset, allocator);

  return utils::glob_matches(glob, lowered_name.view(), glob_active,
                             mask_offset, mode, charset);
}

} /* namespace */

fn
EvalContext::get_glob_charset() const throws -> glob_charset
{
  for (let const name : {"LC_ALL", "LC_CTYPE", "LANG"}) {
    let const value = get_variable_value(name);

    if (!value.has_value() || value->is_empty()) {
      continue;
    }

    /* a locale the system cannot set leaves the next variable in charge. */
    if (!utils::locale_name_is_usable(value->view())) continue;

    return utils::locale_name_is_utf8(value->view()) ? glob_charset::Utf8
                                                     : glob_charset::Bytes;
  }

  return os::IS_DEFAULT_LOCALE_UTF8 ? glob_charset::Utf8 : glob_charset::Bytes;
}

hot fn
EvalContext::get_glob_charset_for(StringView subject) const throws
    -> glob_charset
{
  usize position    = 0;
  using byte_vector = u64 __attribute__((vector_size(16)));

  while (position + 4 * sizeof(byte_vector) <= subject.length) {
    byte_vector lanes[4];

    __builtin_memcpy(lanes, subject.data + position, sizeof(lanes));

    let const merged = lanes[0] | lanes[1] | lanes[2] | lanes[3];

    if (((merged[0] | merged[1]) & byte_scan::HIGH_BITS) != 0) {
      return get_glob_charset();
    }

    position += sizeof(lanes);
  }

  while (position + sizeof(u64) <= subject.length) {
    if ((byte_scan::load_word(subject.data + position) &
         byte_scan::HIGH_BITS) != 0)
    {
      return get_glob_charset();
    }

    position += sizeof(u64);
  }

  for (; position < subject.length; position++) {
    if (static_cast<u8>(subject[position]) >= 0x80) return get_glob_charset();
  }

  return glob_charset::Bytes;
}

fn
EvalContext::first_field_separator() const throws -> StringView
{
  let const separators = variable_store().field_separators();

  if (separators.is_empty()) return separators;

  return separators.substring_of_length(
      0, utils::charset_character_length(separators, 0,
                                         get_glob_charset_for(separators)));
}

/* memory: scratch_allocator() holds the result list, the candidate fields, and
           the stat batch until the caller releases the scratch arena mark.
           entries uses the default allocator and is destroyed on return.
   time:   one directory read and O(e) filename matches for e entries. in
           Directories mode, one batched stat() call covers each matching entry
           of kind Symlink or Unknown. */
fn
EvalContext::expand_path_once(const GlobField    &field,
                              glob_expansion_mode expansion_mode) throws
    -> ArrayList<GlobField>
{
  let const scratch  = scratch_allocator();
  let       expanded = ArrayList<GlobField>{scratch};

  let const path = field.text.view();

  LOG(All, "scanning a directory for the glob component '%.*s'",
      static_cast<int>(path.length), path.data);

  let const last_slash  = field.text.find_last_character('/');
  let const has_slashes = last_slash.has_value();

  let parent_dir = Path{};

  if (has_slashes)
    parent_dir =
        Path{*last_slash != 0 ? path.substring_of_length(0, *last_slash)
                              : path.substring_of_length(0, 1)};
  else
    parent_dir = Path{StringView{"."}};

  let const stem_start = has_slashes ? *last_slash + 1 : 0;
  let const has_glob   = stem_start < path.length;
  let       glob       = StringView{};

  if (has_glob) glob = path.substring(stem_start);

  let entries = Path::read_directory_typed(parent_dir);

  if (!entries.has_value()) {
    LOG(Debug,
        "the parent directory is unreadable, the glob '%.*s' yields no match",
        static_cast<int>(path.length), path.data);

    return expanded;
  }

  if (!has_glob) {
    let literal_field = GlobField{scratch};
    literal_field.text.append(field.text.view());
    literal_field.glob_active = field.glob_active;
    expanded.push(steal(literal_field));

    return expanded;
  }

  let const typed_prefix =
      has_slashes ? path.substring_of_length(0, stem_start) : StringView{};

  ASSERT(has_glob);
  ASSERT(!glob.is_empty());

  /* at this point: entries holds the listing of parent_dir, glob is the
     non-empty last component of path, and typed_prefix is the text of path
     before glob, or empty when path has no slash. */
  let const is_dot_pattern = glob[0] == '.';

  if (is_dot_pattern && !is_shopt_enabled(shopt_option_id::Globskipdots)) {
    entries->push(Path::DirectoryChild{
        String{heap_allocator(), "."},
        Path::EntryKind::Directory
    });
    entries->push(Path::DirectoryChild{
        String{heap_allocator(), ".."},
        Path::EntryKind::Directory
    });
  }

  let const is_dotglob_on    = is_shopt_enabled(shopt_option_id::Dotglob);
  let const is_nocaseglob_on = is_shopt_enabled(shopt_option_id::Nocaseglob);
  let const extglob          = get_extglob_mode();
  Maybe<glob_charset> locale_charset = None;

  let const do_get_entry_charset =
      [&](StringView filename) throws -> glob_charset {
    if (get_glob_charset_for(filename) == glob_charset::Bytes) {
      return glob_charset::Bytes;
    }
    if (!locale_charset.has_value()) locale_charset = get_glob_charset();

    return *locale_charset;
  };

  let lowered_glob = String{scratch};

  if (is_nocaseglob_on) {
    lowered_glob =
        utils::lowercase_for_glob(glob, get_glob_charset_for(glob), scratch);
  }

  let const match_glob = is_nocaseglob_on ? lowered_glob.view() : glob;

  let const do_entry_matches =
      [&](const Path::DirectoryChild &entry) throws -> bool {
    let const filename = entry.name.view();

    if (filename == "." || filename == "..") {
      if (!is_dot_pattern) {
        return false;
      }
    } else if (!is_dot_pattern && !filename.is_empty() && filename[0] == '.' &&
               !is_dotglob_on)
    {
      return false;
    }

    return name_matches_glob(
        match_glob, filename, field.glob_active, stem_start, extglob,
        do_get_entry_charset(filename), scratch,
        is_nocaseglob_on ? os::case_sensitivity::Insensitive
                         : os::case_sensitivity::Sensitive);
  };

  let const do_append_entry = [&](StringView filename) throws -> void {
    evaluation_metrics_store().add_expansion(runtime_state().stats_enabled());

    let result_field = GlobField{scratch};

    result_field.text.append(typed_prefix);
    result_field.text.append(filename);
    expanded.push(steal(result_field));
  };

  if (expansion_mode == glob_expansion_mode::Files) {
    for (let const &entry : *entries)
      if (do_entry_matches(entry)) do_append_entry(entry.name.view());

    return expanded;
  }

  let should_include      = ArrayList<bool>{scratch};
  let uncertain_positions = ArrayList<usize>{scratch};
  let uncertain_paths     = ArrayList<Path>{scratch};
  let uncertain_statuses  = ArrayList<os::file_status>{scratch};

  should_include.reserve(entries->count());
  uncertain_positions.reserve(entries->count());
  uncertain_paths.reserve(entries->count());
  uncertain_statuses.reserve(entries->count());

  for (usize index = 0; index < entries->count(); index++) {
    let const &entry = (*entries)[index];

    should_include.push(false);
    if (!do_entry_matches(entry)) continue;

    if (entry.kind == Path::EntryKind::Directory) {
      should_include[index] = true;
      continue;
    }

    if (entry.kind == Path::EntryKind::Regular ||
        entry.kind == Path::EntryKind::Other)
    {
      continue;
    }

    let full_path = parent_dir.clone();

    full_path.append(entry.name.view());
    uncertain_positions.push(index);
    uncertain_paths.push(steal(full_path));
    uncertain_statuses.push({});
  }

  let directory_batch = os::Batch{scratch};

  directory_batch.reserve(uncertain_paths.count());

  for (usize index = 0; index < uncertain_paths.count(); index++)
    directory_batch.add(os::BatchOperation::stat(uncertain_paths[index],
                                                 uncertain_statuses[index]));

  let const directory_results = directory_batch.execute();

  for (usize index = 0; index < uncertain_paths.count(); index++)
    should_include[uncertain_positions[index]] =
        directory_results[index].error_number == 0 &&
        os::file_type_letter(uncertain_statuses[index].mode) == 'd';

  for (usize index = 0; index < entries->count(); index++)
    if (should_include[index]) do_append_entry((*entries)[index].name.view());

  return expanded;
}

hot pure fn
first_active_glob(StringView    text,
                  const Bitset &mask,
                  extglob_mode  mode) wontthrow -> Maybe<usize>
{
  let open_bracket = Maybe<usize>{};

  for (usize i = 0; i < text.length; i++) {
    if (i >= mask.count() || !mask[i]) {
      continue;
    }

    let const ch = text.data[i];

    if (mode == extglob_mode::Enabled && i + 1 < text.length &&
        lexer::is_extglob_operator(ch) && text.data[i + 1] == '(')
    {
      return i;
    }

    if (ch == '*' || ch == '?') {
      return i;
    }

    if (ch == '[') {
      if (!open_bracket) {
        open_bracket = i;
      }
    } else if (ch == ']' && open_bracket) {
      return open_bracket;
    }
  }

  return koshka::None;
}

namespace {

constexpr usize GLOBSTAR_MAX_DEPTH = 256;

/* memory: allocator holds the flags, uncertain paths, and statuses until
           return. out receives one relative path per match, and each child
           relative path is copied from its parent's.
   time:   one directory read per visited directory, one batched lstat() call
           for the Unknown entries, and one batched stat() call for the
           uncertain entries. non-symlink directories are descended until
           GLOBSTAR_MAX_DEPTH, so the walk covers every listed entry in the
           tree below dir up to that depth. */
fn
collect_globstar_paths(const Path        &dir,
                       StringView         relative,
                       bool               should_match_directories_only,
                       bool               should_match_dotfiles,
                       bool               should_list_symlinked_directories,
                       bool               should_include_base,
                       usize              depth,
                       Allocator          allocator,
                       ArrayList<String> &out) throws -> void
{
  LOG(All,
      "collecting globstar paths under the relative path '%.*s', depth %zu",
      static_cast<int>(relative.length), relative.data, depth);
  if (should_match_directories_only && should_include_base) {
    out.push_managed(relative);
  }

  if (depth >= GLOBSTAR_MAX_DEPTH) return;

  let const entries = Path::read_directory_typed(dir);

  if (!entries.has_value()) return;

  /* at this point: entries holds the listing of dir, and depth is below
     GLOBSTAR_MAX_DEPTH. */
  let is_directory        = Bitset{allocator};
  let is_symbolic_link    = Bitset{allocator};
  let uncertain_positions = ArrayList<usize>{allocator};
  let uncertain_paths     = ArrayList<Path>{allocator};
  let uncertain_statuses  = ArrayList<os::file_status>{allocator};

  is_directory.reset(entries->count());
  is_symbolic_link.reset(entries->count());

  usize uncertain_count = 0;
  usize unknown_count   = 0;

  for (usize index = 0; index < entries->count(); index++) {
    let const &entry = (*entries)[index];
    let const  name  = entry.name.view();
    let const  should_skip =
        !should_match_dotfiles && !name.is_empty() && name[0] == '.';

    switch (entry.kind) {
    case Path::EntryKind::Directory: is_directory.set(index); break;

    case Path::EntryKind::Symlink:
      is_symbolic_link.set(index);
      if (!should_skip) uncertain_count++;
      break;

    case Path::EntryKind::Unknown:
      if (!should_skip) {
        uncertain_count++;
        unknown_count++;
      }

      break;

    case Path::EntryKind::Regular:
    case Path::EntryKind::Other:   break;
    }
  }

  uncertain_positions.reserve(uncertain_count);
  uncertain_paths.reserve(uncertain_count);
  uncertain_statuses.reserve(uncertain_count);

  for (usize index = 0; index < entries->count(); index++) {
    let const &entry = (*entries)[index];
    let const  name  = entry.name.view();

    if (!should_match_dotfiles && !name.is_empty() && name[0] == '.') {
      continue;
    }

    switch (entry.kind) {
    case Path::EntryKind::Symlink:
    case Path::EntryKind::Unknown: break;

    case Path::EntryKind::Directory:
    case Path::EntryKind::Regular:
    case Path::EntryKind::Other:     continue;
    }

    let child_path = dir;

    child_path.append(name);
    uncertain_positions.push(index);
    uncertain_paths.push(steal(child_path));
    uncertain_statuses.push({});
  }

  let lstat_batch = os::Batch{allocator};

  lstat_batch.reserve(unknown_count);

  for (usize index = 0; index < uncertain_paths.count(); index++)
    if ((*entries)[uncertain_positions[index]].kind == Path::EntryKind::Unknown)
    {
      lstat_batch.add(os::BatchOperation::lstat(uncertain_paths[index],
                                                uncertain_statuses[index]));
    }

  let const lstat_results      = lstat_batch.execute();
  usize     lstat_result_index = 0;

  for (usize index = 0; index < uncertain_paths.count(); index++) {
    if ((*entries)[uncertain_positions[index]].kind != Path::EntryKind::Unknown)
    {
      continue;
    }

    is_symbolic_link.set(
        uncertain_positions[index],
        lstat_results[lstat_result_index].error_number == 0 &&
            os::file_type_letter(uncertain_statuses[index].mode) == 'l');
    lstat_result_index++;
  }

  let stat_batch = os::Batch{allocator};

  stat_batch.reserve(uncertain_paths.count());

  for (usize index = 0; index < uncertain_paths.count(); index++)
    stat_batch.add(os::BatchOperation::stat(uncertain_paths[index],
                                            uncertain_statuses[index]));

  let const stat_results = stat_batch.execute();

  for (usize index = 0; index < uncertain_paths.count(); index++)
    is_directory.set(uncertain_positions[index],
                     stat_results[index].error_number == 0 &&
                         os::file_type_letter(uncertain_statuses[index].mode) ==
                             'd');

  for (usize index = 0; index < entries->count(); index++) {
    let const &entry = (*entries)[index];
    let const  name  = entry.name.view();

    if (!should_match_dotfiles && !name.is_empty() && name[0] == '.') {
      continue;
    }

    let const should_descend = is_directory[index] && !is_symbolic_link[index];

    if (should_match_directories_only && !should_descend &&
        !(is_directory[index] && should_list_symlinked_directories))
    {
      continue;
    }

    let child_relative = String{allocator};

    child_relative.reserve(relative.length + name.length + 1);

    if (!relative.is_empty()) {
      child_relative.append(relative);
      child_relative += '/';
    }

    child_relative.append(name);

    out.push_managed(child_relative.view());
    if (should_descend) {
      let child_dir = dir;
      child_dir.append(name);
      collect_globstar_paths(
          child_dir, child_relative.view(), should_match_directories_only,
          should_match_dotfiles, should_list_symlinked_directories, false,
          depth + 1, allocator, out);
    }
  }
}

} /* namespace */

fn
EvalContext::expand_path_recurse(ArrayList<GlobField> fields) throws
    -> ArrayList<GlobField>
{
  let const scratch = scratch_allocator();
  let       result  = ArrayList<GlobField>{scratch};

  let glob_indices = ArrayList<Maybe<usize>>{scratch};

  glob_indices.reserve(fields.count());

  let should_batch_literals = !fields.is_empty();

  for (let const &field : fields) {
    let const glob_index = first_active_glob(
        field.text.view(), field.glob_active, get_extglob_mode());

    if (glob_index.has_value()) should_batch_literals = false;
    glob_indices.push(glob_index);
  }

  if (should_batch_literals) {
    let literal_paths = ArrayList<Path>{scratch};

    literal_paths.reserve(fields.count());

    for (let const &field : fields)
      literal_paths.push(Path{field.text.view(), scratch});

    let literal_batch = os::Batch{scratch};

    literal_batch.reserve(fields.count());

    for (usize index = 0; index < fields.count(); index++)
      literal_batch.add(os::BatchOperation::exists(literal_paths[index]));

    let const literal_results = literal_batch.execute();

    for (usize index = 0; index < fields.count(); index++)
      if (literal_results[index].error_number == 0 &&
          literal_results[index].is_existing)
      {
        result.push(steal(fields[index]));
      }

    return result;
  }

  for (usize field_index = 0; field_index < fields.count(); field_index++) {
    let      &field      = fields[field_index];
    let const text       = field.text.view();
    let const glob_index = glob_indices[field_index];

    if (!glob_index) {
      if (Path{field.text.view(), scratch}.exists()) result.push(steal(field));
      continue;
    }

    ASSERT(*glob_index < text.length);
    ASSERT(field.glob_active.count() == text.length);

    /* at this point: glob_index holds a position inside text, and
       field.glob_active holds one flag for each byte of text. */
    let slash_after = Maybe<usize>{};

    for (usize k = *glob_index; k < text.length; k++) {
      if (text.data[k] == '/') {
        slash_after = k;
        break;
      }
    }

    usize component_start = 0;

    for (usize k = *glob_index; k > 0; k--)
      if (text.data[k - 1] == '/') {
        component_start = k;
        break;
      }

    let const component_end = slash_after.value_or(text.length);
    let const is_globstar_component =
        component_end - component_start == 2 &&
        text.data[component_start] == '*' &&
        text.data[component_start + 1] == '*' &&
        field.glob_active[component_start] &&
        field.glob_active[component_start + 1] &&
        is_shopt_enabled(shopt_option_id::Globstar);

    if (is_globstar_component) {
      LOG(All, "expanding a globstar component across directory levels");

      /* consecutive ** components match what one of them matches. */
      while (slash_after.has_value()) {
        let const next = *slash_after + 1;

        if (next + 2 > text.length || text.data[next] != '*' ||
            text.data[next + 1] != '*' || !field.glob_active[next] ||
            !field.glob_active[next + 1])
        {
          break;
        }

        if (next + 2 == text.length) {
          slash_after = None;
          break;
        }

        if (text.data[next + 2] != '/') break;

        slash_after = next + 2;
      }

      let const prefix = text.substring_of_length(0, component_start);
      let       base   = Path{StringView{"."}};

      if (component_start == 1)
        base = Path{StringView{"/"}};
      else if (component_start > 1)
        base = Path{text.substring_of_length(0, component_start - 1)};

      let const has_slash_after = slash_after.has_value();
      let const has_pattern_after =
          has_slash_after && *slash_after + 1 < text.length;
      let const should_list_symlinked_directories =
          !has_pattern_after || component_start != 0;
      let relatives = ArrayList<String>{scratch};

      collect_globstar_paths(base, StringView{""}, has_slash_after,
                             is_shopt_enabled(shopt_option_id::Dotglob),
                             should_list_symlinked_directories, true, 0,
                             scratch, relatives);

      if (!has_slash_after) {
        if (!prefix.is_empty() && base.is_directory()) {
          let base_field = GlobField{scratch};

          base_field.text.append(prefix);
          result.push(steal(base_field));
        }

        for (let const &relative : relatives) {
          let match_field = GlobField{scratch};

          match_field.text.append(prefix);
          match_field.text.append(relative.view());
          result.push(steal(match_field));
        }

        continue;
      }

      let const suffix  = text.substring(*slash_after + 1);
      let       rebuilt = ArrayList<GlobField>{scratch};

      for (let const &relative : relatives) {
        let candidate = GlobField{scratch};

        candidate.text.append(prefix);
        if (!relative.view().is_empty()) {
          candidate.text.append(relative.view());
          candidate.text += '/';
        }

        let const literal_byte_count = candidate.text.count();

        candidate.text.append(suffix);
        if (candidate.text.is_empty()) continue;

        for (usize k = 0; k < literal_byte_count; k++)
          candidate.glob_active.push(false);

        for (usize k = *slash_after + 1; k < field.glob_active.count(); k++)
          candidate.glob_active.push(field.glob_active[k]);

        rebuilt.push(steal(candidate));
      }

      let recursed = expand_path_recurse(steal(rebuilt));

      for (let &f : recursed)
        result.push(steal(f));

      continue;
    }

    if (!slash_after) {
      let expanded_files = expand_path_once(field, glob_expansion_mode::Files);

      for (let &f : expanded_files)
        result.push(steal(f));

      continue;
    }

    let directory_component = GlobField{scratch};

    directory_component.text.append(StringView{text.data, *slash_after});

    for (usize k = 0; k < *slash_after; k++)
      directory_component.glob_active.push(field.glob_active[k]);

    let removed_suffix = GlobField{scratch};

    removed_suffix.text.append(
        StringView{text.data + *slash_after, text.length - *slash_after});

    for (usize k = *slash_after; k < field.glob_active.count(); k++)
      removed_suffix.glob_active.push(field.glob_active[k]);

    let expanded_directories =
        expand_path_once(directory_component, glob_expansion_mode::Directories);

    for (let &f : expanded_directories) {
      let const matched_byte_count = f.text.count();
      f.text.append(removed_suffix.text.view());
      f.glob_active.clear();

      for (usize k = 0; k < matched_byte_count; k++)
        f.glob_active.push(false);

      for (usize k = 0; k < removed_suffix.glob_active.count(); k++)
        f.glob_active.push(removed_suffix.glob_active[k]);
    }

    let recursed_matches = expand_path_recurse(steal(expanded_directories));

    for (let &f : recursed_matches)
      result.push(steal(f));
  }

  return result;
}

fn
EvalContext::expand_tilde(WordSegment &leading_segment,
                          bool         is_word_continued,
                          bool         should_stop_at_colon,
                          usize       *directory_byte_count_out) const throws
    -> void
{
  if (!leading_segment.is_tilde_candidate()) return;

  let &text = leading_segment.text;

  if (text.is_empty() || text[0] != '~') {
    return;
  }

  usize name_end = 1;

  while (name_end < text.length() && text[name_end] != '/' &&
         !(should_stop_at_colon && text[name_end] == ':'))
  {
    name_end++;
  }

  let const name = text.view().substring_of_length(1, name_end - 1);

  if (name_end == text.length() && is_word_continued) {
    return;
  }

  let const directory = resolve_tilde_prefix(name);

  if (name.is_empty() && !directory.has_value()) {
    throw Error{"Cannot determine the home directory"};
  }

  if (!directory.has_value()) return;

  /* at this point: directory holds the home path for name, and text starts
     with ~. */
  LOG(All, "the tilde prefix '~%.*s' expands to '%.*s'",
      static_cast<int>(name.length), name.data,
      static_cast<int>(directory->view().length), directory->view().data);

  let expanded = String{heap_allocator()};

  expanded.append(directory->view());
  expanded.append(text.view().substring(name_end));
  text.assign_copy(heap_allocator(), expanded.view());
  if (directory_byte_count_out != nullptr)
    *directory_byte_count_out = directory->count();
}

fn
EvalContext::resolve_tilde_prefix(StringView name) const throws
    -> Maybe<String>
{
  if (name == "+" || name == "-") {
    return get_variable_value(name == "+" ? StringView{"PWD"}
                                          : StringView{"OLDPWD"});
  }

  if (name.is_empty()) {
    if (let home = get_variable_value("HOME"); home.has_value()) return home;
  }

  let const home =
      name.is_empty() ? os::get_home_directory() : os::get_home_for_user(name);

  if (!home) return koshka::None;

  return home->text().clone_to(heap_allocator());
}

fn
EvalContext::expand_colon_tildes(WordSegment &segment,
                                 bool         is_word_continued,
                                 usize        scan_position,
                                 Maybe<usize> equals_position) const throws -> void
{
  if (!segment.is_tilde_candidate()) return;

  let const view          = segment.text.view();
  let       rewritten     = String{heap_allocator()};
  usize     copy_position = 0;
  usize     i             = scan_position;

  while (i < view.length) {
    let const is_separator = view[i] == ':' || (equals_position.has_value() &&
                                                *equals_position == i);

    if (is_separator && i + 1 < view.length && view[i + 1] == '~') {
      usize prefix_end = i + 2;

      while (prefix_end < view.length && view[prefix_end] != '/' &&
             view[prefix_end] != ':')
      {
        prefix_end++;
      }

      if (!(prefix_end == view.length && is_word_continued)) {
        let const name = view.substring_of_length(i + 2, prefix_end - i - 2);

        if (let const directory = resolve_tilde_prefix(name)) {
          rewritten.append(
              view.substring_of_length(copy_position, i + 1 - copy_position));
          rewritten.append(directory->view());
          copy_position = prefix_end;
          i             = prefix_end;
          continue;
        }
      }
    }

    i++;
  }

  if (copy_position != 0) {
    rewritten.append(view.substring(copy_position));
    LOG(All, "rewrote colon tilde prefixes in an assignment value");
    segment.text.assign_copy(heap_allocator(), rewritten.view());
  }
}

namespace {

struct glob_ignore_pattern
{
  String text;
  Bitset active;
};

fn
parse_glob_ignore_patterns(const EvalContext &context,
                           StringView         list,
                           bool               should_fold_case,
                           Allocator          allocator) throws
    -> ArrayList<glob_ignore_pattern>
{
  /* e.g. list is x\*.o:b. the colon splits it into the entries x\*.o and b.
     the backslash keeps the star literal, so the first pattern has text x*.o
     and active flags true, false, true, true. the second pattern has text b
     and active flag true. */
  let   patterns    = ArrayList<glob_ignore_pattern>{allocator};
  usize entry_start = 0;

  while (entry_start <= list.length) {
    let const rest  = list.substring(entry_start);
    let const colon = rest.find_character(':');
    let const entry =
        colon.has_value() ? rest.substring_of_length(0, *colon) : rest;

    entry_start += entry.length + 1;
    if (entry.is_empty()) continue;

    let pattern = glob_ignore_pattern{String{allocator}, Bitset{allocator}};

    for (usize index = 0; index < entry.length; index++) {
      let const is_escaped = entry[index] == '\\' && index + 1 < entry.length;

      if (is_escaped) index++;
      pattern.text.push(entry[index]);
      pattern.active.push(!is_escaped);
    }
    if (should_fold_case)
      pattern.text = utils::lowercase_for_glob(
          pattern.text.view(), context.get_glob_charset_for(pattern.text),
          allocator);

    patterns.push(steal(pattern));
  }

  return patterns;
}

fn
glob_ignore_segments_match(const glob_ignore_pattern &pattern,
                           usize                      pattern_length,
                           StringView                 text,
                           extglob_mode               mode,
                           glob_charset               charset) throws -> bool
{
  let const pattern_text  = pattern.text.view();
  usize     pattern_start = 0;
  usize     text_start    = 0;

  while (true) {
    let const pattern_rest = pattern_text.substring_of_length(
        pattern_start, pattern_length - pattern_start);
    let const text_rest     = text.substring(text_start);
    let const pattern_slash = pattern_rest.find_character('/');
    let const text_slash    = text_rest.find_character('/');
    let const pattern_segment =
        pattern_slash.has_value()
            ? pattern_rest.substring_of_length(0, *pattern_slash)
            : pattern_rest;
    let const text_segment = text_slash.has_value()
                                 ? text_rest.substring_of_length(0, *text_slash)
                                 : text_rest;

    if (!utils::glob_matches(pattern_segment, text_segment, pattern.active,
                             pattern_start, mode, charset))
    {
      return false;
    }

    if (!pattern_slash.has_value() || !text_slash.has_value()) {
      return !pattern_slash.has_value() && !text_slash.has_value();
    }

    /* at this point: pattern_segment matches text_segment, and both
       pattern_slash and text_slash hold a '/' position in their remainders. */
    pattern_start += *pattern_slash + 1;
    text_start += *text_slash + 1;
  }
}

fn
glob_ignore_pattern_matches(const glob_ignore_pattern &pattern,
                            StringView                 path,
                            extglob_mode               mode,
                            glob_charset               charset) throws -> bool
{
  let const length            = pattern.text.length();
  let const has_trailing_star = length > 0 && pattern.text[length - 1] == '*' &&
                                pattern.active[length - 1];

  if (!has_trailing_star) {
    return glob_ignore_segments_match(pattern, length, path, mode, charset);
  }

  for (usize prefix_length = 0; prefix_length <= path.length; prefix_length++) {
    if (glob_ignore_segments_match(pattern, length - 1,
                                   path.substring_of_length(0, prefix_length),
                                   mode, charset))
    {
      return true;
    }
  }

  return false;
}

} /* namespace */

fn
EvalContext::sort_glob_matches(ArrayList<String> &matches) const throws
    -> void
{
  if (!runtime_state().is_bash_compatible()) {
    matches.sort();

    return;
  }

  matches.sort([](const String &left, const String &right) {
    let const order = os::collate_compare(left, right);

    return order != 0 ? order < 0 : left < right;
  });
}

hot fn
EvalContext::expand_path(GlobField             field,
                         const SourceLocation &location) throws
    -> ArrayList<String>
{
  let const scratch = scratch_allocator();

  let pattern = String{scratch};

  pattern.append(field.text.view());

  let const has_literal_glob = field.has_literal_glob;

  let input = ArrayList<GlobField>{scratch};

  input.push(steal(field));

  let fields = expand_path_recurse(steal(input));

  let values = ArrayList<String>{scratch};

  values.reserve(fields.count());

  let const glob_ignore_value = runtime_state().was_glob_ignore_assigned()
                                    ? get_variable_value("GLOBIGNORE")
                                    : Maybe<String>{};
  let const has_glob_ignore =
      glob_ignore_value.has_value() && !glob_ignore_value->is_empty();
  let const should_fold_case = is_shopt_enabled(shopt_option_id::Nocaseglob);
  let const ignored_patterns =
      has_glob_ignore
          ? parse_glob_ignore_patterns(*this, glob_ignore_value->view(),
                                       should_fold_case, scratch)
          : ArrayList<glob_ignore_pattern>{scratch};
  let const extglob = get_extglob_mode();

  let const do_is_ignored = [&](StringView path) throws -> bool {
    let const last_slash = path.find_last_character('/');
    let const name =
        last_slash.has_value() ? path.substring(*last_slash + 1) : path;

    if (name == "." || name == "..") {
      return true;
    }

    let const charset = get_glob_charset_for(path);
    let const folded_path =
        should_fold_case ? utils::lowercase_for_glob(path, charset, scratch)
                         : String{scratch};
    let const subject = should_fold_case ? folded_path.view() : path;

    for (let const &pattern : ignored_patterns) {
      if (glob_ignore_pattern_matches(pattern, subject, extglob, charset)) {
        return true;
      }
    }

    return false;
  };

  for (let &f : fields) {
    if (has_glob_ignore && do_is_ignored(f.text.view())) {
      continue;
    }

    values.push(steal(f.text));
  }

  LOG(All, "the glob pattern '%s' matched %zu paths", pattern.c_str(),
      values.count());

  if (values.count() == 0) {
    let const is_failglob_on = runtime_state().failglob();
    let const is_failglob_explicit =
        runtime_state().was_failglob_set_explicitly();
    let const is_failglob_fatal =
        is_failglob_on &&
        (is_failglob_explicit || !strict_diagnostics_are_warnings());

    if (!expansion_store().glob_exempt_for_test() &&
        (is_failglob_fatal || has_literal_glob))
    {
      try {
        warn_or_throw(is_failglob_on, is_failglob_explicit, location,
                      "The glob pattern '" + pattern + "' matched no file",
                      "Probe for matches with compgen -G '" + pattern +
                          "' or relax it with shopt -u failglob outside the "
                          "kosh mood");
      } catch (ErrorBase &error) {
        if (runtime_state().get_mood() == mimic_mood::Default &&
            !execution_store().shell_is_interactive())
        {
          error.set_script_fatal();
        } else {
          mark_expansion_error(error, expansion_error_reach::Line);
        }
        throw;
      }
    }

    if (expansion_store().glob_exempt_for_test() ||
        !is_shopt_enabled(shopt_option_id::Nullglob))
    {
      values.push(steal(pattern));
    }
  }

  sort_glob_matches(values);

  return values;
}

fn
EvalContext::expand_glob_lenient(StringView pattern) throws
    -> ArrayList<String>
{
  let const scratch = scratch_allocator();
  let       values  = ArrayList<String>{scratch};

  let field = GlobField{scratch};

  field.text.append(pattern);
  field.glob_active.reserve(pattern.length);

  for (usize i = 0; i < pattern.length; i++)
    field.glob_active.push(true);

  if (!first_active_glob(field.text.view(), field.glob_active,
                         get_extglob_mode())
           .has_value())
  {
    LOG(Debug, "compgen -G probe of '%.*s' has no glob, checking existence",
        static_cast<int>(pattern.length), pattern.data);
    if (Path{pattern, scratch}.exists()) values.push_managed(pattern);

    return values;
  }

  /* at this point: field.glob_active holds an active flag for each byte of
     pattern, and pattern contains an active glob. */
  let input = ArrayList<GlobField>{scratch};

  input.push(steal(field));

  for (let &f : expand_path_recurse(steal(input)))
    values.push(steal(f.text));

  LOG(Debug, "compgen -G probe matched %zu paths", values.count());

  sort_glob_matches(values);

  return values;
}

} /* namespace koshka */
