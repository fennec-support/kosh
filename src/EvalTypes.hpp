/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file defines lightweight evaluator enums and value records for
 * argument lifetimes, execution modes, status propagation, restrictions, and
 * glob fields. It also defines the value the exported set stores beside each
 * name and owns the grouped job state and the composite-key array storage kept
 * by EvalContext. It prevents common evaluator types from depending on
 * Eval.hpp.
 */

#pragma once

#include "Builtin.hpp"
#include "CLIColors.hpp"
#include "Errors.hpp"
#include "EvalRuntime.hpp"
#include "MimicMood.hpp"
#include "base/Arena.hpp"
#include "base/Bitset.hpp"
#include "base/Common.hpp"
#include "base/Containers.hpp"
#include "base/CopyOnWrite.hpp"
#include "base/Hive.hpp"
#include "base/Maybe.hpp"
#include "base/Path.hpp"
#include "platform/Platform.hpp"

namespace koshka {

enum class assignment_update_mode : u8
{
  Replace,
  Append,
};

using exported_name_value =
    conditional_t<os::IS_ENVIRONMENT_CASE_SENSITIVE, nothing, String>;

class CompositeKeyArrays
{
public:
  pure fn
  has(StringView name) const wontthrow -> bool
  {
    return m_names.contains(name);
  }

  fn
  declare(StringView name) throws -> void
  {
    m_names.add(name);
    if (name == StringView{"PIPESTATUS"}) m_has_pipestatus = true;
  }

  fn
  forget(StringView name) throws -> void
  {
    m_names.remove(name);
    m_index_limits.erase(name);
    if (name == StringView{"PIPESTATUS"}) m_has_pipestatus = false;
  }

  /* whether PIPESTATUS is declared. */
  pure fn
  has_pipestatus() const wontthrow -> bool
  {
    return m_has_pipestatus;
  }

  fn
  names() wontthrow -> HashSet &
  {
    return m_names;
  }

  pure fn
  names() const wontthrow -> const HashSet &
  {
    return m_names;
  }

  fn
  values() wontthrow -> StringMap<String> &
  {
    return m_values;
  }

  pure fn
  values() const wontthrow -> const StringMap<String> &
  {
    return m_values;
  }

  fn
  put_ordered(StringView composite, StringView value) throws -> void
  {
    if (!m_values.find(composite).has_value())
      m_sequences.set(composite, m_next_sequence++);
    m_values.set(composite, value);
  }

  fn
  erase_ordered(StringView composite) throws -> void
  {
    m_values.erase(composite);
    m_sequences.erase(composite);
  }

  pure fn
  sequence_of(StringView composite) const wontthrow -> u64
  {
    let const found = m_sequences.find(composite);

    return found.has_value() ? *found.value() : u64{0};
  }

  fn
  put_counted(StringView name,
              StringView composite,
              StringView value) throws -> void
  {
    if (!m_values.find(composite).has_value())
      m_entry_counts.set(name, get_entry_count(name) + 1);
    m_values.set(composite, value);
    m_index_limits.erase(name);
  }

  fn
  erase_counted(StringView name, StringView composite) throws -> void
  {
    if (!m_values.find(composite).has_value()) return;
    m_values.erase(composite);
    m_index_limits.erase(name);

    let const entry_count = get_entry_count(name);

    if (entry_count <= 1)
      m_entry_counts.erase(name);
    else
      m_entry_counts.set(name, entry_count - 1);
  }

  pure fn
  get_entry_count(StringView name) const wontthrow -> usize
  {
    let const found = m_entry_counts.find(name);

    return found.has_value() ? *found.value() : usize{0};
  }

  /* one past the largest stored index of name, when it is known. */
  pure fn
  find_index_limit(StringView name) const wontthrow -> Maybe<usize>
  {
    let const found = m_index_limits.find(name);

    return found.has_value() ? Maybe<usize>{*found.value()} : Maybe<usize>{};
  }

  fn
  set_index_limit(StringView name, usize limit) throws -> void
  {
    m_index_limits.set(name, limit);
  }

private:
  HashSet           m_names{heap_allocator()};
  bool              m_has_pipestatus{false};
  StringMap<String> m_values{heap_allocator()};
  StringMap<u64>    m_sequences{heap_allocator()};
  StringMap<usize>  m_entry_counts{heap_allocator()};
  StringMap<usize>  m_index_limits{heap_allocator()};
  u64               m_next_sequence{1};
};

enum class argument_lifetime : u8
{
  Persistent,
  Transient,
};

enum class argument_context : u8
{
  Command,
  ArrayLiteral,
  AssociativeLiteral,
};

enum class execution_mode : u8
{
  Foreground,
  Background,
};

enum class script_isolation : u8
{
  Shared,
  Isolated,
};

enum class shell_identity_mode : u8
{
  Native,
  Bash,
};

enum class return_handling : u8
{
  Propagate,
  Consume,
  Reject,
};

enum class history_recording : u8
{
  Disabled,
  Enabled,
};

enum class syntax_error_reach : u8
{
  Command,
  PosixScript,
};

enum class source_tilde_expansion : u8
{
  Disabled,
  Enabled,
};

enum class status_flag : u32
{
  ErrResolved      = 1U << 0,
  ExitCodeReported = 1U << 1,
};

struct StatusResult
{
  i32 status{0};
  u32 flags{0};

  constexpr StatusResult() wontthrow = default;
  constexpr StatusResult(i64 exit_status, u32 status_flags = 0) wontthrow
      : status{static_cast<i32>(exit_status)}, flags{status_flags}
  {}

  pure fn
  has(status_flag flag) const wontthrow -> bool
  {
    return (flags & static_cast<u32>(flag)) != 0;
  }

  fn
  set(status_flag flag) wontthrow -> void
  {
    flags |= static_cast<u32>(flag);
  }
};

static_assert(sizeof(StatusResult) == 8);

enum class restricted_path_use : u8
{
  Command,
  Source,
  History,
  Hash,
};

enum class variable_attribute : u8
{
  Readonly  = 1U << 0,
  Integer   = 1U << 1,
  Lowercase = 1U << 2,
  Uppercase = 1U << 3,
  Declared  = 1U << 4,
  Nameref   = 1U << 5,
};

struct VariableEntry
{
  explicit VariableEntry(Allocator allocator) wontthrow
      : value{allocator}, elements{allocator}
  {}
  VariableEntry(const VariableEntry &) = delete;
  VariableEntry &
  operator=(const VariableEntry &) = delete;
  VariableEntry(VariableEntry &&)  = default;
  VariableEntry &
  operator=(VariableEntry &&) = default;

  cold fn
  move_to_allocator(Allocator allocator) throws -> void
  {
    value.move_to_allocator(allocator);
    elements.move_to_allocator(allocator);
  }

  mustuse fn
  clone() const throws -> VariableEntry
  {
    return clone_to(value.allocator());
  }

  mustuse fn
  clone_to(Allocator allocator) const throws -> VariableEntry
  {
    return VariableEntry{value.clone_to(allocator),
                         elements.clone_to(allocator), attribute_bits,
                         has_value, is_indexed_array};
  }

  String            value;
  ArrayList<String> elements;
  u8                attribute_bits{0};
  bool              has_value{false};
  bool              is_indexed_array{false};

private:
  VariableEntry(String            cloned_value,
                ArrayList<String> cloned_elements,
                u8                cloned_attribute_bits,
                bool              has_cloned_value,
                bool              is_cloned_indexed_array) wontthrow
      : value{steal(cloned_value)}, elements{steal(cloned_elements)},
        attribute_bits{cloned_attribute_bits}, has_value{has_cloned_value},
        is_indexed_array{is_cloned_indexed_array}
  {}
};

struct VariableTableBody
{
  explicit VariableTableBody(Allocator allocator) wontthrow
      : index{allocator}, entries{allocator}
  {}

  VariableTableBody(VariableTableBody &&other) wontthrow
      : index{steal(other.index)}, entries{steal(other.entries)},
        pipestatus_entry{other.pipestatus_entry},
        value_count{other.value_count},
        indexed_array_count{other.indexed_array_count},
        noted_attribute_bits{other.noted_attribute_bits}
  {
    other.pipestatus_entry    = nullptr;
    other.value_count         = 0;
    other.indexed_array_count = 0;
  }
  VariableTableBody(const VariableTableBody &) = delete;
  VariableTableBody &
  operator=(const VariableTableBody &) = delete;
  VariableTableBody &
  operator=(VariableTableBody &&) = delete;

  mustuse fn
  clone() const throws -> VariableTableBody
  {
    return clone_to(index.allocator());
  }

  mustuse fn
  clone_to(Allocator allocator) const throws -> VariableTableBody
  {
    let copy = VariableTableBody{allocator};

    copy.index                = index.clone_to(allocator);
    copy.value_count          = value_count;
    copy.indexed_array_count  = indexed_array_count;
    copy.noted_attribute_bits = noted_attribute_bits;
    copy.index.for_each([&](StringView, VariableEntry *&entry) throws {
      entry = copy.entries.emplace(entry->clone_to(allocator));
    });

    return copy;
  }

  StringMap<VariableEntry *> index;
  Hive<VariableEntry>        entries;
  mutable VariableEntry     *pipestatus_entry{nullptr};
  usize                      value_count{0};
  usize                      indexed_array_count{0};
  u8                         noted_attribute_bits{0};
};

class VariableTable
{
public:
  explicit VariableTable(Allocator allocator) wontthrow : m_body{allocator} {}
  VariableTable(VariableTable &&other) wontthrow                = default;
  fn
  operator=(VariableTable &&other) wontthrow -> VariableTable & = default;

  VariableTable(const VariableTable &) = delete;
  VariableTable &
  operator=(const VariableTable &) = delete;

  mustuse fn
  clone() const throws -> VariableTable
  {
    return clone_to(m_body.allocator());
  }

  mustuse fn
  clone_to(Allocator allocator) const throws -> VariableTable
  {
    let copy = VariableTable{allocator};

    copy.m_body = m_body.clone_to(allocator);

    return copy;
  }

  mustuse fn
  share() const wontthrow -> VariableTable
  {
    let copy = VariableTable{m_body.allocator()};

    copy.m_body = m_body;
#if !defined NDEBUG
    copy.m_debug_shared_checksum = debug_checksum();
#endif

    return copy;
  }

  pure fn
  is_unchanged_since_share() const wontthrow -> bool
  {
#if !defined NDEBUG
    return !m_debug_shared_checksum.has_value() ||
           *m_debug_shared_checksum == debug_checksum();
#else
    return true;
#endif
  }

  hot pure fn
  find(StringView name) const wontthrow -> Maybe<const VariableEntry *>
  {
    if (m_body.is_empty()) return None;

    return find_hashed(name, hash_bytes(name));
  }

  hot pure fn
  find_hashed(StringView name, u64 hash) const wontthrow
      -> Maybe<const VariableEntry *>
  {
    if (m_body.is_empty()) return None;

    let const found = m_body.read().index.find_hashed(name, hash);

    if (!found.has_value()) return None;

    return *found.value();
  }

  hot fn
  find_for_write(StringView name) throws -> Maybe<VariableEntry *>
  {
    if (m_body.is_empty()) return None;
    /* a miss returns before body() clones a shared body made by share(). */
    if (m_body.has_been_shared() && !find(name).has_value()) {
      return None;
    }
    /* at this point: m_body holds a table, and when it was shared,
       find() has a value for name. */

    let const found = body().index.find(name);

    if (!found.has_value()) return None;

    return *found.value();
  }

  fn
  get_or_create(StringView name) throws -> VariableEntry &
  {
    let &table = body();
    let &slot  = table.index.get_or_create(name, nullptr);

    if (slot != nullptr) return *slot;

    /* the null slot must not stay in index when emplace() throws, because
       find() returns the stored pointer and its callers dereference it. */
    try {
      slot = table.entries.emplace(allocator());
    } catch (...) {
      table.index.erase(name);
      throw;
    }

    /* at this point: slot holds a new entry from table.entries, and index maps
       name to it. */
    return *slot;
  }

  fn
  release_if_unused(StringView name, VariableEntry &entry) throws
      -> void
  {
    if (entry.has_value || entry.is_indexed_array || entry.attribute_bits != 0)
    {
      return;
    }

    let &table = body();

    /* pipestatus_entry must not dangle after entries.erase() frees entry. */
    if (&entry == table.pipestatus_entry) table.pipestatus_entry = nullptr;
    table.index.erase(name);
    table.entries.erase(&entry);
  }

  fn
  set_elements(StringView name, ArrayList<String> elements) throws
      -> ArrayList<String> *
  {
    let &entry = get_or_create(name);

    if (!entry.is_indexed_array) body().indexed_array_count++;
    entry.is_indexed_array = true;
    entry.elements         = steal(elements);

    return &entry.elements;
  }

  fn
  erase_elements(StringView name) throws -> void
  {
    let const current = find(name);

    if (!current.has_value() || !(*current)->is_indexed_array) {
      return;
    }

    let &entry = *find_for_write(name).value();

    entry.is_indexed_array = false;
    entry.elements.clear();
    body().indexed_array_count--;
    release_if_unused(name, entry);
  }

  fn
  find_pipestatus() const wontthrow -> Maybe<const VariableEntry *>
  {
    if (m_body.is_empty()) return None;

    let const &table = m_body.read();

    if (table.pipestatus_entry != nullptr) return table.pipestatus_entry;

    let const found = table.index.find(StringView{"PIPESTATUS", 10});

    if (!found.has_value()) return None;
    /* at this point: m_body holds a table, table.pipestatus_entry is
       nullptr, and found holds the PIPESTATUS entry. */

    table.pipestatus_entry = *found.value();

    return table.pipestatus_entry;
  }

  fn
  find_pipestatus_for_write() throws -> Maybe<VariableEntry *>
  {
    return find_for_write(StringView{"PIPESTATUS", 10});
  }

  fn
  set_value(StringView name, StringView value) throws -> String *
  {
    return assign_value(get_or_create(name), value);
  }

  fn
  assign_value(VariableEntry &entry, StringView value) throws
      -> String *
  {
    let &table = body();

    if (!entry.has_value) table.value_count++;
    entry.has_value = true;

    let const is_buffer_wasteful =
        entry.value.count() > 256 && value.length < entry.value.count() / 2;

    if (is_buffer_wasteful) {
      entry.value = String{allocator(), value};

      return &entry.value;
    }

    entry.value.clear();
    entry.value.append(value);

    return &entry.value;
  }

  fn
  erase_value(StringView name) throws -> void
  {
    let const current = find(name);

    if (!current.has_value() || !(*current)->has_value) {
      return;
    }
    /* at this point: name maps to an entry that has a value. */

    let &entry = *find_for_write(name).value();

    entry.has_value = false;
    entry.value.clear();
    body().value_count--;
    release_if_unused(name, entry);
  }

  fn
  set_attribute_bits(StringView name, u8 bits) throws -> void
  {
    note_attribute_bits(bits);
    if (bits == 0) {
      if (!find(name).has_value()) return;

      let &entry = *find_for_write(name).value();

      entry.attribute_bits = 0;
      release_if_unused(name, entry);

      return;
    }

    get_or_create(name).attribute_bits = bits;
  }

  template <typename Callback>
  fn
  for_each(Callback do_callback) const throws -> void
  {
    if (m_body.is_empty()) return;

    m_body.read().index.for_each(
        [&](StringView name, VariableEntry *const &entry) throws {
          do_callback(name, static_cast<const VariableEntry &>(*entry));
        });
  }

  pure fn
  allocator() const wontthrow -> Allocator
  {
    return m_body.allocator();
  }

  pure fn
  value_count() const wontthrow -> usize
  {
    return m_body.is_empty() ? 0 : m_body.read().value_count;
  }

  pure fn
  indexed_array_count() const wontthrow -> usize
  {
    return m_body.is_empty() ? 0 : m_body.read().indexed_array_count;
  }

  pure fn
  has_noted_attribute_bits(u8 mask) const wontthrow -> bool
  {
    return !m_body.is_empty() &&
           (m_body.read().noted_attribute_bits & mask) != 0;
  }

  pure fn
  has_namerefs() const wontthrow -> bool
  {
    return has_noted_attribute_bits(
        static_cast<u8>(variable_attribute::Nameref));
  }

  pure fn
  has_declared_marks() const wontthrow -> bool
  {
    return has_noted_attribute_bits(
        static_cast<u8>(variable_attribute::Declared));
  }

  fn
  note_attribute_bits(u8 bits) throws -> void
  {
    if (bits == 0) return;

    if (!m_body.is_empty() &&
        (m_body.read().noted_attribute_bits & bits) == bits)
    {
      return;
    }

    body().noted_attribute_bits |= bits;
  }

private:
  fn
  body() throws -> VariableTableBody &
  {
    if (m_body.is_empty()) {
      m_body.assign(VariableTableBody{m_body.allocator()});
    }

    return m_body.write();
  }

  CopyOnWrite<VariableTableBody> m_body;

#if !defined NDEBUG
  /* memory: none beyond the stack.
     time:   O(variable count + bytes in all keys, values, and elements) per
             call. only debug builds call this. */
  pure fn
  debug_checksum() const wontthrow -> u64
  {
    u64 checksum = 14695981039346656037ULL;

    let const do_mix = [&](StringView bytes) wontthrow {
      for (usize index = 0; index < bytes.length; index++) {
        checksum ^= static_cast<u8>(bytes[index]);
        checksum *= 1099511628211ULL;
      }

      checksum ^= bytes.length;
      checksum *= 1099511628211ULL;
    };

    if (m_body.is_empty()) return checksum;

    m_body.read().index.for_each(
        [&](StringView name, VariableEntry *const &entry) {
          do_mix(name);
          do_mix(entry->value.view());
          for (let const &element : entry->elements)
            do_mix(element.view());

          checksum ^= entry->attribute_bits |
                      (static_cast<u64>(entry->has_value) << 8) |
                      (static_cast<u64>(entry->is_indexed_array) << 9);
          checksum *= 1099511628211ULL;
        });

    return checksum;
  }

  Maybe<u64> m_debug_shared_checksum{};
#endif
};

struct GlobField
{
  explicit GlobField(Allocator allocator)
      : text(allocator), glob_active(heap_allocator())
  {}

  String text;
  Bitset glob_active;
  bool   has_literal_glob{false};

  cold fn
  move_to_allocator(Allocator allocator) throws -> void
  {
    text.move_to_allocator(allocator);
    glob_active.move_to_allocator(allocator);
  }

  mustuse cold fn
  clone_to(Allocator allocator) const throws -> GlobField
  {
    let result = GlobField{allocator};

    result.text             = text.clone_to(allocator);
    result.glob_active      = glob_active.clone_to(allocator);
    result.has_literal_glob = has_literal_glob;

    return result;
  }
};

enum class glob_expansion_mode : u8
{
  Files,
  Directories,
};

enum class extglob_mode : u8
{
  Disabled,
  Enabled,
};

enum class glob_charset : u8
{
  Bytes,
  Utf8,
};

hot pure fn
first_active_glob(StringView    text,
                  const Bitset &mask,
                  extglob_mode  mode) wontthrow -> Maybe<usize>;

inline pure fn
is_colon_modifier_operator(char c) wontthrow -> bool
{
  return c == '-' || c == '+' || c == '=' || c == '?';
}

class Token;
class Word;
class WordSegment;
class Expression;
struct ArithTree;
struct ParameterReference;

struct conditional_element
{
  enum class Kind : u8
  {
    Operand,
    And,
    Or,
    Not,
    OpenParen,
    CloseParen,
    Less,
    Greater,
  };

  static constexpr u8 OPERATOR_NONE = 0;
  static constexpr u8 OPERATOR_BASE = 1;

  const Token   *word{nullptr};
  SourceLocation location{};
  Kind           kind;
  bool           is_bare_unquoted{false};
  u8             unary_operator_code{OPERATOR_NONE};
  u8             binary_operator_code{OPERATOR_NONE};
};

static_assert(sizeof(usize) != 8 || sizeof(conditional_element) == 24);

/* one node of a parsed [[ ]] expression. Unary, Less, Greater, Binary, and
   Nonempty point at their first element. Not, And, and Or point at nodes. An
   Error node records the first syntax error, which the evaluator raises when
   it reaches the node or after the result is known. */
struct conditional_node
{
  enum class Kind : u8
  {
    Or,
    And,
    Not,
    Unary,
    Less,
    Greater,
    Binary,
    Nonempty,
    Error,
  };

  enum class Failure : u8
  {
    None,
    Empty,
    EndsUnexpectedly,
    OperatorForOperand,
    UnaryMissingOperand,
    ComparisonMissingOperand,
    BinaryMissingOperand,
    MissingCloseParen,
    TrailingToken,
    NestedTooDeeply,
  };

  static constexpr u32 NO_NODE = 0xffffffffU;

  Kind    kind;
  u8      operator_code{conditional_element::OPERATOR_NONE};
  Failure failure{Failure::None};
  u32     first{NO_NODE};
  u32     second{NO_NODE};
};

static_assert(sizeof(conditional_node) == 12);

struct conditional_tree
{
  ArrayList<conditional_node> nodes{heap_allocator()};
  u32                         root{conditional_node::NO_NODE};
  u32                         failure{conditional_node::NO_NODE};
};

fn
build_conditional_tree(const ArrayList<conditional_element> &elements)
    throws -> conditional_tree;

pure fn
is_conditional_unary_operator(StringView text) wontthrow -> bool;
pure fn
is_conditional_binary_operator(StringView text) wontthrow -> bool;
pure fn
get_conditional_unary_operator_code(StringView text) wontthrow -> u8;
pure fn
get_conditional_binary_operator_code(StringView text) wontthrow -> u8;

pure fn
is_runtime_dynamic_variable_name(StringView name) wontthrow -> bool;
pure fn
is_bash_only_dynamic_variable_name(StringView name) wontthrow -> bool;
pure fn
is_process_dynamic_variable_name(StringView name) wontthrow -> bool;

struct control_flow
{
  enum class Kind : u8
  {
    Normal,
    Break,
    Continue,
    Return,
    Exit,
  };

  i64            value{0};
  const String  *source{nullptr};
  String         origin{heap_allocator()};
  SourceLocation location{0, 0};
  Kind           kind{Kind::Normal};
};

static constexpr u64 EXTERNAL_SOURCE_GENERATION = UINT64_MAX;

enum class source_frame_kind : u8
{
  Ordinary,
  CLIRoot,
  SourcedFile,
};

struct TrapDefinition
{
  String         action_text;
  String         line_source;
  SourceLocation location;
  isize          line_offset{0};
  bool           has_location{false};

  fn
  clone() const throws -> TrapDefinition
  {
    return clone_to(action_text.allocator());
  }

  fn
  clone_to(Allocator allocator) const throws -> TrapDefinition
  {
    return TrapDefinition{action_text.clone_to(allocator),
                          line_source.clone_to(allocator), location,
                          line_offset, has_location};
  }

  static fn
  empty(Allocator allocator) throws -> TrapDefinition
  {
    return TrapDefinition{String{allocator}, String{allocator},
                          SourceLocation{}, 0, false};
  }
};

struct TrapActionFrame
{
  usize      trigger_line_number{0};
  usize      source_frame_count{0};
  usize      function_depth{0};
  Maybe<i32> saved_exit_status{None};
  u32        depth{0};
  u8         running_conditions{0};

  pure fn
  get_trigger_line_number(usize current_source_frame_count,
                          usize current_function_depth) const wontthrow
      -> Maybe<usize>
  {
    if (depth == 0) return None;
    if (current_source_frame_count != source_frame_count) return None;
    if (current_function_depth != function_depth) return None;
    /* at this point: depth is nonzero, and the current source frame count
       and function depth equal the stored source_frame_count and
       function_depth. */

    return trigger_line_number;
  }
};

struct startup_options
{
  bool should_disable_path_expansion{false};
  bool should_echo{false};
  bool should_echo_expanded{false};
  bool is_interactive{false};
  bool should_error_exit{false};
};

struct CoprocessDescriptors
{
  i32    read_fd{-1};
  i32    write_fd{-1};
  i64    process_id{-1};
  String name{heap_allocator()};

  pure fn
  has_any() const wontthrow -> bool
  {
    return read_fd >= 0 || write_fd >= 0;
  }
};

struct trap_install_state
{
  usize debug_active_depth{0};
  usize err_active_depth{0};
  bool  did_reset_inherited_signal_traps{false};
};

struct embedded_source
{
  StringView     text;
  const String  *parent;
  SourceLocation parent_location;
  usize          inner_offset;
  const String  *body{nullptr};
  usize          function_call_depth{0};
  usize          call_depth_floor{0};
  bool           is_mapped{true};
};

struct source_line_base
{
  const String *source;
  usize         preceding_line_count;
};

struct SourceFrame
{
  SourceFrame(String            origin,
              SourceLocation    call_site,
              const String     *parent_source,
              u64               parent_source_generation,
              String            source_path,
              source_frame_kind kind)
      : origin(steal(origin)), source_path(steal(source_path)),
        parent_source(parent_source),
        parent_source_generation(parent_source_generation),
        call_site(steal(call_site)), kind(kind)
  {}

  pure fn
  has_bash_source_row() const wontthrow -> bool
  {
    return kind == source_frame_kind::SourcedFile;
  }

  String                origin;
  String                source_path;
  const String         *parent_source;
  u64                   parent_source_generation;
  const TrapDefinition *definition{nullptr};
  usize                 function_call_depth{0};
  SourceLocation        call_site;
  Maybe<SourceLocation> deferred_trace_location;
  source_frame_kind     kind;
  bool                  was_printed{false};
  bool                  was_definition_printed{false};
  bool                  is_source_changing : 1 {true};
  bool                  should_defer_trace : 1 {false};
  bool                  has_deferred_trace : 1 {false};
};

struct local_binding
{
  String                   name;
  Maybe<String>            previous_value;
  Maybe<SourceLocation>    previous_special_definition_location;
  Maybe<ArrayList<String>> previous_indexed_array;
  ArrayList<String>        previous_associative_keys{heap_allocator()};
  ArrayList<String>        previous_associative_values{heap_allocator()};
  ArrayList<usize>         previous_sparse_indices{heap_allocator()};
  ArrayList<String>        previous_sparse_values{heap_allocator()};
  u8                       previous_attributes{0};
  bool                     was_previously_associative{false};
  bool                     was_previously_exported{false};
  bool                     is_self_reference{false};
  bool                     was_environment_only{false};
};

static_assert(sizeof(usize) != 8 || sizeof(local_binding) == 272);

struct Job
{
  Job() = default;
  explicit Job(Allocator allocator)
      : earlier_pipeline_processes(allocator), earlier_stop_statuses(allocator),
        command(allocator)
  {}

  enum class State : u8
  {
    Running,
    Stopped,
    Done,
  };

  ArrayList<os::process>  earlier_pipeline_processes{heap_allocator()};
  ArrayList<i32>          earlier_stop_statuses{heap_allocator()};
  String                  command{heap_allocator()};
  i64                     process_id{0};
  i64                     process_group_id{0};
  i32                     id{0};
  os::process             pid{KOSH_INVALID_PROCESS};
  i32                     last_status{0};
  i32                     stopped_status{0};
  i32                     primary_stop_status{0};
  Maybe<usize>            pipefail_pending_count;
  os::process_termination termination{};
  State                   state{State::Running};
  bool                    is_primary_process_active{true};
  bool                    has_unreported_state_change{false};
  bool                    is_inherited{false};
  bool                    was_waited{false};

  cold fn
  move_to_allocator(Allocator allocator) throws -> void
  {
    earlier_pipeline_processes.move_to_allocator(allocator);
    earlier_stop_statuses.move_to_allocator(allocator);
    command.move_to_allocator(allocator);
  }

  mustuse cold fn
  clone_to(Allocator allocator) const throws -> Job
  {
    let result = Job{allocator};

    result.earlier_pipeline_processes =
        earlier_pipeline_processes.clone_to(allocator);
    result.earlier_stop_statuses  = earlier_stop_statuses.clone_to(allocator);
    result.command                = command.clone_to(allocator);
    result.process_id             = process_id;
    result.process_group_id       = process_group_id;
    result.id                     = id;
    result.pid                    = pid;
    result.last_status            = last_status;
    result.stopped_status         = stopped_status;
    result.primary_stop_status    = primary_stop_status;
    result.pipefail_pending_count = pipefail_pending_count;
    result.termination            = termination;
    result.state                  = state;
    result.is_primary_process_active   = is_primary_process_active;
    result.has_unreported_state_change = has_unreported_state_change;
    result.is_inherited                = is_inherited;
    result.was_waited                  = was_waited;

    return result;
  }
};

struct job_line_format
{
  bool               should_show_process_id{false};
  bool               is_posix{false};
  colors::ColorStyle state_color{};
};

struct finished_process_status
{
  i64 process_id{0};
  i32 status{0};
};

struct next_job_wait
{
  Maybe<i32> job_id{None};
  i64        process_id{0};
  i32        status{127};
  bool       was_interrupted{false};
};

struct job_table_snapshot
{
  Maybe<i64>                         last_background_pid;
  ArrayList<Job>                     jobs;
  ArrayList<os::process>             detached_job_processes;
  ArrayList<finished_process_status> finished_statuses;
  usize                              next_finished_status_slot;
  i32                                next_job_id;
};

struct SubshellBootstrapReader;

struct JobTableWire
{
  Maybe<i64>             last_background_pid{None};
  i32                    next_job_id{1};
  ArrayList<Job>         jobs{heap_allocator()};
  ArrayList<os::process> detached_processes{heap_allocator()};
  ArrayList<u32>         process_references{heap_allocator()};

  fn
  bind_processes(const os::SubshellBootstrap &bootstrap) throws -> bool;
};

class JobTable
{
  friend class EvalContext;

public:
  explicit JobTable(Allocator allocator)
      : m_finished_statuses(allocator), m_jobs(allocator),
        m_detached_job_processes(allocator)
  {}

  fn
  set_last_background_pid(i64 pid) wontthrow -> void;
  fn
  remember_finished_status(i64 process_id, i32 status) wontthrow -> void;
  pure fn
  find_finished_status(i64 process_id) const wontthrow -> Maybe<i32>;
  fn
  forget_finished_statuses() wontthrow -> void;

  fn
  register_job(os::process pid,
               StringView  command,
               i64         process_group_id) throws -> i32;
  fn
  register_pipeline_job(const ArrayList<os::process> &processes,
                        os::process                   primary_process,
                        StringView                    command,
                        i64                           process_group_id,
                        Maybe<usize> pipefail_pending_count = None,
                        i32          initial_status         = 0) throws -> i32;
  fn
  register_stopped_job(os::process pid,
                       StringView  command,
                       i32         status,
                       i64         process_group_id) throws -> i32;
  fn
  notify_stopped_job(i32 id) throws -> void;

  fn
  append_status_line(String                &out,
                     usize                  index,
                     const job_line_format &format) const throws
      -> void;
  fn
  update_jobs() throws -> void;

  fn
  wait_for_job_processes(
      Job  &entry,
      bool *was_stopped                 = nullptr,
      bool  should_wait_for_termination = false) throws -> i32;
  fn
  wait_for_next_job(const ArrayList<i32> &job_ids,
                    bool                  should_wait_for_termination) throws
      -> next_job_wait;

  fn
  find_job_index_by_spec(StringView spec) throws -> Maybe<usize>;
  fn
  find_job_by_spec(StringView spec) throws -> Job *;
  fn
  most_recent_job() wontthrow -> Job *;
  fn
  forget_done_jobs() throws -> void;
  fn
  forget_done_job(i32 id) throws -> void;
  fn
  mark_job_waited(i32 id, bool should_remember_status) wontthrow -> void;
  fn
  mark_job_waited(Job &entry, bool should_remember_status) wontthrow -> void;

  fn
  forget_waited_jobs() throws -> void
  {
    if (m_has_waited_jobs) forget_marked_waited_jobs();
  }

  fn
  inherit_parent_jobs(bool should_keep_finished_statuses) wontthrow -> void;
  fn
  remove_job(i32 id) throws -> bool;
  fn
  format_done_job_notifications(StringView line_ending,
                                bool       is_posix) throws -> String;
  fn
  take_snapshot() throws -> job_table_snapshot;
  fn
  restore_snapshot(job_table_snapshot snapshot) throws -> void;
  fn
  append_wire(String &output, os::SubshellBootstrap &bootstrap) const throws -> void;
  static fn
  from_wire(SubshellBootstrapReader &reader, JobTableWire &wire) throws
      -> bool;
  fn
  apply_wire(JobTableWire wire) wontthrow -> void;

  fn
  last_background_pid() wontthrow -> Maybe<i64> &
  {
    return m_last_background_pid;
  }

  pure fn
  last_background_pid() const wontthrow -> const Maybe<i64> &
  {
    return m_last_background_pid;
  }

  fn
  jobs() wontthrow -> ArrayList<Job> &
  {
    return m_jobs;
  }

  pure fn
  jobs() const wontthrow -> const ArrayList<Job> &
  {
    return m_jobs;
  }

  fn
  detached_job_processes() wontthrow -> ArrayList<os::process> &
  {
    return m_detached_job_processes;
  }

  pure fn
  detached_job_processes() const wontthrow -> const ArrayList<os::process> &
  {
    return m_detached_job_processes;
  }

  fn
  next_job_id() wontthrow -> i32 &
  {
    return m_next_job_id;
  }

  pure fn
  next_job_id() const wontthrow -> i32
  {
    return m_next_job_id;
  }

  fn
  foreground_program_title_buffer() wontthrow -> String &
  {
    return m_foreground_program_title_buffer;
  }

  fn
  set_in_pipeline_stage(bool is_in_stage) wontthrow -> void
  {
    m_is_in_pipeline_stage = is_in_stage;
  }

  pure fn
  is_in_pipeline_stage() const wontthrow -> bool
  {
    return m_is_in_pipeline_stage;
  }

  fn
  set_shell_process_stage_depth(Maybe<usize> subshell_depth) wontthrow -> void
  {
    m_shell_process_stage_depth = subshell_depth;
  }

  pure fn
  get_shell_process_stage_depth() const wontthrow -> Maybe<usize>
  {
    return m_shell_process_stage_depth;
  }

  /* true while a pipeline stage runs in the process of the shell at
     subshell_depth. */
  pure fn
  is_stage_in_shell_process(usize subshell_depth) const wontthrow -> bool
  {
    return m_is_in_pipeline_stage && m_shell_process_stage_depth.has_value() &&
           *m_shell_process_stage_depth == subshell_depth;
  }

  fn
  set_stage_boundary_published(bool was_published) wontthrow -> void
  {
    m_was_stage_boundary_published = was_published;
  }

  pure fn
  was_stage_boundary_published() const wontthrow -> bool
  {
    return m_was_stage_boundary_published;
  }

private:
  static constexpr usize REMEMBERED_FINISHED_STATUS_COUNT = 1024;

  fn
  claim_job_id() throws -> i32;
  fn
  forget_marked_waited_jobs() throws -> void;

  Maybe<i64>                         m_last_background_pid{};
  ArrayList<finished_process_status> m_finished_statuses;
  usize                              m_next_finished_status_slot{0};
  ArrayList<Job>                     m_jobs;
  ArrayList<os::process>             m_detached_job_processes;
  i32                                m_next_job_id{1};
  String       m_foreground_program_title_buffer{heap_allocator()};
  bool         m_is_in_pipeline_stage{false};
  Maybe<usize> m_shell_process_stage_depth{};
  bool         m_was_stage_boundary_published{false};
  bool         m_has_waited_jobs{false};
};

struct environment_undo_entry
{
  String                name;
  Maybe<String>         previous_value;
  Maybe<SourceLocation> previous_special_definition_location;
};

struct process_substitution
{
  os::descriptor shell_fd;
  os::process    child;
  i64            process_id;
  opaque        *platform_cleanup;
  SourceLocation location;
  StringView     source;
};

struct process_substitution_mark
{
  usize pending{0};
};

struct loop_redirect_fd
{
  i32                target_fd{-1};
  os::file_open_mode mode{};
  String             path;
  os::descriptor     fd{};
  String             directory;
};

struct loop_redirect_fd_mark
{
  usize fd_count{0};
};

struct subshell_saved_descriptor
{
  usize                depth;
  os::saved_descriptor saved;
};

struct function_definition_info
{
  usize           body_start_position{0};
  usize           header_length{0};
  usize           definition_line{0};
  isize           line_offset{0};
  usize           enclosing_line_count{0};
  u32             source_name_index{0};
  u32             body_name_index{0};
  String          line_prefix{heap_allocator()};
  String          line_suffix{heap_allocator()};
  mutable String  render_source{heap_allocator()};
  bool            is_numbered_apart{false};
  String          signature_source{heap_allocator()};
  SourceLocation  signature_location{};
  isize           signature_line_offset{0};
  bool            has_signature_location{false};
  DefinitionState defining_state;
};

struct function_arena_stats
{
  usize used_byte_count{0};
  usize capacity_byte_count{0};
  usize block_count{0};
  usize destructor_count{0};
  usize destructor_capacity{0};
};

struct FunctionBodyStorage
{
  explicit FunctionBodyStorage(BumpArena *arena);
  ~FunctionBodyStorage();

  BumpArena               *arena{nullptr};
  const Expression        *body{nullptr};
  String                   source{heap_allocator()};
  function_definition_info definition_info;
  u32                      reference_count{1};
  FunctionBodyStorage     *previous_live{nullptr};
  FunctionBodyStorage     *next_live{nullptr};
};

pure fn
live_function_storage_stats() wontthrow -> function_arena_stats;

class FunctionBodyHandle
{
public:
  FunctionBodyHandle() = default;
  FunctionBodyHandle(const FunctionBodyHandle &other);
  FunctionBodyHandle(FunctionBodyHandle &&other) noexcept;
  ~FunctionBodyHandle();

  fn
  operator=(const FunctionBodyHandle &other) -> FunctionBodyHandle &;
  fn
  operator=(FunctionBodyHandle &&other) noexcept -> FunctionBodyHandle &;

  static fn
  create(usize source_length_hint) throws -> FunctionBodyHandle;

  pure fn
  has_value() const wontthrow -> bool
  {
    return m_storage != nullptr;
  }

  pure fn
  get_arena() const wontthrow -> BumpArena *;
  pure fn
  get_body() const wontthrow -> const Expression *;
  pure fn
  get_source() const wontthrow -> const String *;
  pure fn
  get_definition_info() const wontthrow -> const function_definition_info *;

  fn
  set_body(const Expression *body) wontthrow -> void;
  fn
  set_definition(StringView               source,
                 function_definition_info definition_info) const throws
      -> void;

private:
  explicit FunctionBodyHandle(FunctionBodyStorage *storage) : m_storage(storage)
  {}

  fn
  retain() wontthrow -> void;
  fn
  release() wontthrow -> void;

  FunctionBodyStorage *m_storage{nullptr};

  friend struct FunctionBodyStorage;
};

struct ShellOptionMutations
{
  u64 revision{0};
  u64 last_revision[static_cast<usize>(shell_option_id::Count)]{};

  fn
  note(shell_option_id option) wontthrow -> void
  {
    revision++;
    last_revision[static_cast<usize>(option)] = revision;
  }

  pure fn
  touched_since(shell_option_id option, u64 prior_revision) const wontthrow
      -> bool
  {
    return last_revision[static_cast<usize>(option)] > prior_revision;
  }
};

enum class reporting_field : u8
{
  Mood        = 1U << 0,
  Warning     = 1U << 1,
  Diagnostics = 1U << 2,
  Annoying    = 1U << 3,
};

struct ReportingRevisions
{
  bool was_mood_set_explicitly{false};
  u64  mood{0};
  u64  warning{0};
  u64  diagnostics{0};
  u64  annoying{0};

  pure fn
  changed_fields_since(const ReportingRevisions &prior) const wontthrow -> u8
  {
    u8 fields = 0;

    if (mood != prior.mood) fields |= static_cast<u8>(reporting_field::Mood);
    if (warning != prior.warning)
      fields |= static_cast<u8>(reporting_field::Warning);
    if (diagnostics != prior.diagnostics)
      fields |= static_cast<u8>(reporting_field::Diagnostics);
    if (annoying != prior.annoying)
      fields |= static_cast<u8>(reporting_field::Annoying);

    return fields;
  }

  static constexpr pure fn
  has_field(u8 fields, reporting_field field) wontthrow -> bool
  {
    return (fields & static_cast<u8>(field)) != 0;
  }
};

struct control_mutations
{
  ReportingRevisions   reporting;
  ShellOptionMutations options;
};

enum class definition_state_exit : u8
{
  PropagateMutations,
  RestoreCaller,
};

struct function_runtime_state
{
  RuntimeState      previous;
  RuntimeState      entered;
  control_mutations entry_mutations;
};

struct saved_frame_trap
{
  Maybe<TrapDefinition> definition;
  usize                 active_depth{0};
};

fn
record_directory_access(StringView directory,
                        Allocator  allocator) throws -> void;

fn
z_completion_candidates(StringView query, Allocator allocator) throws
    -> ArrayList<String>;

fn
find_frecent_directory(StringView query, Allocator allocator) throws
    -> Maybe<Path>;

enum class suppressible_warning : u8
{
  UnsetReference,
  UnsetTestOperand,
};

} /* namespace koshka */
