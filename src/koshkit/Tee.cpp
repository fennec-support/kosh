/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the tee utility in koshkit, which copies standard input
 * to standard output and to each given file. It truncates the files unless -a
 * makes it append.
 */

#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"

KOSHKIT_UTIL_DECL(
    "[-ai] [file ...]",
    "Copy standard input to standard output and to each file. The files are "
    "truncated unless -a is given.");

FLAG(TEE_APPEND, Bool, 'a', "", "Append to the files.");
FLAG(TEE_IGNORE_INTERRUPTS, Bool, 'i', "", "Keep copying after an interrupt.");

REGISTER_KOSHKIT_UTIL_FLAGS(Tee);

namespace koshka::koshkit {

/* memory: the descriptor, name, byte count, position, and batch vectors are
           allocated in the scratch allocator and reused for each chunk. the
           read buffer is 65536 bytes on the stack.
   time:   one read per chunk of up to 65536 bytes. A write round sends the
           rest of the chunk to each output that has not finished it. each
           output either advances in the round or is removed, so a chunk of
           n bytes takes at most n rounds. */
fn
Tee::execute(const ExecContext               &ec,
             EvalContext                     &cxt,
             const ArrayList<String>         &args,
             const ArrayList<SourceLocation> &arg_locations) const throws -> i32
{
  KOSHKIT_PARSE_OPERANDS_OR_HELP(args, arg_locations);

  let const mode = FLAG_TEE_APPEND.is_enabled() ? os::file_open_mode::Append
                                                : os::file_open_mode::Truncate;
  let output_descriptors  = ArrayList<os::descriptor>{cxt.scratch_allocator()};
  let output_names        = ArrayList<StringView>{cxt.scratch_allocator()};
  let written_byte_counts = ArrayList<usize>{cxt.scratch_allocator()};
  let output_positions    = ArrayList<usize>{cxt.scratch_allocator()};
  let batch               = os::Batch{cxt.scratch_allocator()};
  let batch_results = ArrayList<os::batch_result>{cxt.scratch_allocator()};
  i32 status        = 0;

  for (let const &operand : operands) {
    let const fd = os::open_file_descriptor(operand.view(), mode);

    if (!fd.has_value()) {
      KOSHKIT_REPORT_PATH_ERROR("open", operand);
      status = 1;
      continue;
    }

    output_descriptors.push(*fd);
    output_names.push(operand.view());
  }

  written_byte_counts.reserve(output_descriptors.count());
  output_positions.reserve(output_descriptors.count());
  batch.reserve(output_descriptors.count());
  batch_results.reserve(output_descriptors.count());
  defer {
    for (let const descriptor : output_descriptors)
      os::close_fd(descriptor);
  };

  char buffer[65536];
  bool has_stdout_failed = false;

  loop {
    let const read_byte_count =
        os::read_fd(ec.in_fd.value_or(KOSH_STDIN), buffer, sizeof(buffer));

    if (!read_byte_count.has_value()) {
      if (os::INTERRUPT_REQUESTED) {
        if (!FLAG_TEE_IGNORE_INTERRUPTS.is_enabled()) return 130;

        os::INTERRUPT_REQUESTED = 0;
        continue;
      }

      report_soft_koshkit_error(
          ec, cxt, "Read failed: " + os::last_system_error_message());

      return 1;
    }

    if (*read_byte_count == 0) break;

    if (!has_stdout_failed) {
      try {
        ec.print_to_stdout(StringView{buffer, *read_byte_count});
      } catch (const BrokenPipeExit &) {
        throw;
      } catch (const Error &error) {
        report_soft_koshkit_error(ec, cxt, error.message().view());
        has_stdout_failed = true;
        status            = 1;
      }
    }
    written_byte_counts.clear();

    for (usize index = 0; index < output_descriptors.count(); index++)
      written_byte_counts.push(0);

    loop {
      batch.clear();
      output_positions.clear();

      /* e.g. outputs [a, b, c] are submitted at indices [2, 1, 0]. removing
         failed index 2 leaves [a, b], then removing index 1 leaves [a]. */
      usize output_index = output_descriptors.count();

      while (output_index > 0) {
        output_index--;

        let const written_byte_count = written_byte_counts[output_index];

        if (written_byte_count == *read_byte_count) continue;

        batch.add(os::BatchOperation::write_current(
            output_descriptors[output_index], buffer + written_byte_count,
            *read_byte_count - written_byte_count));
        output_positions.push(output_index);
      }

      if (batch.count() == 0) break;

      batch.execute(batch_results);

      for (usize result_index = 0; result_index < batch_results.count();
           result_index++)
      {
        let const  output_position = output_positions[result_index];
        let const &result          = batch_results[result_index];
        let const  remaining_byte_count =
            *read_byte_count - written_byte_counts[output_position];

        if (result.error_number == 0 && result.transferred_byte_count > 0 &&
            result.transferred_byte_count <= remaining_byte_count)
        {
          written_byte_counts[output_position] += result.transferred_byte_count;
          continue;
        }

        let reason = String{cxt.scratch_allocator()};

        if (result.error_number != 0) {
          os::set_last_system_error(result.error_number);
          reason = os::last_system_error_message();
        } else {
          reason = String{reason.allocator(), "write made no progress"};
        }

        report_soft_koshkit_error(
            ec, cxt,
            "Cannot write '" +
                String{cxt.scratch_allocator(), output_names[output_position]} +
                "': " + reason);
        os::close_fd(output_descriptors[output_position]);
        output_descriptors.remove(output_position);
        output_names.remove(output_position);
        written_byte_counts.remove(output_position);
        status = 1;
      }

      if (os::INTERRUPT_REQUESTED && !FLAG_TEE_IGNORE_INTERRUPTS.is_enabled()) {
        return 130;
      }
    }

    if (has_stdout_failed && output_descriptors.is_empty()) return status;
  }

  return status;
}

} /* namespace koshka::koshkit */
