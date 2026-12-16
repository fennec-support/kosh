/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements shell glob matching and completion prefix matching. It
 * handles extended glob groups, repetition, bracket expressions, POSIX
 * character classes, active-character masks, and smart-case prefixes. The
 * shared pattern engine serves expansion, conditionals, completion, compgen,
 * and find from one source unit.
 */

#include "../Builtin.hpp"
#include "../CLI.hpp"
#include "../Errors.hpp"
#include "../Eval.hpp"
#include "../Koshkit.hpp"
#include "../Lexer.hpp"
#include "../Toiletline.hpp"
#include "../base/Containers.hpp"
#include "../base/Debug.hpp"
#include "../base/Trace.hpp"
#include "../platform/Platform.hpp"
#include "Utils.hpp"

namespace koshka {

namespace utils {

/* inspiration taken from https://github.com/tsoding/glob.h
 * This fragment is under MIT License (c) Alexey Kutepov <reximkut@gmail.com> */
namespace {

struct extglob_alternative
{
  StringView pattern;
  usize      mask_offset;
};

class ExtglobAlternatives
{
public:
  fn
  push(extglob_alternative alternative) throws -> void
  {
    if (m_inline_count < countof(m_inline)) {
      m_inline[m_inline_count++] = alternative;

      return;
    }

    m_overflow.push(alternative);
  }

  pure fn
  count() const wontthrow -> usize
  {
    return m_inline_count + m_overflow.count();
  }

  pure fn
  get_at(usize index) const wontthrow -> const extglob_alternative &
  {
    if (index < m_inline_count) return m_inline[index];

    return m_overflow[index - m_inline_count];
  }

private:
  extglob_alternative            m_inline[8]{};
  usize                          m_inline_count{0};
  ArrayList<extglob_alternative> m_overflow{heap_allocator()};
};

hot fn
extglob_active(const Bitset &mask, usize index) wontthrow -> bool
{
  return index < mask.count() ? mask[index] : true;
}

fn
extglob_opens_group(StringView    glob,
                    const Bitset &mask,
                    usize         mask_offset,
                    usize         index) wontthrow -> bool
{
  if (index + 1 >= glob.count()) return false;

  let const op = glob[index];

  if (op != '?' && op != '*' && op != '+' && op != '@' && op != '!') {
    return false;
  }

  return glob[index + 1] == '(' && extglob_active(mask, mask_offset + index) &&
         extglob_active(mask, mask_offset + index + 1);
}

pure fn
get_next_split(StringView str, usize position, glob_charset charset) wontthrow
    -> usize
{
  return position + charset_character_length(str, position, charset);
}

fn
get_bracket_span(StringView glob, const Bitset &mask, usize mask_offset)
    wontthrow
    -> usize
{
  let const do_is_close_at = [&](usize index) wontthrow -> bool {
    return glob[index] == ']' && extglob_active(mask, mask_offset + index);
  };

  usize scan = 1;

  if (scan < glob.count() && (glob[scan] == '!' || glob[scan] == '^') &&
      extglob_active(mask, mask_offset + scan))
  {
    scan++;
  }

  if (scan < glob.count() && do_is_close_at(scan)) {
    scan++;
  }

  while (scan < glob.count()) {
    if (scan + 1 < glob.count() && glob[scan] == '[' &&
        (glob[scan + 1] == ':' || glob[scan + 1] == '=' ||
         glob[scan + 1] == '.') &&
        extglob_active(mask, mask_offset + scan))
    {
      let const delimiter  = glob[scan + 1];
      usize     class_scan = scan + 2;

      while (class_scan + 1 < glob.count() &&
             !(glob[class_scan] == delimiter && glob[class_scan + 1] == ']') &&
             !do_is_close_at(class_scan))
      {
        class_scan++;
      }

      if (class_scan + 1 < glob.count() && glob[class_scan] == delimiter &&
          glob[class_scan + 1] == ']')
      {
        scan = class_scan + 2;
        continue;
      }
    }

    if (do_is_close_at(scan)) return scan + 1;
    scan++;
  }

  return 0;
}

fn
extglob_group_close(StringView    glob,
                    const Bitset &mask,
                    usize         mask_offset) wontthrow -> usize
{
  usize depth = 0;

  for (usize i = 1; i < glob.count(); i++) {
    if (!extglob_active(mask, mask_offset + i)) continue;

    if (glob[i] == '[') {
      let const span =
          get_bracket_span(glob.substring(i), mask, mask_offset + i);

      if (span != 0) i += span - 1;
    } else if (glob[i] == '(') {
      depth++;
    } else if (glob[i] == ')') {
      depth--;
      if (depth == 0) return i;
    }
  }

  return glob.count();
}

/* a nested group retries its contents on every split of its subject, so the
   answer for one position of the pattern and one slice of the subject is kept
   once a match takes this many steps. */
constexpr u64 EXTGLOB_MEMO_STEP_THRESHOLD = 4096;

constexpr usize EXTGLOB_MEMO_ENTRY_LIMIT = 256 * 1024;

struct extglob_search
{
  StringMap<bool> memo{heap_allocator()};
  u64             step_count{0};
};

struct extglob_memo_key
{
  usize       pattern_offset;
  usize       pattern_length;
  const char *subject_data;
  usize       subject_length;
  usize       repetition_tag;
};

fn
extglob_full_match(StringView      glob,
                   StringView      str,
                   const Bitset   &mask,
                   usize           mask_offset,
                   glob_charset    charset,
                   extglob_search &search) throws -> bool;

/* do_match() runs before memoization starts or when the memo has no answer
   for key. */
template <typename DoMatch>
fn
extglob_with_memo(extglob_search         &search,
                  const extglob_memo_key &key,
                  DoMatch               &&do_match) throws -> bool
{
  search.step_count++;
  if (search.step_count < EXTGLOB_MEMO_STEP_THRESHOLD) return do_match();

  let const key_text =
      StringView{reinterpret_cast<const char *>(&key), sizeof(key)};

  if (let const known = search.memo.find(key_text); known.has_value()) {
    return *known.value();
  }

  let const is_match = do_match();

  if (search.memo.count() >= EXTGLOB_MEMO_ENTRY_LIMIT) {
    LOG(Debug, "the extglob memo is full, so it starts again");
    search.memo.clear();
  }

  search.memo.set(key_text, is_match);

  return is_match;
}

fn
extglob_match_repetition_uncached(const ExtglobAlternatives &alternatives,
                                  StringView                 suffix,
                                  usize                      suffix_offset,
                                  StringView                 str,
                                  const Bitset              &mask,
                                  usize                      min_reps,
                                  glob_charset               charset,
                                  extglob_search            &search) throws
    -> bool;

fn
extglob_match_repetition(const ExtglobAlternatives &alternatives,
                         StringView                 suffix,
                         usize                      suffix_offset,
                         StringView                 str,
                         const Bitset              &mask,
                         usize                      min_reps,
                         glob_charset               charset,
                         extglob_search            &search) throws -> bool
{
  extglob_memo_key key{};

  key.pattern_offset = suffix_offset;
  key.pattern_length = suffix.count();
  key.subject_data   = str.data;
  key.subject_length = str.count();
  key.repetition_tag = min_reps + 1;

  return extglob_with_memo(search, key, [&]() throws -> bool {
    return extglob_match_repetition_uncached(alternatives, suffix,
                                             suffix_offset, str, mask, min_reps,
                                             charset, search);
  });
}

fn
extglob_match_repetition_uncached(const ExtglobAlternatives &alternatives,
                                  StringView                 suffix,
                                  usize                      suffix_offset,
                                  StringView                 str,
                                  const Bitset              &mask,
                                  usize                      min_reps,
                                  glob_charset               charset,
                                  extglob_search            &search) throws -> bool
{
  if (min_reps == 0 &&
      extglob_full_match(suffix, str, mask, suffix_offset, charset, search))
  {
    return true;
  }

  for (usize alternative_index = 0; alternative_index < alternatives.count();
       alternative_index++)
  {
    let const &alternative = alternatives.get_at(alternative_index);

    for (usize length = min_reps > 0 ? 0 : get_next_split(str, 0, charset);
         length <= str.count(); length = get_next_split(str, length, charset))
    {
      if (!extglob_full_match(alternative.pattern,
                              str.substring_of_length(0, length), mask,
                              alternative.mask_offset, charset, search))
        continue;

      const usize next_min = min_reps > 0 ? min_reps - 1 : 0;

      if (extglob_match_repetition(alternatives, suffix, suffix_offset,
                                   str.substring(length), mask, next_min,
                                   charset, search))
        return true;
    }
  }

  return false;
}

fn
extglob_full_match_uncached(StringView      glob,
                            StringView      str,
                            const Bitset   &mask,
                            usize           mask_offset,
                            glob_charset    charset,
                            extglob_search &search) throws -> bool;

fn
extglob_full_match(StringView      glob,
                   StringView      str,
                   const Bitset   &mask,
                   usize           mask_offset,
                   glob_charset    charset,
                   extglob_search &search) throws -> bool
{
  if (os::is_stack_nearly_exhausted()) {
    throw Error{"The pattern needs too many recursive steps to match"};
  }

  extglob_memo_key key{};

  key.pattern_offset = mask_offset;
  key.pattern_length = glob.count();
  key.subject_data   = str.data;
  key.subject_length = str.count();

  return extglob_with_memo(search, key, [&]() throws -> bool {
    return extglob_full_match_uncached(glob, str, mask, mask_offset, charset,
                                       search);
  });
}

fn
extglob_full_match_uncached(StringView      glob,
                            StringView      str,
                            const Bitset   &mask,
                            usize           mask_offset,
                            glob_charset    charset,
                            extglob_search &search) throws -> bool
{
  if (glob.is_empty()) return str.is_empty();

  let const is_active = extglob_active(mask, mask_offset);
  let const head      = glob[0];

  if (extglob_opens_group(glob, mask, mask_offset, 0)) {
    const usize close = extglob_group_close(glob, mask, mask_offset);

    if (close < glob.count()) {
      const StringView content        = glob.substring_of_length(2, close - 2);
      const usize      content_offset = mask_offset + 2;
      const StringView suffix         = glob.substring(close + 1);
      const usize      suffix_offset  = mask_offset + close + 1;

      let   alternatives = ExtglobAlternatives{};
      usize depth        = 0;
      usize start        = 0;

      for (usize i = 0; i <= content.count(); i++) {
        let const is_active_byte =
            i < content.count() && extglob_active(mask, content_offset + i);
        let const is_boundary =
            i == content.count() ||
            (is_active_byte && content[i] == '|' && depth == 0);

        if (is_boundary) {
          alternatives.push({content.substring_of_length(start, i - start),
                             content_offset + start});
          start = i + 1;
        } else if (is_active_byte && content[i] == '[') {
          let const span =
              get_bracket_span(content.substring(i), mask, content_offset + i);

          if (span != 0) i += span - 1;
        } else if (is_active_byte && content[i] == '(') {
          depth++;
        } else if (is_active_byte && content[i] == ')') {
          depth--;
        }
      }

      switch (head) {
      case '*':
        return extglob_match_repetition(alternatives, suffix, suffix_offset,
                                        str, mask, 0, charset, search);
      case '+':
        return extglob_match_repetition(alternatives, suffix, suffix_offset,
                                        str, mask, 1, charset, search);
      case '?':
      case '@':
        for (usize alternative_index = 0;
             alternative_index < alternatives.count(); alternative_index++)
        {
          let const &alternative = alternatives.get_at(alternative_index);

          for (usize length = 0; length <= str.count();
               length       = get_next_split(str, length, charset))
          {
            if (extglob_full_match(alternative.pattern,
                                   str.substring_of_length(0, length), mask,
                                   alternative.mask_offset, charset, search) &&
                extglob_full_match(suffix, str.substring(length), mask,
                                   suffix_offset, charset, search))
            {
              return true;
            }
          }
        }

        return head == '?' &&
               extglob_full_match(suffix, str, mask, suffix_offset, charset,
                                  search);
      case '!':
        /* e.g. glob = "!(a)b", str = "ab", mask_offset = 0, and all bytes
           are active. the alternative is "a" at offset 2, and suffix is "b"
           at offset 4.
           length 0 rejects the suffix against "ab". length 1 matches the
           forbidden prefix "a". length 2 rejects the suffix against "".
           the result is false. */
        for (usize length = 0; length <= str.count();
             length       = get_next_split(str, length, charset))
        {
          bool has_matching_alternative = false;

          for (usize alternative_index = 0;
               alternative_index < alternatives.count(); alternative_index++)
          {
            let const &alternative = alternatives.get_at(alternative_index);

            if (extglob_full_match(alternative.pattern,
                                   str.substring_of_length(0, length), mask,
                                   alternative.mask_offset, charset, search))
            {
              has_matching_alternative = true;
              break;
            }
          }

          if (!has_matching_alternative &&
              extglob_full_match(suffix, str.substring(length), mask,
                                 suffix_offset, charset, search))
          {
            return true;
          }
        }

        return false;
      default: break;
      }
    }
  }

  if (is_active && head == '*') {
    for (usize eaten = 0; eaten <= str.count();
         eaten       = get_next_split(str, eaten, charset))
    {
      if (extglob_full_match(glob.substring(1), str.substring(eaten), mask,
                             mask_offset + 1, charset, search))
        return true;
    }

    return false;
  }

  if (str.is_empty()) return false;

  /* at this point: glob and str are non-empty, so head is glob[0] and str[0]
     is valid. */
  if (is_active && head == '?') {
    return extglob_full_match(glob.substring(1),
                              str.substring(get_next_split(str, 0, charset)),
                              mask, mask_offset + 1, charset, search);
  }

  if (is_active && head == '[') {
    let const span = get_bracket_span(glob, mask, mask_offset);

    if (span != 0) {
      let const character_length = get_next_split(str, 0, charset);
      let const did_class_match =
          glob_matches(glob.substring_of_length(0, span),
                       str.substring_of_length(0, character_length), mask,
                       mask_offset, extglob_mode::Disabled, charset);

      if (!did_class_match) return false;

      return extglob_full_match(glob.substring(span),
                                str.substring(character_length), mask,
                                mask_offset + span, charset, search);
    }
  }

  if (str[0] != head) return false;

  usize literal_byte_count = 1;

  while (literal_byte_count < glob.count() &&
         literal_byte_count < str.count() &&
         !extglob_active(mask, mask_offset + literal_byte_count) &&
         glob[literal_byte_count] == str[literal_byte_count])
  {
    literal_byte_count++;
  }

  return extglob_full_match(glob.substring(literal_byte_count),
                            str.substring(literal_byte_count), mask,
                            mask_offset + literal_byte_count, charset, search);
}

using posix_class_test = bool (*)(u8 byte);

constexpr static_string_entry<posix_class_test> POSIX_CLASS_ENTRIES[] = {
    {SSK("alnum"),  [](u8 byte) { return isalnum(byte) != 0; } },
    {SSK("alpha"),  [](u8 byte) { return isalpha(byte) != 0; } },
    {SSK("blank"),  [](u8 byte) { return isblank(byte) != 0; } },
    {SSK("cntrl"),  [](u8 byte) { return iscntrl(byte) != 0; } },
    {SSK("digit"),  [](u8 byte) { return isdigit(byte) != 0; } },
    {SSK("graph"),  [](u8 byte) { return isgraph(byte) != 0; } },
    {SSK("lower"),  [](u8 byte) { return islower(byte) != 0; } },
    {SSK("print"),  [](u8 byte) { return isprint(byte) != 0; } },
    {SSK("punct"),  [](u8 byte) { return ispunct(byte) != 0; } },
    {SSK("space"),  [](u8 byte) { return isspace(byte) != 0; } },
    {SSK("upper"),  [](u8 byte) { return isupper(byte) != 0; } },
    {SSK("xdigit"), [](u8 byte) { return isxdigit(byte) != 0; }},
};

constexpr StaticStringMap POSIX_CLASSES{POSIX_CLASS_ENTRIES};

fn
byte_is_in_posix_class(StringView class_name, u8 byte) throws -> bool
{
  if (const Maybe<posix_class_test> test = POSIX_CLASSES.find(class_name);
      test.has_value())
    return (*test)(byte);

  return false;
}

} /* namespace */

pure fn
token_has_uppercase(StringView token) wontthrow -> bool
{
  for (usize position = 0; position < token.length; position++)
    if (token[position] >= 'A' && token[position] <= 'Z') {
      return true;
    }

  return false;
}

pure fn
smart_case_prefix_matches(StringView candidate,
                          StringView prefix,
                          bool       is_prefix_case_sensitive) wontthrow -> bool
{
  if (candidate.starts_with(prefix)) return true;

  if (is_prefix_case_sensitive || candidate.length < prefix.length) {
    return false;
  }

  /* at this point: candidate does not start with prefix, prefix may match
     without case, and candidate is at least prefix.length bytes long. */
  for (usize position = 0; position < prefix.length; position++)
    if (ascii_to_lower(candidate[position]) != ascii_to_lower(prefix[position]))
      return false;

  return true;
}

pure fn
smart_case_prefix_matches(StringView candidate, StringView prefix) wontthrow
    -> bool
{
  if (candidate.starts_with(prefix)) return true;

  return smart_case_prefix_matches(candidate, prefix,
                                   token_has_uppercase(prefix));
}

struct locale_availability_entry
{
  char name[48];
  u8   name_byte_count;
  bool is_available;
};

/* memory: none. the cache is static thread_local storage of four entries.
   time:   O(4) per call on a hit. a miss calls os::locale_is_available() and
           replaces one entry in round-robin order. a locale_name of 48 or more
           bytes skips the cache. */
static fn
locale_is_installed(StringView locale_name) wontthrow -> bool
{
  constexpr usize                               CACHE_ENTRY_COUNT = 4;
  static thread_local locale_availability_entry cache[CACHE_ENTRY_COUNT]{};
  static thread_local usize                     next_slot = 0;

  if (locale_name.length >= sizeof(cache[0].name)) {
    return os::locale_is_available(locale_name);
  }

  for (let const &entry : cache) {
    if (entry.name_byte_count == locale_name.length &&
        memcmp(entry.name, locale_name.data, locale_name.length) == 0)
    {
      return entry.is_available;
    }
  }

  /* at this point: locale_name is shorter than 48 bytes and no cache entry
     holds it, so cache[next_slot] is the entry to overwrite. */
  let &slot = cache[next_slot];

  next_slot = (next_slot + 1) % CACHE_ENTRY_COUNT;
  memcpy(slot.name, locale_name.data, locale_name.length);
  slot.name_byte_count = static_cast<u8>(locale_name.length);
  slot.is_available    = os::locale_is_available(locale_name);

  return slot.is_available;
}

static fn
locale_codeset_is_utf8(StringView locale_name) wontthrow -> bool
{
  let const dot = locale_name.find_character('.');

  if (!dot.has_value()) return false;

  usize end = *dot + 1;

  while (end < locale_name.length && locale_name[end] != '@') {
    end++;
  }

  let const codeset = locale_name.substring_of_length(*dot + 1, end - *dot - 1);

  if (codeset.length == 4) {
    return ascii_to_lower(codeset[0]) == 'u' &&
           ascii_to_lower(codeset[1]) == 't' &&
           ascii_to_lower(codeset[2]) == 'f' && codeset[3] == '8';
  }

  return codeset.length == 5 && ascii_to_lower(codeset[0]) == 'u' &&
         ascii_to_lower(codeset[1]) == 't' &&
         ascii_to_lower(codeset[2]) == 'f' && codeset[3] == '-' &&
         codeset[4] == '8';
}

fn
locale_name_is_utf8(StringView locale_name) wontthrow -> bool
{
  if (!locale_codeset_is_utf8(locale_name)) return false;
  if (locale_name == "C.UTF-8" || locale_name == "C.utf8") {
    return true;
  }

  /* at this point: locale_name has a UTF-8 codeset, and it is neither
     C.UTF-8 nor C.utf8. locale_is_installed() decides the result. */
  return locale_is_installed(locale_name);
}

fn
locale_name_is_usable(StringView locale_name) wontthrow -> bool
{
  if (locale_name == "C" || locale_name == "POSIX" ||
      locale_name == "C.UTF-8" || locale_name == "C.utf8")
  {
    return true;
  }

  return locale_is_installed(locale_name);
}

pure fn
utf8_character_length(StringView text, usize position) wontthrow -> usize
{
  if (static_cast<u8>(text[position]) < 0x80) return 1;

  return decode_utf8(text, position, 0xfffd).length;
}

/* memory: when charset is not glob_charset::Utf8, to_lower_ascii() allocates
           the result. otherwise result uses allocator, and the returned String
           frees it. each multibyte code point makes one temporary folded
           String, freed at the end of its iteration.
   time:   O(text.length) for the decode loop, plus one
           os::code_point_to_lower() call per multibyte code point. */
fn
lowercase_for_glob(StringView   text,
                   glob_charset charset,
                   Allocator    allocator) throws -> String
{
  if (charset != glob_charset::Utf8) return text.to_lower_ascii(allocator);

  let result = String{allocator};

  result.reserve(text.length);

  usize position = 0;

  while (position < text.length) {
    let const decoded  = decode_utf8(text, position, 0xfffd);
    let const original = text.substring_of_length(position, decoded.length);

    position += decoded.length;

    if (decoded.length == 1) {
      let const byte = original[0];

      result.push(byte >= 'A' && byte <= 'Z' ? static_cast<char>(byte + 32)
                                             : byte);
      continue;
    }

    let folded = String{allocator};

    append_utf8(folded, os::code_point_to_lower(decoded.value));
    /* glob_matches() indexes glob_active by byte offset, so a fold that alters
       the byte length keeps the original bytes. */
    result.append(folded.length() == decoded.length ? folded.view() : original);
  }

  return result;
}

pure fn
utf8_character_count(StringView text) wontthrow -> usize
{
  usize character_count = 0;

  for (usize position = 0; position < text.length; character_count++) {
    position += utf8_character_length(text, position);
  }

  return character_count;
}

hot static fn
basic_glob_matches(StringView    glob,
                   StringView    str,
                   const Bitset *glob_active,
                   usize         mask_offset,
                   glob_charset  charset,
                   bool          should_fold_ascii) throws -> bool
{
  let const is_utf8 = charset == glob_charset::Utf8;

  let const do_is_active = [&](usize i) wontthrow -> bool {
    return glob_active == nullptr || (*glob_active)[mask_offset + i];
  };
  let const do_subject_byte = [&](usize i) wontthrow -> char {
    return should_fold_ascii ? ascii_to_lower(str[i]) : str[i];
  };

  usize s                    = 0;
  usize g                    = 0;
  usize star_glob_position   = static_cast<usize>(-1);
  usize star_string_position = 0;

  while (s < str.count()) {
    if (g >= glob.count()) goto retry_star;
    ASSERT(g < glob.count() && s < str.count());

    if (!do_is_active(g)) {
      if (glob[g] != do_subject_byte(s)) goto retry_star;
      g++;
      s++;
      continue;
    }

    switch (glob[g]) {
    case '?': {
      g++;
      s += is_utf8 ? utf8_character_length(str, s) : 1;
    } break;

    case '*': {
      while (g < glob.count() && glob[g] == '*' && do_is_active(g)) {
        g++;
      }

      if (g >= glob.count()) return true;

      if (glob[g] != '*' && glob[g] != '?' && glob[g] != '[') {
        let const suffix_length  = glob.length - g;
        usize     literal_length = 1;

        for (; literal_length < suffix_length; literal_length++) {
          let const position = g + literal_length;
          let const byte     = glob[position];
          if ((byte == '*' || byte == '?' || byte == '[') &&
              do_is_active(position))
          {
            break;
          }
        }

        if (literal_length == suffix_length) {
          if (suffix_length > str.length - s) return false;

          let const suffix_position = str.length - suffix_length;
          if (!is_utf8 ||
              (static_cast<u8>(str[suffix_position]) & 0xc0) != 0x80)
          {
            let const suffix = glob.substring(g);
            return should_fold_ascii
                       ? ends_with_ascii_ignoring_case(str, suffix)
                       : str.substring(suffix_position) == suffix;
          }
        }
      }

      star_glob_position   = g;
      star_string_position = s;
    } break;

    case '[': {
      bool is_matched    = false;
      bool should_negate = false;

      /* clang-format off */
#define GLOB_GROUP_ERR()                                                       \
  throw ErrorWithLocationAndDetails{                                           \
      {0, 0},                               \
      "The '[' group in the glob pattern has no closing ']'",                  \
      {0, 1},                                                \
      "expected ] here"                                                        \
  };
      /* clang-format on */

      let const do_is_close_at = [&](usize index) wontthrow -> bool {
        return glob[index] == ']' && do_is_active(index);
      };

      let const do_get_character_at =
          [&](StringView view, usize index) wontthrow -> decoded_codepoint {
        let const byte = static_cast<u8>(view[index]);

        if (!is_utf8 || byte < 0x80) {
          return {byte, 1};
        }

        let const decoded = decode_utf8(view, index, 0xfffd);

        if (decoded.value == 0xfffd && decoded.length == 1) {
          return {0x110000u + byte, 1};
        }

        return decoded;
      };

      let const subject = do_get_character_at(str, s);
      let const literal =
          should_fold_ascii && subject.value < 0x80
              ? static_cast<u32>(static_cast<u8>(do_subject_byte(s)))
              : subject.value;

      let const do_get_class_end_past =
          [&](usize index) wontthrow -> Maybe<usize> {
        if (index + 1 >= glob.count() || glob[index] != '[' ||
            (glob[index + 1] != ':' && glob[index + 1] != '=' &&
             glob[index + 1] != '.') ||
            !do_is_active(index))
        {
          return None;
        }

        let const delimiter = glob[index + 1];

        for (usize scan = index + 2; scan + 1 < glob.count(); scan++) {
          if (glob[scan] == delimiter && glob[scan + 1] == ']') {
            return scan + 2;
          }
          if (glob[scan] == ']' && do_is_active(scan)) {
            return None;
          }
        }

        return None;
      };

      usize close_scan = g + 1;

      if (close_scan < glob.count() &&
          (glob[close_scan] == '!' || glob[close_scan] == '^') &&
          do_is_active(close_scan))
      {
        close_scan++;
      }

      if (close_scan < glob.count() && do_is_close_at(close_scan)) {
        close_scan++;
      }

      bool has_closing_bracket = false;

      while (close_scan < glob.count()) {
        if (Maybe<usize> past_class = do_get_class_end_past(close_scan);
            past_class.has_value())
        {
          close_scan = *past_class;
          continue;
        }

        if (do_is_close_at(close_scan)) {
          has_closing_bracket = true;
          break;
        }

        close_scan++;
      }

      if (!has_closing_bracket) {
        if (glob[g] != do_subject_byte(s)) goto retry_star;
        g++;
        s++;
        break;
      }

      g++;
      if (g >= glob.count()) GLOB_GROUP_ERR();

      if ((glob[g] == '!' || glob[g] == '^') && do_is_active(g)) {
        g++;
        should_negate = true;

        if (g >= glob.count()) GLOB_GROUP_ERR();
      }

      bool is_first_member = true;

      /* the character inside [=a=] or [.a.], with the length of the whole
         element. a longer element counts as no character. */
      let const do_get_element_at =
          [&](usize index) wontthrow -> decoded_codepoint {
        if (let const past_element = do_get_class_end_past(index);
            past_element.has_value() && glob[index + 1] != ':')
        {
          let const element_length = *past_element - index;
          let const inner_length   = element_length - 4;

          if (inner_length != 0) {
            let const inner = do_get_character_at(glob, index + 2);

            if (inner.length == inner_length) {
              return {inner.value, element_length};
            }
          }

          return {0x7fffffffu, element_length};
        }

        return do_get_character_at(glob, index);
      };

      while (g < glob.count() && (is_first_member || !do_is_close_at(g))) {
        if (Maybe<usize> past_class = do_get_class_end_past(g);
            past_class.has_value() && glob[g + 1] == ':')
        {
          let const class_name =
              glob.substring_of_length(g + 2, *past_class - g - 4);

          is_matched |=
              (!is_utf8 || subject.value < 0x80)
                  ? byte_is_in_posix_class(class_name,
                                           static_cast<u8>(subject.value))
                  : subject.value < 0x110000 &&
                        os::code_point_is_in_class(class_name, subject.value);
          g               = *past_class;
          is_first_member = false;
          continue;
        }

        let const lower      = do_get_element_at(g);
        let const range_dash = g + lower.length;
        let const is_upper_named_class =
            range_dash + 2 < glob.count() &&
            do_get_class_end_past(range_dash + 1).has_value() &&
            glob[range_dash + 2] == ':';

        if (range_dash + 1 < glob.count() && glob[range_dash] == '-' &&
            do_is_active(range_dash) && !do_is_close_at(range_dash + 1) &&
            !is_upper_named_class)
        {
          let const upper = do_get_element_at(range_dash + 1);

          is_matched |=
              lower.value <= subject.value && subject.value <= upper.value;
          if (should_fold_ascii && literal >= 'a' && literal <= 'z') {
            let const alternate = subject.value ^ 0x20u;
            is_matched |= lower.value <= alternate && alternate <= upper.value;
          }
          g = range_dash + 1 + upper.length;
        } else {
          is_matched |= lower.value == literal;
          g += lower.length;
        }

        is_first_member = false;
      }

      if (g >= glob.count() || !do_is_close_at(g)) {
        GLOB_GROUP_ERR();
      }

      if (should_negate) is_matched = !is_matched;
      if (!is_matched) goto retry_star;

      g++;
      s += subject.length;
    } break;

    default:
      if (glob[g] != do_subject_byte(s)) goto retry_star;
      g++;
      s++;
    }

    continue;

retry_star:
    if (star_glob_position == static_cast<usize>(-1) ||
        star_string_position >= str.count())
    {
      return false;
    }

    star_string_position +=
        is_utf8 ? utf8_character_length(str, star_string_position) : 1;
    s = star_string_position;
    g = star_glob_position;
  }

  if (s < str.count()) return false;

  while (g < glob.count() && glob[g] == '*' && do_is_active(g)) {
    g++;
  }

  return g >= glob.count();
}

hot fn
glob_matches(StringView    glob,
             StringView    str,
             const Bitset &glob_active,
             usize         mask_offset,
             extglob_mode  mode,
             glob_charset  charset) throws -> bool
{
  if (mode == extglob_mode::Enabled) {
    for (usize i = 0; i + 1 < glob.count(); i++) {
      if (extglob_opens_group(glob, glob_active, mask_offset, i)) {
        extglob_search search{};
        return extglob_full_match(glob, str, glob_active, mask_offset, charset,
                                  search);
      }
    }
  }
  return basic_glob_matches(glob, str, &glob_active, mask_offset, charset,
                            false);
}

hot fn
raw_glob_matches(StringView glob,
                 StringView str,
                 bool       is_case_sensitive) throws -> bool
{
  return basic_glob_matches(glob, str, nullptr, 0, glob_charset::Utf8,
                            !is_case_sensitive);
}

} /* namespace utils */

} /* namespace koshka */
