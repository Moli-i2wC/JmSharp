#pragma once
// Compile-time recognition of a narrow, provably-safe pattern: the naive
// binary Fibonacci recurrence. Rewrites it to the O(n) sliding-window loop.
// This is a source-to-source AST pass (both engines see the rewritten body);
// the native backend is untouched. Pattern is deliberately strict so no other
// recursion is ever rewritten.
#include "jdk/jms_lang.h"

namespace jms {
// Returns number of functions rewritten.
int rewrite_linear_recurrence(JModule& module);
} // namespace jms
