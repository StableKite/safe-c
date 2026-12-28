// A general builtin with no code for it ends up in the AArch64 NEON emitter,
// which read its last argument without looking: with no arguments the compiler
// crashed. Both are errors now.
// REQUIRES: aarch64-registered-target
// RUN: not %clang -target arm64-apple-macos14 -fsafe-c -c -o /dev/null -DSTACK %s 2>&1 | FileCheck %s --check-prefix=STACK
// RUN: not %clang_cc1 -triple arm64-apple-macos14 -emit-llvm -o /dev/null %s 2>&1 | FileCheck %s --check-prefix=HLSL

#ifdef STACK
void t(void) { (void)__builtin_stack_address(); }
// STACK: error: Safe C cannot check this yet{{.*}}unimplemented builtin call: __builtin_stack_address
#else
void t(void) { (void)__builtin_hlsl_resource_getpointer_typed(); }
// HLSL: error: cannot compile this builtin function yet
#endif
