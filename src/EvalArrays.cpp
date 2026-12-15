/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements indexed, sparse, and associative shell arrays, including
 * assignment, lookup, removal, subscripting, key collection, local bindings,
 * and scalar or array expansion through the common variable interface. It
 * projects call stack variables, flattened Bash call arguments, and DIRSTACK
 * through the same array paths. EvalContext retains the frame and directory
 * storage, and aggregate subscripting and list expansion are shared even when
 * an array has no ordinary indexed allocation.
 */

#include "Builtin.hpp"
#include "Errors.hpp"
#include "Eval.hpp"
#include "base/Arena.hpp"
#include "base/Common.hpp"
#include "base/Debug.hpp"
#include "base/StaticStringMap.hpp"
#include "base/Trace.hpp"
#include "platform/Platform.hpp"
#include "util/Utils.hpp"

namespace koshka {

static constexpr static_string_entry<EvalContext::DynamicArray>
    DYNAMIC_ARRAY_ENTRIES[] = {
        {SSK("BASH_ARGC"),   EvalContext::DynamicArray::ArgumentCount},
        {SSK("BASH_ARGV"),   EvalContext::DynamicArray::ArgumentValue},
        {SSK("BASH_LINENO"), EvalContext::DynamicArray::LineNumber   },
        {SSK("BASH_SOURCE"), EvalContext::DynamicArray::SourcePath   },
        {SSK("FUNCNAME"),    EvalContext::DynamicArray::FunctionName },
};
static constexpr StaticStringMap DYNAMIC_ARRAYS{DYNAMIC_ARRAY_ENTRIES};

static fn
evaluate_array_index(
    EvalContext          &context,
    StringView            subscript,
    const SourceLocation *source_location = nullptr) throws -> i64
{
  static constexpr usize MAX_SUBSCRIPT_DEPTH = 512;

  let &depth = context.expansion_store().array_subscript_depth();

  depth++;
  defer { depth--; };

  if (depth > MAX_SUBSCRIPT_DEPTH || os::is_stack_nearly_exhausted()) {
    throw ErrorWithDetails{"Array subscripts are nested too deeply",
                           "Assign the inner subscript to a variable"};
  }

  return context.evaluate_arithmetic(subscript, source_location, true);
}

static fn
sparse_array_key(StringView name,
                 usize      index,
                 Allocator  allocator) throws -> String
{
  let key = String{allocator, name};

  key.push('\x01');

  char index_text[24];

  key.append(utils::int_to_text_into(static_cast<i64>(index), index_text,
                                     sizeof(index_text)));

  return key;
}

/* memory: one prefix key in allocator, which the caller's allocator reclaims.
   time:   O(S) over every entry of sparse, S counting the entries of all
           arrays, plus one integer parse for each entry that matches the
           prefix. */
template <class Visit>
static fn
for_each_sparse_index(const StringMap<String> &sparse,
                      StringView               name,
                      Allocator                allocator,
                      Visit                    do_visit) throws -> void
{
  let const prefix      = sparse_array_key(name, 0, allocator);
  let const name_prefix = prefix.view().substring_of_length(0, name.length + 1);

  sparse.for_each([&](StringView key, const String &value) throws {
    if (key.length <= name_prefix.length ||
        key.substring_of_length(0, name_prefix.length) != name_prefix)
    {
      return;
    }

    if (let const parsed = key.substring(name_prefix.length).to<i64>();
        !parsed.is_error() && parsed.value() >= 0)
    {
      do_visit(static_cast<usize>(parsed.value()), value);
    }
  });
}

struct sparse_array_entry
{
  usize  index;
  String value;
};

struct SparseArrayEntryComparator
{
  pure fn
  operator()(const sparse_array_entry &left,
             const sparse_array_entry &right) const wontthrow -> bool
  {
    return left.index < right.index;
  }
};

static fn
collect_sparse_array_entries(const StringMap<String> &sparse,
                             StringView               name,
                             Allocator                allocator) throws
    -> SortedArrayList<sparse_array_entry, SparseArrayEntryComparator>
{
  let out = ArrayList<sparse_array_entry>{allocator};

  for_each_sparse_index(
      sparse, name, allocator,
      [&](usize index, const String &value) throws {
        out.push(sparse_array_entry{index, value.clone_to(allocator)});
      });

  return steal(out).make_sorted(SparseArrayEntryComparator{});
}

fn
EvalContext::clear_sparse_array(StringView name) throws -> void
{
  if (!variable_store().sparse_arrays().has(name)) return;

  let indices = ArrayList<usize>{scratch_allocator()};

  for_each_sparse_index(variable_store().sparse_arrays().values(), name,
                        scratch_allocator(),
                        [&](usize index, const String &value) throws {
                          unused(value);
                          indices.push(index);
                        });

  for (let const index : indices)
    variable_store().sparse_arrays().erase_counted(
        name, sparse_array_key(name, index, scratch_allocator()).view());

  variable_store().sparse_arrays().forget(name);
}

/* subscript_end is the offset of the ']' that closes the subscript. */
static fn
split_subscripted_element(StringView  element,
                          usize       subscript_end,
                          StringView &subscript_out,
                          StringView &value_out) wontthrow -> bool
{
  let const is_append = element[subscript_end + 1] == '+';

  subscript_out = element.substring_of_length(1, subscript_end - 1);
  value_out     = element.substring(subscript_end + (is_append ? 3 : 2));

  return is_append;
}

fn
EvalContext::assign_associative_elements(
    StringView               name,
    const ArrayList<String> &elements,
    const ArrayList<usize>  &subscript_ends) throws -> void
{
  if (elements.is_empty()) return;

  let const is_integer   = is_integer_variable(name);
  let       integer_text = String{scratch_allocator()};

  let const do_set = [&](StringView key,
                         StringView element_value) throws {
    if (is_integer) {
      integer_text  = evaluate_arithmetic_text(element_value);
      element_value = integer_text.view();
    }

    set_associative_element(name, key, element_value);
  };

  StringView subscript;
  StringView value;

  if (subscript_ends[0] != 0) {
    for (usize i = 0; i < elements.count(); i++) {
      let const &element = elements[i];

      if (subscript_ends[i] == 0) {
        let error = ErrorWithDetails{
            "Unable to assign '" + element + "' to the associative array '" +
                name + "' because it has no [key]= subscript",
            "Write every element as [key]=value, or write none that way to "
            "alternate keys and values."};

        mark_expansion_error(error, expansion_error_reach::LineOrPosixScript);
        throw steal(error);
      }

      if (!split_subscripted_element(element.view(), subscript_ends[i],
                                     subscript, value))
      {
        do_set(subscript, value);
        continue;
      }

      let combined = String{scratch_allocator()};

      if (let const existing = lookup_associative_element(name, subscript))
        combined.append(existing->view());
      if (is_integer)
        append_integer_expression(combined, value);
      else
        combined.append(value);
      do_set(subscript, combined.view());
    }

    return;
  }

  /* at this point: elements is not empty, and elements[0] has no [key]=
     subscript, so elements holds alternating keys and values. */
  for (usize i = 0; i < elements.count(); i += 2) {
    let const key = elements[i].view();

    if (key.is_empty()) {
      show_runtime_error_at(source_store().current_location(),
                            "Unable to assign to the associative array '" +
                                name + "' because a key is empty");
      continue;
    }

    do_set(key, i + 1 < elements.count() ? elements[i + 1].view() : "");
  }
}

fn
EvalContext::assign_indexed_array_elements(
    StringView               name,
    const ArrayList<String> &elements,
    assignment_update_mode   update_mode,
    const ArrayList<usize>  &subscript_ends) throws -> void
{
  let resolved_name = Maybe<String>{};

  if (variable_store().attributes().is_nameref(name)) rarely {
    if (unbind_circular_nameref(name)) {
      warn_circular_nameref(name);
    } else {
      resolved_name = resolve_nameref_whole_variable_for_write(name, true);
      name          = resolved_name->view();
    }
  }

  if (is_readonly(name))
    throw Error{"Unable to assign '" + name + "' because it is read only"};
  if (is_write_discarded_dynamic_variable(name)) return;
  variable_store().attributes().unmark_declared(name);

  if (runtime_state().is_posix_mode()) rarely {
    LOG(Debug,
        "posix mode stores the array literal for '%.*s' as an empty scalar",
        static_cast<int>(name.length), name.data);
    set_shell_variable(name, "");

    return;
  }

  let const is_integer   = is_integer_variable(name);
  let       integer_text = String{scratch_allocator()};

  let const do_element_value =
      [&](StringView value) throws -> StringView {
    if (!is_integer) return value;

    integer_text = evaluate_arithmetic_text(value);

    return integer_text.view();
  };

  if (is_associative_array(name)) {
    if (update_mode != assignment_update_mode::Append) {
      clear_associative_array(name);
      declare_associative_array(name);
    }

    assign_associative_elements(name, elements, subscript_ends);

    return;
  }

  /* at this point: name is not readonly, is not a write-discarded dynamic
     variable, is not associative, and the shell is not in posix mode. */
  usize running_index = 0;

  if (is_bash_directory_stack_special(name)) {
    if (update_mode == assignment_update_mode::Append)
      running_index = variable_store().directory_stack().count() + 1;
  } else if (update_mode == assignment_update_mode::Append) {
    if (let const array = variable_store().indexed_arrays().find(name);
        array.has_value())
      running_index = array->count();
    else if (variable_store().shell_variables().find(name).has_value())
      running_index = 1;
    if (variable_store().sparse_arrays().has(name)) {
      let &sparse = variable_store().sparse_arrays();
      let  limit  = sparse.find_index_limit(name);

      if (!limit.has_value()) {
        usize scanned_limit = 0;

        for_each_sparse_index(
            sparse.values(), name, scratch_allocator(),
            [&](usize index, const String &value) throws {
              unused(value);
              if (index >= scanned_limit) scanned_limit = index + 1;
            });
        sparse.set_index_limit(name, scanned_limit);
        limit = scanned_limit;
      }

      if (*limit > running_index) running_index = *limit;
    }
  } else {
    set_indexed_array(name, ArrayList<String>{heap_allocator()});
  }

  for (usize element_position = 0; element_position < elements.count();
       element_position++)
  {
    let const &element       = elements[element_position];
    let const  subscript_end = subscript_ends[element_position];
    let        index         = running_index;

    if (subscript_end != 0) {
      StringView subscript;
      StringView value;
      let const  is_append = split_subscripted_element(
          element.view(), subscript_end, subscript, value);
      i64 raw_index = evaluate_array_index(*this, subscript);

      if (raw_index < 0)
        raw_index = resolve_negative_array_index(name, raw_index);
      if (raw_index < 0)
        throw Error{"Unable to index '" + name +
                    "' because the array subscript is invalid"};
      index = static_cast<usize>(raw_index);
      if (is_append) {
        char index_text[24];

        assign_array_element(
            name,
            utils::int_to_text_into(raw_index, index_text, sizeof(index_text)),
            value, assignment_update_mode::Append);
      } else {
        set_array_element(name, index, do_element_value(value));
      }
    } else {
      if (index > static_cast<usize>(INT64_MAX))
        throw Error{"Unable to append to '" + name +
                    "' because its index is too large"};
      set_array_element(name, index, do_element_value(element.view()));
    }

    running_index = index + 1;
  }
}

fn
EvalContext::set_array_element(StringView name,
                               usize      index,
                               StringView value) throws -> void
{
  if (is_readonly(name))
    throw Error{"Unable to assign '" + name + "' because it is read only"};

  if (is_write_discarded_dynamic_variable(name)) return;

  if (is_bash_directory_stack_special(name)) {
    set_bash_directory_stack_element(index, value);

    return;
  }

  if (environment_store().confined_write_depth() > 0) rarely
    record_confined_write(name, true);

  variable_store().attributes().unmark_declared(name);

  let adjusted = String{scratch_allocator()};

  if (variable_store().attributes().has_case(name)) rarely {
    adjusted.append(value);
    variable_store().attributes().apply_case(name, adjusted);
    value = adjusted.view();
  }

  let dense = variable_store().indexed_arrays().find_for_write(name);

  if (!dense.has_value()) {
    let elements = ArrayList<String>{heap_allocator()};

    if (let scalar = get_variable_value(name); scalar.has_value())
      elements.push(scalar.take());
    set_indexed_array(name, steal(elements));
    dense = variable_store().indexed_arrays().find_for_write(name);
  }

  ASSERT(dense.has_value());

  /* at this point: name is not readonly, is not a write-discarded dynamic
     variable, and dense is the indexed array of name in the variable store. */
  let const dense_count = dense->count();

  if (index < dense_count) {
    (*dense.value())[index] = String{heap_allocator(), value};

    return;
  }

  /* e.g. a=([2]=two [0]=zero [1]=one) first holds index 2 sparsely.
     writing index 0 gives dense ["zero"] and leaves index 2 sparse.
     writing index 1 gives ["zero", "one"], then migrates index 2 to
     give ["zero", "one", "two"]. no sparse entries remain, and the
     sparse-array record is forgotten. */
  if (index == dense_count) {
    dense->push_managed(value);

    if (!variable_store().sparse_arrays().has(name)) return;

    loop {
      let const key =
          sparse_array_key(name, dense->count(), scratch_allocator());
      let const migrated =
          variable_store().sparse_arrays().values().find(key.view());

      if (!migrated.has_value()) break;
      dense->push_managed(migrated->view());
      variable_store().sparse_arrays().erase_counted(name, key.view());
    }

    if (variable_store().sparse_arrays().get_entry_count(name) == 0)
      variable_store().sparse_arrays().forget(name);

    return;
  }

  LOG(All, "holding element %zu of '%.*s' sparsely past the dense run of %zu",
      index, static_cast<int>(name.length), name.data, dense_count);

  let      &sparse      = variable_store().sparse_arrays();
  let const known_limit = sparse.get_entry_count(name) == 0
                              ? Maybe<usize>{usize{0}}
                              : sparse.find_index_limit(name);

  sparse.declare(name);
  sparse.put_counted(
      name, sparse_array_key(name, index, scratch_allocator()).view(), value);
  if (known_limit.has_value() && index != SIZE_MAX)
    sparse.set_index_limit(name,
                           *known_limit > index ? *known_limit : index + 1);
}

fn
EvalContext::get_bash_directory_stack_element(usize index,
                                              Allocator allocator) const throws -> Maybe<String>
{
  if (index >= variable_store().directory_stack().count() + 1) return None;
  if (index == 0) {
    let const current = logical_working_directory(*this);

    return current.text().clone_to(allocator);
  }

  let const &stack = variable_store().directory_stack();

  return String{allocator, stack[stack.count() - index].view()};
}

fn
EvalContext::set_bash_directory_stack_element(usize      index,
                                              StringView value) throws
    -> void
{
  if (index == 0 || index >= variable_store().directory_stack().count() + 1) {
    return;
  }

  let &stack = variable_store().directory_stack();

  stack[stack.count() - index] = String{heap_allocator(), value};
}

static fn
associative_composite_key(StringView name,
                          StringView key,
                          Allocator  allocator) throws -> String
{
  let composite = String{allocator, name};

  composite.push('\x01');
  composite.append(key);

  return composite;
}

struct associative_entry
{
  u64        sequence;
  StringView key;
  StringView value;
};

/* memory: one entry per matching key in allocator. the key and value fields
           are views into arrays and stay valid while arrays is unchanged.
   time:   O(C) scan over every composite key of arrays, C being the keys of
           all associative arrays, then a sort of the k matching entries by
           sequence. */
static fn
collect_associative_entries(const CompositeKeyArrays &arrays,
                            StringView                prefix,
                            Allocator                 allocator) throws
    -> ArrayList<associative_entry>
{
  let entries = ArrayList<associative_entry>{allocator};

  arrays.values().for_each([&](StringView composite, const String &value) {
    if (!composite.starts_with(prefix)) return;

    entries.push(associative_entry{arrays.sequence_of(composite),
                                   composite.substring(prefix.length),
                                   value.view()});
  });

  entries.sort(
      [](const associative_entry &left, const associative_entry &right) {
        return left.sequence < right.sequence;
      });

  return entries;
}

fn
EvalContext::assign_array_element(
    StringView             name,
    StringView             subscript,
    StringView             value,
    assignment_update_mode update_mode) throws -> void
{
  LOG(All, "assigning the array element '%.*s[%.*s]'",
      static_cast<int>(name.length), name.data,
      static_cast<int>(subscript.length), subscript.data);

  let resolved_name = Maybe<String>{};

  if (variable_store().attributes().is_nameref(name)) rarely {
    if (unbind_circular_nameref(name)) {
      warn_circular_nameref(name);
    } else {
      resolved_name = resolve_nameref_whole_variable_for_write(name, true);
      name          = resolved_name->view();
    }
  }

  if (is_readonly(name))
    throw Error{"Unable to assign '" + name + "' because it is read only"};

  let const do_integer_element_value =
      [&](Maybe<String> existing) throws -> String {
    let joined = String{scratch_allocator()};

    if (update_mode == assignment_update_mode::Append) {
      if (existing.has_value()) joined.append(existing->view());
      append_integer_expression(joined, value);
    } else {
      joined.append(value);
    }

    return joined.is_empty() ? String{scratch_allocator(), "0"}
                             : evaluate_arithmetic_text(joined.view());
  };

  if (is_associative_array(name)) {
    let const key = expand_modifier_word(subscript);

    if (is_integer_variable(name)) rarely {
      let       existing = update_mode == assignment_update_mode::Append
                               ? lookup_associative_element(name, key.view())
                               : Maybe<String>{};
      let const result   = do_integer_element_value(steal(existing));
      set_associative_element(name, key.view(), result.view());

      return;
    }

    if (update_mode == assignment_update_mode::Append) {
      let const existing = lookup_associative_element(name, key.view());
      let       combined = existing.has_value()
                               ? String{scratch_allocator(), existing->view()}
                               : String{scratch_allocator()};

      combined += value;
      set_associative_element(name, key.view(), combined.view());
    } else {
      set_associative_element(name, key.view(), value);
    }

    return;
  }

  i64 index = evaluate_array_index(*this, subscript);

  if (index < 0) index = resolve_negative_array_index(name, index);
  if (index < 0)
    throw Error{"Unable to index '" + name +
                "' because the array subscript is invalid"};

  /* at this point: name is not readonly, is not associative, and index is not
     negative. */
  let const resolved_index = static_cast<usize>(index);

  let const do_lookup_existing_element = [&]() throws -> Maybe<String> {
    if (is_bash_directory_stack_special(name))
      return get_bash_directory_stack_element(resolved_index,
                                              scratch_allocator());

    if (let const array = variable_store().indexed_arrays().find(name);
        array.has_value() && resolved_index < array->count())
    {
      return array->operator[](resolved_index).clone_to(heap_allocator());
    }

    if (variable_store().sparse_arrays().has(name)) {
      let const key =
          sparse_array_key(name, resolved_index, scratch_allocator());

      if (let const sparse =
              variable_store().sparse_arrays().values().find(key.view());
          sparse.has_value())
        return String{heap_allocator(), sparse->view()};
    }

    if (resolved_index == 0)
      if (let const scalar = variable_store().shell_variables().find(name);
          scalar.has_value())
        return String{heap_allocator(), scalar->view()};

    return None;
  };

  if (is_integer_variable(name)) rarely {
    let existing = Maybe<String>{};

    if (update_mode == assignment_update_mode::Append)
      existing = do_lookup_existing_element();
    set_array_element(name, resolved_index,
                      do_integer_element_value(steal(existing)).view());

    return;
  }

  let element = String{scratch_allocator(), value};

  if (update_mode == assignment_update_mode::Append) {
    let combined = String{scratch_allocator()};

    if (let const existing = do_lookup_existing_element(); existing.has_value())
      combined = String{combined.allocator(), existing->view()};
    combined += value;
    element = steal(combined);
  }

  set_array_element(name, resolved_index, element.view());
}

fn
EvalContext::declare_associative_array(StringView name) throws -> void
{
  if (is_readonly(name))
    throw Error{"Unable to assign '" + name + "' because it is read only"};
  if (is_bash_table_special(name)) return;

  LOG(Debug, "declaring '%.*s' as an associative array",
      static_cast<int>(name.length), name.data);

  let scalar = get_variable_value(name);

  variable_store().associative_arrays().declare(name);
  variable_store().shell_variables().erase(name);
  if (is_exported(name)) {
    record_environment_change(name);
    os::unset_environment_variable(name);
  }

  if (scalar.has_value()) set_associative_element(name, "0", scalar->view());
}

fn
EvalContext::is_valueless_array(StringView name) const throws -> bool
{
  if (!variable_store().attributes().is_declared(name)) return false;

  if (is_associative_array(name)) return associative_keys(name).is_empty();

  let const dense = variable_store().indexed_arrays().find(name);

  return dense.has_value() && dense->is_empty() &&
         !variable_store().sparse_arrays().has(name);
}

/* whether a subscripted reference to name finds a set variable, which an
   array has from an assignment even when it holds no element. */
fn
EvalContext::has_array_base_value(StringView name) const throws -> bool
{
  if (runtime_state().bash_dynamic_variables_enabled() &&
      DYNAMIC_ARRAYS.find(name).has_value())
  {
    return true;
  }

  if (is_bash_table_special(name) || is_bash_directory_stack_special(name))
    return true;

  if (is_array_variable(name)) return !is_valueless_array(name);

  return get_variable_value(name).has_value();
}

fn
EvalContext::set_associative_element(StringView name,
                                     StringView key,
                                     StringView value) throws -> void
{
  if (is_readonly(name))
    throw Error{"Unable to assign '" + name + "' because it is read only"};
  if (environment_store().confined_write_depth() > 0 &&
      !is_bash_table_special(name)) rarely
  {
    record_confined_write(name, true);
  }
  variable_store().attributes().unmark_declared(name);
  if (is_bash_aliases_special(name)) {
    scope_store().set_alias(key, value);

    return;
  }

  if (is_bash_commands_special(name)) {
    /* a restricted shell rejects the write, as it rejects hash -p, since a
       bare value binds a command to a file in the current directory. */
    if (runtime_state().option_is_enabled(shell_option_id::Restricted)) {
      throw Error{"Unable to assign '" + name +
                  "' because the shell is restricted"};
    }

    program_resolver().remember_path(key, Path{value});

    return;
  }

  let adjusted = String{scratch_allocator()};

  if (variable_store().attributes().has_case(name)) rarely {
    adjusted.append(value);
    variable_store().attributes().apply_case(name, adjusted);
    value = adjusted.view();
  }

  if (!is_associative_array(name)) {
    variable_store().associative_arrays().declare(name);
    variable_store().shell_variables().erase(name);
    if (is_exported(name)) {
      record_environment_change(name);
      os::unset_environment_variable(name);
    }
  }

  /* at this point: name is not readonly, is_bash_aliases_special() is false,
     and name is an associative array. */
  variable_store().associative_arrays().put_ordered(
      associative_composite_key(name, key, scratch_allocator()).view(), value);
}

fn
EvalContext::lookup_associative_element(StringView name, StringView key) const throws -> Maybe<String>
{
  if (is_bash_aliases_special(name)) return scope_store().get_alias(key);

  if (is_bash_commands_special(name)) {
    let const *const path = program_resolver().find_remembered_path(key);

    if (path == nullptr) return None;

    return String{heap_allocator(), path->text()};
  }

  if (let const value = variable_store().associative_arrays().values().find(
          associative_composite_key(name, key, scratch_allocator()).view());
      value.has_value())
    return *value.value();

  return None;
}

fn
EvalContext::associative_keys(StringView name) const throws
    -> ArrayList<String>
{
  let keys = ArrayList<String>{heap_allocator()};

  if (is_bash_aliases_special(name)) {
    keys.reserve(scope_store().aliases().count());
    scope_store().aliases().for_each([&](StringView key, const String &value) {
      unused(value);
      keys.push_managed(key);
    });

    return keys;
  }

  if (is_bash_commands_special(name)) {
    program_resolver().for_each_remembered_path(
        [&](StringView key, const Path &) { keys.push_managed(key); });

    return keys;
  }

  const String prefix =
      associative_composite_key(name, "", scratch_allocator());

  for (let const &entry :
       collect_associative_entries(variable_store().associative_arrays(),
                                   prefix.view(), scratch_allocator()))
    keys.push_managed(entry.key);

  return keys;
}

fn
EvalContext::associative_values(StringView name) const throws
    -> ArrayList<String>
{
  let values = ArrayList<String>{heap_allocator()};

  if (is_bash_aliases_special(name)) {
    values.reserve(scope_store().aliases().count());
    scope_store().aliases().for_each([&](StringView key, const String &value) {
      unused(key);
      values.push_managed(value.view());
    });

    return values;
  }

  if (is_bash_commands_special(name)) {
    program_resolver().for_each_remembered_path(
        [&](StringView, const Path &path) {
          values.push_managed(path.text());
        });

    return values;
  }

  const String prefix =
      associative_composite_key(name, "", scratch_allocator());

  for (let const &entry :
       collect_associative_entries(variable_store().associative_arrays(),
                                   prefix.view(), scratch_allocator()))
    values.push_managed(entry.value);

  return values;
}

fn
EvalContext::clear_associative_array(StringView name) throws -> void
{
  if (is_bash_table_special(name)) return;
  if (!is_associative_array(name)) return;
  const String prefix =
      associative_composite_key(name, "", scratch_allocator());
  let to_erase = ArrayList<String>{heap_allocator()};

  variable_store().associative_arrays().values().for_each(
      [&](StringView composite, const String &) {
        if (composite.starts_with(prefix.view()))
          to_erase.push_managed(composite);
      });

  for (let const &composite : to_erase)
    variable_store().associative_arrays().erase_ordered(composite.view());

  variable_store().associative_arrays().forget(name);
}

fn
EvalContext::guard_expanded_subscript(StringView subscript) throws
    -> DataExpansionScope
{
  /* the bash and sh moods run the substitution, as Bash does. */
  let const is_kosh_mood = runtime_state().get_mood() == mimic_mood::Default;

  /* an indirection is rejected here because a name reference target is
     expanded after this scope ends. */
  if (is_kosh_mood && (utils::has_command_substitution(subscript) ||
                       subscript.find_substring("${!").has_value()))
  {
    LOG(Debug,
        "rejecting a command substitution in the expanded subscript '%.*s'",
        static_cast<int>(subscript.length), subscript.data);

    throw ErrorWithDetails{
        "The subscript '" + subscript + "' runs a command substitution",
        "A subscript from an operand or a name reference is expanded again. "
        "Store the result in a variable and use the variable in the "
        "subscript"};
  }

  return DataExpansionScope{*this, is_kosh_mood};
}

fn
EvalContext::refuse_command_in_data_expansion(StringView kind) const throws -> void
{
  if (expansion_store().data_expansion_depth() == 0) return;

  LOG(Debug, "refusing a %.*s inside a subscript taken from data",
      static_cast<int>(kind.length), kind.data);

  throw ErrorWithDetails{"A subscript taken from data cannot run a " + kind,
                         "Store the result in a variable and use the variable "
                         "in the subscript"};
}

DataExpansionScope::DataExpansionScope(EvalContext &context,
                                       bool         should_apply) wontthrow
    : m_context(context), m_should_apply(should_apply)
{
  if (m_should_apply) m_context.expansion_store().data_expansion_depth()++;
}

DataExpansionScope::~DataExpansionScope()
{
  if (m_should_apply) m_context.expansion_store().data_expansion_depth()--;
}

fn
EvalContext::unset_array_element(StringView name,
                                 StringView subscript) throws -> void
{
  LOG(All, "unsetting the array element '%.*s[%.*s]'",
      static_cast<int>(name.length), name.data,
      static_cast<int>(subscript.length), subscript.data);

  let resolved_name = Maybe<String>{};

  if (variable_store().attributes().is_nameref(name)) rarely {
    resolved_name = resolve_nameref_for_write(name);
    name          = resolved_name->view();
  }

  if (is_readonly(name))
    throw Error{"Unable to unset '" + name + "' because it is read only"};

  if (is_bash_argument_array(name)) throw Error{name + ": cannot unset"};

  if (is_bash_directory_stack_special(name)) {
    unused(evaluate_array_index(*this, subscript));

    return;
  }

  if ((subscript == "@" || subscript == "*") &&
      variable_store().indexed_arrays().find(name).has_value())
  {
    set_indexed_array(name, ArrayList<String>{heap_allocator()});

    return;
  }

  if (is_associative_array(name)) {
    let const key = expand_modifier_word(subscript);

    if (is_bash_table_special(name)) return;
    variable_store().associative_arrays().erase_ordered(
        associative_composite_key(name, key.view(), scratch_allocator())
            .view());

    return;
  }

  if (variable_store().indexed_arrays().find(name).has_value()) {
    let const index = evaluate_array_index(*this, subscript);
    let       array = variable_store().indexed_arrays().find_for_write(name);

    if (!array.has_value()) return;

    let const array_count = static_cast<i64>(array->count());
    const i64 resolved =
        index < 0 ? resolve_negative_array_index(name, index) : index;

    if (resolved < 0)
      throw Error{"Unable to index '" + name +
                  "' because the array subscript is invalid"};
    if (resolved < array_count) {
      if (static_cast<usize>(resolved) + 1 < array->count())
        variable_store().sparse_arrays().declare(name);

      for (usize i = static_cast<usize>(resolved) + 1;
           i < static_cast<usize>(array_count); i++)
        variable_store().sparse_arrays().put_counted(
            name, sparse_array_key(name, i, scratch_allocator()).view(),
            (*array.value())[i].view());

      while (array->count() > static_cast<usize>(resolved))
        array->remove(array->count() - 1);
    } else {
      variable_store().sparse_arrays().erase_counted(
          name, sparse_array_key(name, static_cast<usize>(resolved),
                                 scratch_allocator())
                    .view());
      if (variable_store().sparse_arrays().has(name) &&
          variable_store().sparse_arrays().get_entry_count(name) == 0)
      {
        variable_store().sparse_arrays().forget(name);
      }
    }

    return;
  }

  /* at this point: name is not readonly, is not an argument array, is not the
     directory stack, is not associative, and has no indexed array. */
  if (name.find_character('[').has_value()) return;

  if (variable_store().shell_variables().find(name).has_value() &&
      !is_dynamic_write_owner(name))
  {
    if (subscript == "@" || subscript == "*" ||
        evaluate_array_index(*this, subscript) != 0)
    {
      throw Error{name + ": not an array variable"};
    }

    unset_shell_variable(name);
  }
}

fn
EvalContext::declare_local(StringView name,
                           bool       should_inherit_value) throws -> void
{
  if (scope_store().local_scope_depth() == 0) return;
  if (is_readonly(name))
    throw Error{"Unable to assign '" + name + "' because it is read only"};
  ASSERT(scope_store().local_scope_depth() <=
         scope_store().local_scopes().count());
  scope_store().forget_current_self_reference(name);
  if (scope_store().has_current_local(name)) return;

  /* at this point: name is not readonly, the current local scope has no
     binding for name, and the local scope depth is non-zero. */
  LOG(All, "declaring '%.*s' local in scope depth %zu",
      static_cast<int>(name.length), name.data,
      scope_store().local_scope_depth());

  let const was_bash_directory_stack_special =
      is_bash_directory_stack_special(name);
  let inherited_directory_stack = ArrayList<String>{heap_allocator()};

  if (should_inherit_value && was_bash_directory_stack_special) {
    inherited_directory_stack = collect_array_elements(name);
  }

  let binding = capture_variable_binding(name);

  if (!should_inherit_value) variable_store().attributes().erase(name);
  variable_store().attributes().unmark_readonly(name);

  let const was_previously_exported = binding.was_previously_exported;

  scope_store().current_local_scope().push(steal(binding));

  if (should_inherit_value && was_bash_directory_stack_special) {
    set_indexed_array(name, steal(inherited_directory_stack));
  }

  if (!should_inherit_value) {
    force_unset_shell_variable(name);
    if (was_previously_exported) mark_exported(name);
    variable_store().indexed_arrays().erase(name);
    clear_sparse_array(name);
    clear_associative_array(name);
  }
}

fn
EvalContext::is_array_variable(StringView name) const throws -> bool
{
  return variable_store().indexed_arrays().find(name).has_value() ||
         variable_store().sparse_arrays().has(name) ||
         is_associative_array(name);
}

fn
EvalContext::overlay_array_with_scalar(StringView name) throws
    -> local_binding
{
  let binding = capture_variable_binding(name);

  variable_store().attributes().erase(name);
  force_unset_shell_variable(name);
  variable_store().indexed_arrays().erase(name);
  clear_sparse_array(name);
  clear_associative_array(name);

  return binding;
}

fn
EvalContext::restore_confined_array(local_binding &binding) throws
    -> void
{
  let const name = binding.name.view();
  if (binding.previous_indexed_array.has_value())
    variable_store().indexed_arrays().set(
        name, steal(*binding.previous_indexed_array));
  else
    variable_store().indexed_arrays().erase(name);
  clear_sparse_array(name);
  let &sparse = variable_store().sparse_arrays();
  if (!binding.previous_sparse_indices.is_empty()) sparse.declare(name);
  for (usize i = 0; i < binding.previous_sparse_indices.count(); i++) {
    let const key = sparse_array_key(name, binding.previous_sparse_indices[i],
                                     scratch_allocator());
    sparse.put_counted(name, key.view(),
                       binding.previous_sparse_values[i].view());
  }

  clear_associative_array(name);
  if (binding.was_previously_associative) {
    let &arrays = variable_store().associative_arrays();
    arrays.declare(name);
    for (usize i = 0; i < binding.previous_associative_keys.count(); i++) {
      let const key = associative_composite_key(
          name, binding.previous_associative_keys[i].view(),
          scratch_allocator());
      arrays.put_ordered(key.view(),
                         binding.previous_associative_values[i].view());
    }
  }
  variable_store().attributes().set_bits(name, binding.previous_attributes);
}

fn
EvalContext::capture_variable_binding(StringView name) throws
    -> local_binding
{
  let const was_bash_directory_stack_special =
      is_bash_directory_stack_special(name);
  let previous_array = Maybe<ArrayList<String>>{};

  if (variable_store().indexed_arrays().count() != 0)
    if (let const array = variable_store().indexed_arrays().find(name);
        array.has_value())
    {
      let copy = ArrayList<String>{heap_allocator()};

      copy.reserve(array->count());

      for (let const &element : *array.value())
        copy.push_managed(element.view());

      previous_array = steal(copy);
    }

  let const was_table_special = is_bash_table_special(name);
  let const was_previously_associative =
      is_associative_array(name) && !was_table_special;
  let previous_keys   = ArrayList<String>{heap_allocator()};
  let previous_values = ArrayList<String>{heap_allocator()};

  if (was_previously_associative) {
    let const prefix = associative_composite_key(name, "", scratch_allocator());
    let const entries =
        collect_associative_entries(variable_store().associative_arrays(),
                                    prefix.view(), scratch_allocator());
    previous_keys.reserve(entries.count());
    previous_values.reserve(entries.count());
    for (let const &entry : entries) {
      previous_keys.push_managed(entry.key);
      previous_values.push_managed(entry.value);
    }
  }

  let previous_sparse_indices = ArrayList<usize>{heap_allocator()};
  let previous_sparse_values  = ArrayList<String>{heap_allocator()};

  if (variable_store().sparse_arrays().has(name)) {
    let previous_sparse_entries = collect_sparse_array_entries(
        variable_store().sparse_arrays().values(), name, heap_allocator());

    for (sparse_array_entry &entry : previous_sparse_entries) {
      previous_sparse_indices.push(entry.index);
      previous_sparse_values.push(steal(entry.value));
    }
  }

  let const previous_attributes = variable_store().attributes().get_bits(name);
  let const previous_special_definition_location =
      special_variable_definition_location(name);
  let const was_previously_exported = is_exported(name);

  let  previous_value       = Maybe<String>{};
  bool was_environment_only = false;

  if (let const scalar = variable_store().shell_variables().find(name);
      scalar.has_value())
  {
    previous_value = *scalar.value();
  } else if (previous_array.has_value() && !previous_array->is_empty()) {
    previous_value = previous_array->front();
  } else if (!is_dynamic_write_owner(name) && !was_table_special &&
             (was_previously_exported ||
              (variable_requires_dynamic_lookup(name) &&
               !was_bash_directory_stack_special)))
  {
    previous_value       = get_variable_value(name);
    was_environment_only = was_previously_exported &&
                           previous_value.has_value() &&
                           !variable_requires_dynamic_lookup(name);
  }

  return local_binding{
      String{heap_allocator(), name},
      steal(previous_value),
      previous_special_definition_location,
      steal(previous_array),
      steal(previous_keys),
      steal(previous_values),
      steal(previous_sparse_indices),
      steal(previous_sparse_values),
      previous_attributes,
      was_previously_associative,
      was_previously_exported,
      false,
      was_environment_only
  };
}

fn
EvalContext::declare_self_reference(StringView name) throws -> void
{
  ASSERT(scope_store().local_scope_depth() != 0);

  let self_reference = local_binding{
      .name                                 = String{heap_allocator(), name},
      .previous_value                       = None,
      .previous_special_definition_location = None,
      .previous_indexed_array               = None,
      .previous_associative_keys   = ArrayList<String>{heap_allocator()},
      .previous_associative_values = ArrayList<String>{heap_allocator()},
      .previous_sparse_indices     = ArrayList<usize>{heap_allocator()},
      .previous_sparse_values      = ArrayList<String>{heap_allocator()},
      .previous_attributes         = 0,
      .was_previously_associative  = false,
      .was_previously_exported     = false,
      .is_self_reference           = true,
  };

  for (let &binding : scope_store().current_local_scope()) {
    if (binding.name.view() != name) continue;

    if (!binding.is_self_reference) {
      restore_local_binding(binding);
      binding = steal(self_reference);
    }

    return;
  }

  scope_store().current_local_scope().push(steal(self_reference));
}

hot fn
EvalContext::expand_variable(StringView name) const throws -> String
{
  let value = get_variable_value(name);

  if (value.has_value()) return value.take();

  return String{heap_allocator()};
}

fn
EvalContext::resolve_negative_array_index(StringView name, i64 offset) const throws -> i64
{
  ASSERT(offset < 0);
  if (runtime_state().bash_dynamic_variables_enabled()) rarely {
    if (let const which = DYNAMIC_ARRAYS.find(name); which.has_value())
      return offset + static_cast<i64>(dynamic_array_element_count(*which));
  }

  if (is_bash_directory_stack_special(name))
    return offset +
           static_cast<i64>(variable_store().directory_stack().count() + 1);

  i64 highest = -1;

  if (let const array = variable_store().indexed_arrays().find(name);
      array.has_value())
    highest = static_cast<i64>(array->count()) - 1;

  if (variable_store().sparse_arrays().has(name)) {
    if (let const limit =
            variable_store().sparse_arrays().find_index_limit(name);
        limit.has_value())
    {
      if (*limit != 0 && static_cast<i64>(*limit - 1) > highest)
        highest = static_cast<i64>(*limit - 1);
      return highest + (offset + 1);
    }

    for_each_sparse_index(variable_store().sparse_arrays().values(), name,
                          scratch_allocator(),
                          [&](usize index, const String &value) throws {
                            unused(value);
                            if (static_cast<i64>(index) > highest)
                              highest = static_cast<i64>(index);
                          });
  }

  return highest + (offset + 1);
}

fn
EvalContext::array_element_count(StringView name) const throws -> usize
{
  if (runtime_state().bash_dynamic_variables_enabled()) rarely {
    if (let const which = DYNAMIC_ARRAYS.find(name); which.has_value())
      return dynamic_array_element_count(*which);
  }

  if (is_bash_aliases_special(name)) return scope_store().aliases().count();
  if (is_bash_commands_special(name)) {
    usize path_count = 0;

    program_resolver().for_each_remembered_path(
        [&](StringView, const Path &) { path_count++; });

    return path_count;
  }
  if (is_bash_directory_stack_special(name))
    return variable_store().directory_stack().count() + 1;

  if (is_associative_array(name)) {
    usize     element_count = 0;
    let const prefix = associative_composite_key(name, "", scratch_allocator());

    variable_store().associative_arrays().values().for_each(
        [&](StringView composite, const String &value) {
          unused(value);
          if (composite.starts_with(prefix.view())) element_count++;
        });

    return element_count;
  }

  usize element_count = 0;

  if (let const array = variable_store().indexed_arrays().find(name);
      array.has_value())
    element_count = array->count();

  if (variable_store().sparse_arrays().has(name))
    element_count += variable_store().sparse_arrays().get_entry_count(name);

  if (element_count == 0 && get_variable_value(name).has_value()) {
    element_count = 1;
  }

  return element_count;
}

fn
EvalContext::apply_array_subscript(
    StringView            name,
    StringView            subscript,
    const SourceLocation *source_location) throws -> String
{
  let const ifs       = variable_store().field_separators();
  let       separator = StringView{" "};

  if (subscript == "*") {
    separator = ifs.substring_of_length(0, ifs.is_empty() ? 0 : 1);
  }

  if (runtime_state().bash_dynamic_variables_enabled()) rarely {
    if (let const which = DYNAMIC_ARRAYS.find(name); which.has_value()) {
      let const element_count = dynamic_array_element_count(*which);

      if (subscript == "@" || subscript == "*") {
        let out = String{scratch_allocator()};

        for (usize i = 0; i < element_count; i++) {
          if (i > 0) out.append(separator);

          if (*which == DynamicArray::ArgumentValue) {
            ASSERT(variable_store().bash_arguments().is_active());

            let const &values = variable_store().bash_arguments().values();

            out.append(values[values.count() - 1 - i].view());
          } else {
            out.append(
                dynamic_array_element_text(*which, i, scratch_allocator())
                    .view());
          }
        }

        return out;
      }

      let index = evaluate_array_index(*this, subscript, source_location);

      if (index < 0) index += static_cast<i64>(element_count);

      if (index >= 0 && static_cast<usize>(index) < element_count) {
        return dynamic_array_element_text(*which, static_cast<usize>(index),
                                          scratch_allocator());
      }

      return String{scratch_allocator()};
    }
  }

  if (is_bash_directory_stack_special(name)) {
    let const count = variable_store().directory_stack().count() + 1;

    if (subscript == "@" || subscript == "*") {
      let       out               = String{scratch_allocator()};
      let const current_directory = logical_working_directory(*this);

      for (usize index = 0; index < count; index++) {
        if (index > 0) out.append(separator);

        if (index == 0)
          out.append(current_directory.text());
        else {
          let const &stack = variable_store().directory_stack();

          out.append(stack[stack.count() - index].view());
        }
      }

      return out;
    }

    let index = evaluate_array_index(*this, subscript, source_location);

    if (index < 0) index += static_cast<i64>(count);
    if (index < 0 || static_cast<usize>(index) >= count) {
      return String{scratch_allocator()};
    }

    return get_bash_directory_stack_element(static_cast<usize>(index),
                                            scratch_allocator())
        .take();
  }

  if (is_associative_array(name)) {
    if (subscript == "@" || subscript == "*") {
      let       out    = String{scratch_allocator()};
      let const values = associative_values(name);

      for (usize i = 0; i < values.count(); i++) {
        if (i > 0) out.append(separator);

        out.append(values[i].view());
      }

      return out;
    }

    let const key =
        expand_modifier_word(subscript, true, true, source_location);
    let const value = lookup_associative_element(name, key.view());

    if (value.has_value()) return String{heap_allocator(), value->view()};

    return String{heap_allocator()};
  }

  if (subscript == "@" || subscript == "*") {
    let const array = variable_store().indexed_arrays().find(name);

    if (!array.has_value()) return expand_variable(name);

    let out = String{scratch_allocator()};

    if (variable_store().sparse_arrays().has(name)) rarely {
      let const elements = collect_array_elements(name);

      for (usize i = 0; i < elements.count(); i++) {
        if (i > 0) out.append(separator);

        out.append(elements[i].view());
      }

      return out;
    }

    for (usize i = 0; i < array->count(); i++) {
      if (i > 0) out.append(separator);

      out.append(array->operator[](i).view());
    }

    return out;
  }

  i64       index = evaluate_array_index(*this, subscript, source_location);
  let const array = variable_store().indexed_arrays().find(name);

  if (!array.has_value()) {
    if (index == 0) return expand_variable(name);

    return String{scratch_allocator()};
  }

  /* at this point: name is not associative and is not the directory stack,
     and array holds the indexed array of name. */
  let const array_count = static_cast<i64>(array->count());

  if (index < 0) index = resolve_negative_array_index(name, index);
  if (index < 0 || index >= array_count) {
    if (index >= 0) {
      let const probe = sparse_array_key(name, static_cast<usize>(index),
                                         scratch_allocator());

      if (let const sparse =
              variable_store().sparse_arrays().values().find(probe.view());
          sparse.has_value())
      {
        return String{scratch_allocator(), sparse->view()};
      }
    }

    return String{scratch_allocator()};
  }

  return String{scratch_allocator(),
                array->operator[](static_cast<usize>(index)).view()};
}

fn
EvalContext::read_literal_array_element(StringView name,
                                        StringView subscript) const throws -> Maybe<String>
{
  if (is_associative_array(name))
    return lookup_associative_element(name, subscript);

  let const index = subscript.to<i64>();

  if (index.is_error() || index.value() < 0) {
    return None;
  }

  /* at this point: name is not associative, and index holds a non-negative
     integer. */
  let const element_index = static_cast<usize>(index.value());
  let const array         = variable_store().indexed_arrays().find(name);

  if (!array.has_value()) {
    if (element_index != 0) return None;

    if (os::is_stack_nearly_exhausted()) {
      warn_circular_nameref(name);

      return None;
    }

    return get_variable_value(name);
  }

  if (element_index < array->count()) return (*array.value())[element_index];

  let const key = sparse_array_key(name, element_index, scratch_allocator());

  if (let const sparse =
          variable_store().sparse_arrays().values().find(key.view());
      sparse.has_value())
    return String{heap_allocator(), sparse->view()};

  return None;
}

fn
EvalContext::collect_array_elements(StringView name) const throws
    -> ArrayList<String>
{
  if (runtime_state().bash_dynamic_variables_enabled()) rarely {
    if (let const which = DYNAMIC_ARRAYS.find(name); which.has_value()) {
      let const element_count = dynamic_array_element_count(*which);
      let       frames        = ArrayList<String>{heap_allocator()};

      frames.reserve(element_count);

      for (usize i = 0; i < element_count; i++)
        frames.push(dynamic_array_element_text(*which, i, heap_allocator()));

      return frames;
    }
  }

  if (is_bash_directory_stack_special(name)) {
    let       elements        = ArrayList<String>{heap_allocator()};
    let const directory_count = variable_store().directory_stack().count() + 1;

    elements.reserve(directory_count);

    for (usize index = 0; index < directory_count; index++)
      elements.push(
          get_bash_directory_stack_element(index, heap_allocator()).take());

    return elements;
  }

  if (is_associative_array(name)) return associative_values(name);

  let out = ArrayList<String>{heap_allocator()};

  if (let const array = variable_store().indexed_arrays().find(name);
      array.has_value())
  {
    out.reserve(array->count());

    for (let const &element : *array.value())
      out.push_managed(element.view());

    if (variable_store().sparse_arrays().has(name)) {
      let sparse = collect_sparse_array_entries(
          variable_store().sparse_arrays().values(), name, heap_allocator());

      for (sparse_array_entry &entry : sparse)
        out.push(steal(entry.value));
    }

    return out;
  }

  if (Maybe<String> scalar = get_variable_value(name); scalar.has_value())
    out.push(steal(*scalar));

  return out;
}

fn
EvalContext::array_element_is_set(StringView name,
                                  StringView subscript) throws -> bool
{
  if (subscript == "@" || subscript == "*") {
    return array_element_count(name) != 0;
  }

  if (runtime_state().bash_dynamic_variables_enabled()) rarely {
    if (let const which = DYNAMIC_ARRAYS.find(name); which.has_value()) {
      let       index = evaluate_array_index(*this, subscript);
      let const element_count =
          static_cast<i64>(dynamic_array_element_count(*which));

      if (index < 0) index += element_count;

      return index >= 0 && index < element_count;
    }
  }

  if (is_bash_directory_stack_special(name)) {
    let       index = evaluate_array_index(*this, subscript);
    let const directory_count =
        static_cast<i64>(variable_store().directory_stack().count() + 1);

    if (index < 0) index += directory_count;

    return index >= 0 && index < directory_count;
  }

  if (is_associative_array(name)) {
    let const key = expand_modifier_word(subscript);

    return lookup_associative_element(name, key.view()).has_value();
  }

  let const index = evaluate_array_index(*this, subscript);

  if (let const array = variable_store().indexed_arrays().find(name);
      array.has_value())
  {
    let const array_count = static_cast<i64>(array->count());
    const i64 resolved =
        index < 0 ? resolve_negative_array_index(name, index) : index;

    if (resolved >= 0 && resolved < array_count) {
      return true;
    }

    return resolved >= 0 &&
           variable_store()
               .sparse_arrays()
               .values()
               .find(sparse_array_key(name, static_cast<usize>(resolved),
                                      scratch_allocator())
                         .view())
               .has_value();
  }

  return index == 0 && get_variable_value(name).has_value();
}

fn
EvalContext::matching_prefix_names(StringView prefix) const throws
    -> SortedArrayList<String, OrderComparator<String>>
{
  LOG(All, "listing variables with the prefix '%.*s'",
      static_cast<int>(prefix.length), prefix.data);

  let names = ArrayList<String>{heap_allocator()};
  let seen  = HashSet{heap_allocator()};

  let const do_consider = [&](StringView candidate) throws {
    if (candidate.starts_with(prefix) && seen.add(candidate)) {
      names.push_managed(candidate);
    }
  };

  let const stored_names = variable_names();

  stored_names.for_each(do_consider);

  for (let const &environment_name : os::environment_names())
    do_consider(environment_name.view());

  let dynamic_names = ArrayList<StringView>{heap_allocator()};

  append_dynamic_variable_names(dynamic_names);

  for (let const dynamic_name : dynamic_names)
    do_consider(dynamic_name);

  return steal(names).make_sorted(sort_order::ascending);
}

fn
EvalContext::collect_array_subscripts(StringView name) const throws
    -> ArrayList<String>
{
  if (is_associative_array(name)) return associative_keys(name);

  let out = ArrayList<String>{heap_allocator()};

  if (runtime_state().bash_dynamic_variables_enabled()) rarely {
    if (let const which = DYNAMIC_ARRAYS.find(name); which.has_value()) {
      let const element_count = dynamic_array_element_count(*which);

      out.reserve(element_count);

      for (usize index = 0; index < element_count; index++)
        out.push(String::from(index, heap_allocator()));

      return out;
    }
  }

  if (is_bash_directory_stack_special(name)) {
    let const directory_count = variable_store().directory_stack().count() + 1;

    out.reserve(directory_count);

    for (usize index = 0; index < directory_count; index++)
      out.push(String::from(index, heap_allocator()));

    return out;
  }

  if (let const array = variable_store().indexed_arrays().find(name);
      array.has_value())
  {
    out.reserve(array->count());

    for (usize i = 0; i < array->count(); i++)
      out.push(String::from(i, heap_allocator()));

    if (variable_store().sparse_arrays().has(name)) {
      let collected_sparse_indices = ArrayList<usize>{scratch_allocator()};

      for_each_sparse_index(
          variable_store().sparse_arrays().values(), name, scratch_allocator(),
          [&](usize index, const String &value) throws {
            unused(value);
            collected_sparse_indices.push(index);
          });

      let const sparse_indices =
          steal(collected_sparse_indices).make_sorted(sort_order::ascending);

      for (let const index : sparse_indices)
        out.push(String::from(index, heap_allocator()));
    }

    return out;
  }

  if (get_variable_value(name).has_value()) out.push_managed("0");

  return out;
}

} /* namespace koshka */
