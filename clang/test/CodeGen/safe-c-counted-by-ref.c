// RUN: %clang_cc1 -triple x86_64-linux-gnu -O1 -emit-llvm -o - %s | FileCheck %s
// RUN: %clang_cc1 -triple x86_64-linux-gnu -fbounds-safety -O1 -emit-llvm -o - %s | FileCheck %s
// RUN: %clang -target x86_64-linux-gnu -ffreestanding -fsafe-c -O1 -S -emit-llvm -o - %s | FileCheck %s
// RUN: %clang -target x86_64-linux-gnu -ffreestanding -fsafe-c -mllvm -safe-c-ownership=false -O1 -S -emit-llvm -o - %s | FileCheck %s
// RUN: %clang_cc1 -triple x86_64-linux-gnu -fclangir -O1 -emit-llvm -o - %s | FileCheck %s

// __builtin_counted_by_ref gives a pointer to the count field, not 'void *',
// under -fbounds-safety too, and the ownership check accepts it in __unsafe.

#ifndef __SAFE_C__
#define __unsafe
#endif

struct flex {
  long a;
  unsigned char n;
  int data[] __attribute__((__counted_by__(n)));
};
struct plain {
  int n;
  int data[];
};

#define set_count(FAM, COUNT)                                                  \
  (*_Generic(__builtin_counted_by_ref(FAM), void *: &(unsigned long){0},       \
       default: __builtin_counted_by_ref(FAM)) = (COUNT))

// CHECK-LABEL: @direct(
// CHECK: [[P:%.*]] = getelementptr inbounds nuw i8, ptr %{{.*}}, i64 8
// CHECK: store i8 %{{.*}}, ptr [[P]]
void direct(struct flex *f, unsigned char k) {
  __unsafe { *__builtin_counted_by_ref(f->data) = k; }
}

// CHECK-LABEL: @generic(
// CHECK: [[P:%.*]] = getelementptr inbounds nuw i8, ptr %{{.*}}, i64 8
// CHECK: store i8 %{{.*}}, ptr [[P]]
void generic(struct flex *f, unsigned long k) {
  __unsafe { set_count(f->data, k); }
}

// CHECK-LABEL: @no_count(
// CHECK-NOT: store
// CHECK: ret void
void no_count(struct plain *f, unsigned long k) {
  __unsafe { set_count(f->data, k); }
}
