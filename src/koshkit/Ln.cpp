/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the ln utility. It creates hard or symbolic links,
 * handles multiple targets, applies logical or physical source policy, and
 * replaces destinations when requested.
 */

#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../base/Path.hpp"
#include "../base/Trace.hpp"

KOSHKIT_UTIL_DECL("[-fLPs] target ... link",
                  "The ln utility can create links to files.");

FLAG(LN_SYMBOLIC, Bool, 's', "", "Create a symbolic link.");
FLAG(LN_FORCE, Bool, 'f', "", "Remove an existing destination first.");
FLAG(LN_LOGICAL, Bool, 'L', "", "Follow symbolic link sources.");
FLAG(LN_PHYSICAL, Bool, 'P', "", "Link symbolic link sources themselves.");

REGISTER_KOSHKIT_UTIL_FLAGS(Ln);

namespace koshka::koshkit {

/* memory: each destination path string comes from scratch_allocator(), which
           the simple command releases with its scratch mark.
   time:   O(operands) iterations, each with up to two stat_path() calls, an
           optional remove_file() under -f, an optional canonical_path() for a
           hard link resolved with -L, and one link creation. */
fn
Ln::execute(const ExecContext               &ec,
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

  if (operands.count() > 2 && !is_destination_directory) {
    report_soft_koshkit_error(
        ec, cxt, operand_locations[operands.count() - 1],
        "The destination '" + String{cxt.scratch_allocator(), destination} +
            "' is not a directory",
        "Pass a single target, or give a directory as the destination");

    return 1;
  }

  /* at this point: operands holds at least two paths, and destination is a
     directory when there is more than one target. */
  i32 status = 0;

  for (usize i = 0; i + 1 < operands.count(); i++) {
    let const target = operands[i].view();
    let       link   = String{cxt.scratch_allocator(), destination};

    if (is_destination_directory) {
      let link_path = Path{destination, cxt.scratch_allocator()};

      usize target_end = target.length;

      while (target_end > 0 &&
             os::is_directory_separator(target[target_end - 1]))
      {
        target_end--;
      }

      link_path.append(
          Path::filename(target.substring_of_length(0, target_end)));
      link = link_path.text();
    }

    let         link_target = target;
    Maybe<Path> resolved_target;
    if (!FLAG_LN_SYMBOLIC.is_enabled() &&
        FLAG_LN_LOGICAL.position() > FLAG_LN_PHYSICAL.position())
    {
      resolved_target = os::canonical_path(Path{target});
      if (!resolved_target.has_value()) {
        KOSHKIT_REPORT_PATH_ERROR_AT(operand_locations[i], "resolve",
                                     operands[i]);
        status = 1;
        continue;
      }
      link_target = resolved_target->view();
    }

    /* the same-file check runs before -f removes the link, so ln -f a a reports
       an error instead of removing a. */
    let       target_status = os::file_status{};
    let       link_status   = os::file_status{};
    let const is_same_file  = os::stat_path(link_target, target_status) &&
                             os::stat_path(link.view(), link_status) &&
                             target_status.has_file_identity &&
                             link_status.has_file_identity &&
                             target_status.device_id == link_status.device_id &&
                             target_status.file_id == link_status.file_id;

    if (is_same_file) {
      report_soft_koshkit_error(ec, cxt,
                                "'" + String{cxt.scratch_allocator(), target} +
                                    "' and '" + link + "' are the same file");
      status = 1;
      continue;
    }

    if (FLAG_LN_FORCE.is_enabled()) os::remove_file(link.view());

    let const did_create = FLAG_LN_SYMBOLIC.is_enabled()
                               ? os::create_symlink(link_target, link.view())
                               : os::create_hard_link(link_target, link.view());

    if (!did_create) {
      let const reason =
          os::last_system_error_is_missing_file()
              ? String{cxt.scratch_allocator(), "No such file or directory"}
              : os::last_system_error_message();

      report_soft_koshkit_error(ec, cxt,
                                "Cannot create link '" + link + "': " + reason);
      status = 1;
    }
  }

  return status;
}

} /* namespace koshka::koshkit */
