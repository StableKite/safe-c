Safe C now accepts the common "fall back to a local default" pattern, CMake projects build with one flag, and the Linux packages run on Debian 12 and Ubuntu 22.04.

**May break your build**

- **A smart pointer result that may be null must be declared `_Nullable` (C++).** Before, this compiled, and a caller that didn't test the result trapped at run time:

  ```cpp
  std::unique_ptr<Page> get_page(size_t n) {
    if (n >= pages.size()) return nullptr;  // error: declare the result _Nullable
    ...
  }
  ```

  Returning a by-value smart pointer parameter now needs a null test first.
- **Using a smart pointer after emptying it is refused in two more places (C++):** a by-value parameter after `reset()`, `release()` or `= nullptr`, and an element moved out through a reference, such as `for (auto &m : v) take(std::move(m));`. Both trapped at run time before.
- **The link check looks through `_Atomic` (C).** Two files that define a struct differently no longer link when the struct is reached through `_Atomic`. 0.5.31 linked them.

**New**

- **A pointer can mean different things on different paths (C).** Each path is checked on its own:

  ```c
  struct limits fallback = {100};
  if (!lim)
    lim = &fallback;   // was SC0011
  return use(lim);
  ```

  `lim ? lim : &fallback` works too. Returning such a pointer is still refused, and so is making the choice inside a loop.
- **CMake toolchain file:** `cmake -DCMAKE_TOOLCHAIN_FILE="$(safecc -print-cmake-toolchain)" ...`. Don't set `CC` or `CXX`. Needs CMake 3.21.
- **Linux packages need glibc 2.35** instead of 2.38. The installer now refuses a package that can't run and keeps the version you have.
- **More of the C++ standard library is accepted:** read-only queries in `<filesystem>`, `<chrono>`, `<system_error>`, `<bitset>`, `<random>` and others.
- **A clearer error for unlisted third-party C++ code (`SCX0028`):** it says to describe the function or class in an API notes file. See [Errors you can't fix yet](https://safe-c-project.github.io/docs/adoption-cxx/#errors-you-cant-fix-yet).

**Fixed**

- `__builtin_counted_by_ref` gives the count field's own type, so the Linux kernel's flexible array macros set the count.
- The ownership check no longer crashes on a pointer made from an integer that is passed to `memcpy` or to a function from a legacy header.
- Proving bounds at compile time no longer crashes after a refused call.
- The `sizeof` warning on a local pointer names the spelling for the whole object. Following the old advice could drop the bounds from a copy.

**Faster**

- Proving array accesses at compile time in a function with 400 checked reads: 0.21 seconds instead of 7.3.
- The ownership check uses about a third of the memory and half the time on very large functions.
- C++ files with a precompiled header of library code check about 2.5 times faster.

**Evidence**

- The replay of real fixed bugs grew to 95 for Safe C and 236 for Safe C++. None is missed.

**Packages:** Linux x86-64 and arm64, Windows, and macOS arm64.
