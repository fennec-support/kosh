/* A bounded match on a full, length-delimited subject. */
#ifndef KOSH_REGEX_SPAN_H
#define KOSH_REGEX_SPAN_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif
int kosh_regexec_span(const void *, const char *, size_t, ptrdiff_t *,
                      ptrdiff_t *);
#ifdef KOSH_SEPARATE_SPAN_REGEX
void *kosh_compile_span_regex(const char *, int, int);
void kosh_free_span_regex(void *);
#endif
#ifdef __cplusplus
}
#endif

#endif
