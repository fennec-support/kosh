/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the mv utility. It handles multiple sources and
 * overwrite policy, uses atomic renames, and falls back to copy and removal
 * across filesystems.
 */

#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../base/HashSet.hpp"
#include "../base/Path.hpp"

KOSHKIT_UTIL_DECL("[-fiv] source ... destination",
                  "The mv utility renames each source to the destination.");

FLAG(MV_FORCE, Bool, 'f', "", "Overwrite an existing destination.");
FLAG(MV_INTERACTIVE, Bool, 'i', "", "Ask before overwriting a destination.");
FLAG(MV_VERBOSE, Bool, 'v', "", "Print the name of each move as it happens.");

REGISTER_KOSHKIT_UTIL_FLAGS(Mv);

namespace koshka::koshkit {

static fn
move_directory_or_fifo_across_devices(const ExecContext &ec,
                                      EvalContext       &cxt,
                                      StringView         source,
                                      StringView         target,
                                      bool               is_directory,
                                      Allocator          allocator) throws
    -> void
{
  let const target_path = Path{target, allocator};
  let const temporary_directory =
      os::make_temp_directory(target_path.parent_or_current(), ".kosh_mv");

  if (!temporary_directory.has_value())
    throw Error{
        "Unable to create a temporary directory beside '" +
        String{allocator, target}
        + "': " + os::last_system_error_message()
    };

  bool was_directory_published = false;

  defer {
    if (!was_directory_published) {
      unused(remove_path(temporary_directory->view(), allocator,
                         removal_mode::Recursive));
    }
  };

  let staged_source = temporary_directory->clone_to(allocator);

  if (!is_directory) {
    if (!os::set_file_mode(temporary_directory->view(), 0700)) {
      throw Error{"Unable to set temporary directory permissions: " +
                  os::last_system_error_message()};
    }
    staged_source.append("fifo");
  }

  if (!copy_tree_for_move(ec, cxt, source, staged_source.view(), allocator)) {
    throw Error{
        "Unable to copy '" + String{allocator, source}
          +
        "' to another file system"
    };
  }

  if (!os::rename_path(staged_source.view(), target))
    throw Error{
        "Unable to publish '" + String{allocator, target}
          +
        "': " + os::last_system_error_message()
    };

  was_directory_published = is_directory;

  if (!(is_directory ? remove_path(source, allocator, removal_mode::Recursive)
                     : os::remove_file(source)))
    throw Error{
        "Unable to remove '" + String{allocator, source}
          +
        "': " + os::last_system_error_message()
    };
}

static fn
move_across_devices(const ExecContext &ec,
                    EvalContext       &cxt,
                    StringView         source,
                    StringView         target,
                    Allocator          allocator) throws -> void
{
  let const source_path             = Path{source, allocator};
  let const is_source_symbolic_link = source_path.is_symbolic_link();

  if (!is_source_symbolic_link) {
    let const is_directory = source_path.is_directory();

    if (is_directory || os::path_is_fifo(source)) {
      move_directory_or_fifo_across_devices(ec, cxt, source, target,
                                            is_directory, allocator);

      return;
    }
  }

  /* the temporary file sits beside target because rename() cannot cross
     filesystems, and the publishing rename() must stay on target's
     filesystem. */
  let const target_path    = Path{target, allocator};
  let const temporary_path = os::write_to_named_temp_file(
      target_path.parent(), ".kosh_mv", StringView{});

  if (!temporary_path.has_value())
    throw Error{
        "Unable to create a temporary file beside '" +
        String{allocator, target}
        + "': " + os::last_system_error_message()
    };

  defer {
    unused(os::remove_file(temporary_path->text().view()));
  };

  if (is_source_symbolic_link) {
    let const link_target = os::read_symlink(source, allocator);

    if (!link_target.has_value())
      throw Error{
          "Unable to read the symlink '" + String{allocator, source}
            +
          "': " + os::last_system_error_message()
      };

    if (!os::remove_file(temporary_path->text().view()) ||
        !os::create_symlink(link_target->view(), temporary_path->text().view()))
    {
      throw Error{
          "Unable to create a temporary symlink beside '" +
          String{allocator, target}
          + "': " + os::last_system_error_message()
      };
    }
  } else {
    copy_file_or_throw(source, temporary_path->text().view(),
                       copy_force_mode::Normal, allocator);

    os::file_status source_status{};
    let const       has_source_status = os::stat_path(source, source_status);

    if (has_source_status &&
        !os::set_file_mode(temporary_path->text().view(), source_status.mode))
    {
      throw Error{
          "Unable to preserve the mode of '" + String{allocator, source}
            +
          "': " + os::last_system_error_message()
      };
    }

    if (has_source_status &&
        !os::set_file_times(temporary_path->text().view(),
                            {source_status.access_time,
                             source_status.access_nanoseconds,
                             source_status.modification_time,
                             source_status.modification_nanoseconds}))
    {
      throw Error{
          "Unable to preserve the times of '" + String{allocator, source}
            +
          "': " + os::last_system_error_message()
      };
    }
  }

  if (!os::rename_path(temporary_path->text().view(), target))
    throw Error{
        "Unable to publish '" + String{allocator, target}
          +
        "': " + os::last_system_error_message()
    };

  if (!os::remove_file(source))
    throw Error{
        "Unable to remove '" + String{allocator, source}
          +
        "': " + os::last_system_error_message()
    };
}

fn
Mv::execute(const ExecContext               &ec,
            EvalContext                     &cxt,
            const ArrayList<String>         &args,
            const ArrayList<SourceLocation> &arg_locations) const throws
    -> i32
{
  KOSHKIT_PARSE_OPERANDS_OR_HELP(args, arg_locations);

  if (operands.count() < 2) return report_usage_error(ec, cxt, args[0].view());

  let const destination = operands[operands.count() - 1].view();
  let const is_destination_directory =
      Path{destination, cxt.scratch_allocator()}.is_directory();
  let const should_prompt =
      FLAG_MV_INTERACTIVE.is_enabled() &&
      (!FLAG_MV_FORCE.is_enabled() ||
       FLAG_MV_INTERACTIVE.position() > FLAG_MV_FORCE.position());

  if (operands.count() > 2 && !is_destination_directory) {
    report_soft_koshkit_error(
        ec, cxt, operand_locations[operands.count() - 1],
        "The destination '" + String{cxt.scratch_allocator(), destination} +
            "' is not a directory, so it cannot hold several sources");

    return 1;
  }

  /* at this point: operands holds at least two entries, and
     is_destination_directory is true when several sources are given. */
  let output        = String{cxt.scratch_allocator()};
  let moved_targets = HashSet{heap_allocator()};
  i32 status        = 0;

  for (usize i = 0; i + 1 < operands.count(); i++) {
    let const source = operands[i].view();
    let       target = String{cxt.scratch_allocator(), destination};

    if (is_destination_directory) {
      let target_path = Path{destination, cxt.scratch_allocator()};

      target_path.append(
          Path{source, cxt.scratch_allocator()}.normalized().filename());
      target = target_path.text();
    }

    if (moved_targets.contains(target.view())) {
      report_soft_koshkit_error(ec, cxt, operand_locations[i],
                                "'" + String{cxt.scratch_allocator(), source} +
                                    "' would overwrite '" + target +
                                    "', which this command just created");
      status = 1;
      continue;
    }

    os::file_status source_status{}, target_status{};
    if (os::stat_path(source, source_status) &&
        source_status.has_file_identity &&
        os::stat_path(target.view(), target_status) &&
        target_status.has_file_identity &&
        source_status.device_id == target_status.device_id &&
        source_status.file_id == target_status.file_id)
    {
      report_soft_koshkit_error(ec, cxt, operand_locations[i],
                                "'" + String{cxt.scratch_allocator(), source} +
                                    "' and '" + target + "' are the same file");
      status = 1;
      continue;
    }

    if (should_prompt) {
      let const target_path = Path{target.view(), cxt.scratch_allocator()};

      if ((target_path.exists() || target_path.is_symbolic_link()) &&
          !confirm_koshkit_action(ec, "overwrite '" + target + "'?",
                                  confirm_default::No))
      {
        continue;
      }
    }

    try {
      if (!os::rename_path(source, target.view())) {
        if (errno != EXDEV) {
          report_soft_koshkit_error(
              ec, cxt, operand_locations[i],
              "Unable to move '" + String{cxt.scratch_allocator(), source} +
                  "' to '" + target + "' because " +
                  os::last_system_error_message());
          status = 1;
          continue;
        }

        move_across_devices(ec, cxt, source, target.view(),
                            cxt.scratch_allocator());
      }
    } catch (Error &error) {
      report_soft_koshkit_error(ec, cxt, operand_locations[i],
                                error.message().view());
      status = 1;
      continue;
    }

    unused(moved_targets.add(target.view()));

    if (FLAG_MV_VERBOSE.is_enabled())
      output += "renamed '" + String{cxt.scratch_allocator(), source} +
                "' -> '" + target + "'\n";
  }

  ec.print_to_stdout(output);

  return status;
}

} /* namespace koshka::koshkit */
