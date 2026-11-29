/*
 *    This file is a part of the Koshka shell, (c) toiletbril, 2026
 *    See the top-level LICENSE file for the licensing information.
 *
 * This file implements integer, floating-point, duration, and time-report
 * conversion together with source line indexing, tilde-prefix expansion, and
 * ANSI C quoting. These allocation-light text transformations remain separate
 * from process, filesystem-input, glob, and command-resolution helpers.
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

static pure fn
saturate_signed_magnitude(u64  magnitude,
                          bool is_negative,
                          bool has_overflowed) wontthrow -> i64
{
  if (is_negative) {
    if (has_overflowed || magnitude > static_cast<u64>(INT64_MAX) + 1) {
      return INT64_MIN;
    }

    return static_cast<i64>(~magnitude + 1u);
  }

  if (has_overflowed || magnitude > static_cast<u64>(INT64_MAX)) {
    return INT64_MAX;
  }

  return static_cast<i64>(magnitude);
}

fn
int_to_text_into(i64 value, char *buffer, usize buffer_byte_count) wontthrow
    -> StringView
{
  ASSERT(buffer_byte_count >= 21,
         "the buffer must hold a sign and twenty digits");
  let const is_negative = value < 0;
  u64       magnitude =
      is_negative ? ~static_cast<u64>(value) + 1 : static_cast<u64>(value);
  usize offset = buffer_byte_count;

  do {
    buffer[--offset] = static_cast<char>('0' + magnitude % 10);
    magnitude /= 10;
  } while (magnitude > 0);

  if (is_negative) buffer[--offset] = '-';

  return StringView{buffer + offset, buffer_byte_count - offset};
}

fn
uint_to_text_into(u64 value, char *buffer, usize buffer_byte_count) wontthrow
    -> StringView
{
  ASSERT(buffer_byte_count >= 20, "the buffer must hold twenty digits");
  usize offset = buffer_byte_count;

  do {
    buffer[--offset] = static_cast<char>('0' + value % 10);
    value /= 10;
  } while (value > 0);

  return StringView{buffer + offset, buffer_byte_count - offset};
}

fn
format_minutes_seconds(double seconds, i32 decimal_count) throws
    -> String
{
  if (seconds < 0.0) seconds = 0.0;

  char buffer[64];

  /* round before splitting, so 59.9996 with three decimals gives 1m0.000s. */
  snprintf(buffer, sizeof(buffer), "%.*f", static_cast<int>(decimal_count),
           seconds);

  let const    rounded_seconds = ::strtod(buffer, nullptr);
  const i64    minutes         = static_cast<i64>(rounded_seconds) / 60;
  const double remainder = rounded_seconds - static_cast<double>(minutes * 60);

  snprintf(buffer, sizeof(buffer), "%ldm%.*fs", static_cast<long>(minutes),
           static_cast<int>(decimal_count), remainder);

  return String{heap_allocator(), buffer};
}

fn
format_duration_nanoseconds(u64 nanoseconds, Allocator allocator) throws
    -> String
{
  if (nanoseconds < 1000) {
    let result = String::from(nanoseconds, allocator);

    result += "ns";

    return result;
  }

  u64        divisor = 100;
  StringView suffix  = "us";

  if (nanoseconds >= 1000000000) {
    divisor = 100000000;
    suffix  = "s";
  } else if (nanoseconds >= 1000000) {
    divisor = 100000;
    suffix  = "ms";
  }

  let const tenths = nanoseconds / divisor;
  let       result = String::from(tenths / 10, allocator);

  result += ".";
  result.push(static_cast<char>('0' + tenths % 10));
  result += suffix;

  return result;
}

static fn
format_time_report_posix(double real_seconds,
                         double user_seconds,
                         double system_seconds) throws -> String
{
  char buffer[64];
  let  report = String{heap_allocator()};

  snprintf(buffer, sizeof(buffer), "real %.2f\n",
           real_seconds < 0.0 ? 0.0 : real_seconds);
  report += buffer;
  snprintf(buffer, sizeof(buffer), "user %.2f\n",
           user_seconds < 0.0 ? 0.0 : user_seconds);
  report += buffer;
  snprintf(buffer, sizeof(buffer), "sys %.2f\n",
           system_seconds < 0.0 ? 0.0 : system_seconds);
  report += buffer;

  return report;
}

static fn
format_time_report_bash(double real_seconds,
                        double user_seconds,
                        double system_seconds) throws -> String
{
  let report = String{heap_allocator()};

  report += "\nreal\t" + format_minutes_seconds(real_seconds) + "\n";
  report += "user\t" + format_minutes_seconds(user_seconds) + "\n";
  report += "sys\t" + format_minutes_seconds(system_seconds) + "\n";

  return report;
}

static fn
format_time_report_pretty(double real_seconds,
                          double user_seconds,
                          double system_seconds) throws -> String
{
  const double cpu_percent =
      real_seconds > 0.0
          ? (user_seconds + system_seconds) / real_seconds * 100.0
          : 0.0;
  char buffer[64];
  let  report = String{heap_allocator()};

  report += "\n";
  report += "  real   " + format_minutes_seconds(real_seconds) + "\n";
  report += "  user   " + format_minutes_seconds(user_seconds) + "\n";
  report += "  sys    " + format_minutes_seconds(system_seconds) + "\n";
  snprintf(buffer, sizeof(buffer), "  cpu    %.0f%%\n", cpu_percent);
  report += buffer;

  return report;
}

static fn
format_time_report_custom(StringView format,
                          double     real_seconds,
                          double     user_seconds,
                          double     system_seconds) throws -> String
{
  let report = String{heap_allocator()};

  for (usize i = 0; i < format.length; i++) {
    if (format[i] != '%') {
      report.push(format[i]);
      continue;
    }

    i++;
    if (i >= format.length) {
      report.push('%');
      break;
    }

    if (format[i] == '%') {
      report.push('%');
      continue;
    }

    usize precision = 3;

    if (format[i] >= '0' && format[i] <= '9') {
      precision = static_cast<usize>(format[i] - '0');
      if (precision > 6) precision = 6;
      i++;
    }

    bool is_long_format = false;

    if (i < format.length && format[i] == 'l') {
      is_long_format = true;
      i++;
    }

    if (i >= format.length) {
      report.push('%');
      break;
    }

    char      buffer[64];
    let const code = format[i];

    double value = 0.0;

    switch (code) {
    case 'R': value = real_seconds; break;
    case 'U': value = user_seconds; break;
    case 'S': value = system_seconds; break;

    case 'P': {
      const double cpu_percent =
          real_seconds > 0.0
              ? (user_seconds + system_seconds) / real_seconds * 100.0
              : 0.0;

      snprintf(buffer, sizeof(buffer), "%.2f", cpu_percent);
      report += buffer;
      continue;
    }

    default:
      report.push('%');
      report.push(code);
      continue;
    }

    if (value < 0.0) value = 0.0;

    if (is_long_format) {
      report +=
          format_minutes_seconds(value, static_cast<i32>(precision)).view();
    } else {
      snprintf(buffer, sizeof(buffer), "%.*f", static_cast<int>(precision),
               value);
      report += buffer;
    }
  }

  report.push('\n');

  return report;
}

fn
format_time_report(const Maybe<String> &time_format,
                   double               real_seconds,
                   double               user_seconds,
                   double               system_seconds,
                   u64                  peak_rss_byte_count,
                   time_report_layout   layout,
                   time_report_rss      rss) throws -> String
{
  let       report = String{heap_allocator()};
  let const should_use_pretty_format =
      layout == time_report_layout::Rich && !time_format.has_value();

  if (layout == time_report_layout::Posix) {
    report =
        format_time_report_posix(real_seconds, user_seconds, system_seconds);
  } else if (time_format.has_value()) {
    if (!time_format->is_empty()) {
      report = format_time_report_custom(time_format->view(), real_seconds,
                                         user_seconds, system_seconds);
    }
  } else if (layout == time_report_layout::Bash) {
    report =
        format_time_report_bash(real_seconds, user_seconds, system_seconds);
  } else {
    report =
        format_time_report_pretty(real_seconds, user_seconds, system_seconds);
  }

  if (rss == time_report_rss::Include ||
      (should_use_pretty_format && peak_rss_byte_count > 0))
  {
    switch (layout) {
    case time_report_layout::Bash:  report += "rss\t"; break;
    case time_report_layout::Posix: report += "rss "; break;
    case time_report_layout::Rich:  report += "  rss    "; break;
    }

    report += koshkit::format_human_size(peak_rss_byte_count, heap_allocator());
    report += "\n";
  }

  return report;
}

class LineNumberCache
{
public:
  fn
  locate(StringView source, usize position) throws
      -> source_line_position
  {
    let &indexed_source = indexed_source_for(source);

    indexed_source.set_last_use_tick(++m_use_tick);

    return indexed_source.locate(position);
  }

  fn
  invalidate_for(StringView source) wontthrow -> void
  {
    for (let &indexed_source : m_indexed_sources)
      indexed_source.invalidate_for(source);
  }

private:
  struct NewlineOffsetComparator
  {
    pure fn
    operator()(usize left, usize right) const wontthrow -> bool
    {
      return left < right;
    }
  };

  class IndexedSource
  {
  public:
    IndexedSource()
        : m_newline_offsets(heap_allocator(), NewlineOffsetComparator{})
    {}

    pure fn
    is_built_for(StringView source) const wontthrow -> bool
    {
      return m_source_data == source.data && m_source_length == source.count();
    }

    /* memory: m_newline_offsets keeps the capacity it grows to after
               invalidate(). the thread_local cache frees it when its thread
               exits.
       time:   O(source length), with O(1) work per newline. */
    fn
    build_for(StringView source) throws -> void
    {
      invalidate();

      let const indexable_length =
          source.count() < UINT32_MAX ? source.count() : usize{UINT32_MAX};
      let const indexable = source.substring_of_length(0, indexable_length);

      usize scan_position = 0;

      while (scan_position < indexable_length) {
        let const remaining = indexable.substring(scan_position);
        let const newline   = remaining.find_character('\n');

        if (!newline.has_value()) break;
        m_newline_offsets.push_in_order(
            static_cast<u32>(scan_position + *newline));
        scan_position += *newline + 1;
      }

      m_source_data   = source.data;
      m_source_length = source.count();
    }

    fn
    invalidate() wontthrow -> void
    {
      m_source_data   = nullptr;
      m_source_length = 0;
      m_newline_offsets.clear();
      m_last_use_tick = 0;
    }

    fn
    invalidate_for(StringView source) wontthrow -> void
    {
      if (m_source_data == nullptr || source.data == nullptr) {
        return;
      }

      let const cached_address = reinterpret_cast<usize>(m_source_data);
      let const source_address = reinterpret_cast<usize>(source.data);

      if (cached_address < source_address) return;

      let const offset = cached_address - source_address;

      if (offset > source.length || m_source_length > source.length - offset) {
        return;
      }

      /* at this point: m_source_data and source.data are non-null, and
         the cached range lies inside source, so invalidate() drops it. */
      invalidate();
    }

    pure fn
    locate(usize position) const wontthrow -> source_line_position
    {
      let const low = m_newline_offsets.lower_bound(position);

      const usize line_start = low == 0 ? 0 : m_newline_offsets[low - 1] + 1;
      const usize line_end   = low == m_newline_offsets.count()
                                   ? m_source_length
                                   : m_newline_offsets[low];

      return source_line_position{low, line_start, line_end};
    }

    pure fn
    get_last_use_tick() const wontthrow -> u64
    {
      return m_last_use_tick;
    }

    fn
    set_last_use_tick(u64 tick) wontthrow -> void
    {
      m_last_use_tick = tick;
    }

  private:
    const char                                   *m_source_data{nullptr};
    usize                                         m_source_length{0};
    SortedArrayList<u32, NewlineOffsetComparator> m_newline_offsets;
    u64                                           m_last_use_tick{0};
  };

  fn
  indexed_source_for(StringView source) throws -> IndexedSource &
  {
    let *least_recent = &m_indexed_sources[0];

    for (let &indexed_source : m_indexed_sources) {
      if (indexed_source.is_built_for(source)) return indexed_source;
      if (indexed_source.get_last_use_tick() <
          least_recent->get_last_use_tick())
      {
        least_recent = &indexed_source;
      }
    }

    least_recent->build_for(source);

    return *least_recent;
  }

  static constexpr usize INDEXED_SOURCE_COUNT = 4;

  IndexedSource m_indexed_sources[INDEXED_SOURCE_COUNT];
  u64           m_use_tick{0};
};

static thread_local LineNumberCache LINE_NUMBER_CACHE{};

fn
source_line_position_at(StringView source, usize position) throws
    -> source_line_position
{
  return LINE_NUMBER_CACHE.locate(source, position);
}

fn
line_number_at(StringView source, usize position) throws -> usize
{
  return source_line_position_at(source, position).line_number + 1;
}

fn
invalidate_line_number_cache_for(StringView source) wontthrow -> void
{
  LINE_NUMBER_CACHE.invalidate_for(source);
}

static fn
skip_ascii_whitespace(StringView text, usize &offset) wontthrow -> void
{
  while (offset < text.length && is_ascii_whitespace(text.data[offset])) {
    offset++;
  }
}

struct parsed_integer_magnitude
{
  u64  magnitude;
  bool is_negative;
  bool has_overflowed;
};

static fn
parse_magnitude_in_base(StringView text, int_base base) throws
    -> ErrorOr<parsed_integer_magnitude>;

fn
parse_decimal_i64(StringView text, bool *is_out_of_range) throws
    -> ErrorOr<i64>
{
  return parse_integer_in_base(text, is_out_of_range, int_base::decimal);
}

fn
parse_decimal_u64(StringView text) throws -> ErrorOr<u64>
{
  return parse_integer_in_base_u64(text, int_base::decimal);
}

fn
parse_decimal_f64(const String &text) throws -> ErrorOr<f64>
{
  let const start = text.c_str();
  char     *end   = nullptr;

  errno = 0;

  let const parsed_value = ::strtold(start, &end);

  if (end == start || end != start + text.length()) {
    return Error{"invalid number"};
  }

  let digits = start;

  while (is_ascii_whitespace(*digits)) {
    digits++;
  }

  if (*digits == '+' || *digits == '-') {
    digits++;
  }

  if (digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X')) {
    return Error{"invalid number"};
  }

  let const magnitude = __builtin_fabsl(parsed_value);

  if (errno == ERANGE &&
      (magnitude == 0.0L || !__builtin_isfinite(parsed_value)))
  {
    return Error{"number value out of range"};
  }

  if (__builtin_isfinite(parsed_value) &&
      magnitude > static_cast<long double>(__DBL_MAX__))
  {
    return Error{"number value out of range"};
  }

  let const narrowed_value = static_cast<f64>(parsed_value);

  if (parsed_value != 0.0L && narrowed_value == 0.0) {
    return Error{"number value out of range"};
  }

  /* at this point: strtold() consumed all of text, text has no hex prefix
     after its sign, and narrowed_value is zero only if parsed_value is zero. */
  return narrowed_value;
}

fn
format_f64(f64 value, Allocator allocator) throws -> String
{
  char      buffer[32];
  let const length = ::snprintf(buffer, sizeof(buffer), "%.17g", value);

  if (length < 0 || static_cast<usize>(length) >= sizeof(buffer)) {
    return String{allocator};
  }

  /* at this point: buffer holds length bytes of the %.17g text. */

  return String{
      allocator, StringView{buffer, static_cast<usize>(length)}
  };
}

fn
parse_timeout_seconds_to_nanos(StringView text) throws -> ErrorOr<i64>
{
  usize offset = 0;

  skip_ascii_whitespace(text, offset);

  u64  whole_seconds  = 0;
  bool has_overflowed = false;
  bool has_digits     = false;

  /* e.g. text = "1.2345678909" */

  while (offset < text.length && text.data[offset] >= '0' &&
         text.data[offset] <= '9')
  {
    let const digit = static_cast<u64>(text.data[offset] - '0');

    if (whole_seconds > (UINT64_MAX - digit) / 10)
      has_overflowed = true;
    else
      whole_seconds = whole_seconds * 10 + digit;
    has_digits = true;
    offset++;
  }
  /* -> whole_seconds = 1 */

  i64 fractional_nanos = 0;

  if (offset < text.length && text.data[offset] == '.') {
    offset++;
    i64 digit_scale = 100'000'000;

    while (offset < text.length && text.data[offset] >= '0' &&
           text.data[offset] <= '9')
    {
      fractional_nanos += (text.data[offset] - '0') * digit_scale;
      /* -> after nine digits fractional_nanos = 234567890 */
      digit_scale /= 10;
      /* -> digit_scale = 0 after nine digits. the tenth adds zero. */
      has_digits = true;
      offset++;
    }
  }

  skip_ascii_whitespace(text, offset);
  if (!has_digits || offset != text.length) {
    return Error{"'" + text + "' is not a valid timeout"};
  }

  constexpr u64 max_whole_seconds    = INT64_MAX / 1'000'000'000;
  constexpr i64 max_fractional_nanos = INT64_MAX % 1'000'000'000;

  if (has_overflowed || whole_seconds > max_whole_seconds ||
      (whole_seconds == max_whole_seconds &&
       fractional_nanos > max_fractional_nanos))
  {
    return static_cast<i64>(INT64_MAX);
  }

  /* at this point: the text is a valid timeout, has_overflowed is false,
     and whole_seconds * 1'000'000'000 + fractional_nanos fits in i64. */
  /* -> the returned timeout is 1234567890 nanoseconds */
  return static_cast<i64>(whole_seconds) * 1'000'000'000 + fractional_nanos;
}

static pure fn
digit_value_in_base(char c, u32 radix) wontthrow -> i32
{
  u32 value;

  if (c >= '0' && c <= '9') {
    value = static_cast<u32>(c - '0');
  } else if (c >= 'a' && c <= 'z') {
    value = static_cast<u32>(c - 'a') + 10;
  } else if (c >= 'A' && c <= 'Z') {
    value = static_cast<u32>(c - 'A') + 10;
  } else {
    return -1;
  }

  return value < radix ? static_cast<i32>(value) : -1;
}

static fn
parse_magnitude_in_base(StringView text, int_base base) throws
    -> ErrorOr<parsed_integer_magnitude>
{
  let const radix  = static_cast<u32>(base);
  usize     offset = 0;

  skip_ascii_whitespace(text, offset);

  bool is_negative = false;

  if (offset < text.length &&
      (text.data[offset] == '+' || text.data[offset] == '-'))
  {
    is_negative = text.data[offset] == '-';
    offset++;
  }

  switch (base) {
  case int_base::hex:
    if (offset + 1 < text.length && text.data[offset] == '0' &&
        (text.data[offset + 1] == 'x' || text.data[offset + 1] == 'X'))
    {
      offset += 2;
    }

    break;

  case int_base::binary:
    if (offset + 1 < text.length && text.data[offset] == '0' &&
        (text.data[offset + 1] == 'b' || text.data[offset + 1] == 'B'))
    {
      offset += 2;
    }

    break;

  case int_base::octal:
  case int_base::decimal: break;
  }

  u64   magnitude      = 0;
  bool  has_digits     = false;
  bool  has_overflowed = false;
  usize digit_count    = 0;

  while (offset < text.length) {
    let const digit = digit_value_in_base(text.data[offset], radix);

    if (digit < 0) break;
    has_digits = true;
    digit_count++;
    if (base == int_base::decimal && digit_count <= 19) {
      magnitude = magnitude * radix + static_cast<u64>(digit);
    } else if (magnitude > (UINT64_MAX - static_cast<u64>(digit)) / radix) {
      has_overflowed = true;
    } else {
      magnitude = magnitude * radix + static_cast<u64>(digit);
    }

    offset++;
  }

  skip_ascii_whitespace(text, offset);
  if (!has_digits || offset != text.length) {
    return Error{"'" + text + "' is not a valid integer"};
  }

  /* at this point: at least one digit was parsed, all of text was consumed,
     and magnitude is exact unless has_overflowed is set. */
  return parsed_integer_magnitude{magnitude, is_negative, has_overflowed};
}

fn
parse_integer_in_base(StringView text,
                      bool      *is_out_of_range,
                      int_base   base) throws -> ErrorOr<i64>
{
  let const parsed = TRY(parse_magnitude_in_base(text, base));

  if (is_out_of_range != nullptr)
    *is_out_of_range = parsed.has_overflowed ||
                       parsed.magnitude > static_cast<u64>(INT64_MAX) +
                                              (parsed.is_negative ? 1u : 0u);

  return saturate_signed_magnitude(parsed.magnitude, parsed.is_negative,
                                   parsed.has_overflowed);
}

fn
parse_integer_in_base_u64(StringView text, int_base base) throws
    -> ErrorOr<u64>
{
  let const parsed = TRY(parse_magnitude_in_base(text, base));
  if (parsed.is_negative || parsed.has_overflowed) {
    return Error{"integer value out of range"};
  }

  return parsed.magnitude;
}

fn
expand_leading_tilde_path(StringView name) throws -> Maybe<String>
{
  if (name.is_empty() || name[0] != '~') {
    return None;
  }

  let const slash = name.find_character('/');
  let const user  = slash.has_value() ? name.substring_of_length(1, *slash - 1)
                                      : name.substring(1);
  let       home =
      user.is_empty() ? os::get_home_directory() : os::get_home_for_user(user);

  if (!home.has_value()) return None;

  let expanded = home.take();

  if (slash.has_value()) expanded.append(name.substring(*slash + 1));

  return String{heap_allocator(), expanded.view()};
}

fn
decode_ansi_c_escapes(String &out, StringView body) throws -> void
{
  usize i = 0;

  /* e.g. body = A\x4Z\101
       'A' is pushed. \x4 takes one hex digit and pushes 0x04. 'Z' is pushed.
       \101 takes three octal digits and pushes 'A'.
       out = "A\x04ZA", where 0x04 is one byte. */
  while (i < body.length) {
    let const c = body[i];

    i++;

    if (c != '\\') {
      out.push(c);
      continue;
    }

    if (i >= body.length) {
      out.push('\\');
      break;
    }

    let const e = body[i];

    i++;
    switch (e) {
    case 'n':  out.push('\n'); break;
    case 't':  out.push('\t'); break;
    case 'r':  out.push('\r'); break;
    case 'a':  out.push('\a'); break;
    case 'b':  out.push('\b'); break;
    case 'f':  out.push('\f'); break;
    case 'v':  out.push('\v'); break;
    case 'e':
    case 'E':  out.push('\x1b'); break;
    case '\\': out.push('\\'); break;
    case '\'': out.push('\''); break;
    case '"':  out.push('"'); break;
    case '?':  out.push('?'); break;
    case 'x':  {
      let const scanned = scan_escape_digits(body, i, 16, 2);

      i += scanned.digit_count;
      if (scanned.digit_count == 0) {
        out.push('\\');
        out.push('x');
      } else {
        out.push(static_cast<char>(scanned.value));
      }
    } break;

    case 'c': {
      if (i >= body.length) {
        out.push('\\');
        out.push('c');
        break;
      }

      let const target = body[i];

      i++;
      if (target == '\\' && i < body.length && body[i] == '\\') {
        i++;
      }

      let const upper   = (target >= 'a' && target <= 'z')
                              ? static_cast<char>(target - 'a' + 'A')
                              : target;
      const u8  control = upper == '?'
                              ? static_cast<u8>(0x7fu)
                              : static_cast<u8>(static_cast<u8>(upper) & 0x1fu);

      out.push(static_cast<char>(control));
    } break;
    case 'u':
    case 'U': {
      let letter_index = i - 1;

      if (append_unicode_escape(out, body, letter_index)) {
        i = letter_index + 1;
      } else {
        out.push('\\');
        out.push(e);
      }
    } break;

    default:
      if (e >= '0' && e <= '7') {
        let const scanned =
            scan_escape_digits(body, i, 8, 2, static_cast<u32>(e - '0'));

        i += scanned.digit_count;
        out.push(static_cast<char>(scanned.value));
      } else {
        out.push('\\');
        out.push(e);
      }

      break;
    }
  }
}

fn
decode_ansi_c_quote(String &out, StringView body) throws -> void
{
  let const first_byte = out.count();

  decode_ansi_c_escapes(out, body);
  if (let const nul = out.view().substring(first_byte).find_character('\0');
      nul.has_value())
  {
    out.truncate(first_byte + *nul);
  }
}

static fn
get_printable_character_length(StringView text,
                               usize      position,
                               bool       is_utf8_locale,
                               bool       should_preserve_unicode = false) wontthrow
    -> usize
{
  let const byte = static_cast<unsigned char>(text[position]);

  if (byte < 0x80) return byte < 0x20 || byte == 0x7f ? 0 : 1;
  if (!is_utf8_locale) return 0;

  let const decoded = decode_strict_utf8(text, position);

  if (!decoded.has_value()) return 0;

  if (should_preserve_unicode) {
    let const codepoint  = decoded->value;
    let const is_control = codepoint < 0xa0 || codepoint == 0x061c ||
                           codepoint == 0xfeff ||
                           (codepoint >= 0x200e && codepoint <= 0x200f) ||
                           (codepoint >= 0x2028 && codepoint <= 0x202e) ||
                           (codepoint >= 0x2066 && codepoint <= 0x2069);

    return is_control ? 0 : decoded->length;
  }

  if (!os::code_point_is_in_class("print", decoded->value)) {
    return 0;
  }

  /* at this point: is_utf8_locale is true, and decoded holds a printable
     code point of at least 2 bytes in its shortest form. */
  return decoded->length;
}

fn
should_ansi_c_quote(StringView text,
                    bool       is_utf8_locale,
                    bool       should_preserve_unicode) throws -> bool
{
  usize position = 0;

  while (position < text.length) {
    let const length = get_printable_character_length(
        text, position, is_utf8_locale, should_preserve_unicode);

    if (length == 0) return true;

    position += length;
  }

  return false;
}

fn
append_ansi_c_quoted(String    &out,
                     StringView text,
                     bool       is_utf8_locale,
                     bool       should_preserve_unicode) throws -> void
{
  out += "$'";

  usize position = 0;

  /* e.g. text = a\x01'b
       'a' is copied. 0x01 becomes \001. ' becomes \'. 'b' is copied.
       out = $'a\001\'b' once the closing quote is appended. */
  while (position < text.length) {
    let const character = text[position];

    switch (character) {
    case '\a':   out += "\\a"; break;
    case '\b':   out += "\\b"; break;
    case '\t':   out += "\\t"; break;
    case '\n':   out += "\\n"; break;
    case '\v':   out += "\\v"; break;
    case '\f':   out += "\\f"; break;
    case '\r':   out += "\\r"; break;
    case '\x1b': out += "\\E"; break;
    case '\'':   out += "\\'"; break;
    case '\\':   out += "\\\\"; break;
    default:     {
      let const length = get_printable_character_length(
          text, position, is_utf8_locale, should_preserve_unicode);

      if (length == 0) {
        let const byte = static_cast<unsigned char>(character);

        out.push('\\');
        out.push(static_cast<char>('0' + ((byte >> 6) & 7)));
        out.push(static_cast<char>('0' + ((byte >> 3) & 7)));
        out.push(static_cast<char>('0' + (byte & 7)));
      } else {
        out.append(text.substring_of_length(position, length));
        position += length - 1;
      }

      break;
    }
    }

    position++;
  }

  out += "'";
}

fn
append_ansi_c_quote_if_needed(String    &out,
                              StringView arg,
                              bool       is_utf8_locale) throws -> bool
{
  if (arg.is_empty()) {
    out += "''";

    return true;
  }

  if (!should_ansi_c_quote(arg, is_utf8_locale)) return false;

  /* at this point: arg is not empty, and at least one of its characters
     is not printable, so append_ansi_c_quoted() writes arg as $'...'. */
  append_ansi_c_quoted(out, arg, is_utf8_locale);

  return true;
}

fn
append_shell_quoted(String    &out,
                    StringView arg,
                    bool       is_utf8_locale) throws -> void
{
  if (append_ansi_c_quote_if_needed(out, arg, is_utf8_locale)) return;

  append_shell_quoted_arg(out, arg, true);
}

fn
parse_calendar_date(StringView text,
                    bool       is_utc,
                    u32       *out_nanoseconds) throws -> Maybe<i64>
{
  if (!text.is_empty() && text[0] == '@') {
    let  seconds     = text.substring(1);
    bool is_negative = false;

    if (!seconds.is_empty() && (seconds[0] == '-' || seconds[0] == '+')) {
      is_negative = seconds[0] == '-';
      seconds     = seconds.substring(1);
    }

    let fraction = StringView{};

    if (let const point = seconds.find_character('.'); point.has_value()) {
      fraction = seconds.substring(*point + 1);
      seconds  = seconds.substring_of_length(0, *point);
    }

    if ((seconds.is_empty() && fraction.is_empty()) ||
        (!seconds.is_empty() && !seconds.is_all_decimal_digits()) ||
        (!fraction.is_empty() && !fraction.is_all_decimal_digits()))
    {
      return None;
    }

    let parsed = u64{0};

    if (!seconds.is_empty()) {
      let const whole = parse_decimal_u64(seconds);

      if (whole.is_error() || whole.value() > static_cast<u64>(INT64_MAX)) {
        return None;
      }

      parsed = whole.value();
    }

    u32 nanoseconds = 0;

    for (usize digit_position = 0; digit_position < 9; digit_position++) {
      nanoseconds *= 10;
      if (digit_position < fraction.length) {
        nanoseconds += static_cast<u32>(fraction[digit_position] - '0');
      }
    }

    let result = static_cast<i64>(parsed);

    if (is_negative) {
      result = -result;
      /* the seconds round down, so the nanoseconds stay nonnegative. */
      if (nanoseconds != 0) {
        result--;
        nanoseconds = 1000000000 - nanoseconds;
      }
    }

    if (out_nanoseconds != nullptr) *out_nanoseconds = nanoseconds;

    return result;
  }

  constexpr usize date_length           = 10;
  constexpr usize minute_timestamp_size = 16;
  constexpr usize second_timestamp_size = 19;

  if (text.length != date_length && text.length != minute_timestamp_size &&
      text.length != second_timestamp_size)
  {
    return None;
  }

  let const do_read_pair = [&](usize position, i32 &value) -> bool {
    let const tens = text[position];
    let const ones = text[position + 1];

    if (tens < '0' || tens > '9' || ones < '0' || ones > '9') {
      return false;
    }

    value = (tens - '0') * 10 + (ones - '0');

    return true;
  };

  i32 century = 0;
  i32 year    = 0;
  i32 month   = 0;
  i32 day     = 0;
  i32 hour    = 0;
  i32 minute  = 0;
  i32 second  = 0;

  if (!do_read_pair(0, century) || !do_read_pair(2, year) || text[4] != '-' ||
      !do_read_pair(5, month) || text[7] != '-' || !do_read_pair(8, day))
  {
    return None;
  }

  if (text.length > date_length) {
    if ((text[10] != ' ' && text[10] != 'T') || !do_read_pair(11, hour) ||
        text[13] != ':' || !do_read_pair(14, minute))
    {
      return None;
    }

    if (text.length == second_timestamp_size &&
        (text[16] != ':' || !do_read_pair(17, second)))
    {
      return None;
    }
  }

  if (month < 1 || month > 12 || day < 1 || hour > 23 || minute > 59 ||
      second > 59)
  {
    return None;
  }

  constexpr i32 month_day_counts[] = {31, 28, 31, 30, 31, 30,
                                      31, 31, 30, 31, 30, 31};

  let const full_year = century * 100 + year;
  let const is_leap_year =
      full_year % 4 == 0 && (full_year % 100 != 0 || full_year % 400 == 0);
  let const has_leap_day = month == 2 && is_leap_year;

  if (day > month_day_counts[month - 1] + (has_leap_day ? 1 : 0)) return None;

  if (is_utc) {
    /* days since 1970-01-01 in the proleptic Gregorian calendar. the shift of
       one 400 year cycle keeps the year positive for the divisions. */
    /* e.g. 1969-01-01 at midnight */
    let const shifted_year =
        static_cast<i64>(month <= 2 ? full_year - 1 : full_year) + 400;
    /* -> shifted_year = 2368 */
    let const shifted_month =
        static_cast<i64>(month > 2 ? month - 3 : month + 9);
    /* -> shifted_month = 10 */
    let const day_of_year = (153 * shifted_month + 2) / 5 + day - 1;
    /* -> day_of_year = 306 */
    let const leap_days =
        shifted_year / 4 - shifted_year / 100 + shifted_year / 400;
    /* -> leap_days = 592 - 23 + 5 = 574 */
    let const day_count = shifted_year * 365 + leap_days + day_of_year - 865565;
    /* -> day_count = -365, so the result is -31536000 seconds */

    return day_count * 86400 + hour * 3600 + minute * 60 + second;
  }

  tm value{};

  value.tm_year  = full_year - 1900;
  value.tm_mon   = month - 1;
  value.tm_mday  = day;
  value.tm_hour  = hour;
  value.tm_min   = minute;
  value.tm_sec   = second;
  value.tm_isdst = -1;
  /* mktime returns -1 for one second before the epoch as well, so an untouched
     tm_wday tells failure apart. */
  value.tm_wday = -1;

  let const timestamp = mktime(&value);

  if ((timestamp == static_cast<time_t>(-1) && value.tm_wday == -1) ||
      value.tm_year != full_year - 1900 || value.tm_mon != month - 1 ||
      value.tm_mday != day ||
      (text.length > date_length &&
       (value.tm_hour != hour || value.tm_min != minute ||
        value.tm_sec != second)))
  {
    return None;
  }

  return static_cast<i64>(timestamp);
}

} /* namespace utils */

} /* namespace koshka */
