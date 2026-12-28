// A header reached through ".." ("../lib/vec.h" from a header in lib/ itself)
// gets the notes of the directory above, like one included directly.
// RUN: rm -rf %t && split-file %s %t
// RUN: %clang_cc1 -std=c++20 -fsyntax-only -fsafe-cxx -fapinotes -isystem %t/sys -verify %t/use.cpp

//--- sys/APINotes.apinotes
Name: lib
Namespaces:
  - Name: lib
    Tags:
      - Name: vec
        SafeCXXKind: owner

//--- sys/lib/all.h
#pragma once
#include "../lib/detail/size.h"
#include "../lib/vec.h"

//--- sys/lib/detail/size.h
#pragma once
#include "../../lib/detail/../types.h"

//--- sys/lib/types.h
#pragma once
namespace lib { using size = unsigned; }

//--- sys/lib/vec.h
#pragma once
namespace lib {
class vec {
public:
  bool push_back(int) { return true; }
  size count() const { return 0; }
};
}

//--- use.cpp
// expected-no-diagnostics
#include <lib/all.h>
int main() {
  lib::vec v;
  (void)v.push_back(1);
  return (int)v.count();
}
