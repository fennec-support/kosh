/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements common expression and command bases, analysis
 * diagnostics, variable dataflow, assignment indexes, source-following
 * analysis, substitution body analysis, and shared syntax helpers. It also
 * provides analyze_ast and the common command execution flags. The split keeps
 * behavior shared by every syntax node outside the specialized expression
 * sources.
 */

#include "Expressions.hpp"

#include "Builtin.hpp"
#include "CLI.hpp"
#include "CLIColors.hpp"
#include "Completion.hpp"
#include "Errors.hpp"
#include "Eval.hpp"
#include "ExpressionsInternal.hpp"
#include "Koshkit.hpp"
#include "Lexer.hpp"
#include "Optimizer.hpp"
#include "Parser.hpp"
#include "ParserFormats.hpp"
#include "Toiletline.hpp"
#include "Tokens.hpp"
#include "base/Arena.hpp"
#include "base/Common.hpp"
#include "base/Debug.hpp"
#include "base/StaticStringMap.hpp"
#include "base/Trace.hpp"
#include "platform/Platform.hpp"
#include "util/Utils.hpp"

namespace koshka {

using namespace expressions::internal;

static constexpr StringView BINDER_DESCRIPTIONS[] = {
    "The value is assigned here.",
    "The loop assigns each word to the variable.",
    "The select menu assigns the chosen entry to the variable.",
    "The arithmetic expression sets the variable.",
    "read assigns an input field to the variable.",
    "mapfile assigns input lines to the variable.",
    "getopts assigns the current option letter to the variable.",
    "printf assigns formatted text to the variable.",
    "This declaration does not assign a value.",
};
static_assert(countof(BINDER_DESCRIPTIONS) ==
              static_cast<usize>(assignment_binder::Declaration) + 1);

pure fn
binder_description(assignment_binder binder) wontthrow -> StringView
{
  let const index = static_cast<usize>(binder);
  if (index >= countof(BINDER_DESCRIPTIONS)) return StringView{};

  return BINDER_DESCRIPTIONS[index];
}

struct assignment_index_storage
{
  usize reference_count{1};
  usize element_count{0};
  usize allocation_count{0};
};

static fn
assignment_index_storage_byte_count(usize count) throws -> usize
{
  if (count > (SIZE_MAX - sizeof(assignment_index_storage)) / sizeof(usize))
    throw std::bad_alloc{};

  return sizeof(assignment_index_storage) + count * sizeof(usize);
}

static pure fn
assignment_index_data(assignment_index_storage *storage) wontthrow -> usize *
{
  return reinterpret_cast<usize *>(storage + 1);
}

static fn
allocate_assignment_index_storage(usize count) throws
    -> assignment_index_storage *
{
  let const allocation_byte_count = assignment_index_storage_byte_count(count);
  let      *storage =
      static_cast<assignment_index_storage *>(heap_allocator().raw_alloc(
          allocation_byte_count, alignof(assignment_index_storage)));

  if (storage == nullptr) throw std::bad_alloc{};
  new (storage) assignment_index_storage{};
  storage->allocation_count = count;

  return storage;
}

AssignmentIndexSet::AssignmentIndexSet(const AssignmentIndexSet &other)
    wontthrow
    : m_storage(other.m_storage)
{
  retain();
}

AssignmentIndexSet::AssignmentIndexSet(AssignmentIndexSet &&other) noexcept
    : m_storage(other.m_storage)
{
  other.m_storage = nullptr;
}

AssignmentIndexSet::~AssignmentIndexSet() { release(); }

fn
AssignmentIndexSet::operator=(const AssignmentIndexSet &other) wontthrow
    -> AssignmentIndexSet &
{
  if (this == &other) return *this;

  release();
  m_storage = other.m_storage;
  retain();

  return *this;
}

fn
AssignmentIndexSet::operator=(AssignmentIndexSet &&other) noexcept
    -> AssignmentIndexSet &
{
  if (this == &other) return *this;

  release();
  m_storage       = other.m_storage;
  other.m_storage = nullptr;

  return *this;
}

fn
AssignmentIndexSet::singleton(usize index) throws -> AssignmentIndexSet
{
  let *storage = allocate_assignment_index_storage(1);

  storage->element_count            = 1;
  assignment_index_data(storage)[0] = index;

  return AssignmentIndexSet{storage};
}

/* memory: allocate_assignment_index_storage() for count() + other.count()
           indices, only when both sets are non-empty and distinct. the storage
           is reference counted and freed by release() after the last copy.
   time:   O(count() + other.count()) for the two-pointer merge. duplicate
           indices are dropped during the merge. */
fn
AssignmentIndexSet::merge(const AssignmentIndexSet &other) throws
    -> void
{
  if (other.is_empty() || m_storage == other.m_storage) {
    return;
  }

  if (is_empty()) {
    *this = other;

    return;
  }

  if (count() > SIZE_MAX - other.count()) throw std::bad_alloc{};

  /* at this point: this and other are both non-empty and do not share
     storage, and count() + other.count() does not overflow. */
  let *merged_storage =
      allocate_assignment_index_storage(count() + other.count());
  let  *merged_indices = assignment_index_data(merged_storage);
  usize left_index     = 0;
  usize right_index    = 0;
  usize merged_count   = 0;

  while (left_index < count() || right_index < other.count()) {
    usize assignment_index;
    if (right_index >= other.count() ||
        (left_index < count() && (*this)[left_index] < other[right_index]))
    {
      assignment_index = (*this)[left_index++];
    } else if (left_index >= count() ||
               other[right_index] < (*this)[left_index])
    {
      assignment_index = other[right_index++];
    } else {
      assignment_index = (*this)[left_index++];
      right_index++;
    }

    if (merged_count == 0 ||
        merged_indices[merged_count - 1] != assignment_index)
    {
      merged_indices[merged_count++] = assignment_index;
    }
  }

  merged_storage->element_count = merged_count;
  release();
  m_storage = merged_storage;
}

pure fn
AssignmentIndexSet::count() const wontthrow -> usize
{
  return m_storage != nullptr ? m_storage->element_count : 0;
}

pure fn
AssignmentIndexSet::is_empty() const wontthrow -> bool
{
  return m_storage == nullptr || m_storage->element_count == 0;
}

pure fn
AssignmentIndexSet::operator[](usize index) const wontthrow -> usize
{
  ASSERT(index < count());

  return assignment_index_data(m_storage)[index];
}

pure fn
AssignmentIndexSet::begin() const wontthrow -> const usize *
{
  return m_storage != nullptr ? assignment_index_data(m_storage) : nullptr;
}

pure fn
AssignmentIndexSet::end() const wontthrow -> const usize *
{
  return m_storage != nullptr ? assignment_index_data(m_storage) + count()
                              : nullptr;
}

fn
AssignmentIndexSet::retain() wontthrow -> void
{
  if (m_storage != nullptr) m_storage->reference_count++;
}

fn
AssignmentIndexSet::release() wontthrow -> void
{
  if (m_storage == nullptr) return;

  ASSERT(m_storage->reference_count > 0);
  m_storage->reference_count--;
  if (m_storage->reference_count == 0) {
    let const allocation_byte_count =
        sizeof(assignment_index_storage) +
        m_storage->allocation_count * sizeof(usize);

    m_storage->~assignment_index_storage();
    heap_allocator().raw_free(m_storage, allocation_byte_count,
                              alignof(assignment_index_storage));
  }

  m_storage = nullptr;
}

struct variable_occurrence_map_storage
{
  usize                                    reference_count{1};
  usize                                    depth{0};
  variable_occurrence_map_storage         *parent{nullptr};
  StringMap<variable_occurrence_map_entry> entries{heap_allocator(),
                                                   SMALL_MAP_FIRST_CAPACITY};
};

static fn
create_variable_occurrence_map_storage(
    variable_occurrence_map_storage *parent) throws
    -> variable_occurrence_map_storage *
{
  let *storage =
      heap_allocator().alloc_array<variable_occurrence_map_storage>(1);

  new (storage) variable_occurrence_map_storage{};
  storage->parent = parent;
  storage->depth  = parent != nullptr ? parent->depth + 1 : 0;

  return storage;
}

static fn
retain_variable_occurrence_map_storage(
    variable_occurrence_map_storage *storage) wontthrow -> void
{
  if (storage == nullptr) return;

  ASSERT(storage->reference_count < SIZE_MAX);
  storage->reference_count++;
}

static fn
release_variable_occurrence_map_storage(
    variable_occurrence_map_storage *storage) wontthrow -> void
{
  while (storage != nullptr) {
    ASSERT(storage->reference_count > 0);
    storage->reference_count--;
    if (storage->reference_count != 0) return;

    let *const parent = storage->parent;
    storage->~variable_occurrence_map_storage();
    heap_allocator().free_array(storage, 1);
    storage = parent;
  }
}

static fn
find_common_variable_occurrence_storage(
    const variable_occurrence_map_storage *left,
    const variable_occurrence_map_storage *right) wontthrow
    -> const variable_occurrence_map_storage *
{
  while (left != nullptr && right != nullptr && left != right) {
    if (left->depth >= right->depth) {
      left = left->parent;
    } else {
      right = right->parent;
    }
  }

  return left == right ? left : nullptr;
}

VariableOccurrenceStateMap::VariableOccurrenceStateMap(
    const VariableOccurrenceStateMap &other)
    : m_head(other.m_head)
{
  retain_variable_occurrence_map_storage(m_head);
}

VariableOccurrenceStateMap::VariableOccurrenceStateMap(
    VariableOccurrenceStateMap &&other) noexcept
    : m_head(other.m_head)
{
  other.m_head = nullptr;
}

VariableOccurrenceStateMap::~VariableOccurrenceStateMap()
{
  release_variable_occurrence_map_storage(m_head);
}

fn
VariableOccurrenceStateMap::operator=(
    const VariableOccurrenceStateMap &other) throws
    -> VariableOccurrenceStateMap &
{
  if (this == &other) return *this;

  let copy = VariableOccurrenceStateMap{other};

  *this = steal(copy);

  return *this;
}

fn
VariableOccurrenceStateMap::operator=(
    VariableOccurrenceStateMap &&other) noexcept -> VariableOccurrenceStateMap &
{
  if (this == &other) return *this;

  release_variable_occurrence_map_storage(m_head);
  m_head       = other.m_head;
  other.m_head = nullptr;

  return *this;
}

fn
VariableOccurrenceStateMap::snapshot() throws
    -> VariableOccurrenceStateMap
{
  collapse_exclusive_layers();

  return VariableOccurrenceStateMap{*this};
}

/* time: one find_hashed() probe per layer from the head toward the root, so
         at most depth + 1 probes. no allocation. */
pure fn
VariableOccurrenceStateMap::find(StringView name) const wontthrow
    -> const variable_occurrence_state *
{
  let const hash = hash_bytes(name);

  for (let const *storage = m_head; storage != nullptr;
       storage            = storage->parent)
  {
    let const entry = storage->entries.find_hashed(name, hash);
    if (entry.has_value()) return entry->is_present ? &entry->state : nullptr;
  }

  return nullptr;
}

fn
VariableOccurrenceStateMap::set(StringView                name,
                                variable_occurrence_state state) throws
    -> void
{
  get_private_head()->entries.set(
      name, variable_occurrence_map_entry{steal(state), true});
}

fn
VariableOccurrenceStateMap::erase(StringView name) throws -> void
{
  if (find(name) == nullptr) return;
  get_private_head()->entries.set(name, variable_occurrence_map_entry{});
}

fn
VariableOccurrenceStateMap::get_private_head() throws
    -> variable_occurrence_map_storage *
{
  if (m_head != nullptr && m_head->reference_count == 1) {
    collapse_exclusive_layers();

    return m_head;
  }

  m_head = create_variable_occurrence_map_storage(m_head);

  return m_head;
}

/* memory: collapsed layers are released through
           release_variable_occurrence_map_storage(). entries are copied into
           the surviving layer, which may grow its StringMap.
   time:   each pass copies min(upper, lower) entries, the entry counts of the
           two top layers. each pass removes one layer, so passes are bounded
           by the layer depth. */
fn
VariableOccurrenceStateMap::collapse_exclusive_layers() throws -> void
{
  while (m_head != nullptr && m_head->reference_count == 1 &&
         m_head->parent != nullptr && m_head->parent->reference_count == 1)
  {
    let *const upper = m_head;
    let *const lower = upper->parent;
    if (upper->entries.count() <= lower->entries.count()) {
      upper->entries.for_each(
          [&](StringView name, const variable_occurrence_map_entry &entry) {
            lower->entries.set(name, entry);
          });

      upper->parent = nullptr;
      release_variable_occurrence_map_storage(upper);
      m_head = lower;
      continue;
    }

    lower->entries.for_each(
        [&](StringView name, const variable_occurrence_map_entry &entry) {
          upper->entries.insert(name, entry);
        });

    upper->parent = lower->parent;
    upper->depth  = lower->depth;
    lower->parent = nullptr;
    release_variable_occurrence_map_storage(lower);
  }
}

fn
VariableOccurrenceStateMap::merge(
    const VariableOccurrenceStateMap &other) throws -> void
{
  if (this == &other) return;

  /* e.g. left x has assignment_indices [2], right x has [5], and both have
     is_definitely_set set. the merge stores [2, 5] and keeps
     is_definitely_set set. if right has no x, the merge keeps [2], clears
     is_definitely_set and is_definitely_unset, and sets has_unset_path and
     has_inherited_path. */
  let do_merge_name = [&](VariableOccurrenceStateMap &result, StringView name) {
    let const *left_state  = find(name);
    let const *right_state = other.find(name);

    if (left_state == nullptr && right_state == nullptr) {
      result.erase(name);

      return;
    }

    let merged_state = left_state != nullptr ? *left_state : *right_state;

    if (left_state == nullptr) {
      merged_state.is_definitely_set   = false;
      merged_state.is_definitely_unset = false;
      merged_state.has_inherited_path  = true;
    } else if (right_state == nullptr) {
      merged_state.is_definitely_set   = false;
      merged_state.is_definitely_unset = false;
      merged_state.has_unset_path      = true;
      merged_state.has_inherited_path  = true;
    } else {
      merged_state.assignment_indices.merge(right_state->assignment_indices);
      merged_state.is_definitely_set =
          merged_state.is_definitely_set && right_state->is_definitely_set;
      merged_state.is_definitely_unset =
          merged_state.is_definitely_unset && right_state->is_definitely_unset;
      merged_state.has_unset_path =
          merged_state.has_unset_path || right_state->has_unset_path;
      merged_state.has_inherited_path =
          merged_state.has_inherited_path || right_state->has_inherited_path;
    }

    result.set(name, steal(merged_state));
  };

  let const *const common_storage =
      find_common_variable_occurrence_storage(m_head, other.m_head);
  let result = VariableOccurrenceStateMap{*this};

  let do_merge_layers = [&](const variable_occurrence_map_storage *storage) {
    for (; storage != common_storage; storage = storage->parent) {
      storage->entries.for_each(
          [&](StringView name, const variable_occurrence_map_entry &) {
            do_merge_name(result, name);
          });
    }
  };

  do_merge_layers(m_head);
  do_merge_layers(other.m_head);
  *this = steal(result);
}

Expression::Expression(SourceLocation location)
    : m_location(steal(location)),
      m_source_end_position(m_location.position + m_location.length)
{}

pure fn
Expression::source_location() const wontthrow -> SourceLocation
{
  return m_location;
}

pure fn
Expression::source_end_position() const wontthrow -> usize
{
  return m_source_end_position;
}

fn
Expression::set_source_end_position(usize position) wontthrow -> void
{
  m_source_end_position = static_cast<u32>(position);
}

AstWriter::AstWriter(StringView source, mimic_mood mood)
    : m_source{source}, m_mood{mood}
{
  utils::invalidate_line_number_cache_for(m_source);
}

cold fn
AstWriter::open(StringView kind) throws -> void
{
  if (!m_output.is_empty()) {
    m_output.push('\n');
    m_output.append_repeated(' ', m_depth * 2);
  }

  m_output.push('(');
  m_output.append(kind);
  m_depth++;
}

cold fn
AstWriter::close() throws -> void
{
  ASSERT(m_depth > 0);

  m_depth--;
  m_output.push(')');
}

cold fn
AstWriter::append_quoted(StringView value) throws -> void
{
  constexpr const char *HEX_DIGITS = "0123456789abcdef";

  m_output.push('"');

  for (usize i = 0; i < value.length; i++) {
    let const byte = static_cast<u8>(value[i]);

    if (byte == '"' || byte == '\\') {
      m_output.push('\\');
      m_output.push(static_cast<char>(byte));
    } else if (byte == '\n') {
      m_output.append(StringView{"\\n"});
    } else if (byte == '\t') {
      m_output.append(StringView{"\\t"});
    } else if (byte < 0x20 || byte == 0x7f) {
      m_output.append(StringView{"\\x"});
      m_output.push(HEX_DIGITS[byte >> 4]);
      m_output.push(HEX_DIGITS[byte & 0xf]);
    } else {
      m_output.push(static_cast<char>(byte));
    }
  }

  m_output.push('"');
}

cold fn
AstWriter::text(StringView value) throws -> void
{
  m_output.push(' ');
  append_quoted(value);
}

cold fn
AstWriter::flag(StringView key) throws -> void
{
  m_output.append(StringView{" :"});
  m_output.append(key);
}

cold fn
AstWriter::symbol(StringView key, StringView value) throws -> void
{
  flag(key);
  m_output.push(' ');
  m_output.append(value);
}

cold fn
AstWriter::quoted(StringView key, StringView value) throws -> void
{
  flag(key);
  m_output.push(' ');
  append_quoted(value);
}

cold fn
AstWriter::number(StringView key, i64 value) throws -> void
{
  flag(key);
  m_output.push(' ');
  m_output.append(String::from(value, heap_allocator()).view());
}

pure fn
AstWriter::get_column() const wontthrow -> usize
{
  let const line_end = m_output.view().find_last_character('\n');

  return line_end.has_value() ? m_output.count() - *line_end - 1
                              : m_output.count();
}

static pure fn
ast_quoted_byte_width(u8 byte) wontthrow -> usize
{
  if (byte == '"' || byte == '\\' || byte == '\n' || byte == '\t') return 2;
  if (byte < 0x20 || byte == 0x7f) return 4;
  if ((byte & 0xc0) == 0x80) return 0;

  return 1;
}

/* Writes marks on a new line, one under the quoted rendering of each
   character of text, which starts at column. */
cold fn
AstWriter::append_marks_under(usize      column,
                              StringView text,
                              StringView marks) throws -> void
{
  ASSERT(text.length == marks.length);

  m_output.push('\n');
  m_output.append_repeated(' ', column);

  for (usize i = 0; i < text.length; i++) {
    let const width = ast_quoted_byte_width(static_cast<u8>(text[i]));

    if (width == 0) continue;
    m_output.push(marks[i]);
    m_output.append_repeated(' ', width - 1);
  }

  while (!m_output.is_empty() && m_output.back() == ' ')
    m_output.pop_back();
}

cold fn
AstWriter::position(StringView key, usize source_position) throws
    -> void
{
  flag(key);
  m_output.push(' ');
  append_position(source_position);
}

cold fn
AstWriter::span(StringView key,
                usize      start_position,
                usize      end_position) throws -> void
{
  flag(key);
  m_output.push(' ');
  append_position(start_position);
  m_output.append(StringView{".."});
  append_position(end_position);
}

cold fn
AstWriter::append_position(usize source_position) throws -> void
{
  source_position += m_position_offset;

  if (m_is_detached_from_source || m_source.is_empty() ||
      source_position > m_source.length)
  {
    m_output.push('@');
    m_output.append(String::from(source_position, heap_allocator()).view());

    return;
  }

  let const line = utils::source_line_position_at(m_source, source_position);
  let const column_number = source_position - line.line_start + 1;

  m_output.append(String::from(line.line_number + 1, heap_allocator()).view());
  m_output.push(':');
  m_output.append(String::from(column_number, heap_allocator()).view());
}

static pure fn
ast_segment_kind_symbol(WordSegment::Kind kind) wontthrow -> StringView
{
  switch (kind) {
  case WordSegment::Kind::LiteralText:          return "literal";
  case WordSegment::Kind::UnquotedText:         return "unquoted";
  case WordSegment::Kind::DoubleQuotedText:     return "double-quoted";
  case WordSegment::Kind::VariableReference:    return "variable";
  case WordSegment::Kind::CommandSubstitution:  return "command-substitution";
  case WordSegment::Kind::ArithmeticExpansion:  return "arithmetic";
  case WordSegment::Kind::ProcessSubstitution:  return "process-substitution";
  case WordSegment::Kind::FunctionSubstitution: return "function-substitution";
  }

  return "unknown";
}

static pure fn
ast_plain_literal_symbol(Word::PlainLiteral kind) wontthrow -> StringView
{
  switch (kind) {
  case Word::PlainLiteral::NotPlain:     return "none";
  case Word::PlainLiteral::PlainNoSplit: return "no-split";
  case Word::PlainLiteral::PlainUnquotedOneSegment:
    return "unquoted-one-segment";
  }

  return "unknown";
}

static pure fn
ast_segment_escape_mark(const WordSegment &segment) wontthrow -> char
{
  switch (segment.kind) {
  case WordSegment::Kind::LiteralText:
  case WordSegment::Kind::DoubleQuotedText: return '.';

  case WordSegment::Kind::UnquotedText: return '^';

  default: return segment.is_in_double_quotes ? '"' : '$';
  }
}

static pure fn
ast_word_is_single_plain_segment(const Word &word) wontthrow -> bool
{
  if (word.segments.count() != 1) return false;

  let const kind = word.segments[0].kind;

  return kind == WordSegment::Kind::LiteralText ||
         kind == WordSegment::Kind::UnquotedText;
}

cold fn
AstWriter::word(const Word &word, Maybe<SourceLocation> location) throws
    -> void
{
  let cooked_text  = String{heap_allocator()};
  let escape_marks = String{heap_allocator()};
  let span_start   = Maybe<usize>{};

  for (let const &segment : word.segments) {
    cooked_text.append(segment.text.view());
    escape_marks.append_repeated(ast_segment_escape_mark(segment),
                                 segment.text.count());

    if (segment.source_length > 0 &&
        (!span_start.has_value() || segment.source_position < *span_start))
    {
      span_start = static_cast<usize>(segment.source_position);
    }
  }

  let const source_start =
      location.has_value() ? m_position_offset + location->position : usize{0};
  let const has_source_span =
      location.has_value() && !m_is_detached_from_source &&
      !m_source.is_empty() &&
      source_start + location->length <= m_source.length;

  open("word");

  usize marks_column = 0;

  if (has_source_span) {
    let const source_text =
        m_source.substring_of_length(source_start, location->length);

    marks_column = get_column() + 2;
    text(source_text);
    position("at", location->position);
    if (source_text != cooked_text.view()) {
      marks_column = get_column() + StringView{" :text \""}.length;
      quoted("text", cooked_text.view());
    }
  } else {
    marks_column = get_column() + 2;
    text(cooked_text.view());
    if (span_start.has_value()) position("at", *span_start);
  }

  if (word.plain_literal_kind() != Word::PlainLiteral::NotPlain)
    symbol("plain", ast_plain_literal_symbol(word.plain_literal_kind()));

  struct fact_name
  {
    Word::Fact fact;
    StringView name;
  };

  constexpr fact_name FACT_NAMES[] = {
      {Word::Fact::IsStaticName,      "static-name"    },
      {Word::Fact::HasSubstitution,   "substitution"   },
      {Word::Fact::HasUnquotedGlob,   "unquoted-glob"  },
      {Word::Fact::HasLeadingTilde,   "leading-tilde"  },
      {Word::Fact::HasColonTilde,     "colon-tilde"    },
      {Word::Fact::HasBraceCandidate, "brace-candidate"},
  };

  let fact_list = String{heap_allocator(), "("};

  for (let const &entry : FACT_NAMES) {
    if (!word.has_fact(entry.fact)) continue;
    if (fact_list.count() > 1) fact_list.push(' ');
    fact_list.append(entry.name);
  }

  let has_reference         = false;
  let has_complex_reference = false;

  for (let const &segment : word.segments) {
    if (segment.kind != WordSegment::Kind::VariableReference) continue;

    let const *const reference = segment.get_parameter_reference();

    has_reference = true;
    if (reference != nullptr
            ? reference->kind != ParameterReference::Form::Name
            : !lexer::word_is_variable_name(segment.text.view()))
    {
      has_complex_reference = true;
    }
  }

  if (has_reference && !has_complex_reference) {
    if (fact_list.count() > 1) fact_list.push(' ');
    fact_list.append(StringView{"plain-references"});
  }

  fact_list.push(')');
  if (fact_list.count() > 2) symbol("facts", fact_list.view());
  if (word.has_locale_translation_quote) flag("locale-quote");
  if (!escape_marks.is_empty())
    append_marks_under(marks_column, cooked_text.view(), escape_marks.view());

  if (!ast_word_is_single_plain_segment(word)) {
    for (let const &segment : word.segments) {
      open("segment");
      text(segment.text.view());
      symbol("kind", ast_segment_kind_symbol(segment.kind));
      if (segment.source_length > 0) position("at", segment.source_position);
      if (segment.is_in_double_quotes) flag("in-double-quotes");
      if (segment.is_greedy_name) flag("greedy-name");
      if (segment.was_ansi_c_quoted) flag("ansi-c-quoted");
      if (segment.has_optimizer_arithmetic_result()) flag("folded");

      if (segment.kind == WordSegment::Kind::CommandSubstitution ||
          segment.kind == WordSegment::Kind::ProcessSubstitution ||
          segment.kind == WordSegment::Kind::FunctionSubstitution)
      {
        substitution_body(segment);
      }

      if (let const *const reference = segment.get_parameter_reference();
          reference != nullptr)
      {
        parameter(*reference, segment.text.view());
      }

      if (segment.kind == WordSegment::Kind::ArithmeticExpansion) {
        arithmetic(segment.text.view(), segment.get_arithmetic_tree());
      }

      close();
    }
  }

  close();
}

static pure fn
ast_parameter_form_symbol(ParameterReference::Form form) wontthrow -> StringView
{
  using reference_form = ParameterReference::Form;

  switch (form) {
  case reference_form::Empty:       return "empty";
  case reference_form::Name:        return "name";
  case reference_form::Special:     return "special";
  case reference_form::Length:      return "length";
  case reference_form::Indirect:    return "indirect";
  case reference_form::PrefixNames: return "prefix-names";
  case reference_form::Keys:        return "keys";
  case reference_form::Subscripted: return "subscripted";
  case reference_form::Slice:       return "slice";
  case reference_form::Operator:    return "operator";
  case reference_form::InvalidName: return "invalid-name";
  }

  return "unknown";
}

cold fn
AstWriter::parameter(const ParameterReference &reference,
                     StringView                text) throws -> void
{
  open("param");
  symbol("form", ast_parameter_form_symbol(reference.kind));

  let const spec    = reference.name_length > 0
                          ? text.substring_of_length(reference.name_offset,
                                                     reference.name_length)
                          : StringView{};
  let const bracket = spec.find_character('[');

  if (reference.kind == ParameterReference::Form::PrefixNames &&
      !spec.is_empty())
  {
    quoted("name", spec.substring_of_length(0, spec.length - 1));
    quoted("suffix", spec.substring(spec.length - 1));
  } else if (reference.kind == ParameterReference::Form::Keys &&
             bracket.has_value())
  {
    quoted("name", spec.substring_of_length(0, *bracket));
    quoted("subscript",
           spec.substring_of_length(*bracket + 1, spec.length - *bracket - 2));
  } else if (!spec.is_empty()) {
    quoted("name", spec);
  }

  if (reference.kind == ParameterReference::Form::Subscripted) {
    quoted("subscript",
           text.substring_of_length(reference.rest_offset + 1,
                                    reference.subscript_close -
                                        reference.rest_offset - 1));
  }

  let operator_text = String{heap_allocator()};

  if (reference.is_colon()) operator_text.push(':');
  if (reference.op != '\0' &&
      (!reference.is_colon() || is_colon_modifier_operator(reference.op)))
  {
    operator_text.push(reference.op);
    if (reference.is_doubled()) operator_text.push(reference.op);
  }

  if (!operator_text.is_empty()) quoted("op", operator_text.view());
  if (reference.is_operand_literal()) flag("literal-operand");
  if (reference.operand != nullptr) word(*reference.operand, None);

  close();
}

cold fn
AstWriter::substitution_body(const WordSegment &segment) throws -> void
{
  let const text = segment.text.view();
  let       body = text;

  if (segment.kind == WordSegment::Kind::ProcessSubstitution &&
      !text.is_empty())
  {
    body = text.substring(1);
  } else if (segment.kind == WordSegment::Kind::FunctionSubstitution &&
             !text.is_empty() && text[0] == '|')
  {
    body = text.substring(1);
  }

  let       body_position = Maybe<usize>{};
  let const span_start =
      m_position_offset + static_cast<usize>(segment.source_position);

  if (segment.source_length > 0 && !m_is_detached_from_source &&
      span_start + segment.source_length <= m_source.length)
  {
    let const span =
        m_source.substring_of_length(span_start, segment.source_length);
    let const found = span.find_substring(body);

    if (found.has_value()) body_position = span_start + *found;
  }

  let arena  = BumpArena{};
  let parser = Parser{
      Lexer{body, arena, None, m_mood}
  };
  const Expression *ast = nullptr;

  try {
    ast = parser.construct_ast();
  } catch (const ErrorBase &) {
    flag("unparsed-body");

    return;
  }

  if (ast == nullptr) return;

  let const saved_offset = m_position_offset;
  let const was_detached = m_is_detached_from_source;

  if (body_position.has_value()) {
    m_position_offset = *body_position;
  } else {
    flag("relative-positions");
    m_position_offset         = 0;
    m_is_detached_from_source = true;
  }

  defer {
    m_position_offset         = saved_offset;
    m_is_detached_from_source = was_detached;
  };

  ast->write_ast(*this);
}

cold fn
AstWriter::atom(StringView value) throws -> void
{
  m_output.push(' ');
  m_output.append(value);
}

static pure fn
ast_arithmetic_operator(char op) wontthrow -> StringView
{
  switch (op) {
  case 'P': return "**";
  case 'L': return "<<";
  case 'R': return ">>";
  case 'l': return "<=";
  case 'g': return ">=";
  case 'e': return "==";
  case 'n': return "!=";
  case 'A': return "&&";
  case 'O': return "||";
  case '*': return "*";
  case '/': return "/";
  case '%': return "%";
  case '+': return "+";
  case '-': return "-";
  case '<': return "<";
  case '>': return ">";
  case '&': return "&";
  case '^': return "^";
  case '|': return "|";
  default:  return "?";
  }
}

cold fn
AstWriter::arithmetic(StringView       expression,
                      const ArithTree *tree) throws -> void
{
  if (tree == nullptr) return;
  if (tree->should_expand) {
    flag("arith-after-expansion");

    return;
  }

  if (tree->is_simple) flag("arith-simple");
  if (tree->root != ARITH_NO_NODE)
    arithmetic_node(expression, *tree, tree->root);

  if (tree->exact_root != tree->root && tree->exact_root != ARITH_NO_NODE) {
    open("arith-exact");
    arithmetic_node(expression, *tree, tree->exact_root);
    close();
  }
}

cold fn
AstWriter::arithmetic_lvalue(StringView       expression,
                             const ArithTree &tree,
                             u32              index) throws -> void
{
  let const &node = tree.nodes[index];
  let const  name = expression.substring_of_length(node.start, node.length);

  if ((node.flags & arith_node::SUBSCRIPT_FLAG) == 0) {
    open("arith-name");
    text(name);
    close();

    return;
  }

  open("arith-element");
  text(name);
  quoted("subscript", expression.substring_of_length(node.middle, node.end));
  close();
}

cold fn
AstWriter::arithmetic_chain(StringView       expression,
                            const ArithTree &tree,
                            u32              index) throws -> void
{
  let const &chain = tree.nodes[index];
  let        steps = ArrayList<u32>{heap_allocator()};

  for (let step = chain.second; step != ARITH_NO_NODE;
       step     = tree.nodes[step].next)
    steps.push(step);

  for (usize position = steps.count(); position > 0; position--) {
    open("arith-binary");
    quoted("op", ast_arithmetic_operator(tree.nodes[steps[position - 1]].op));
  }

  arithmetic_node(expression, tree, chain.first);

  for (let const step : steps) {
    arithmetic_node(expression, tree, tree.nodes[step].first);
    close();
  }
}

cold fn
AstWriter::arithmetic_node(StringView       expression,
                           const ArithTree &tree,
                           u32              index) throws -> void
{
  let const &node = tree.nodes[index];

  switch (node.kind) {
  case arith_node_kind::Number:
    open("arith-number");
    atom(expression.substring_of_length(node.start, node.length));
    close();

    return;
  case arith_node_kind::Read: {
    let const &target = tree.nodes[node.first];

    if ((target.flags & arith_node::SUBSCRIPT_FLAG) != 0) {
      arithmetic_lvalue(expression, tree, node.first);

      return;
    }

    open("arith-name");
    text(expression.substring_of_length(target.start, target.length));
    close();

    return;
  }
  case arith_node_kind::PrefixStep:
  case arith_node_kind::PostfixStep:
    open(node.kind == arith_node_kind::PrefixStep ? "arith-prefix"
                                                  : "arith-postfix");
    quoted("op", node.value > 0 ? StringView{"++"} : StringView{"--"});
    arithmetic_lvalue(expression, tree, node.first);
    close();

    return;
  case arith_node_kind::Lvalue:
    arithmetic_lvalue(expression, tree, index);

    return;
  case arith_node_kind::Group:
  case arith_node_kind::Argument:
    arithmetic_node(expression, tree, node.first);

    return;
  case arith_node_kind::Negate:
  case arith_node_kind::Not:
  case arith_node_kind::BitNot:
    open("arith-unary");
    quoted("op", node.kind == arith_node_kind::Negate ? StringView{"-"}
                 : node.kind == arith_node_kind::Not  ? StringView{"!"}
                                                      : StringView{"~"});
    arithmetic_node(expression, tree, node.first);
    close();

    return;
  case arith_node_kind::Chain:
    arithmetic_chain(expression, tree, index);

    return;
  case arith_node_kind::ChainStep: return;
  case arith_node_kind::Ternary:
    open("arith-ternary");
    for (let const child : {node.first, node.second, node.third}) {
      if (child != ARITH_NO_NODE) arithmetic_node(expression, tree, child);
    }

    close();

    return;
  case arith_node_kind::Assign:
  case arith_node_kind::CompoundAssign:
    open("arith-assign");
    {
      let op = String{heap_allocator()};

      if (node.kind == arith_node_kind::CompoundAssign)
        op.append(ast_arithmetic_operator(node.op));
      op.push('=');
      quoted("op", op.view());
    }

    arithmetic_lvalue(expression, tree, node.first);
    arithmetic_node(expression, tree, node.second);
    close();

    return;
  case arith_node_kind::Comma:
  case arith_node_kind::Call:
    open(node.kind == arith_node_kind::Comma ? "arith-comma" : "arith-call");
    if (node.kind == arith_node_kind::Call) {
      text(expression.substring_of_length(node.start, node.length));
    }

    for (let child = node.first; child != ARITH_NO_NODE;
         child     = tree.nodes[child].next)
      arithmetic_node(expression, tree, child);

    close();

    return;
  case arith_node_kind::Error:
    open("arith-error");
    text(tree.get_text(node.first, node.second));
    close();

    return;
  case arith_node_kind::DepthLimit:
    open("arith-error");
    text("Expression nested too deeply");
    close();

    return;
  }
}

cold fn
AstWriter::token(const Token *token) throws -> void
{
  ASSERT(token != nullptr);

  let const location = token->source_location();

  if (token->kind() == Token::Kind::Word) {
    word(static_cast<const tokens::WordToken *>(token)->word(), location);

    return;
  }

  if (token->kind() == Token::Kind::Assignment) {
    let const *const assignment = static_cast<const Assignment *>(token);
    let const        is_append =
        assignment->get_update_mode() == assignment_update_mode::Append;
    let const operator_text  = is_append ? StringView{"+="} : StringView{"="};
    let const value_offset   = assignment->key().count() + operator_text.length;
    let       value_location = Maybe<SourceLocation>{};

    if (value_offset <= location.length) {
      value_location =
          SourceLocation{static_cast<u32>(location.position + value_offset),
                         static_cast<u32>(location.length - value_offset),
                         location.source_name_index};
    }

    open("assignment");
    text(assignment->key());
    quoted("op", operator_text);
    position("at", location.position);
    word(assignment->value_word(), value_location);
    close();

    return;
  }

  open("token");
  text(token->raw_string().view());
  position("at", location.position);
  close();
}

cold fn
AstWriter::take() throws -> String
{
  ASSERT(m_depth == 0);

  return steal(m_output);
}

cold fn
Expression::to_ast_string(StringView source, mimic_mood mood) const throws -> String
{
  let out = AstWriter{source, mood};

  write_ast(out);

  return out.take();
}

hot flatten fn
Expression::evaluate_root_status(EvalContext         &cxt,
                                 root_evaluation_mode mode) const throws
    -> StatusResult
{
  os::reap_unowned_children();

  if (os::INTERRUPT_REQUESTED ||
      (os::TERMINATION_SIGNAL != 0 && !cxt.trap_store().did_exit_trap_run()))
  {
    os::INTERRUPT_REQUESTED = 0;
    throw InterruptErrorWithLocation{source_location()};
  }

  if (os::SIGNAL_PENDING) {
    let const was_control_flow_pending = cxt.control_flow_store().has_pending();

    cxt.run_pending_traps();

    if (!was_control_flow_pending && cxt.control_flow_store().has_pending()) {
      return cxt.execution_store().last_exit_status();
    }
  }

  cxt.evaluation_metrics_store().add_evaluated_expression(
      cxt.runtime_state().stats_enabled());
  if (is_compound_command()) {
    let const command = static_cast<const CompoundCommand *>(this);

    if (command->is_async()) return command->evaluate_async(cxt);
  }

  try {
    return evaluate_impl(cxt, mode);
  } catch (InterruptErrorWithLocation &error) {
    let const location = error.location();

    if (location.position == 0 && location.length == 0 &&
        location.source_name_index == 0)
    {
      error.set_location(source_location());
    }

    throw;
  }
}

fn
Expression::operator delete(opaque *pointer) wontthrow -> void
{
  if (is_arena_pointer(pointer)) return;
  ::operator delete(pointer);
}

fn
AnalysisReporter::warn(diagnostic_id                id,
                       const SourceLocation        &location,
                       StringView                   message,
                       StringView                   suggestion,
                       diagnostic_tier              tier,
                       const Maybe<SourceLocation> &related_location,
                       StringView                   related_message) throws -> void
{
  if (!should_report(tier)) return;

  totals.warning_count++;

  pending.push(pending_analysis_warning{
      id, location, String{heap_allocator(), message},
      String{heap_allocator(), suggestion},
        related_location,
      String{heap_allocator(), related_message},
        None,
      String{heap_allocator()}
  });
}

fn
AnalysisReporter::set_last_trace(diagnostic_id         id,
                                 const SourceLocation &location,
                                 const SourceLocation &trace_location,
                                 StringView            trace_message) throws
    -> void
{
  if (pending.is_empty()) return;

  let &warning = pending.back();

  if (warning.id != id || warning.location.position != location.position) {
    return;
  }

  warning.trace_location = trace_location;
  warning.trace_message =
      String{warning.trace_message.allocator(), trace_message};
}

fn
AnalysisReporter::flush(const analysis_report_site &site) throws -> void
{
  if (pending.is_empty()) return;

  let const  source       = site.source;
  let *const eval_context = site.eval_context;

  if (eval_context != nullptr && colors::stderr_wants_color()) {
    let collected_positions = ArrayList<usize>{heap_allocator()};

    collected_positions.reserve(pending.count() * 2);

    for (let const &warning : pending) {
      if (warning.location.position <= source.length)
        collected_positions.push(warning.location.position);
      if (warning.related_location.has_value() &&
          warning.related_location->position <= source.length)
      {
        collected_positions.push(warning.related_location->position);
      }
    }

    let const positions =
        steal(collected_positions).make_sorted(sort_order::ascending);

    let *cache = eval_context->get_or_create_diagnostic_highlight_cache();
    Maybe<usize> previous_line_start;

    for (let const position : positions) {
      let const line = utils::source_line_position_at(source, position);

      if (previous_line_start.has_value() &&
          *previous_line_start == line.line_start)
      {
        continue;
      }

      cache->spans_for(source, line.line_start, line.line_end, *eval_context);
      previous_line_start = line.line_start;
    }
  }

  let report_order = ArrayList<usize>{heap_allocator()};

  report_order.reserve(pending.count());

  for (usize index = 0; index < pending.count(); index++)
    report_order.push(index);

  report_order.sort([this](const usize &left, const usize &right) {
    let const &left_location  = pending[left].location;
    let const &right_location = pending[right].location;

    if (left_location.source_name_index != right_location.source_name_index)
      return left_location.source_name_index < right_location.source_name_index;
    if (left_location.position != right_location.position)
      return left_location.position < right_location.position;

    return left < right;
  });

  for (let const report_index : report_order) {
    let &warning = pending[report_index];

    if (sink != nullptr) {
      let source_name = String{heap_allocator()};

      if (let const name = warning.location.get_filename(); name.has_value())
        source_name = String{source_name.allocator(), *name};

      let related_source_name = String{heap_allocator()};

      if (warning.related_location.has_value()) {
        if (let const related_name = warning.related_location->get_filename();
            related_name.has_value())
        {
          related_source_name =
              String{related_source_name.allocator(), *related_name};
        }
      }

      sink->push(source_diagnostic{
          warning.id, error_severity::warning, warning.location,
          steal(source_name), steal(warning.message), steal(warning.suggestion),
          warning.related_location, steal(related_source_name),
          steal(warning.related_message),
          source_fixes_for_diagnostic(warning.id, source, warning.location)});
      continue;
    }

    if (warning.related_location.has_value()) {
      let const located =
          WarningWithLocation{warning.location, warning.message};

      show_message(located.to_string(source, eval_context));

      let const related = ErrorWithLocationAndDetails{warning.location,
                                                      {},
                                                      *warning.related_location,
                                                      warning.related_message,
                                                      warning.suggestion};

      show_message(related.details_to_string(source, eval_context));
    } else {
      let const located = WarningWithLocationAndDetails{
          warning.location, warning.message, warning.suggestion};

      show_message(located.to_string(source, eval_context));
    }

    if (warning.trace_location.has_value()) {
      let const trace =
          TraceWithLocation{*warning.trace_location, warning.trace_message};

      show_message(trace.to_string(source, eval_context));
    }

    if (eval_context != nullptr)
      eval_context->print_source_backtrace(warning.location);
  }

  pending.clear();
}

cold fn
print_analysis_diagnostic_summary(
    const analysis_diagnostic_totals &totals) throws -> void
{
  if (totals.warning_count == 0 && totals.error_count == 0) {
    return;
  }

  let const should_color = colors::stderr_wants_color();
  let const warning_color =
      should_color ? colors::ColorStyle{colors::color::Yellow,
                                        colors::color_variant::Soft}
                   : colors::ColorStyle{};
  let const error_color = should_color
                              ? colors::ColorStyle{colors::color::BoldBrightRed,
                                                   colors::color_variant::Soft}
                              : colors::ColorStyle{};
  let const reset       = colors::ColorStyle{should_color ? colors::color::Reset
                                                          : colors::color::None};

  let summary = String{heap_allocator(), "kosh: "};

  if (totals.warning_count > 0) {
    summary.append(colors::color_to_sv(warning_color));
    summary.append(String::from(totals.warning_count, heap_allocator()));
    summary.append(totals.warning_count == 1 ? " warning" : " warnings");
    summary.append(colors::color_to_sv(reset));
  }

  if (totals.warning_count > 0 && totals.error_count > 0) {
    summary.append(" and ");
  }

  if (totals.error_count > 0) {
    summary.append(colors::color_to_sv(error_color));
    summary.append(String::from(totals.error_count, heap_allocator()));
    summary.append(totals.error_count == 1 ? " error" : " errors");
    summary.append(colors::color_to_sv(reset));
  }

  summary.append(" generated.");

  show_message(summary.view());
}

cold fn
AnalysisContext::print_optimizer_summary() const throws -> void
{
  if (!options.should_report_optimizer_diagnostics) return;

  let const should_color = colors::stderr_wants_color();

  let summary = String{heap_allocator(), "Eliminated "};

  if (should_color)
    summary.append(colors::color_to_sv(
        colors::ColorStyle{colors::color::Blue, colors::color_variant::Soft}));
  summary.append(String::from(optimizer_eliminated_count, heap_allocator()));
  summary.append(optimizer_eliminated_count == 1 ? " statement"
                                                 : " statements");
  if (should_color) summary.append(colors::color_to_sv(colors::color::Reset));
  summary.append(".");

  show_message(summary.view());
}

pure fn
AnalysisReporter::should_report(diagnostic_id id) const wontthrow -> bool
{
  return should_report(get_diagnostic_definition(id).tier);
}

pure fn
AnalysisReporter::should_report(diagnostic_tier tier) const wontthrow -> bool
{
  if (tier == diagnostic_tier::Annoying && !options.should_emit_annoying) {
    return false;
  }

  if (options.is_default_mood) return true;

  u8 required_level = 0;

  switch (tier) {
  case diagnostic_tier::Strict:   required_level = 1; break;
  case diagnostic_tier::Lenient:  required_level = 2; break;
  case diagnostic_tier::Annoying: required_level = 3; break;
  }

  return options.warning_level >= required_level;
}

pure fn
AnalysisContext::should_silence_unresolved_command_at(
    usize position) const wontthrow -> bool
{
  if (effects.should_silence_unresolved_commands) return true;
  if (format_document == nullptr) return false;
  let const fragment_index =
      parser_format_fragment_at(*format_document, position);
  if (!fragment_index.has_value()) return false;

  /* at this point: effects does not silence unresolved commands,
     format_document is non-null, and fragment_index has a value. */
  return format_document->fragments[*fragment_index]
      .should_silence_unresolved_commands;
}

fn
AnalysisReporter::report(
    const analysis_report_site       &site,
    diagnostic_id                     id,
    const SourceLocation             &location,
    std::initializer_list<StringView> arguments,
    const Maybe<SourceLocation>      &related_location) throws -> bool
{
  if (!should_report(id)) return false;
  if (is_suppressed(site, id, location)) return false;

  /* at this point: id passes the tier filter, and no suppression disables
     id at location. */
  let named_location = location;

  if (named_location.source_name_index == 0)
    named_location.source_name_index = source_name_index;

  let const &definition = get_diagnostic_definition(id);
  let        message =
      format_diagnostic_template(definition.message_template, arguments);

  append_diagnostic_code(message, definition.shellcheck_code);

  let suggestion      = String{heap_allocator()};
  let related_message = String{heap_allocator()};

  if (definition.suggestion_template.has_value()) {
    suggestion =
        format_diagnostic_template(*definition.suggestion_template, arguments);
  }

  if (definition.related_template.has_value()) {
    related_message =
        format_diagnostic_template(*definition.related_template, arguments);
  }

  switch (definition.delivery) {
  case diagnostic_delivery::Policy:
    fail(site, id, named_location, message.view(), suggestion.view(),
         definition.tier, related_location, related_message.view());
    break;

  case diagnostic_delivery::Warning:
    warn(id, named_location, message.view(), suggestion.view(), definition.tier,
         related_location, related_message.view());
    break;
  }

  return true;
}

fn
AnalysisReporter::fail(const analysis_report_site  &site,
                       diagnostic_id                id,
                       const SourceLocation        &location,
                       StringView                   message,
                       StringView                   suggestion,
                       diagnostic_tier              tier,
                       const Maybe<SourceLocation> &related_location,
                       StringView                   related_message) throws -> void
{
  let const  source       = site.source;
  let *const eval_context = site.eval_context;

  if (!options.is_default_mood) {
    warn(id, location, message, suggestion, tier, related_location,
         related_message);

    return;
  }

  u8 demote_at_level = 0;

  switch (tier) {
  case diagnostic_tier::Strict:   demote_at_level = 3; break;
  case diagnostic_tier::Lenient:  demote_at_level = 2; break;
  case diagnostic_tier::Annoying: break;
  }

  if (options.warning_level >= demote_at_level) {
    warn(id, location, message, suggestion, tier, related_location,
         related_message);

    return;
  }

  /* at this point: the mood is default, and warning_level is below
     demote_at_level, so the diagnostic is reported as an error. */
  flush(site);
  totals.error_count++;

  if (sink != nullptr) {
    let source_name = String{heap_allocator()};

    if (let const name = location.get_filename(); name.has_value())
      source_name = String{source_name.allocator(), *name};

    let related_source_name = String{heap_allocator()};

    if (related_location.has_value()) {
      if (let const related_name = related_location->get_filename();
          related_name.has_value())
      {
        related_source_name =
            String{related_source_name.allocator(), *related_name};
      }
    }

    sink->push(source_diagnostic{
        id, error_severity::error, location, steal(source_name),
        String{heap_allocator(), message        },
        String{heap_allocator(), suggestion     },
        related_location, steal(related_source_name),
        String{heap_allocator(), related_message},
        source_fixes_for_diagnostic(id, source, location)
    });
    has_fatal = true;

    return;
  }

  if (related_location.has_value()) {
    let const located = ErrorWithLocation{location, message};

    show_message(located.to_string(source, eval_context));

    let const related = ErrorWithLocationAndDetails{
        location, {}, *related_location, related_message, suggestion};

    show_message(related.details_to_string(source, eval_context));
  } else {
    let const located =
        ErrorWithLocationAndDetails{location, message, suggestion};

    show_message(located.to_string(source, eval_context));
  }

  if (eval_context != nullptr) eval_context->print_source_backtrace(location);
  has_fatal = true;
}

pure fn
AnalysisReporter::is_suppressed(const analysis_report_site &site,
                                diagnostic_id               id,
                                const SourceLocation       &location) const wontthrow
    -> bool
{
  if (suppressions == nullptr) return false;

  for (let const &suppression : *suppressions) {
    if (location.position < suppression.start_position ||
        location.position >= suppression.end_position)
    {
      continue;
    }

    for (let const &selector : suppression.selectors) {
      if (shellcheck_selector_disables(selector, site.source, id)) return true;
    }
  }

  return false;
}

fn
AnalysisContext::note_variable_assignment(
    StringView            name,
    const SourceLocation &location,
    bool                  is_proven_unconditional) throws -> void
{
  if (name.is_empty()) return;

  assigned_names_so_far.set(name, location);

  let const name_location = location.length >= name.length
                                ? location.subspan(0, name.length)
                                : location;

  diagnostic_assignment_traces.set(
      name, diagnostic_assignment_trace{name_location,
                                        assignment_binder::Assignment});
  if (current_source_effects != nullptr)
    current_source_effects->assigned_names.add(name);
  if (!is_proven_unconditional) return;

  if (let const read_location = reads_before_assignment.find(name);
      read_location.has_value())
  {
    report_diagnostic(diagnostic_id::use_before_assign, *read_location.value(),
                      {name}, location);
    reads_before_assignment.erase(name);
  }
}

static constexpr usize RECORDED_LITERAL_LENGTH_LIMIT = 256;

fn
AnalysisContext::note_variable_assignment_record(
    StringView             name,
    const Word            *value_word,
    const SourceLocation  &location,
    bool                   is_conditional,
    assignment_update_mode update_mode) throws -> void
{
  if (name.is_empty()) return;

  let const name_location = location.length >= name.length
                                ? location.subspan(0, name.length)
                                : location;

  diagnostic_assignment_traces.set(
      name, diagnostic_assignment_trace{name_location,
                                        assignment_binder::Assignment});
  if (symbol_records == nullptr) return;

  let literal_value = Maybe<String>{None};

  if (value_word != nullptr) {
    let folded = optimizer::literal_word_value(*value_word);

    if (folded.has_value()) {
      literal_value =
          folded->count() > RECORDED_LITERAL_LENGTH_LIMIT
              ? String{heap_allocator(), folded->view().substring_of_length(
                                             0, RECORDED_LITERAL_LENGTH_LIMIT)}
              : steal(*folded);
    }
  }

  symbol_records->assignments.push(variable_assignment_record{
      String{heap_allocator(), name},
      steal(literal_value), location.position,
      location.length, assignment_binder::Assignment, is_conditional,
      update_mode, value_word == nullptr
  });
}

fn
AnalysisContext::note_variable_binding_record(
    StringView            name,
    const SourceLocation &location,
    assignment_binder     binder,
    bool                  is_conditional) throws -> void
{
  if (name.is_empty()) return;

  diagnostic_assignment_traces.set(
      name, diagnostic_assignment_trace{location, binder});
  if (symbol_records == nullptr) return;

  symbol_records->assignments.push(variable_assignment_record{
      String{heap_allocator(), name},
      None, location.position, location.length,
      binder, is_conditional, assignment_update_mode::Replace, false
  });
}

fn
AnalysisContext::note_variable_occurrence(
    StringView               name,
    const SourceLocation    &location,
    variable_occurrence_kind kind,
    bool                     is_unresolved,
    assignment_update_mode   update_mode) throws -> void
{
  if (name.is_empty() || location.length == 0) {
    return;
  }

  if (name.length > 1 && name[0] == '#') {
    name = name.substring(1);
  }

  if (!lexer::word_is_variable_name(name) && !reference_names_positional(name))
  {
    name = expressions::internal::operand_target_name(name);
  }

  if (name.is_empty()) return;

  note_variable_scope(name, location);

  if (kind == variable_occurrence_kind::Assignment &&
      active_function_definition_index == NO_ACTIVE_FUNCTION_DEFINITION)
  {
    top_level_assigned_names.add(name);
  }

  let const  function_definition_index = active_function_definition_index;
  let const *current_state = kind == variable_occurrence_kind::Reference
                                 ? occurrences.assigned.find(name)
                                 : nullptr;
  let const  has_inherited_function_path =
      function_definition_index != NO_ACTIVE_FUNCTION_DEFINITION &&
      kind == variable_occurrence_kind::Reference &&
      (current_state == nullptr || current_state->has_inherited_path);
  let       is_occurrence_unresolved = is_unresolved;
  let       is_occurrence_unused     = false;
  let const occurrence_index =
      symbol_records != nullptr ? symbol_records->variable_occurrences.count()
                                : usize{0};

  if (kind == variable_occurrence_kind::Assignment) {
    if (update_mode == assignment_update_mode::Append &&
        symbol_records != nullptr)
    {
      let const *prior_state = occurrences.find(name);

      if (prior_state != nullptr) {
        for (let const assignment_index : prior_state->assignment_indices)
          symbol_records->variable_occurrences[assignment_index].is_unused =
              false;
      }
    }

    let state = variable_occurrence_state{};

    if (symbol_records != nullptr)
      state.assignment_indices =
          AssignmentIndexSet::singleton(occurrence_index);
    state.is_definitely_set = true;
    occurrences.assigned.set(name, steal(state));
    is_occurrence_unused = true;
    if (function_definition_index != NO_ACTIVE_FUNCTION_DEFINITION)
      functions.records[function_definition_index].affected_names.add(name);
  } else if (kind == variable_occurrence_kind::Reference) {
    let const *state = occurrences.find(name);

    if (state != nullptr && symbol_records != nullptr) {
      for (let const assignment_index : state->assignment_indices)
        symbol_records->variable_occurrences[assignment_index].is_unused =
            false;
    }

    is_occurrence_unresolved =
        is_unresolved || (state != nullptr && !state->is_definitely_set) ||
        (state == nullptr &&
         !expressions::internal::is_shell_maintained_variable(name) &&
         !(eval_context != nullptr && eval_context->has_variable_name(name)) &&
         !os::has_environment_variable(name));
  } else {
    let const *state = occurrences.find(name);

    is_occurrence_unresolved = state == nullptr || !state->is_definitely_set;

    let unset_state = variable_occurrence_state{};

    unset_state.is_definitely_unset = true;
    unset_state.has_unset_path      = true;
    occurrences.replace(name, steal(unset_state));
    if (function_definition_index != NO_ACTIVE_FUNCTION_DEFINITION)
      functions.records[function_definition_index].affected_names.add(name);
  }

  if (symbol_records == nullptr) return;

  if (has_inherited_function_path) {
    functions.records[function_definition_index]
        .inherited_reference_indices.push_in_order(occurrence_index);
  }

  symbol_records->variable_occurrences.push(variable_occurrence_record{
      String{heap_allocator(), name},
      location.position, location.length,
      function_definition_index, kind, is_occurrence_unresolved,
      is_occurrence_unused, false, false, has_inherited_function_path
  });
}

fn
AnalysisContext::apply_called_function(
    StringView name, const SourceLocation &call_location) throws -> void
{
  if (active_function_definition_index != NO_ACTIVE_FUNCTION_DEFINITION &&
      functions.records[active_function_definition_index].name.view() == name)
  {
    return;
  }

  let const selected_definition_index = functions.latest_indices.find(name);

  if (!selected_definition_index.has_value()) return;

  let &definition = functions.records[*selected_definition_index.value()];

  if (!definition.is_analysis_complete ||
      definition.location.position > call_location.position)
  {
    return;
  }

  /* at this point: definition is the latest definition of name, its
     analysis is complete, and it starts at or before call_location. */
  if (active_function_definition_index != NO_ACTIVE_FUNCTION_DEFINITION) {
    let &active_definition =
        functions.records[active_function_definition_index];

    definition.affected_names.for_each([&](StringView affected_name) {
      if (!definition.local_names.contains(affected_name))
        active_definition.affected_names.add(affected_name);
    });
  }

  if (symbol_records != nullptr) {
    for (let const occurrence_index : definition.inherited_reference_indices) {
      let &occurrence  = symbol_records->variable_occurrences[occurrence_index];
      let const *state = occurrences.find(occurrence.name.view());

      let const should_inherit =
          active_function_definition_index != NO_ACTIVE_FUNCTION_DEFINITION &&
          (state == nullptr || state->has_inherited_path);

      if (should_inherit) {
        let &indices = functions.records[active_function_definition_index]
                           .inherited_reference_indices;
        let const position = indices.lower_bound(occurrence_index);

        if (position == indices.count() ||
            indices[position] != occurrence_index)
        {
          indices.insert_at(position, occurrence_index);
        }
      }

      if (state != nullptr) {
        for (let const assignment_index : state->assignment_indices)
          symbol_records->variable_occurrences[assignment_index].is_unused =
              false;
      }

      if (state != nullptr && state->is_definitely_set) {
        occurrence.has_resolved_function_path = true;
      } else if (!should_inherit) {
        occurrence.has_unresolved_function_path = true;
      }
    }
  }

  definition.affected_names.for_each([&](StringView affected_name) {
    if (definition.local_names.contains(affected_name)) return;

    let const *exit_state = definition.exit_states.find(affected_name);

    if (exit_state == nullptr) return;

    let const *caller_state = occurrences.find(affected_name);

    if (caller_state == nullptr || exit_state->is_definitely_set ||
        exit_state->is_definitely_unset)
    {
      occurrences.replace(affected_name, *exit_state);

      return;
    }

    let merged_state = *caller_state;

    merged_state.assignment_indices.merge(exit_state->assignment_indices);
    merged_state.is_definitely_set =
        merged_state.is_definitely_set && exit_state->is_definitely_set;
    merged_state.is_definitely_unset = false;
    merged_state.has_unset_path =
        merged_state.has_unset_path || exit_state->has_unset_path;
    merged_state.has_inherited_path =
        merged_state.has_inherited_path || exit_state->has_inherited_path;
    occurrences.replace(affected_name, steal(merged_state));
  });
}

static fn
resolve_function_occurrence_states(
    AnalysisSymbolRecords &symbol_records) wontthrow -> void
{
  for (let &occurrence : symbol_records.variable_occurrences) {
    if (occurrence.kind != variable_occurrence_kind::Reference) continue;
    if (!occurrence.has_inherited_function_path) continue;

    occurrence.is_unresolved = occurrence.has_unresolved_function_path ||
                               !occurrence.has_resolved_function_path;
  }
}

fn
AnalysisContext::note_function_body_record(
    StringView name,
    usize      name_position,
    usize      body_position,
    usize      body_end_position) throws -> void
{
  if (symbol_records == nullptr) return;
  if (name.is_empty()) return;

  symbol_records->functions.push(function_body_record{
      String{heap_allocator(), name},
      name_position, body_position,
      body_end_position
  });
}

static pure fn
assign_form_target_name(StringView expansion_text) wontthrow -> StringView
{
  let const name = expressions::internal::operand_target_name(expansion_text);

  if (!lexer::word_is_variable_name(name)) return StringView{};

  let remainder = expansion_text.substring(name.length);

  if (!remainder.is_empty() && remainder[0] == ':') {
    remainder = remainder.substring(1);
  }

  if (remainder.is_empty() || remainder[0] != '=') {
    return StringView{};
  }

  return name;
}

fn
AnalysisContext::get_current_variable_scope() const wontthrow -> usize
{
  return active_function_definition_index == NO_ACTIVE_FUNCTION_DEFINITION
             ? usize{0}
             : active_function_definition_index + 1;
}

fn
AnalysisContext::note_variable_scope(
    StringView name, const SourceLocation &location) throws -> void
{
  let const scope  = get_current_variable_scope();
  let const record = variable_scopes.find(name);

  if (!record.has_value()) {
    variable_scopes.set(name, variable_scope_record{scope, location, None});

    return;
  }

  if ((*record)->first_scope != scope &&
      !(*record)->first_other_scope_location.has_value())
  {
    (*record)->first_other_scope_location = location;
  }
}

pure fn
AnalysisContext::is_posix_mood() const wontthrow -> bool
{
  return is_posix_sh_shebang ||
         (eval_context != nullptr &&
          eval_context->runtime_state().get_mood() == mimic_mood::Posix);
}

static pure fn
is_assumed_variable(const ArrayList<String> *assumed_variables,
                    StringView               name) wontthrow -> bool
{
  if (assumed_variables == nullptr) return false;

  for (let const &assumed : *assumed_variables) {
    let const pattern = assumed.view();

    if (pattern == name) return true;
    if (!pattern.is_empty() && pattern[pattern.length - 1] == '*' &&
        name.starts_with(pattern.substring_of_length(0, pattern.length - 1)))
    {
      return true;
    }
  }

  return false;
}

fn
AnalysisContext::note_variable_read(
    StringView            name,
    const SourceLocation &location,
    bool                  is_top_level_unconditional) throws -> void
{
  if (!is_top_level_unconditional) return;
  if (effects.has_seen_runtime_definer) return;

  if (!lexer::word_is_variable_name(name)) {
    let const assigned = assign_form_target_name(name);

    if (!assigned.is_empty()) {
      let state = variable_occurrence_state{};

      state.is_definitely_set = true;
      occurrences.replace(assigned, steal(state));
      note_variable_assignment(assigned, location, true);
    }

    return;
  }

  let const *assignment_state = occurrences.find(name);

  if (assignment_state != nullptr && assignment_state->is_definitely_set) {
    return;
  }

  if (inherited_assigned_names.contains(name)) return;
  if (is_assumed_variable(options.assumed_variables, name)) return;
  if (function_local_names.find(name).has_value()) return;
  if (global_assigned_names.find(name).has_value()) return;
  if (reads_before_assignment.find(name).has_value()) return;
  if (expressions::internal::is_shell_maintained_variable(name)) return;

  if (eval_context != nullptr &&
      (eval_context->is_exported(name) ||
       eval_context->variable_store().shell_variables().find(name).has_value()))
  {
    return;
  }

  reads_before_assignment.set(name, location);
}

cold fn
expressions::internal::report_command_resolution_error(
    EvalContext &cxt, CommandResolutionErrorWithLocation &e) throws
    -> void
{
  let const trace_location = e.location();
  let const windowed       = window_function_body_error(cxt, e);

  show_message(e.to_string(windowed.has_value()
                               ? *windowed
                               : cxt.source_store().current_source_view(),
                           &cxt));
  cxt.print_source_backtrace(trace_location);
}

fn
expressions::internal::window_function_body_error(
    EvalContext &cxt, ErrorWithLocation &error) wontthrow -> Maybe<StringView>
{
  let const resolved = cxt.resolve_render_source(error.location());

  if (!resolved.is_windowed || resolved.text == nullptr) {
    return None;
  }

  let const rebased = resolved.rebase(error.location());

  if (rebased.position > resolved.text->count()) return None;

  /* at this point: resolved is windowed, resolved.text is non-null, and
     rebased.position does not exceed the text count. */
  error.set_location(rebased);
  error.set_line_offset(resolved.line_offset);

  return resolved.text->view();
}

fn
Expression::analyze(AnalysisContext &actx, bool is_unconditional) const throws -> void
{
  unused(actx);
  unused(is_unconditional);
}

fn
Expression::append_presence_tested_command_names(const AnalysisContext &actx,
                                                 HashSet               &names,
                                                 bool is_status_success) const throws -> void
{
  unused(actx);
  unused(names);
  unused(is_status_success);
}

fn
Expression::is_simple_command() const wontthrow -> bool
{
  return false;
}

fn
Expression::is_compound_command() const wontthrow -> bool
{
  return false;
}

fn
Expression::is_dummy() const wontthrow -> bool
{
  return false;
}

fn
Expression::as_if_clause() const wontthrow -> const expressions::IfClause *
{
  return nullptr;
}

fn
Expression::as_while_loop() const wontthrow -> const expressions::WhileLoop *
{
  return nullptr;
}

fn
Expression::as_assign_command() const wontthrow
    -> const expressions::AssignCommand *
{
  return nullptr;
}

fn
Expression::as_simple_command() const wontthrow
    -> const expressions::SimpleCommand *
{
  return nullptr;
}

fn
Expression::as_compound_list() const wontthrow
    -> const expressions::CompoundList *
{
  return nullptr;
}

fn
Expression::always_exits(const AnalysisContext &) const wontthrow -> bool
{
  return false;
}

fn
Expression::as_for_loop() const wontthrow -> const expressions::ForLoop *
{
  return nullptr;
}

fn
Expression::as_cstyle_for_loop() const wontthrow
    -> const expressions::CStyleForLoop *
{
  return nullptr;
}

fn
Expression::as_subshell() const wontthrow -> const expressions::Subshell *
{
  return nullptr;
}

fn
Expression::as_redirected_command() const wontthrow
    -> const expressions::RedirectedCommand *
{
  return nullptr;
}

fn
Expression::error_report_location() const wontthrow -> SourceLocation
{
  return source_location();
}

fn
Expression::try_static_condition_verdict(
    const AnalysisContext &actx) const wontthrow -> Maybe<bool>
{
  unused(actx);

  return koshka::None;
}

fn
Expression::can_evaluate_in_process_substitution(
    const EvalContext &cxt, HashSet &active_functions) const throws
    -> bool
{
  unused(cxt);
  unused(active_functions);

  return false;
}

fn
expressions::internal::static_command_name(const Token *token) throws
    -> Maybe<StringView>
{
  ASSERT(token != nullptr);

  if (token->kind() != Token::Kind::Word) return koshka::None;

  let const &word = static_cast<const tokens::WordToken *>(token)->word();

  if (!word.has_fact(Word::Fact::IsStaticName)) return koshka::None;

  return word.constant_value();
}

pure fn
expressions::internal::is_bracket_command_word(const Token *token) wontthrow
    -> bool
{
  ASSERT(token != nullptr);

  return token->kind() == Token::Kind::Word &&
         static_cast<const tokens::WordToken *>(token)->word().has_fact(
             Word::Fact::IsBracketCommand);
}

fn
expressions::internal::alias_command_name(const Token *token) throws
    -> Maybe<StringView>
{
  ASSERT(token != nullptr);

  if (token->kind() != Token::Kind::Word) return koshka::None;

  let const &word = static_cast<const tokens::WordToken *>(token)->word();

  if (word.segments.count() != 1 ||
      word.segments[0].kind != WordSegment::Kind::UnquotedText)
  {
    return koshka::None;
  }

  return static_command_name(token);
}

fn
expressions::internal::normalized_relative_executable_path(
    StringView path) throws -> Maybe<String>
{
  if (path.is_empty()) return None;

  let const typed_path = Path{path};

  if (!typed_path.is_relative()) return None;

  let normalized = typed_path.normalized().text();

  if (normalized == ".") return None;

  /* at this point: path is a non-empty relative path, and normalized is
     not '.'. */
  return normalized;
}

fn
expressions::internal::borrowed_token_text(const Token *token,
                                           String      &storage) throws
    -> StringView
{
  ASSERT(token != nullptr);

  let const borrowed = token->raw_view();

  if (borrowed.has_value()) return *borrowed;

  storage = token->raw_string();

  return storage.view();
}

static constexpr PackedStringKey SOURCE_LOCATION_VARIABLE_KEYS[] = {
    SSK("HOME"),
    SSK("OLDPWD"),
    SSK("PWD"),
};
static constexpr StaticStringSet SOURCE_LOCATION_VARIABLES{
    SOURCE_LOCATION_VARIABLE_KEYS};

pure fn
is_source_location_variable(StringView name) wontthrow -> bool
{
  return SOURCE_LOCATION_VARIABLES.contains(name);
}

fn
expanded_command_path(StringView name, Allocator allocator) throws
    -> String
{
  let const expanded = utils::expand_leading_tilde_path(name);

  return String{allocator, expanded.has_value() ? expanded->view() : name};
}

fn
expressions::internal::wrapped_command_index(
    command_name_id                 wrapper_id,
    const ArrayList<const Token *> &args) throws -> Maybe<usize>
{
  if (args.count() < 2) return None;

  if (wrapper_id == command_name_id::Builtin) {
    let const first = static_command_name(args[1]);

    if (first.has_value() && *first == "--") {
      return args.count() > 2 ? Maybe<usize>{2} : None;
    }

    return 1;
  }

  if (wrapper_id != command_name_id::Command) return None;

  for (usize argument_index = 1; argument_index < args.count();
       argument_index++)
  {
    let const argument = static_command_name(args[argument_index]);

    if (!argument.has_value()) {
      return args[argument_index]->kind() == Token::Kind::Word
                 ? None
                 : Maybe<usize>{argument_index};
    }

    if (*argument == "--") {
      argument_index++;

      return argument_index < args.count() ? Maybe<usize>{argument_index}
                                           : None;
    }

    if (*argument == "-p") continue;
    if (argument->starts_with("-")) return None;

    return argument_index;
  }

  return None;
}

fn
expressions::internal::apply_followed_source_effects(
    AnalysisContext               &actx,
    const followed_source_effects &followed,
    bool                           should_merge_parent_state,
    bool                           should_merge_parent_uncertainty) throws -> void
{
  if (should_merge_parent_state) {
    followed.defined_functions.for_each(
        [&actx](StringView name) { actx.add_defined_function(name); });
    followed.known_aliases.for_each(
        [&actx](StringView name) { actx.add_known_alias(name); });
    followed.assigned_names.for_each([&actx](StringView name) {
      actx.add_scoped_name(actx.inherited_assigned_names, name);
      if (actx.current_source_effects != nullptr)
        actx.current_source_effects->assigned_names.add(name);
    });
    followed.global_assigned_names.for_each([&actx](StringView name) {
      actx.add_scoped_name(actx.inherited_global_assigned_names, name);
      if (actx.current_source_effects != nullptr)
        actx.current_source_effects->global_assigned_names.add(name);
    });
    followed.array_valued_names.for_each(
        [&actx](StringView name) { actx.add_array_valued_name(name); });
  }

  if (should_merge_parent_uncertainty) {
    if (followed.effects.has_seen_runtime_definer)
      actx.mark_runtime_definer_seen();
    if (followed.effects.has_unknown_path) {
      actx.mark_path_unknown(
          followed.effects.should_silence_unresolved_commands);
    }

    if (followed.effects.has_unknown_working_directory)
      actx.mark_working_directory_unknown();
  }

  actx.reporter.has_fatal = actx.reporter.has_fatal || followed.has_fatal;
}

fn
expressions::internal::analyze_followed_source(
    AnalysisContext                &actx,
    const ArrayList<const Token *> &args,
    usize                           command_index,
    bool                            should_merge_parent_state,
    bool                            should_merge_parent_uncertainty) throws -> bool
{
  if (actx.followed_source_paths == nullptr ||
      actx.followed_source_effects_cache == nullptr ||
      actx.eval_context == nullptr ||
      actx.eval_context->arena_store().parse_arena() == nullptr ||
      command_index + 1 >= args.count())
  {
    return true;
  }

  let       path_index = command_index + 1;
  let const option     = static_command_name(args[path_index]);

  if (option.has_value() && *option == "--help") {
    return true;
  }

  if (option.has_value() && *option == "--") {
    path_index++;
  }

  if (path_index >= args.count()) return true;

  let const do_give_up_on_source = [&actx]() throws -> bool {
    actx.mark_path_unknown(false);
    actx.mark_working_directory_unknown();

    return false;
  };

  let const literal_path = static_command_name(args[path_index]);

  if (!literal_path.has_value()) return do_give_up_on_source();

  let tilde_expansion = source_tilde_expansion::Disabled;

  if (args[path_index]->kind() == Token::Kind::Word) {
    let const &word =
        static_cast<const tokens::WordToken *>(args[path_index])->word();

    if (word.has_fact(Word::Fact::HasLeadingTilde)) {
      tilde_expansion = source_tilde_expansion::Enabled;
    }
  }

  let const source_path        = Path{*literal_path};
  let const is_relative_source = !source_path.is_absolute();

  if (actx.effects.has_unknown_working_directory &&
      (tilde_expansion == source_tilde_expansion::Enabled ||
       is_relative_source))
  {
    return false;
  }

  if (tilde_expansion == source_tilde_expansion::Disabled &&
      is_relative_source && !os::has_directory_separator(*literal_path) &&
      actx.effects.has_unknown_path)
  {
    return false;
  }

  let resolved_path =
      actx.eval_context->resolve_source_path(*literal_path, tilde_expansion);

  if (!resolved_path.has_value()) return do_give_up_on_source();
  if (!resolved_path->is_absolute() &&
      !actx.options.source_base_directory.is_empty())
  {
    let based_path = Path{actx.options.source_base_directory};

    based_path.append(resolved_path->view());
    resolved_path = steal(based_path);
  }

  let canonical_path = os::canonical_path(*resolved_path);

  if (!canonical_path.has_value()) return do_give_up_on_source();

  if (let const effects = actx.followed_source_effects_cache->find(
          canonical_path->text().view());
      effects.has_value())
  {
    apply_followed_source_effects(actx, *effects.value(),
                                  should_merge_parent_state,
                                  should_merge_parent_uncertainty);

    return should_merge_parent_state;
  }

  let contents = actx.source_provider != nullptr
                     ? actx.source_provider->read_source(*canonical_path)
                     : Maybe<String>{None};

  if (!contents.has_value()) contents = canonical_path->read_data_file();

  if (!contents.has_value()) return do_give_up_on_source();
  /* positions in the lexer, analysis, and diagnostics assume LF endings. */
  contents->normalize_crlf_line_endings();

  /* a file that runs in another mood is not followed, since its grammar and
     strictness are not those of the analyzed source. */
  let const current_mood = actx.eval_context->runtime_state().get_mood();
  let const sourced_mood = detect_sourced_file_mood(
      canonical_path->text().view(), contents->view(), current_mood);

  if (sourced_mood.has_value() && *sourced_mood != current_mood) {
    return false;
  }

  if (!actx.followed_source_paths->add(canonical_path->text().view()))
    return false;

  let const arena_mark = actx.eval_context->arena_store().parse_arena()->mark();

  defer {
    actx.eval_context->arena_store().parse_arena()->release(arena_mark);
  };

  let parser = Parser{
      Lexer{contents->view(), *actx.eval_context->arena_store().parse_arena(),
            canonical_path->text().view(),
            actx.eval_context->runtime_state().get_mood()}
  };

  parser.set_analysis_metadata_collection_mode(
      analysis_metadata_collection_mode::Enabled);
  parser.set_substitution_validation_mode(
      substitution_validation_mode::Enabled);
  parser.set_evaluation_fact_mode(evaluation_fact_mode::Disabled);

  let       parse_errors = ArrayList<String>{heap_allocator()};
  let const child_diagnostic_start =
      actx.reporter.sink != nullptr ? actx.reporter.sink->count() : 0;
  let const do_name_child_diagnostics =
      [&actx, child_diagnostic_start,
       &canonical_path]() throws -> void {
    if (actx.reporter.sink == nullptr) return;

    for (usize index = child_diagnostic_start;
         index < actx.reporter.sink->count(); index++)
    {
      let &diagnostic = (*actx.reporter.sink)[index];

      if (diagnostic.source_name.is_empty())
        diagnostic.source_name = canonical_path->text();
    }
  };
  let const ast =
      parser.construct_ast(parse_errors, actx.eval_context, actx.reporter.sink);

  if (!parse_errors.is_empty()) {
    do_name_child_diagnostics();

    if (actx.reporter.sink == nullptr)
      for (let const &error : parse_errors)
        show_message(error);
    actx.reporter.has_fatal = true;

    followed_source_effects effects{};

    effects.has_fatal = true;
    actx.followed_source_effects_cache->set(canonical_path->text().view(),
                                            steal(effects));

    return true;
  }

  let const directives = parser.take_analysis_directives();
  let const was_analyzed_under_uncertainty =
      actx.effects.has_unknown_path ||
      actx.effects.has_unknown_working_directory;

  followed_source_effects effects{};
  let                     child_options = actx.options;

  child_options.should_silence_unresolved_commands =
      actx.effects.should_silence_unresolved_commands;
  child_options.source_start_position = 0;
  child_options.display_source        = {};

  analyze_ast(ast, contents->view(), actx.functions.defined,
              actx.functions.aliases, actx.eval_context, child_options,
              directives,
              {actx.followed_source_paths, actx.followed_source_effects_cache},
              {&actx, should_merge_parent_state,
               should_merge_parent_uncertainty, &effects},
              {nullptr, actx.reporter.sink, nullptr}, actx.source_provider);

  do_name_child_diagnostics();

  /* an analysis under an unknown path or working directory depends on the
     caller state, so its effects are not cached for other callers. */
  if (!was_analyzed_under_uncertainty) {
    actx.followed_source_effects_cache->set(canonical_path->text().view(),
                                            steal(effects));
  }

  return should_merge_parent_state;
}

fn
expressions::internal::command_resolves(
    StringView                                       name,
    const SourceLocation                            &location,
    const AnalysisContext                           &actx,
    Maybe<utils::unavailable_path_source_component> &unavailable) throws
    -> bool
{
  if (name.is_empty()) return false;

  let const *const eval_context = actx.eval_context;

  if (search_builtin(name).has_value() &&
      (eval_context == nullptr ||
       !eval_context->is_builtin_name_disabled(name)))
  {
    return true;
  }

  let const is_utility_reachable =
      eval_context != nullptr ? eval_context->is_koshkit_utility_reachable(name)
                              : actx.is_koshkit_utility_reachable &&
                                    koshkit::find_util(name).has_value();

  if (is_utility_reachable) return true;

  if (os::has_directory_separator(name)) {
    if (let normalized = normalized_relative_executable_path(name);
        normalized.has_value() &&
        actx.generated_relative_executable_paths.contains(normalized->view()))
    {
      return true;
    }

    let const expanded   = expanded_command_path(name, heap_allocator());
    let const typed_path = Path{expanded.view()};
    let const was_resolved =
        typed_path.has_trailing_separator()
            ? os::canonical_path(typed_path.to_absolute_without_normalizing())
                  .has_value()
            : Path::canonicalize(expanded.view()).has_value();

    if (was_resolved) return true;

    let const target      = typed_path.to_absolute_without_normalizing();
    let       raw_operand = name;

    if (let source_text = location.get_source_text(actx.source))
      raw_operand = *source_text;
    unavailable = utils::locate_first_unavailable_path_component(
        target, expanded.view(), raw_operand, location, heap_allocator());

    return false;
  }

  /* at this point: name is non-empty without a directory separator,
     and no enabled builtin or reachable koshkit utility matches it. */
  let              environment_resolver = Maybe<ProgramResolver>{};
  ProgramResolver *resolver             = nullptr;

  if (actx.eval_context != nullptr) {
    resolver = &actx.eval_context->program_resolver();
  } else {
    environment_resolver =
        ProgramResolver{os::get_environment_variable("PATH")};
    resolver = &*environment_resolver;
  }

  const bool was_resolved =
      resolver
          ->search(name, ProgramResolver::SearchMode::First,
                   ProgramResolver::Requirement::Regular,
                   ProgramResolver::CachePolicy::Bypass)
          .count() != 0;

  LOG(Debug, "scanning PATH for '%.*s', the command was %s",
      static_cast<int>(name.length), name.data,
      was_resolved ? "found" : "not found");

  return was_resolved;
}

enum class bracket_scan_state : u8
{
  Outside,
  AfterOpen,
  AfterNegation,
  InsideClass,
};

pure fn
expressions::internal::word_has_malformed_glob_bracket(const Word &word)
    wontthrow
    -> bool
{
  /* e.g. word text "[!a" with live glob characters in its only segment
       '[' moves Outside to AfterOpen
       '!' moves AfterOpen to AfterNegation
       'a' moves AfterNegation to InsideClass
       the end of the word is in InsideClass, so the result is true */
  let state = bracket_scan_state::Outside;

  for (let const &segment : word.segments) {
    let const is_glob_active = segment.has_live_glob_chars();

    for (usize i = 0; i < segment.text.count(); i++) {
      let const byte = segment.text[i];

      switch (state) {
      case bracket_scan_state::Outside:
        if (is_glob_active && byte == '[') {
          state = bracket_scan_state::AfterOpen;
        }

        break;

      case bracket_scan_state::AfterOpen:
        if (is_glob_active && (byte == '!' || byte == '^')) {
          state = bracket_scan_state::AfterNegation;
        } else {
          state = bracket_scan_state::InsideClass;
        }

        break;

      case bracket_scan_state::AfterNegation:
        state = bracket_scan_state::InsideClass;
        break;

      case bracket_scan_state::InsideClass:
        if (is_glob_active && byte == ']') {
          state = bracket_scan_state::Outside;
        }

        break;
      }
    }
  }

  return state == bracket_scan_state::InsideClass ||
         state == bracket_scan_state::AfterNegation;
}

fn
analyze_ast(const Expression                *root,
            StringView                       source,
            const HashSet                   &known_functions,
            const HashSet                   &known_aliases,
            EvalContext                     *eval_context,
            const AnalysisOptions           &options,
            const analysis_directives       &directives,
            const analysis_followed_sources &followed_sources,
            const analysis_parent_link      &parent,
            const analysis_outputs          &outputs,
            AnalysisSourceProvider          *source_provider,
            AnalysisUnitStream              *unit_stream,
            const parsed_format_document    *format_document) throws
    -> bool
{
  ASSERT(root != nullptr || unit_stream != nullptr);

  let const parent_analysis_context = parent.context;
  let const symbol_records          = outputs.symbol_records;
  let const source_effects          = parent.source_effects;

  AnalysisContext actx{source, options};

  actx.is_koshkit_utility_reachable  = options.is_default_mood;
  actx.reporter.suppressions         = &directives.shellcheck_suppressions;
  actx.reporter.source_name_index    = directives.source_name_index;
  actx.format_document               = format_document;
  actx.eval_context                  = eval_context;
  actx.followed_source_paths         = followed_sources.paths;
  actx.followed_source_effects_cache = followed_sources.effects_cache;
  actx.reporter.sink                 = outputs.diagnostic_sink;
  actx.source_provider               = source_provider;
  actx.symbol_records                = symbol_records;
  if (parent_analysis_context != nullptr) {
    actx.effects.has_seen_runtime_definer =
        parent_analysis_context->effects.has_seen_runtime_definer;
    actx.effects.has_unknown_path =
        parent_analysis_context->effects.has_unknown_path;
    actx.effects.has_unknown_working_directory =
        parent_analysis_context->effects.has_unknown_working_directory;
    parent_analysis_context->inherited_assigned_names.for_each(
        [&actx](StringView name) { actx.inherited_assigned_names.add(name); });
    parent_analysis_context->assigned_names_so_far.for_each(
        [&actx](StringView name, const SourceLocation &) {
          actx.inherited_assigned_names.add(name);
        });
    parent_analysis_context->inherited_global_assigned_names.for_each(
        [&actx](StringView name) {
          actx.inherited_global_assigned_names.add(name);
        });
    parent_analysis_context->global_assigned_names.for_each(
        [&actx](StringView name, const SourceLocation &) {
          actx.inherited_global_assigned_names.add(name);
        });
    parent_analysis_context->array_valued_names.for_each(
        [&actx](StringView name) { actx.array_valued_names.add(name); });
    parent_analysis_context->associative_array_names.for_each(
        [&actx](StringView name) { actx.associative_array_names.add(name); });
  }

  if (source.length >= 3 && static_cast<u8>(source[0]) == 0xef &&
      static_cast<u8>(source[1]) == 0xbb && static_cast<u8>(source[2]) == 0xbf)
  {
    actx.report_diagnostic(diagnostic_id::sc1082, SourceLocation{0, 3});
  }

  expressions::internal::check_source_bytes(actx, source,
                                            options.source_start_position);

  if (parent_analysis_context != nullptr) {
    actx.is_posix_sh_shebang = parent_analysis_context->is_posix_sh_shebang;
    actx.has_foreign_shell_shebang =
        parent_analysis_context->has_foreign_shell_shebang;
  } else {
    expressions::internal::check_shebang(actx, source, options.shebang_policy,
                                         options.source_start_position);
  }

  expressions::internal::check_shellcheck_directives(
      actx, source, directives.directive_spans);

  expressions::internal::check_heredoc_terminators(actx, source,
                                                   directives.heredoc_misses);

  LOG(Debug, "analyzing the ast, the posix sh shebang gate is %s",
      actx.is_posix_sh_shebang ? "armed" : "off");

  known_functions.for_each(
      [&actx](StringView name) { actx.functions.defined.add(name); });
  known_aliases.for_each(
      [&actx](StringView name) { actx.functions.aliases.add(name); });
  actx.current_source_effects = source_effects;
  actx.apply_scope_definitions(directives.scope_definitions);

  if (unit_stream != nullptr) {
    let sibling_carry = top_level_sibling_carry{};

    loop {
      let const *unit = unit_stream->next_unit();

      if (unit == nullptr) break;

      actx.stream_sibling_carry = &sibling_carry;
      unit->analyze(actx, true);
      actx.stream_sibling_carry = nullptr;

      actx.flush_warnings();
      unit_stream->release_unit();
    }
  } else {
    root->analyze(actx, true);
  }

  expressions::internal::check_command_name_assignments(actx);
  expressions::internal::check_unassigned_variable_reads(actx);
  expressions::internal::check_function_argument_dataflow(actx);

  for (let const &assignment : actx.function_global_assignments) {
    let const record = actx.variable_scopes.find(assignment.name.view());

    if (!record.has_value() ||
        !(*record)->first_other_scope_location.has_value())
    {
      continue;
    }

    let const &outside_location = (*record)->first_scope != assignment.scope
                                      ? (*record)->first_location
                                      : *(*record)->first_other_scope_location;

    if (!actx.report_diagnostic(diagnostic_id::function_global_assignment,
                                assignment.location, {assignment.name.view()},
                                outside_location))
    {
      continue;
    }

    ASSERT(assignment.scope != 0);

    let const &function = actx.functions.records[assignment.scope - 1];

    actx.reporter.set_last_trace(diagnostic_id::function_global_assignment,
                                 assignment.location, function.location,
                                 "'" + function.name + "' sets '" +
                                     assignment.name + "'");
  }

  if (symbol_records != nullptr)
    resolve_function_occurrence_states(*symbol_records);

  actx.flush_warnings();

  if (parent_analysis_context != nullptr) {
    parent_analysis_context->reporter.totals.warning_count +=
        actx.reporter.totals.warning_count;
    parent_analysis_context->reporter.totals.error_count +=
        actx.reporter.totals.error_count;
    ASSERT(source_effects != nullptr);
    source_effects->has_fatal = actx.reporter.has_fatal;
    apply_followed_source_effects(*parent_analysis_context, *source_effects,
                                  parent.should_merge_state,
                                  parent.should_merge_uncertainty);
  } else if (outputs.deferred_totals != nullptr) {
    outputs.deferred_totals->warning_count +=
        actx.reporter.totals.warning_count;
    outputs.deferred_totals->error_count += actx.reporter.totals.error_count;
  } else if (outputs.diagnostic_sink == nullptr &&
             (eval_context == nullptr ||
              !eval_context->execution_store().shell_is_interactive()))
  {
    print_analysis_diagnostic_summary(actx.reporter.totals);
  }

  actx.print_optimizer_summary();

  return !actx.reporter.has_fatal;
}

namespace expressions {

using namespace internal;

pure fn
internal::analysis_source_text(const AnalysisContext &actx,
                               const SourceLocation  &location) wontthrow
    -> StringView
{
  if (location.position > actx.source.length ||
      location.length > actx.source.length - location.position)
  {
    return {};
  }

  return actx.source.substring_of_length(location.position, location.length);
}

pure fn
classify_assignment_builtin(StringView name) wontthrow -> assignment_builtin
{
  static constexpr static_string_entry<assignment_builtin> ENTRIES[] = {
      {SSK("declare"),  assignment_builtin::Declare },
      {SSK("export"),   assignment_builtin::Export  },
      {SSK("local"),    assignment_builtin::Local   },
      {SSK("readonly"), assignment_builtin::Readonly},
      {SSK("typeset"),  assignment_builtin::Declare },
  };
  static constexpr StaticStringMap ASSIGNMENT_BUILTINS{ENTRIES};

  return ASSIGNMENT_BUILTINS.find(name).value_or(assignment_builtin::None);
}

pure fn
internal::expansion_location_with_sigil(const AnalysisContext &actx,
                                        SourceLocation         location) wontthrow
    -> SourceLocation
{
  if (location.length == 0) return location;
  if (location.position > actx.source.length ||
      location.length > actx.source.length - location.position)
  {
    return location;
  }

  /* e.g. source "echo ${x}", location {7, 1} for the x
       start 7 and length 1; source[6] is '{' and source[5] is '$', so
       start 5 and length 3; source[8] is '}', so length 4
       -> {5, 4}, the text "${x}" */
  usize start  = location.position;
  usize length = location.length;

  if (start >= 2 && actx.source[start - 1] == '{' &&
      actx.source[start - 2] == '$')
  {
    start -= 2;
    length += 2;

    if (start + length < actx.source.length &&
        actx.source[start + length] == '}')
    {
      length++;
    }
  } else if (start >= 1 && actx.source[start - 1] == '$') {
    start--;
    length++;
  } else {
    return location;
  }

  return SourceLocation{start, length, location.source_name_index};
}

fn
internal::note_variable_reference(
    AnalysisContext   &actx,
    const WordSegment &segment,
    SourceLocation     fallback_location) throws -> void
{
  let const segment_location =
      segment.get_source_location(fallback_location.source_name_index)
          .value_or(fallback_location);
  let const expansion_location =
      expansion_location_with_sigil(actx, segment_location);

  actx.note_variable_occurrence(segment.text.view(), expansion_location,
                                variable_occurrence_kind::Reference);
  actx.note_positional_reference(segment.text.view(), expansion_location);
}

internal::AnalysisScopeGuard::AnalysisScopeGuard(AnalysisContext    &actx,
                                                 analysis_scope_mode mode)
    : m_actx{actx}, m_mode{mode},
      m_occurrences{mode == analysis_scope_mode::Substitution
                        ? VariableOccurrencePair{}
                        : actx.occurrences.snapshot()},
      m_function_mark{actx.functions.get_mark()},
      m_scoped_name_mark{actx.get_scoped_name_mark()},
      m_source_effects{actx.current_source_effects}, m_effects{actx.effects},
      m_was_inside_subshell_analysis{actx.walk.is_inside_subshell_analysis}
{
  if (mode == analysis_scope_mode::Substitution) {
    m_constants                           = steal(actx.constant_variables);
    actx.constant_variables               = StringMap<String>{heap_allocator()};
    actx.walk.is_inside_subshell_analysis = true;

    return;
  }

  actx.current_source_effects = nullptr;

  switch (mode) {
  case analysis_scope_mode::Pipeline:
  case analysis_scope_mode::Substitution: break;

  case analysis_scope_mode::Subshell:
    m_constants                           = steal(actx.constant_variables);
    actx.walk.is_inside_subshell_analysis = true;
    break;

  case analysis_scope_mode::Function:
    m_constants                        = steal(actx.constant_variables);
    m_function_local_names             = steal(actx.function_local_names);
    actx.occurrences                   = VariableOccurrencePair{};
    m_loop_body_depth                  = actx.loop_body_depth;
    actx.loop_body_depth               = 0;
    m_conditional_branch_depth         = actx.conditional_branch_depth;
    actx.conditional_branch_depth      = 0;
    m_active_function_definition_index = actx.active_function_definition_index;
    actx.function_scope_depth++;
    break;
  }
}

internal::AnalysisScopeGuard::~AnalysisScopeGuard() { leave(); }

fn
internal::AnalysisScopeGuard::leave() throws -> void
{
  if (m_mode == analysis_scope_mode::Substitution) {
    m_actx.walk.is_inside_subshell_analysis = m_was_inside_subshell_analysis;
    m_actx.constant_variables               = steal(m_constants);

    return;
  }

  m_actx.current_source_effects = m_source_effects;
  m_actx.rollback_scoped_names(m_scoped_name_mark);
  m_actx.occurrences = steal(m_occurrences);
  m_actx.functions.rollback(m_function_mark);

  switch (m_mode) {
  case analysis_scope_mode::Pipeline:
  case analysis_scope_mode::Substitution: m_actx.effects = m_effects; break;

  case analysis_scope_mode::Subshell:
    m_actx.effects                          = m_effects;
    m_actx.walk.is_inside_subshell_analysis = m_was_inside_subshell_analysis;
    m_actx.constant_variables               = steal(m_constants);
    break;

  case analysis_scope_mode::Function:
    m_actx.function_scope_depth--;
    m_actx.active_function_definition_index =
        m_active_function_definition_index;
    m_actx.loop_body_depth          = m_loop_body_depth;
    m_actx.conditional_branch_depth = m_conditional_branch_depth;
    m_actx.function_local_names     = steal(m_function_local_names);
    m_actx.constant_variables       = steal(m_constants);
    break;
  }
}

static fn
body_is_bare_file_read(const Expression *ast) wontthrow -> bool
{
  let const *list = ast->as_compound_list();
  let const *command =
      list != nullptr ? list->single_unconditional_command() : nullptr;
  let const *simple =
      command != nullptr ? command->as_simple_command() : nullptr;

  if (simple == nullptr || !simple->args().is_empty() ||
      !simple->local_vars().is_empty() || simple->redirections().count() != 1)
  {
    return false;
  }

  return simple->redirections()[0].kind == Redirection::Kind::ReadInput;
}

static fn
is_plain_substitution_word(const Token *token) throws -> bool
{
  if (token == nullptr || token->kind() != Token::Kind::Word) {
    return false;
  }

  let const &word = static_cast<const tokens::WordToken *>(token)->word();

  for (let const &segment : word.segments) {
    switch (segment.kind) {
    case WordSegment::Kind::LiteralText:
    case WordSegment::Kind::UnquotedText:
    case WordSegment::Kind::DoubleQuotedText:
    case WordSegment::Kind::CommandSubstitution: break;

    case WordSegment::Kind::VariableReference:
      if (!lexer::word_is_variable_name(segment.text.view())) return false;
      break;

    default: return false;
    }
  }

  return true;
}

static fn
is_trivial_substitution_body(const AnalysisContext &actx,
                             const Expression      *ast) throws -> bool
{
  let const *list = ast->as_compound_list();
  let const *command =
      list != nullptr ? list->single_unconditional_command() : nullptr;
  let const *simple =
      command != nullptr ? command->as_simple_command() : nullptr;

  if (simple == nullptr || !simple->local_vars().is_empty()) {
    return false;
  }

  let const &args = simple->args();

  if (args.is_empty()) return false;

  let const name = static_command_name(args[0]);

  if (!name.has_value()) return false;

  if (actx.functions.defined.contains(*name) ||
      actx.functions.aliases.contains(*name))
  {
    return false;
  }

  /* at this point: args is non-empty, name is the command word of args[0],
     and name is neither a defined function nor an alias. */
  let const info = get_analysis_command_info(*name);

  switch (info.id) {
  case command_name_id::Cd:
  case command_name_id::Unset:
  case command_name_id::Eval:
  case command_name_id::Dot:
  case command_name_id::Source:
  case command_name_id::Alias:
  case command_name_id::Command:
  case command_name_id::Builtin: return false;

  default: break;
  }

  constexpr u32 STATE_GROUPS =
      COMMAND_GROUP_RUNTIME_DEFINER | COMMAND_GROUP_ASSIGNMENT_BUILTIN |
      COMMAND_GROUP_DECLARATION_BUILTIN | COMMAND_GROUP_VARIABLE_TARGET;

  if (info.is_in_group(STATE_GROUPS)) return false;

  if (search_builtin(*name).has_value()) {
    let const is_neutral = info.is_in_group(COMMAND_GROUP_ENVIRONMENT_NEUTRAL);

    if (!is_neutral && info.id != command_name_id::Printf) {
      return false;
    }
  } else if (args.count() == 1) {
    return false;
  }

  for (usize index = 0; index < args.count(); index++) {
    if (!is_plain_substitution_word(args[index])) return false;

    if (info.id == command_name_id::Printf && index > 0) {
      let const operand = static_command_name(args[index]);

      if (!operand.has_value() || operand->starts_with("-v")) {
        return false;
      }
    }
  }

  for (let const &redirection : simple->redirections()) {
    if (redirection.fd_allocation_name_token != nullptr ||
        redirection.kind == Redirection::Kind::Heredoc ||
        redirection.kind == Redirection::Kind::HereString ||
        (redirection.target != nullptr &&
         !is_plain_substitution_word(redirection.target)))
    {
      return false;
    }
  }

  return true;
}

/* memory: the nested parse allocates in substitution_arena, and the defer
           releases that space on return.
   time:   one lex and parse of the body, then one analysis walk of its tree.
           recursion depth is bounded by MAX_SUBSTITUTION_NESTING_DEPTH. */
static fn
analyze_substitution_body(AnalysisContext                  &actx,
                          const lexer::nested_substitution &body,
                          const SourceLocation             &location,
                          bool is_unconditional) throws -> void
{
  if (!body.is_exact ||
      actx.substitution_analysis_depth >= lexer::MAX_SUBSTITUTION_NESTING_DEPTH)
  {
    return;
  }

  let      &arena      = actx.substitution_arena;
  let const arena_mark = arena.mark();

  defer { arena.release(arena_mark); };

  actx.substitution_analysis_depth++;
  defer { actx.substitution_analysis_depth--; };

  let const mood         = actx.eval_context != nullptr
                               ? actx.eval_context->runtime_state().get_mood()
                               : mimic_mood::Default;
  let       nested_lexer = Lexer{
      actx.source.substring_of_length(0, body.body_position + body.body_length),
      arena, source_name_at(location.source_name_index), mood};

  nested_lexer.set_start_position(body.body_position);
  nested_lexer.set_evaluation_fact_mode(evaluation_fact_mode::Disabled);

  let        nested_parser = Parser{steal(nested_lexer)};
  let        parse_errors  = ArrayList<String>{heap_allocator()};
  let const *ast = nested_parser.construct_ast(parse_errors, nullptr, nullptr);

  if (!parse_errors.is_empty()) return;

  /* at this point: parse_errors is empty, ast is owned by substitution_arena
     until the defer releases it, and the walk flags set below are restored
     before return. */
  let const was_direct_pipeline_stage  = actx.walk.is_direct_pipeline_stage;
  let const was_analyzing_condition    = actx.walk.is_analyzing_condition;
  let const was_bare_read_substitution = actx.walk.is_bare_read_substitution;
  let const was_inside_substitution_subshell =
      actx.walk.is_inside_substitution_subshell;
  let const                      saved_getopts = actx.active_getopts;
  top_level_sibling_carry *const saved_carry   = actx.stream_sibling_carry;

  actx.walk.is_direct_pipeline_stage  = false;
  actx.walk.is_analyzing_condition    = false;
  actx.stream_sibling_carry           = nullptr;
  actx.walk.is_bare_read_substitution = body_is_bare_file_read(ast);
  actx.walk.is_inside_substitution_subshell =
      body.is_subshell || was_inside_substitution_subshell;

  if (body.is_subshell) {
    let const mode  = is_trivial_substitution_body(actx, ast)
                          ? analysis_scope_mode::Substitution
                          : analysis_scope_mode::Subshell;
    let       scope = AnalysisScopeGuard{actx, mode};

    ast->analyze(actx, is_unconditional);
  } else {
    ast->analyze(actx, is_unconditional);
  }

  actx.walk.is_inside_substitution_subshell = was_inside_substitution_subshell;
  actx.walk.is_bare_read_substitution       = was_bare_read_substitution;
  actx.stream_sibling_carry                 = saved_carry;
  actx.active_getopts                       = saved_getopts;
  actx.walk.is_analyzing_condition          = was_analyzing_condition;
  actx.walk.is_direct_pipeline_stage        = was_direct_pipeline_stage;
}

fn
internal::analyze_region_substitutions(AnalysisContext      &actx,
                                       const SourceLocation &location,
                                       usize                 region_position,
                                       usize                 region_length,
                                       bool                  is_heredoc,
                                       bool                  is_unconditional,
                                       bool is_region_in_double_quotes) throws
    -> void
{
  if (region_position > actx.source.length ||
      region_length > actx.source.length - region_position)
  {
    return;
  }

  let rules = lexer::shell_quoting_rules{};
  if (actx.eval_context != nullptr) {
    let const &state = actx.eval_context->runtime_state();
    rules = {state.is_posix_option_on(), state.bash_additions_enabled()};
  }
  let const found = lexer::find_nested_substitutions(
      actx.source, region_position, region_length, is_heredoc,
      is_region_in_double_quotes, rules);

  for (let const &body : found) {
    analyze_substitution_body(actx, body, location, is_unconditional);
  }
}

fn
internal::note_subscript_arithmetic(
    AnalysisContext      &actx,
    StringView            text,
    const SourceLocation &location) throws -> void
{
  let const bracket = text.find_character('[');

  if (!bracket.has_value() || text[text.length - 1] != ']') {
    return;
  }

  let const subscript_start = *bracket + 1;
  let const subscript =
      text.substring_of_length(subscript_start, text.length - *bracket - 2);
  let const position = location.position + subscript_start;

  if (analysis_source_text(actx, {position, subscript.length}) != subscript) {
    return;
  }

  actx.note_arithmetic_span(position, subscript.length);
}

fn
internal::analyze_word_substitutions(AnalysisContext      &actx,
                                     const Word           &word,
                                     const SourceLocation &location,
                                     bool                  is_unconditional) throws
    -> void
{
  for (let const &segment : word.segments) {
    if (segment.kind == WordSegment::Kind::ArithmeticExpansion) {
      actx.note_arithmetic_span(segment.source_position, segment.text.length());
    }

    switch (segment.kind) {
    case WordSegment::Kind::CommandSubstitution:
    case WordSegment::Kind::ProcessSubstitution:
    case WordSegment::Kind::FunctionSubstitution: {
      let const body = lexer::find_segment_substitution(actx.source, segment);

      if (!body.has_value()) break;

      analyze_substitution_body(actx, *body, location, is_unconditional);
      break;
    }

    case WordSegment::Kind::VariableReference:
    case WordSegment::Kind::ArithmeticExpansion: {
      let const text = segment.text.view();

      if (!text.find_character('$').has_value() &&
          !text.find_character('`').has_value())
      {
        break;
      }

      let const position = static_cast<usize>(segment.source_position);

      if (analysis_source_text(actx, {position, text.length}) != text) {
        break;
      }

      analyze_region_substitutions(actx, location, position, text.length, false,
                                   is_unconditional,
                                   segment.is_in_double_quotes != 0);
      break;
    }

    default: break;
    }
  }
}

fn
internal::analyze_token_substitutions(AnalysisContext &actx,
                                      const Token     *token,
                                      bool             is_unconditional) throws
    -> void
{
  if (token == nullptr) return;

  if (token->kind() == Token::Kind::Assignment) {
    analyze_word_substitutions(
        actx, static_cast<const tokens::Assignment *>(token)->value_word(),
        token->source_location(), is_unconditional);

    return;
  }

  if (token->kind() != Token::Kind::Word) return;

  analyze_word_substitutions(
      actx, static_cast<const tokens::WordToken *>(token)->word(),
      token->source_location(), is_unconditional);
}

fn
internal::analyze_token_list_substitutions(
    AnalysisContext                &actx,
    const ArrayList<const Token *> &tokens,
    bool                            is_unconditional) throws -> void
{
  for (let const *token : tokens)
    analyze_token_substitutions(actx, token, is_unconditional);
}

fn
internal::analyze_redirection_substitutions(
    AnalysisContext      &actx,
    const Redirection    &redirection,
    const SourceLocation &node_location,
    bool                  is_unconditional) throws -> void
{
  analyze_token_substitutions(actx, redirection.target, is_unconditional);
  if (redirection.fd_allocation_name_token != nullptr) {
    let const allocation_target = static_cast<const tokens::WordToken *>(
                                      redirection.fd_allocation_name_token)
                                      ->word()
                                      .get_fd_allocation_target();

    if (allocation_target.has_value()) {
      let const allocation_location =
          redirection.fd_allocation_name_token->source_location();
      let const name_location =
          allocation_location.length > allocation_target->name.length
              ? allocation_location.subspan(1, allocation_target->name.length)
              : allocation_location;
      let const is_definite =
          is_unconditional && !actx.effects.has_seen_runtime_definer;

      actx.note_variable_occurrence(allocation_target->name, name_location,
                                    variable_occurrence_kind::Assignment,
                                    !is_definite);
      actx.note_variable_assignment(allocation_target->name, name_location,
                                    is_definite);
    }
  }

  if (redirection.heredoc == nullptr || !redirection.should_expand_heredoc ||
      redirection.heredoc->source_end_position <=
          redirection.heredoc->source_position)
  {
    return;
  }

  analyze_region_substitutions(actx, node_location,
                               redirection.heredoc->source_position,
                               redirection.heredoc->source_end_position -
                                   redirection.heredoc->source_position,
                               true, is_unconditional);
}

pure fn
internal::location_spanning(SourceLocation first, SourceLocation last) wontthrow
    -> SourceLocation
{
  if (first.length == 0) return last;
  if (last.length == 0) return first;
  if (last.position < first.position) return first;
  /* at this point: first and last both have a non-zero length, and last
     does not start before first. */

  return SourceLocation{first.position,
                        last.position + last.length - first.position,
                        first.source_name_index};
}

pure fn
internal::arithmetic_reads_external_input(const AnalysisContext &actx,
                                          StringView expression)
    wontthrow -> bool
{
  for (usize position = 0; position < expression.length;) {
    if (lexer::is_number(expression[position])) {
      while (position < expression.length &&
             (lexer::is_variable_name(expression[position]) ||
              expression[position] == '#'))
      {
        position++;
      }

      continue;
    }

    if (!lexer::is_variable_name_start(expression[position])) {
      position++;
      continue;
    }

    let const start = position++;

    while (position < expression.length &&
           lexer::is_variable_name(expression[position]))
    {
      position++;
    }

    let const name = expression.substring_of_length(start, position - start);

    if (actx.external_input_names.contains(name)) return true;
  }

  return false;
}

Command::Command(SourceLocation location) : Expression(steal(location)) {}

fn
Command::make_async() wontthrow -> void
{
  set_execution_flag(ExecutionFlag::Async);
}

pure fn
Command::is_async() const wontthrow -> bool
{
  return has_execution_flag(ExecutionFlag::Async);
}

cold fn
Command::write_ast_command_fields(AstWriter &out) const throws -> void
{
  out.span("at", source_location().position, source_end_position());
  if (is_async()) out.flag("async");
  if (is_negated()) out.flag("negated");

  if (is_timed()) {
    out.position("time-at", m_time_position);
    if (get_time_format_mode() == time_format_mode::Posix)
      out.flag("time-posix");
    if (get_time_rss_mode() == time_rss_mode::Include) out.flag("time-rss");
  }

  if (has_execution_flag(ExecutionFlag::FullyEliminated))
    out.flag("eliminated");
  if (has_execution_flag(ExecutionFlag::FoldedLoopToSkip))
    out.flag("folded-to-skip");
}

static pure fn
ast_redirection_kind_symbol(Redirection::Kind kind) wontthrow -> StringView
{
  switch (kind) {
  case Redirection::Kind::TruncateOutput: return "truncate-output";
  case Redirection::Kind::TruncateOutputOverride:
    return "truncate-output-override";
  case Redirection::Kind::AppendOutput:    return "append-output";
  case Redirection::Kind::ReadInput:       return "read-input";
  case Redirection::Kind::ReadWrite:       return "read-write";
  case Redirection::Kind::DuplicateOutput: return "duplicate-output";
  case Redirection::Kind::DuplicateInput:  return "duplicate-input";
  case Redirection::Kind::Heredoc:         return "heredoc";
  case Redirection::Kind::HereString:      return "here-string";
  }

  return "unknown";
}

cold fn
internal::write_ast_redirection(AstWriter         &out,
                                const Redirection &redirection) throws
    -> void
{
  out.open("redirection");
  out.quoted("op", redirection.get_operator_spelling());
  out.symbol("kind", ast_redirection_kind_symbol(redirection.kind));
  out.position("at", redirection.operator_position);

  switch (redirection.origin) {
  case Redirection::Origin::Written: break;
  case Redirection::Origin::BothStreams:
    out.symbol("origin", "both-streams");
    break;
  case Redirection::Origin::PipeBoth: out.symbol("origin", "pipe-both"); break;
  case Redirection::Origin::MoveClose:
    out.symbol("origin", "move-close");
    break;
  }

  if (redirection.writes_file()) out.flag("writes-file");
  if (redirection.can_change_state()) out.flag("changes-state");

  if (redirection.fd_allocation_name_token != nullptr) {
    out.quoted("fd-variable",
               redirection.fd_allocation_name_token->raw_string().view());
  } else {
    out.number("fd", redirection.fd);
  }

  let const is_duplication =
      redirection.kind == Redirection::Kind::DuplicateOutput ||
      redirection.kind == Redirection::Kind::DuplicateInput;

  if (is_duplication && redirection.target == nullptr) {
    if (redirection.dup_fd == Redirection::DUP_FD_CLOSE)
      out.symbol("dup", "close");
    else
      out.number("dup", redirection.dup_fd);
  }

  if (redirection.is_both_streams_spelling) out.flag("both-streams");
  if (redirection.is_dup_filename_allowed) out.flag("dup-filename-allowed");
  if (redirection.claims_descriptor()) out.flag("claims-descriptor");

  if (redirection.kind == Redirection::Kind::Heredoc) {
    if (redirection.heredoc_delimiter != nullptr) {
      let const raw_delimiter = redirection.heredoc_delimiter->raw_string();
      let       delimiter     = raw_delimiter.view();

      /* <<-EOF lexes the strip dash into the delimiter word. */
      if (redirection.should_strip_heredoc_tabs &&
          !redirection.has_separated_strip_operator && !delimiter.is_empty())
      {
        delimiter = delimiter.substring(1);
      }

      out.quoted("delimiter", delimiter);
    }

    if (redirection.should_expand_heredoc) out.flag("expand");
    if (redirection.should_strip_heredoc_tabs) out.flag("strip-tabs");
    if (redirection.has_separated_strip_operator) out.flag("separated-strip");
    if (redirection.heredoc != nullptr)
      out.quoted("body", redirection.heredoc->text.view());
  }

  if (redirection.target != nullptr) out.token(redirection.target);
  out.close();
}

static fn
descriptor_description(i32 fd) throws -> String
{
  switch (fd) {
  case 0:  return String{heap_allocator(), "standard input"};
  case 1:  return String{heap_allocator(), "standard output"};
  case 2:  return String{heap_allocator(), "standard error"};
  default: return "descriptor " + String::from(fd, heap_allocator());
  }
}

fn
internal::duplication_error(const Redirection &redirection,
                            i32                from_fd,
                            i32                target_fd,
                            SourceLocation     command_location) throws
    -> ErrorWithLocation
{
  let const reason   = os::last_system_error_message();
  let       location = command_location;

  if (redirection.span_length != 0) {
    location =
        SourceLocation{redirection.span_position, redirection.span_length,
                       command_location.source_name_index};
  }

  return ErrorWithLocation{
      location, "Unable to duplicate descriptor " +
                    String::from(from_fd, heap_allocator()) + " onto " +
                    descriptor_description(target_fd) + ": " + reason};
}

cold fn
Command::write_ast_prefix_assignments(AstWriter &out) const throws
    -> void
{
  for (let const &variable : m_local_vars) {
    out.open("prefix");
    out.token(variable.token);
    out.close();
  }
}

fn
Command::set_negated() wontthrow -> void
{
  set_execution_flag(ExecutionFlag::Negated);
}

pure fn
Command::is_negated() const wontthrow -> bool
{
  return has_execution_flag(ExecutionFlag::Negated);
}

fn
Command::set_timed(SourceLocation   location,
                   time_format_mode format,
                   time_rss_mode    rss) wontthrow -> void
{
  set_execution_flag(ExecutionFlag::Timed);
  set_execution_flag(ExecutionFlag::TimePosixFormat,
                     format == time_format_mode::Posix);
  set_execution_flag(ExecutionFlag::TimeReportRss,
                     rss == time_rss_mode::Include);
  m_time_position = location.position;
}

pure fn
Command::is_timed() const wontthrow -> bool
{
  return has_execution_flag(ExecutionFlag::Timed);
}

pure fn
Command::time_location() const wontthrow -> SourceLocation
{
  constexpr usize TIME_KEYWORD_LENGTH = 4;

  return SourceLocation{m_time_position, TIME_KEYWORD_LENGTH,
                        source_location().source_name_index};
}

pure fn
Command::get_time_format_mode() const wontthrow -> time_format_mode
{
  return has_execution_flag(ExecutionFlag::TimePosixFormat)
             ? time_format_mode::Posix
             : time_format_mode::Default;
}

pure fn
Command::get_time_rss_mode() const wontthrow -> time_rss_mode
{
  return has_execution_flag(ExecutionFlag::TimeReportRss)
             ? time_rss_mode::Include
             : time_rss_mode::Omit;
}

fn
Command::set_local_vars(ArrayList<PrefixAssignment> &&vars) throws
    -> void
{
  m_local_vars.fill(steal(vars));
}

pure fn
Command::local_vars() const wontthrow -> const SparseList<PrefixAssignment> &
{
  return m_local_vars;
}

fn
Command::is_assignment() const wontthrow -> bool
{
  return false;
}

DummyExpression::DummyExpression(SourceLocation location)
    : Expression(steal(location))
{}

fn
DummyExpression::is_dummy() const wontthrow -> bool
{
  return true;
}

fn
DummyExpression::evaluate_impl(EvalContext &cxt, root_evaluation_mode) const throws -> StatusResult
{
  SET_AND_RETURN_EXIT_STATUS(cxt, 0);
}

cold fn
DummyExpression::write_ast(AstWriter &out) const throws -> void
{
  out.open("dummy");
  out.position("at", source_location().position);
  out.close();
}

} /* namespace expressions */

} /* namespace koshka */
