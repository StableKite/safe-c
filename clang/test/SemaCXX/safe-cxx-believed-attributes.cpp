// Safe C++ checks null and arithmetic in the built program. An attribute the
// optimizer believes ('returns_nonnull', 'nonnull') lets it delete the null
// check, and 'no_sanitize' switches the traps off, so they are refused as in
// Safe C. The first function is the program that got through: called with
// null and a large index, it read an address of the caller's choice.
// RUN: %clang_cc1 -triple arm64-apple-macos14 -std=c++20 -fsafe-cxx -fsyntax-only -verify %s
struct Huge { unsigned a[1u << 20] = {}; };

[[gnu::returns_nonnull]] Huge *launder(Huge *p) { return p; } // expected-error {{'returns_nonnull' can switch off Safe C's checks}}
Huge *fine(Huge *p) { return p; }

__attribute__((nonnull)) unsigned first(const Huge *q); // expected-error {{'nonnull' can switch off Safe C's checks}}
__attribute__((nonnull(1))) unsigned second(const Huge *q, int n); // expected-error {{'nonnull' can switch off Safe C's checks}}

__attribute__((no_sanitize("undefined"))) int div(int x) { return 100 / x; } // expected-error {{'no_sanitize' can switch off Safe C's checks}}
[[clang::no_sanitize("null")]] int div2(int x) { return 100 / x; } // expected-error {{'no_sanitize' can switch off Safe C's checks}}
__attribute__((no_stack_protector)) int plain(int x) { return x; } // expected-error {{'no_stack_protector' can switch off Safe C's checks}}

__attribute__((assume_aligned(64))) Huge *aligned(Huge *p); // expected-error {{'assume_aligned' can switch off Safe C's checks}}
[[gnu::weak]] void maybe(); // expected-error {{'weak' can switch off Safe C's checks}}
__attribute__((section("__DATA,ro"))) const int placed = 0; // expected-error {{'section' can switch off Safe C's checks}}

// Still fine: these make no promise the optimizer acts on.
[[nodiscard]] int result();
[[maybe_unused]] static const int spare = 0;
__attribute__((noinline)) int slow(int x) { return x; }

// The second program that got through: 'drop' freed the vector's storage, and
// the caller, told the call only reads, kept the old size and buffer.
struct Vec { unsigned long size = 0; };
__attribute__((pure)) int drop(Vec &v); // expected-error {{'pure' can switch off Safe C's checks}}
[[gnu::const]] int drop2(Vec &v); // expected-error {{'const' can switch off Safe C's checks}}
__attribute__((malloc)) Vec *fresh(); // expected-error {{'malloc' can switch off Safe C's checks}}
__attribute__((leaf)) int outside(int n); // expected-error {{'leaf' can switch off Safe C's checks}}
