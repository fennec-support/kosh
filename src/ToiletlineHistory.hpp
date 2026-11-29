/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file defines the history constants and the atomic history file
 * replacement shared by both editor configurations.
 */

#pragma once

#include "base/ArrayList.hpp"
#include "base/Common.hpp"
#include "base/Path.hpp"
#include "base/String.hpp"
#include "base/StringView.hpp"
#include "platform/Platform.hpp"

namespace toiletline {

inline constexpr usize UNWRITTEN_HISTORY_RECORD_BYTE_OFFSET =
    static_cast<usize>(-1);

inline constexpr int HISTORY_RACE_ATTEMPT_COUNT = 3;

inline constexpr usize HISTORY_RECORD_MAX_DECODED_BYTE_COUNT =
    koshka::os::HISTORY_RECORD_MAX_DECODED_BYTE_COUNT;

/* the longest command the history keeps, with and without the editor. */
inline constexpr usize HISTORY_ENTRY_MAX_BYTE_COUNT = 2048;

/* Bytes needed to finish an imported record without consuming an unpaired
   backslash or mistaking an escaped newline for a record separator. */
fn
history_import_terminator(koshka::StringView contents) -> koshka::StringView;

/* replaces path with contents through a temporary file renamed over it, and
   keeps the identity of that file in written when written is not null. */
fn
write_history_file_atomically(
    const koshka::Path      &path,
    koshka::StringView       name_prefix,
    koshka::StringView       contents,
    koshka::os::file_status *written = nullptr) throws -> bool;

/* the largest history file that a snapshot or a load without the editor will
   read. */
inline constexpr usize HISTORY_FILE_MAX_BYTE_COUNT = usize{256} << 20;

/* contents is None when the file is missing, is neither a regular file nor a
   directory, holds more than HISTORY_FILE_MAX_BYTE_COUNT bytes, or cannot be
   read. A failed read keeps the system error. status describes the open
   file when the open succeeded. */
struct history_file_read
{
  koshka::Maybe<koshka::String> contents;
  koshka::os::file_status       status{};
  bool                          is_missing{false};
  bool                          is_special_file{false};
  bool                          is_too_large{false};
};

/* opens path once without blocking and checks its type on the descriptor. */
fn
read_history_file(const koshka::Path &path) throws -> history_file_read;

struct history_record_span
{
  usize start_byte_offset;
  usize end_byte_offset;
};

fn
splice_history_spans(koshka::String                               &output,
                     koshka::StringView                            contents,
                     const koshka::ArrayList<history_record_span> &spans,
                     koshka::StringView inserted) throws -> usize;

} /* namespace toiletline */
