/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements the one-word project allocator and process heap pool.
 * It routes storage through pooled heap, uncached heap, bump-arena, or fake
 * allocation while preserving alignment and ownership checks.
 */

#pragma once

#include "Common.hpp"
#include "Debug.hpp"

namespace koshka {

class BumpArena;
fn
bump_arena_allocate(BumpArena *arena,
                    usize      length,
                    usize      alignment) throws -> opaque *;
fn
bump_arena_owns(const BumpArena *arena, const opaque *pointer)
    wontthrow -> bool;

namespace os {
fn
allocate_aligned(usize length, usize alignment) wontthrow -> opaque *;
fn
free_aligned(opaque *pointer) wontthrow -> void;
/* get_startup_random() mixes a stack address with random bytes if the platform
   supplies them. */
fn
get_startup_random() wontthrow -> u64;
} /* namespace os */

namespace allocators {

hot inline fn
validate_alignment(usize alignment) wontthrow -> void
{
  GUARANTEE(alignment != 0 && (alignment & (alignment - 1)) == 0,
            "allocation alignment must be a nonzero power of two");
}

hot inline fn
uncached_heap_alloc(usize length, usize alignment) wontthrow -> opaque *
{
  if (alignment > alignof(max_align_t)) {
    if (length > SIZE_MAX - (alignment - 1)) return nullptr;

    /* at this point: length + alignment - 1 does not overflow usize, so
       rounding up to alignment cannot wrap. */
    let const rounded_length = (length + alignment - 1) & ~(alignment - 1);

    return os::allocate_aligned(rounded_length, alignment);
  }

  return malloc(length);
}

hot inline fn
uncached_heap_free(opaque *pointer, usize alignment) wontthrow -> void
{
  if (alignment > alignof(max_align_t)) {
    os::free_aligned(pointer);

    return;
  }

  free(pointer);
}

class HeapPool
{
public:
  hot fn
  take(usize length) wontthrow -> opaque *
  {
    let const shift = class_shift_for(length);

    if (shift > MAX_CLASS_SHIFT) return malloc(length);

    /* at this point: shift is in [MIN_CLASS_SHIFT, MAX_CLASS_SHIFT], so
       class_index indexes m_bins. */
    let const class_index = shift - MIN_CLASS_SHIFT;

    if (m_bins[class_index] != nullptr) {
      let const reused = m_bins[class_index];

      m_bins[class_index] = unmangle(reused);
      m_counts[class_index]--;

      return reused;
    }

    return malloc(usize{1} << shift);
  }

  hot static fn
  regrow(opaque *pointer, usize old_length, usize new_length) wontthrow
      -> opaque *
  {
    let const old_shift = class_shift_for(old_length);
    let const new_shift = class_shift_for(new_length);

    if (old_shift == new_shift && new_shift <= MAX_CLASS_SHIFT) {
      return pointer;
    }

    let const target_length =
        new_shift <= MAX_CLASS_SHIFT ? (usize{1} << new_shift) : new_length;

    return realloc(pointer, target_length);
  }

  /* memory: keeps up to min(64 KiB / class_length, 512) blocks per class,
             where class_length is the block size of that class. other
             blocks go to free().
     time:   O(1), with at most one free() call. */
  hot fn
  give(opaque *pointer, usize length) wontthrow -> void
  {
    if (pointer == nullptr) return;

    let const shift = class_shift_for(length);

    if (shift > MAX_CLASS_SHIFT) {
      free(pointer);

      return;
    }

    let const class_index  = shift - MIN_CLASS_SHIFT;
    let const class_length = usize{1} << shift;
    let const byte_limit   = MAX_RETAINED_BYTES_PER_CLASS / class_length;
    let const class_limit =
        byte_limit < MAX_BLOCKS_PER_CLASS ? byte_limit : MAX_BLOCKS_PER_CLASS;

    let const recycled = static_cast<pool_node *>(pointer);

    GUARANTEE(recycled != m_bins[class_index],
              "heap pool free received the current bin head");
    if (m_counts[class_index] >= class_limit) {
      free(pointer);

      return;
    }

    recycled->mangled_next = mangle(recycled, m_bins[class_index]);
    m_bins[class_index]    = recycled;
    m_counts[class_index]++;
  }

private:
  static constexpr usize MIN_CLASS_SHIFT = 4;
  static constexpr usize MAX_CLASS_SHIFT = 16;
  static constexpr usize CLASS_COUNT = MAX_CLASS_SHIFT - MIN_CLASS_SHIFT + 1;
  static constexpr usize MAX_BLOCKS_PER_CLASS         = 512;
  static constexpr usize MAX_RETAINED_BYTES_PER_CLASS = 64 * 1024;

  /* a freed block encodes its next pointer with XOR. it uses the block address
     after a right shift of 12 bits and a startup secret. */
  struct pool_node
  {
    uintptr mangled_next;
  };

  pool_node *m_bins[CLASS_COUNT]   = {};
  u16        m_counts[CLASS_COUNT] = {};
  uintptr    m_secret = static_cast<uintptr>(os::get_startup_random());

  hot fn
  mangle(const pool_node *node, const pool_node *next) const wontthrow -> uintptr
  {
    return reinterpret_cast<uintptr>(next) ^
           (reinterpret_cast<uintptr>(node) >> 12) ^ m_secret;
  }

  /* traps when a decoded link is not malloc-aligned. */
  hot fn
  unmangle(const pool_node *node) const wontthrow -> pool_node *
  {
    let const next =
        node->mangled_next ^ (reinterpret_cast<uintptr>(node) >> 12) ^ m_secret;

    GUARANTEE((next & (alignof(max_align_t) - 1)) == 0,
              "heap pool link is not aligned");

    return reinterpret_cast<pool_node *>(next);
  }

  hot static fn
  class_shift_for(usize length) wontthrow -> usize
  {
    let const size = length <= (usize{1} << MIN_CLASS_SHIFT)
                         ? (usize{1} << MIN_CLASS_SHIFT)
                         : length;

    return static_cast<usize>(64 - __builtin_clzll(size - 1));
  }
};

hot inline fn
heap_pool_instance() wontthrow -> HeapPool &
{
  static HeapPool pool;

  return pool;
}

hot inline fn
heap_alloc(usize length, usize alignment) wontthrow -> opaque *
{
  if (alignment > alignof(max_align_t)) {
    return uncached_heap_alloc(length, alignment);
  }
/* under AddressSanitizer, blocks bypass the pool, so free() returns each one
   to the allocator and ASan reports a later use of it. */
#if defined KOSH_HAS_ADDRESS_SANITIZER

  return malloc(length);
#else

  return heap_pool_instance().take(length);
#endif
}

hot inline fn
heap_realloc(opaque *pointer, usize old_length, usize new_length) wontthrow
    -> opaque *
{
#if defined KOSH_HAS_ADDRESS_SANITIZER
  unused(old_length);

  return realloc(pointer, new_length);
#else

  return HeapPool::regrow(pointer, old_length, new_length);
#endif
}

hot inline fn
heap_free(opaque *pointer, usize length, usize alignment) wontthrow -> void
{
  if (alignment > alignof(max_align_t)) {
    uncached_heap_free(pointer, alignment);

    return;
  }
#if defined KOSH_HAS_ADDRESS_SANITIZER
  unused(length);
  free(pointer);
#else
  heap_pool_instance().give(pointer, length);
#endif
}

} /* namespace allocators */

class Allocator
{
public:
  enum class Kind : uintptr
  {
    Heap         = 0,
    Bump         = 1,
    Fake         = 2,
    UncachedHeap = 3,
  };

  static constexpr uintptr KIND_MASK = 3;

  uintptr tagged;

  pure fn
  get_kind() const wontthrow -> Kind
  {
    return static_cast<Kind>(tagged & KIND_MASK);
  }

  pure fn
  operator==(Allocator other) const wontthrow -> bool
  {
    return tagged == other.tagged;
  }

  pure fn
  owns(const opaque *pointer) const wontthrow -> bool
  {
    switch (get_kind()) {
    case Kind::Heap:         return false;
    case Kind::Bump:         return bump_arena_owns(get_arena(), pointer);
    case Kind::Fake:         return false;
    case Kind::UncachedHeap: return false;
    }

    unreachable("the allocator carries no known kind");
  }

  hot flatten fn
  raw_alloc(usize length, usize alignment) const throws -> opaque *
  {
    allocators::validate_alignment(alignment);

    return allocate_with_valid_alignment(length, alignment);
  }

  hot fn
  raw_realloc(opaque *pointer,
              usize   old_length,
              usize   new_length,
              usize   alignment) const throws -> opaque *
  {
    allocators::validate_alignment(alignment);

    if (pointer == nullptr) {
      let const replacement =
          allocate_with_valid_alignment(new_length, alignment);

      if (replacement == nullptr && new_length != 0) {
        throw std::bad_alloc{};
      }

      return replacement;
    }

    if (new_length == 0) {
      free_with_valid_alignment(pointer, old_length, alignment);

      return nullptr;
    }

    if (alignment <= alignof(max_align_t)) {
      if (get_kind() == Kind::UncachedHeap) {
        let const replacement = realloc(pointer, new_length);

        if (replacement == nullptr) throw std::bad_alloc{};

        return replacement;
      }

      if (get_kind() == Kind::Heap) {
        let const replacement =
            allocators::heap_realloc(pointer, old_length, new_length);

        if (replacement == nullptr) throw std::bad_alloc{};

        return replacement;
      }
    }

    /* at this point: pointer is non-null, new_length is nonzero, and either
       alignment exceeds alignof(max_align_t) or the kind is Bump or Fake. */
    let const replacement =
        allocate_with_valid_alignment(new_length, alignment);

    if (replacement == nullptr) throw std::bad_alloc{};
    memcpy(replacement, pointer,
           old_length < new_length ? old_length : new_length);
    free_with_valid_alignment(pointer, old_length, alignment);

    return replacement;
  }

  flatten fn
  raw_free(opaque *pointer, usize length, usize alignment) const wontthrow -> void
  {
    allocators::validate_alignment(alignment);
    free_with_valid_alignment(pointer, length, alignment);
  }

  template <class T>
  hot flatten fn
  alloc_array(usize count) const throws -> T *
  {
    let const is_count_overflowing_usize =
        sizeof(T) != 0 && count > (static_cast<usize>(-1) / sizeof(T));

    if (is_count_overflowing_usize) rarely {
      throw std::bad_alloc{};
    }

    let const result =
        static_cast<T *>(raw_alloc(count * sizeof(T), alignof(T)));

    if (result == nullptr && count != 0) {
      throw std::bad_alloc{};
    }

    /* at this point: count * sizeof(T) does not overflow usize, and result
       is nullptr only when count is zero. */
    return result;
  }

  template <class T>
  flatten fn
  free_array(T *pointer, usize count) const wontthrow -> void
  {
    raw_free(pointer, count * sizeof(T), alignof(T));
  }

private:
  hot flatten fn
  allocate_with_valid_alignment(usize length, usize alignment) const throws -> opaque *
  {
    switch (get_kind()) {
    case Kind::Heap: return allocators::heap_alloc(length, alignment);
    case Kind::Bump: return bump_arena_allocate(get_arena(), length, alignment);
    case Kind::Fake:
      unreachable("a container with the fake allocator attempted to allocate");
    case Kind::UncachedHeap:
      return allocators::uncached_heap_alloc(length, alignment);
    }

    unreachable("the allocator carries no known kind");
  }

  flatten fn
  free_with_valid_alignment(opaque *pointer,
                            usize   length,
                            usize   alignment) const wontthrow -> void
  {
    switch (get_kind()) {
    case Kind::Heap: allocators::heap_free(pointer, length, alignment); return;
    case Kind::UncachedHeap:
      allocators::uncached_heap_free(pointer, alignment);

      return;
    case Kind::Bump:
    case Kind::Fake: return;
    }
  }

  pure fn
  get_arena() const wontthrow -> BumpArena *
  {
    return reinterpret_cast<BumpArena *>(tagged & ~KIND_MASK);
  }
};

static_assert(sizeof(usize) != 8 || sizeof(Allocator) == 8);

inline fn
bump_allocator(BumpArena &arena) wontthrow -> Allocator
{
  let const address = reinterpret_cast<uintptr>(&arena);

  ASSERT((address & Allocator::KIND_MASK) == 0,
         "an arena address must leave the two tag bits clear");

  return Allocator{address | static_cast<uintptr>(Allocator::Kind::Bump)};
}

inline fn
heap_allocator() wontthrow -> Allocator
{
  return Allocator{static_cast<uintptr>(Allocator::Kind::Heap)};
}

inline fn
uncached_heap_allocator() wontthrow -> Allocator
{
  return Allocator{static_cast<uintptr>(Allocator::Kind::UncachedHeap)};
}

inline fn
fake_allocator() wontthrow -> Allocator
{
  return Allocator{static_cast<uintptr>(Allocator::Kind::Fake)};
}

/* a type whose storage can move to another allocator. */
template <class T>
concept is_allocator_movable = requires(T &value, Allocator allocator) {
  value.move_to_allocator(allocator);
};

/* a type whose deep copy can sit in another allocator. */
template <class T>
concept is_allocator_clonable =
    requires(const T &value, Allocator allocator) {
      value.clone_to(allocator);
    } &&
    is_same_v<decltype(declval<const T &>().clone_to(declval<Allocator>())), T>;

} /* namespace koshka */
