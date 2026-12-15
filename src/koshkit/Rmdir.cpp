/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the rmdir utility. It removes empty operand directories
 * and can continue upward through empty parent directories.
 */

#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"

KOSHKIT_UTIL_DECL("[-p] directory ...", "Remove each empty directory.");

FLAG(RMDIR_PARENTS, Bool, 'p', "", "Remove empty parent directories.");

REGISTER_KOSHKIT_UTIL_FLAGS(Rmdir);

namespace koshka::koshkit {

/* time:   one os::remove_directory() call per operand, and with -p one more
           call per parent up to the first failure, so O(operands + removed
           parents) calls. */
fn
Rmdir::execute(const ExecContext               &ec,
               EvalContext                     &cxt,
               const ArrayList<String>         &args,
               const ArrayList<SourceLocation> &arg_locations) const throws -> i32
{
  KOSHKIT_PARSE_OPERANDS_OR_HELP(args, arg_locations);

  if (operands.is_empty()) return report_usage_error(ec, cxt, args[0].view());

  let const allocator = cxt.scratch_allocator();
  i32       status    = 0;

  for (usize operand_index = 0; operand_index < operands.count();
       operand_index++)
  {
    let const &operand = operands[operand_index];

    if (!os::remove_directory(operand.view())) {
      KOSHKIT_REPORT_ERROR_AT(operand_locations[operand_index],
                              "Failed to remove '" + operand +
                                  "': " + os::last_system_error_message());
      status = 1;
      continue;
    }

    if (FLAG_RMDIR_PARENTS.is_enabled()) {
      let       current     = operand.view();
      let const root_length = os::path_root_length(current);

      loop {
        usize length = current.length;

        while (length > root_length &&
               os::is_directory_separator(current[length - 1]))
        {
          length--;
        }

        if (length <= root_length) break;

        let const spelling          = current.substring_of_length(0, length);
        let const filename          = Path::filename(spelling);
        let const filename_position = length - filename.length;

        if (filename_position <= root_length) break;
        current = spelling.substring_of_length(0, filename_position - 1);

        if (!os::remove_directory(current)) {
          KOSHKIT_REPORT_ERROR_AT(operand_locations[operand_index],
                                  "Failed to remove '" +
                                      String{allocator, current} +
                                      "': " + os::last_system_error_message());
          status = 1;
          break;
        }
      }
    }
  }

  return status;
}

} /* namespace koshka::koshkit */
