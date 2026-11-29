/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the sync utility. It flushes every mounted filesystem
 * when it receives no operand, and it flushes the data or the data and the
 * metadata of each given file when it receives one.
 */

#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../platform/Platform.hpp"

KOSHKIT_UTIL_DECL("[-df] [file ...]",
                  "Flush pending writes to permanent storage.");

FLAG(SYNC_DATA, Bool, 'd', "data", "Flush only the data of each operand.");
FLAG(SYNC_FILESYSTEM,
     Bool,
     'f',
     "file-system",
     "Flush the filesystem that holds each operand.");

REGISTER_KOSHKIT_UTIL_FLAGS(Sync);

namespace koshka::koshkit {

fn
Sync::execute(const ExecContext               &ec,
              EvalContext                     &cxt,
              const ArrayList<String>         &args,
              const ArrayList<SourceLocation> &arg_locations) const throws -> i32
{
  KOSHKIT_PARSE_OPERANDS_OR_HELP(args, arg_locations);

  if (FLAG_SYNC_DATA.is_enabled() && FLAG_SYNC_FILESYSTEM.is_enabled()) {
    let conflict_location = FLAG_SYNC_DATA.value_location();

    if (FLAG_SYNC_FILESYSTEM.position() > FLAG_SYNC_DATA.position())
      conflict_location = FLAG_SYNC_FILESYSTEM.value_location();
    KOSHKIT_REPORT_ERROR_AT(conflict_location, "Cannot combine -d with -f",
                            "Select one of the two modes");

    return 1;
  }

  /* -d needs a file, and -f without one flushes every filesystem. */
  if (operands.is_empty()) {
    if (FLAG_SYNC_DATA.is_enabled()) {
      return report_usage_error(ec, cxt, args[0].view());
    }

    if (!os::sync_filesystems()) {
      report_soft_koshkit_error(ec, cxt,
                                "Cannot flush the mounted filesystems: " +
                                    os::last_system_error_message());

      return 1;
    }

    return 0;
  }

  /* at this point: operands is not empty, and at most one of -d and -f is
     set. */
  i32       status = 0;
  let const mode = FLAG_SYNC_DATA.is_enabled() ? os::sync_mode::DataOnly
                   : FLAG_SYNC_FILESYSTEM.is_enabled() ? os::sync_mode::Filesystem
                                                       : os::sync_mode::All;

  for (usize operand_index = 0; operand_index < operands.count();
       operand_index++)
  {
    let const &operand = operands[operand_index];

    if (!os::sync_path(operand.view(), mode)) {
      KOSHKIT_REPORT_PATH_ERROR_AT(operand_locations[operand_index], "flush",
                                   operand);
      status = 1;
    }
  }

  return status;
}

} /* namespace koshka::koshkit */
