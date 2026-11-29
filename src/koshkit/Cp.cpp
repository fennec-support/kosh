/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the cp utility. It copies files and directory trees,
 * handles overwrite policy, follows or preserves symbolic links, and
 * optionally preserves modes and timestamps.
 */

#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../base/HashSet.hpp"
#include "../base/Path.hpp"

KOSHKIT_UTIL_DECL("[-fHiLlnPpRrsvx] [-t directory] source ... [destination]",
                  "The cp utility can copy each source to the destination.");

FLAG(CP_ARCHIVE, Bool, 'a', "archive", "Copy as -R, -P, and -p together.");
FLAG(CP_RECURSIVE_R, Bool, 'r', "", "Copy directories and their contents.");
FLAG(CP_RECURSIVE_UPPER, Bool, 'R', "", "Copy directories and their contents.");
FLAG(CP_FORCE, Bool, 'f', "", "Remove a destination that cannot be opened.");
FLAG(CP_INTERACTIVE, Bool, 'i', "", "Ask before overwriting a destination.");
FLAG(CP_TARGET_DIRECTORY,
     String,
     't',
     "target-directory",
     "Copy every operand into this directory.");
FLAG(CP_NO_CLOBBER,
     Bool,
     'n',
     "no-clobber",
     "Keep every destination file that already exists.");
FLAG(CP_LINK, Bool, 'l', "link", "Hard link files instead of copying them.");
FLAG(CP_SYMBOLIC_LINK,
     Bool,
     's',
     "symbolic-link",
     "Make symbolic links instead of copying files.");
FLAG(CP_PRESERVE, Bool, 'p', "", "Preserve file mode and timestamps.");
FLAG(CP_VERBOSE, Bool, 'v', "", "Print the name of each copy as it happens.");
FLAG(CP_FOLLOW_ROOT,
     Bool,
     'H',
     "",
     "Follow a symbolic link given on the command line.");
FLAG(CP_FOLLOW_ALL, Bool, 'L', "", "Follow every symbolic link.");
FLAG(CP_FOLLOW_NONE, Bool, 'P', "", "Copy symbolic links as links.");
FLAG(CP_ONE_FILE_SYSTEM,
     Bool,
     'x',
     "one-file-system",
     "Do not copy the contents of a directory on another file system.");

REGISTER_KOSHKIT_UTIL_FLAGS(Cp);

namespace koshka::koshkit {

namespace {

enum class cp_recursive_mode : u8
{
  SinglePath,
  Recursive,
};

struct cp_directory_identity
{
  u64 device_id;
  u64 file_id;
};

enum class cp_link_mode : u8
{
  Copy,
  Hard,
  Symbolic,
};

} /* namespace */

enum class cp_symlink_mode : u8
{
  Preserve,
  FollowRoot,
  FollowAll,
};

namespace {

struct CpOptions
{
  bool              should_force;
  bool              should_preserve;
  bool              is_verbose;
  cp_recursive_mode recursive_mode;
  cp_symlink_mode   symlink_mode;
  bool              is_one_file_system;
  Maybe<u64>        root_device_id;
  bool              is_operand_root{true};
  /* cp -p fails when the mode cannot be preserved, and mv keeps going. */
  bool         should_report_mode_failure{true};
  bool         should_keep_existing{false};
  cp_link_mode link_mode{cp_link_mode::Copy};
  /* the files this command wrote, tracked while several sources can meet. */
  HashSet *created_file_targets{nullptr};

  fn
  for_child() const -> CpOptions
  {
    let child = *this;

    if (symlink_mode != cp_symlink_mode::FollowAll)
      child.symlink_mode = cp_symlink_mode::Preserve;
    child.is_operand_root = false;

    return child;
  }
};

} /* namespace */

static fn
report_copy_error(const ExecContext &ec,
                  EvalContext       &cxt,
                  const Error       &error) throws -> void
{
  if (error.detail_message().is_empty()) {
    report_soft_koshkit_error(ec, cxt, error.message().view());

    return;
  }

  report_soft_koshkit_error(ec, cxt, error.message().view(),
                            error.detail_message());
}

static fn
copy_file(const ExecContext &ec,
          StringView         source,
          StringView         destination,
          const CpOptions   &options,
          Allocator          allocator) throws -> void
{
  copy_file_or_throw(source, destination,
                     options.should_force ? copy_force_mode::Force
                                          : copy_force_mode::Normal,
                     allocator);

  if (options.is_verbose)
    ec.print_to_stdout("'" + String{allocator, source} + "' -> '" +
                       String{allocator, destination} + "'\n");
}

static fn
link_file(const ExecContext &ec,
          StringView         source,
          StringView         destination,
          const CpOptions   &options,
          Allocator          allocator) throws -> void
{
  let const source_path      = Path{source, allocator};
  let const destination_path = Path{destination, allocator};
  let const is_symbolic      = options.link_mode == cp_link_mode::Symbolic;

  if (is_symbolic && !source_path.is_absolute() &&
      !destination_path.parent_or_current().is_same_file_as(
          Path{".", allocator}))
  {
    throw ErrorWithDetails{
        "Cannot create the relative symbolic link '" +
            String{allocator, destination}
            + "' outside the current directory",
        "Pass an absolute source, or run cp in the destination directory"
    };
  }

  let         link_target = source;
  Maybe<Path> resolved_source;

  if (!is_symbolic && options.symlink_mode != cp_symlink_mode::Preserve &&
      source_path.is_symbolic_link())
  {
    resolved_source = os::canonical_path(source_path);

    if (!resolved_source.has_value()) {
      throw Error{
          "Unable to read '" + String{allocator, source}
            +
          "': " + os::last_system_error_message()
      };
    }

    link_target = resolved_source->view();
  }

  let const do_create_link = [&](StringView path) wontthrow -> bool {
    return is_symbolic ? os::create_symlink(source, path, destination)
                       : os::create_hard_link(link_target, path);
  };

  bool did_create = do_create_link(destination);

  /* A private directory keeps the temporary link ours even when rename
     leaves both names in place because they link to the same inode. */
  if (!did_create && options.should_force &&
      (destination_path.exists() || destination_path.is_symbolic_link()))
  {
    let const temporary = os::make_temp_directory(
        destination_path.parent_or_current(), ".kosh-cp");

    if (!temporary.has_value())
      throw Error{
          "Unable to create a temporary directory beside '" +
          String{allocator, destination}
          +
          "': " + os::last_system_error_message()
      };

    defer { unused(os::remove_directory(temporary->view())); };
#if K_PLATFORM_IS K_POSIX
    if (!os::set_file_mode(temporary->view(), 0700))
      throw Error{"Unable to set the temporary directory permissions: " +
                  os::last_system_error_message()};
#endif

    let fresh = temporary->clone_to(allocator);
    fresh.append("link");
    if (!do_create_link(fresh.view()))
      throw Error{
          "Unable to replace '" + String{allocator, destination}
            +
          "': " + os::last_system_error_message()
      };

    defer { unused(os::remove_file(fresh.view())); };
    if (!os::rename_path(fresh.view(), destination))
      throw Error{
          "Unable to replace '" + String{allocator, destination}
            +
          "': " + os::last_system_error_message()
      };

    did_create = true;
  }

  if (!did_create) {
    let const link_kind = StringView{is_symbolic ? "symbolic" : "hard"};

    throw Error{
        "Unable to create the " + String{allocator, link_kind  }
          + " link '" +
        String{allocator, destination}
          +
        "': " + os::last_system_error_message()
    };
  }

  if (options.is_verbose)
    ec.print_to_stdout("'" + String{allocator, source} + "' -> '" +
                       String{allocator, destination} + "'\n");
}

static fn
join_with_operand_separator(StringView parent,
                            StringView name,
                            Allocator  allocator) throws -> Path
{
  let joined = Path{parent, allocator};

  if (parent.length == 0 ||
      os::is_directory_separator(parent[parent.length - 1]))
  {
    joined.append_raw(name);

    return joined;
  }

  let separator = os::DIRECTORY_SEPARATOR;

  for (usize position = parent.length; position > 0; position--) {
    if (os::is_directory_separator(parent[position - 1])) {
      separator = parent[position - 1];
      break;
    }
  }

  joined.append_raw(StringView{&separator, 1});
  joined.append_raw(name);

  return joined;
}

static fn
source_file_status(StringView source) throws -> Maybe<os::file_status>
{
  os::file_status status{};

  if (!os::stat_path_following(source, status)) return {};

  return status;
}

/* gives a copy its mode, the source mode without the creation mask for a
   new destination, and with -p the source mode and times. cp -p fails when the
   mode or times cannot be preserved. */
static fn
apply_copied_attributes(const Maybe<os::file_status> &source_status,
                        StringView                    destination,
                        const CpOptions              &options,
                        bool                          did_destination_exist,
                        Allocator                     allocator) throws -> void
{
  if (!source_status.has_value()) return;

  if ((options.should_preserve || !did_destination_exist) &&
      !os::set_file_mode(destination,
                         options.should_preserve
                             ? source_status->mode & 0777
                             : source_status->mode & 0777 &
                                   ~os::get_file_creation_mask()) &&
      options.should_preserve && options.should_report_mode_failure)
  {
    throw Error{
        "Unable to preserve the mode of '" + String{allocator, destination}
          +
        "': " + os::last_system_error_message()
    };
  }

  if (options.should_preserve &&
      !os::set_file_times(destination,
                          {source_status->access_time,
                           source_status->access_nanoseconds,
                           source_status->modification_time,
                           source_status->modification_nanoseconds}))
  {
    throw Error{
        "Unable to preserve timestamps for '" + String{allocator, destination}
          +
        "': " + os::last_system_error_message()
    };
  }
}

static fn
copy_path(const ExecContext                &ec,
          EvalContext                      &cxt,
          StringView                        source,
          StringView                        destination,
          const CpOptions                  &options,
          Allocator                         allocator,
          const os::file_status            *known_lstat,
          ArrayList<cp_directory_identity> &active_directories) throws
    -> bool
{
  let const source_path      = Path{source, allocator};
  let const destination_path = Path{destination, allocator};

  let const was_destination_present = destination_path.exists();

  let const is_same_file =
      was_destination_present && source_path.is_same_file_as(destination_path);

  let const is_destination_link =
      is_same_file && destination_path.is_symbolic_link();

  if (is_same_file && options.link_mode == cp_link_mode::Hard &&
      !is_destination_link)
  {
    return true;
  }

  if (is_same_file &&
      (options.link_mode == cp_link_mode::Copy || !is_destination_link))
  {
    throw Error{
        "'" + String{allocator, source     }
          + "' and '" +
        String{allocator, destination}
          + "' are the same file"
    };
  }

  let const is_source_symlink =
      options.symlink_mode == cp_symlink_mode::Preserve &&
      (known_lstat != nullptr ? os::file_type_letter(known_lstat->mode) == 'l'
                              : source_path.is_symbolic_link());
  /* a dangling link at destination also counts as existing. */
  let const should_keep_destination =
      options.should_keep_existing &&
      (was_destination_present || destination_path.is_symbolic_link());

  if (options.created_file_targets != nullptr &&
      !options.should_keep_existing &&
      options.created_file_targets->contains(destination))
  {
    throw Error{
        "'" + String{allocator, source     }
          + "' would overwrite '" +
        String{allocator, destination}
          + "', which this command just created"
    };
  }

  if (is_source_symlink && options.link_mode == cp_link_mode::Copy) {
    if (let const target = os::read_symlink(source, allocator)) {
      if (should_keep_destination) return true;

      let const is_destination_blocking_symlink =
          destination_path.exists() || destination_path.is_symbolic_link();

      if (is_destination_blocking_symlink && !os::remove_file(destination)) {
        throw Error{
            "Unable to remove '" + String{allocator, destination}
              +
            "': " + os::last_system_error_message()
        };
      }

      if (!os::create_symlink(target->view(), destination)) {
        throw Error{
            "Unable to create the symlink '" + String{allocator, destination}
              +
            "': " + os::last_system_error_message()
        };
      }

      if (options.is_verbose)
        ec.print_to_stdout("'" + String{allocator, source} + "' -> '" +
                           String{allocator, destination} + "'\n");

      if (options.created_file_targets != nullptr) {
        unused(options.created_file_targets->add(destination));
      }

      return true;
    }
  }

  let source_status = Maybe<os::file_status>{};

  if (known_lstat != nullptr && os::file_type_letter(known_lstat->mode) != 'l')
  {
    source_status = *known_lstat;
  } else {
    source_status = source_file_status(source);
  }

  let const is_source_directory =
      source_status.has_value()
          ? os::file_type_letter(source_status->mode) == 'd'
          : source_path.is_directory();

  if (is_source_directory && !is_source_symlink) {
    if (options.recursive_mode == cp_recursive_mode::SinglePath)
      throw Error{
          "'" + String{allocator, source}
            +
          "' is a directory, pass -r to copy it"
      };

    if (options.is_operand_root ||
        options.symlink_mode == cp_symlink_mode::FollowAll)
    {
      let const source_absolute =
          Path{source, allocator}.to_absolute().normalized();
      let const destination_absolute =
          Path{destination, allocator}.to_absolute().normalized();
      let source_prefix = source_absolute.text().clone();

      if (!os::is_directory_separator(source_prefix.back()))
        source_prefix.push(os::DIRECTORY_SEPARATOR);

      let is_destination_inside_source =
          destination_absolute.view() == source_absolute.view() ||
          destination_absolute.view().starts_with(source_prefix.view());

      if (!is_destination_inside_source) {
        let const resolved_source = os::canonical_path(source_absolute);
        let resolved_destination  = os::canonical_path(destination_absolute);

        if (!resolved_destination.has_value()) {
          if (let const parent =
                  os::canonical_path(destination_absolute.parent()))
          {
            resolved_destination = parent->clone();
            resolved_destination->append(destination_absolute.filename());
          }
        }

        if (resolved_source.has_value() && resolved_destination.has_value()) {
          let resolved_prefix = resolved_source->text().clone();

          if (!os::is_directory_separator(resolved_prefix.back()))
            resolved_prefix.push(os::DIRECTORY_SEPARATOR);
          is_destination_inside_source =
              resolved_destination->view() == resolved_source->view() ||
              resolved_destination->view().starts_with(resolved_prefix.view());
        }
      }

      if (is_destination_inside_source) {
        throw ErrorWithDetails{
            "Cannot copy '" + String{allocator, source}
              + "' into itself",
            "The destination is inside the source directory"
        };
      }
    }

    let const has_identity =
        source_status.has_value() && source_status->has_file_identity;

    if (has_identity) {
      for (let const &identity : active_directories) {
        if (identity.device_id == source_status->device_id &&
            identity.file_id == source_status->file_id)
        {
          throw Error{
              "Cannot copy cyclic symbolic link '" + String{allocator, source}
                +
              "'"
          };
        }
      }

      active_directories.push(
          {source_status->device_id, source_status->file_id});
    }

    defer {
      if (has_identity) active_directories.pop_back();
    };

    let const did_destination_exist =
        Path{destination, allocator}.is_directory();

    if (!did_destination_exist && !os::make_directory(destination, 0700)) {
      throw Error{
          "Unable to create the directory '" + String{allocator, destination}
            +
          "': " + os::last_system_error_message()
      };
    }

    /* at this point: destination is a directory, and source is a directory
       that is not copied as a symbolic link. active_directories holds the
       identity of source when has_identity is set. */
    let const directory_scratch = cxt.expansion_store().scratch_arena().mark();

    defer {
      cxt.expansion_store().scratch_arena().release(directory_scratch);
    };

    let child_options        = options.for_child();
    let is_other_file_system = false;

    if (options.is_one_file_system && source_status.has_value()) {
      if (!options.root_device_id.has_value())
        child_options.root_device_id = source_status->device_id;
      else
        is_other_file_system =
            source_status->device_id != *options.root_device_id;
    }

    bool did_succeed = true;

    if (!is_other_file_system) {
      let names = os::list_directory_status(source, allocator);

      if (!names.has_value())
        throw Error{
            "Unable to read the directory '" + String{allocator, source}
              +
            "': " + os::last_system_error_message()
        };

      for (let const &entry : *names) {
        if (os::INTERRUPT_REQUESTED) return false;

        let const child_scratch = cxt.expansion_store().scratch_arena().mark();

        defer {
          cxt.expansion_store().scratch_arena().release(child_scratch);
        };

        let const child_source = join_with_operand_separator(
            source, entry.child.name.view(), allocator);
        let const child_destination = join_with_operand_separator(
            destination, entry.child.name.view(), allocator);

        try {
          if (!copy_path(ec, cxt, child_source.view(), child_destination.view(),
                         child_options, allocator,
                         entry.has_status ? &entry.status : nullptr,
                         active_directories))
            did_succeed = false;
        } catch (const BrokenPipeExit &) {
          throw;
        } catch (const Error &error) {
          report_copy_error(ec, cxt, error);
          did_succeed = false;
        }

        if (os::INTERRUPT_REQUESTED) return false;
      }
    }

    if (!should_keep_destination) {
      apply_copied_attributes(source_status, destination, options,
                              did_destination_exist, allocator);
    }

    return did_succeed;
  }

  if (should_keep_destination) {
    if (source_status.has_value() || source_path.exists()) {
      return true;
    }

    throw Error{
        "Unable to read '" + String{allocator, source}
          +
        "': " + os::last_system_error_message()
    };
  }

  if (options.link_mode != cp_link_mode::Copy) {
    if (!source_status.has_value() && !source_path.is_symbolic_link()) {
      throw Error{
          "Unable to read '" + String{allocator, source}
            +
          "': " + os::last_system_error_message()
      };
    }

    link_file(ec, source, destination, options, allocator);

    if (options.created_file_targets != nullptr) {
      unused(options.created_file_targets->add(destination));
    }

    return true;
  }

  let const source_type_letter = source_status.has_value()
                                     ? os::file_type_letter(source_status->mode)
                                     : '-';

  if (options.recursive_mode == cp_recursive_mode::Recursive &&
      source_type_letter != '-')
  {
    if (source_type_letter != 'p') {
      throw Error{
          "'" + String{allocator, source}
            + "' is a special file, skipping it"
      };
    }

    if (!os::make_fifo(destination, source_status->mode & 0777)) {
      throw Error{
          "Unable to create the FIFO '" + String{allocator, destination}
            +
          "': " + os::last_system_error_message()
      };
    }

    if (options.should_preserve &&
        !os::set_file_mode(destination, source_status->mode & 0777) &&
        options.should_report_mode_failure)
    {
      throw Error{
          "Unable to preserve the mode of '" + String{allocator, destination}
            +
          "': " + os::last_system_error_message()
      };
    }

    return true;
  }

  let const is_destination_link_to_unlink_before_copy =
      destination_path.is_symbolic_link();

  if (is_destination_link_to_unlink_before_copy &&
      !os::remove_file(destination))
  {
    throw Error{
        "Unable to remove '" + String{allocator, destination}
          +
        "': " + os::last_system_error_message()
    };
  }

  /* at this point: destination is not a symbolic link, since a link at
     destination was removed above. */
  let const did_destination_exist =
      was_destination_present && !is_destination_link_to_unlink_before_copy;

  copy_file(ec, source, destination, options, allocator);

  apply_copied_attributes(source_status, destination, options,
                          did_destination_exist, allocator);

  if (options.created_file_targets != nullptr) {
    unused(options.created_file_targets->add(destination));
  }

  return true;
}

fn
Cp::execute(const ExecContext               &ec,
            EvalContext                     &cxt,
            const ArrayList<String>         &args,
            const ArrayList<SourceLocation> &arg_locations) const throws
    -> i32
{
  KOSHKIT_PARSE_OPERANDS_OR_HELP(args, arg_locations);

  let const has_target_directory = FLAG_CP_TARGET_DIRECTORY.is_set();

  if (operands.count() < (has_target_directory ? 1u : 2u)) {
    return report_usage_error(ec, cxt, args[0].view());
  }

  if (FLAG_CP_LINK.is_enabled() && FLAG_CP_SYMBOLIC_LINK.is_enabled()) {
    KOSHKIT_REPORT_ERROR_AT(FLAG_CP_SYMBOLIC_LINK.value_location(),
                            "Conflicting flags",
                            "-l cannot be combined with -s");

    return 2;
  }

  let const is_archive     = FLAG_CP_ARCHIVE.is_enabled();
  let const recursive_mode = FLAG_CP_RECURSIVE_R.is_enabled() ||
                                     FLAG_CP_RECURSIVE_UPPER.is_enabled() ||
                                     is_archive
                                 ? cp_recursive_mode::Recursive
                                 : cp_recursive_mode::SinglePath;

  usize           symlink_position = 0;
  cp_symlink_mode symlink_mode     = FLAG_CP_LINK.is_enabled()
                                         ? cp_symlink_mode::FollowAll
                                         : cp_symlink_mode::Preserve;

  if (FLAG_CP_FOLLOW_ROOT.is_enabled()) {
    symlink_position = FLAG_CP_FOLLOW_ROOT.position();
    symlink_mode     = cp_symlink_mode::FollowRoot;
  }

  if (FLAG_CP_FOLLOW_ALL.is_enabled()) {
    if (FLAG_CP_FOLLOW_ALL.position() > symlink_position) {
      symlink_position = FLAG_CP_FOLLOW_ALL.position();
      symlink_mode     = cp_symlink_mode::FollowAll;
    }
  }

  if (FLAG_CP_FOLLOW_NONE.is_enabled() &&
      FLAG_CP_FOLLOW_NONE.position() > symlink_position)
  {
    symlink_mode = cp_symlink_mode::Preserve;
  }

  if (is_archive && FLAG_CP_ARCHIVE.position() > symlink_position) {
    symlink_mode = cp_symlink_mode::Preserve;
  }

  if (recursive_mode == cp_recursive_mode::SinglePath &&
      !FLAG_CP_FOLLOW_NONE.is_enabled())
  {
    symlink_mode = cp_symlink_mode::FollowRoot;
  }

  let options = CpOptions{FLAG_CP_FORCE.is_enabled(),
                          FLAG_CP_PRESERVE.is_enabled() || is_archive,
                          FLAG_CP_VERBOSE.is_enabled(),
                          recursive_mode,
                          symlink_mode,
                          FLAG_CP_ONE_FILE_SYSTEM.is_enabled(),
                          Maybe<u64>{}};

  options.should_keep_existing = FLAG_CP_NO_CLOBBER.is_enabled();

  if (FLAG_CP_LINK.is_enabled()) options.link_mode = cp_link_mode::Hard;
  if (FLAG_CP_SYMBOLIC_LINK.is_enabled())
    options.link_mode = cp_link_mode::Symbolic;

  let const should_prompt =
      FLAG_CP_INTERACTIVE.is_enabled() &&
      (!options.should_force ||
       FLAG_CP_INTERACTIVE.position() > FLAG_CP_FORCE.position());
  let const destination = has_target_directory
                              ? FLAG_CP_TARGET_DIRECTORY.value()
                              : operands[operands.count() - 1].view();
  let const source_count =
      has_target_directory ? operands.count() : operands.count() - 1;
  let const is_destination_directory =
      Path{destination, cxt.scratch_allocator()}.is_directory();

  if (has_target_directory && !is_destination_directory) {
    throw ErrorWithLocationAndDetails{
        FLAG_CP_TARGET_DIRECTORY.value_location(),
        "The destination '" + String{cxt.scratch_allocator(), destination}
          +
            "' is not a directory",
        "Pass an existing directory after -t"
    };
  }

  if (operands.count() > 2 && !is_destination_directory) {
    throw ErrorWithLocationAndDetails{
        operand_locations[operands.count() - 1],
        "The destination '" + String{cxt.scratch_allocator(), destination}
          +
            "' is not a directory, so it cannot hold several sources",
        "Pass a directory as the last operand, or copy one source"
    };
  }

  /* at this point: at least one source is present, and destination is a
     directory whenever more than one source is given. */
  /* the list may grow inside a child scratch mark, so it uses the heap. */
  ArrayList<cp_directory_identity> active_directories{heap_allocator()};
  let created_file_targets = HashSet{heap_allocator()};
  i32 status               = 0;

  if (source_count > 1) options.created_file_targets = &created_file_targets;

  for (usize i = 0; i < source_count; i++) {
    let const source = operands[i].view();
    let       target = String{cxt.scratch_allocator(), destination};

    usize source_end = source.length;

    while (source_end > 1 && os::is_directory_separator(source[source_end - 1]))
      source_end--;

    /* the contents of a source whose last component is . or .. merge into
       the destination. */
    let const source_leaf =
        Path::filename(source.substring_of_length(0, source_end));
    let const is_contents_source = source_leaf == "." || source_leaf == "..";

    if (is_destination_directory && !is_contents_source) {
      let const source_path =
          Path{source, cxt.scratch_allocator()}.normalized();
      let const leaf = source_path.filename();

      target = join_with_operand_separator(destination, leaf,
                                           cxt.scratch_allocator())
                   .text();
    }

    let const source_path = Path{source, cxt.scratch_allocator()};
    let const is_directory_source =
        source_path.is_directory() &&
        (options.symlink_mode != cp_symlink_mode::Preserve ||
         !source_path.is_symbolic_link());

    if (!is_directory_source && !options.should_keep_existing &&
        created_file_targets.contains(target.view()))
    {
      report_soft_koshkit_error(ec, cxt, operand_locations[i],
                                "'" + String{cxt.scratch_allocator(), source} +
                                    "' would overwrite '" + target +
                                    "', which this command just created");
      status = 1;
      continue;
    }

    let const should_confirm =
        should_prompt && Path{target.view(), cxt.scratch_allocator()}.exists();

    if (should_confirm &&
        !confirm_koshkit_action(ec, "overwrite '" + target + "'?",
                                confirm_default::No))
    {
      continue;
    }

    let source_options = options;

    if (should_confirm && !is_directory_source &&
        options.link_mode != cp_link_mode::Copy)
    {
      source_options.should_force = true;
    }

    try {
      if (!copy_path(ec, cxt, source, target.view(), source_options,
                     cxt.scratch_allocator(), nullptr, active_directories))
      {
        status = 1;
      }
    } catch (const BrokenPipeExit &) {
      throw;
    } catch (const Error &error) {
      report_copy_error(ec, cxt, error);
      status = 1;
    }

    if (os::INTERRUPT_REQUESTED) return 130;
  }

  return status;
}

fn
copy_tree_for_move(const ExecContext &ec,
                   EvalContext       &cxt,
                   StringView         source,
                   StringView         destination,
                   Allocator          allocator) throws -> bool
{
  let const options = CpOptions{
      .should_force               = false,
      .should_preserve            = true,
      .is_verbose                 = false,
      .recursive_mode             = cp_recursive_mode::Recursive,
      .symlink_mode               = cp_symlink_mode::Preserve,
      .is_one_file_system         = false,
      .root_device_id             = None,
      .should_report_mode_failure = false,
  };
  /* the list may grow inside a child scratch mark, so it uses the heap. */
  let active_directories = ArrayList<cp_directory_identity>{heap_allocator()};

  return copy_path(ec, cxt, source, destination, options, allocator, nullptr,
                   active_directories);
}

} /* namespace koshka::koshkit */
