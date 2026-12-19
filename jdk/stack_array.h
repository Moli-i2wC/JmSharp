#pragma once
// Compile-time "super-binding" (v2): prove a local `valt` array never escapes
// its frame, then bind it to a contiguous RAM area addressed by a compile-time
// displacement (IR_STACK_LOAD / IR_STACK_STORE) instead of the handle->Block
// chain. The runtime sizes that area from IR_STACK_AREA hints.
//
// The proof is at the AST level (not IR register dataflow): a variable `a`
// declared as `valt a = alloc(<literal>)` qualifies only if every use in the
// function is a subscript read (a[i]), a subscript write (a[i]=v), or free(a).
// Any other use (passing to a call, returning, assignment, arithmetic, member,
// lambda capture, try/again rollback) disqualifies it. Narrow by design.
#include <cstdint>
#include <map>
#include <string>

namespace jms {
struct JFunc;

// Analyse one function. On return `out` maps a qualifying variable name to its
// byte size (literal element count * 8). Functions with side-effect mechanisms
// that could observe the handle are skipped entirely.
void find_stack_arrays(const JFunc& f, std::map<std::string, int64_t>& out);
} // namespace jms
