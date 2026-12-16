/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the mkdir utility. It creates the given directories or
 * missing parent chains and applies an optional parsed creation mode.
 */

#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../base/Path.hpp"
#include "../base/Trace.hpp"
#include "../util/Utils.hpp"

KOSHKIT_UTIL_DECL("[-pv] [-m mode] directory ...",
                  "Create each specified directory.");

FLAG(MKDIR_PARENTS,
     Bool,
     'p',
     "",
     "Create the missing parent directories and ignore one that already "
     "exists.");
FLAG(MKDIR_MODE,
     String,
     'm',
     "",
     "Set the file mode of the specified directory, an octal or symbolic "
     "operand.");
FLAG(MKDIR_VERBOSE,
     Bool,
     'v',
     "verbose",
     "Print the name of each directory as it is created.");

REGISTER_KOSHKIT_UTIL_FLAGS(Mkdir);

namespace koshka::koshkit {

enum class mode_application : u8
{
  RespectUmask,
  Exact,
};

enum class existing_directory_policy : u8
{
  Reject,
  Accept,
};

static fn
make_one(const ExecContext        &ec,
         EvalContext              &cxt,
         StringView                path,
         u32                       mode,
         mode_application          application,
         existing_directory_policy existing_policy) throws -> bool
{
  let const should_set_exact_mode = application == mode_application::Exact;
  let const should_ignore_existing =
      existing_policy == existing_directory_policy::Accept;

  if (!os::make_directory(path, mode)) {
    return should_ignore_existing && Path{path}.is_directory();
  }

  if (should_set_exact_mode && !os::set_file_mode(path, mode)) {
    return false;
  }

  if (FLAG_MKDIR_VERBOSE.is_enabled()) {
    ec.print_to_stdout(String{cxt.scratch_allocator(), path} + "\n");
  }

  return true;
}

fn
Mkdir::execute(const ExecContext               &ec,
               EvalContext                     &cxt,
               const ArrayList<String>         &args,
               const ArrayList<SourceLocation> &arg_locations) const throws -> i32
{
  KOSHKIT_PARSE_OPERANDS_OR_HELP(args, arg_locations);

  if (operands.is_empty()) return report_usage_error(ec, cxt, args[0].view());

  let const should_make_parents = FLAG_MKDIR_PARENTS.is_enabled();
  let const has_named_mode      = FLAG_MKDIR_MODE.is_set();
  u32       creation_mask       = 0;
  u32       named_mode          = 0777;

  if (should_make_parents || has_named_mode) {
    creation_mask = os::get_file_creation_mask();
  }

  if (has_named_mode) {
    let const parsed =
        utils::parse_file_mode(FLAG_MKDIR_MODE.value(), 0777, creation_mask,
                               utils::file_kind_mode::Directory);

    if (!parsed.has_value()) {
      throw ErrorWithLocationAndDetails{
          FLAG_MKDIR_MODE.value_location(),
          "Invalid mode '" +
              String{cxt.scratch_allocator(), FLAG_MKDIR_MODE.value()}
              + "'",
          "A mode is octal such as 0755 or symbolic such as u=rwx,go=rx"
      };
    }

    named_mode = *parsed;
  }

  /* at this point: operands is not empty, and named_mode holds a valid mode. */

  /* intermediate directories always get owner write and search, so the next
     component can be created inside them under a restrictive umask. */
  constexpr u32 owner_write_and_search_bits = 0300;
  let const     intermediate_mode =
      (0777u & ~creation_mask) | owner_write_and_search_bits;

  i32 status = 0;

  for (let const &operand : operands) {
    if (should_make_parents) {
      let const text = operand.view();

      if (text.is_empty()) {
        if (!make_one(ec, cxt, text, intermediate_mode,
                      mode_application::RespectUmask,
                      existing_directory_policy::Accept))
        {
          KOSHKIT_REPORT_PATH_ERROR("create directory", operand);
          status = 1;
        }

        continue;
      }

      usize end = text.length;
      while (end > 1 && text[end - 1] == '/')
        end--;

      for (usize i = 1; i <= end; i++) {
        if (i < end && (text[i] != '/' || text[i - 1] == '/')) {
          continue;
        }

        let const prefix = text.substring_of_length(0, i);

        let const is_named_directory = i == end;
        let const mode = is_named_directory ? named_mode : intermediate_mode;
        let const should_set_exact_mode = !is_named_directory || has_named_mode;

        if (!make_one(ec, cxt, prefix, mode,
                      should_set_exact_mode ? mode_application::Exact
                                            : mode_application::RespectUmask,
                      existing_directory_policy::Accept))
        {
          KOSHKIT_REPORT_PATH_ERROR("create directory", prefix);
          status = 1;
          break;
        }
      }
    } else if (!make_one(ec, cxt, operand.view(), named_mode,
                         has_named_mode ? mode_application::Exact
                                        : mode_application::RespectUmask,
                         existing_directory_policy::Reject))
    {
      KOSHKIT_REPORT_PATH_ERROR("create directory", operand);
      status = 1;
    }
  }

  return status;
}

} /* namespace koshka::koshkit */
