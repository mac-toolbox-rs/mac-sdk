/* Checks the C++ runtime (runtime/build-libstdcxx.sh): static
 * constructors and destructors, exceptions (thrown through frames with
 * destructors, caught by type, by base class, by pointer, by catch (...),
 * rethrown, past handlers of other types,
 * from the library, and out of a nested function with saved registers),
 * RTTI (typeid, dynamic_cast), virtual functions, new and delete, and the
 * standard library: string, vector, map, unique_ptr, shared_ptr, sort,
 * function, iostream, stringstream and random_device (getentropy, not a
 * fixed mt19937), and steady_clock in microseconds. tests/run.sh runs the 68k build in
 * tools/sim68k.py --os and the PowerPC build in tools/simppc.py, and
 * checks the console output that each leaves: one "ok" line per check,
 * then "all ok".
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <vector>

static int failures;

/// Print one result line and count the failures.
static void check(const char *what, bool ok) {
  std::printf("%s %s\n", ok ? "ok" : "FAILED", what);
  if (!ok)
    failures++;
}

/// A global object whose constructor runs before main.
struct Global {
  int value;
  /// Set the value, to show that the constructor ran.
  Global() : value(42) {}
};
static Global global;

static int destroyed;

/// Counts its destructions, to show that unwinding runs destructors.
struct Guard {
  /// Count one destruction.
  ~Guard() { destroyed++; }
};

/// The base class of the exceptions that the test throws.
struct Base {
  virtual ~Base() {}
  /// Name the class, through the virtual table.
  virtual const char *name() const { return "Base"; }
};

/// A class derived from Base, for catch by base class and dynamic_cast.
struct Derived : Base {
  int code;
  /// Keep the code to check it where the exception is caught.
  explicit Derived(int c) : code(c) {}
  const char *name() const override { return "Derived"; }
};

/// Throw a Derived from below two frames that have destructors to run.
__attribute__((noinline)) static void deep(int depth, int code) {
  Guard g;
  if (depth == 0)
    throw Derived(code);
  deep(depth - 1, code);
}

/// Keep values in callee-saved registers across a throwing call, so that
/// the unwinder must restore them for the handler.
__attribute__((noinline)) static int keep_registers(int a, int b) {
  volatile int x = a * 3, y = b * 5;
  int s1 = x + 1, s2 = y + 2, s3 = x * y, s4 = x - y;
  try {
    deep(2, s1);
  } catch (const Derived &d) {
    return s1 + s2 + s3 + s4 + d.code;
  }
  return -1;
}

/// Throw an exception of one of five types.
__attribute__((noinline)) static void throw_kind(int kind) {
  switch (kind) {
  case 0: throw Base();
  case 1: throw 1.5;
  case 2: throw Derived(8);
  case 3: throw 'x';
  default: throw std::runtime_error("kind");
  }
}

/// Catch the exceptions of throw_kind, each behind the clauses of other
/// types, and give the number of the clause that took it.
__attribute__((noinline)) static int catch_kind(int kind) {
  try {
    try {
      throw_kind(kind);
    } catch (int) {
      return 10;
    } catch (const Derived &d) {
      return d.code == 8 ? 2 : 11;
    } catch (const Base &) {
      return 0;
    }
  } catch (const Base *) {
    return 12;
  } catch (double d) {
    return d == 1.5 ? 1 : 13;
  } catch (const std::exception &e) {
    return std::strcmp(e.what(), "kind") == 0 ? 4 : 14;
  } catch (...) {
    return 3;
  }
  return 15;
}

/// Throw an int, to catch it with catch (...) and rethrow it.
__attribute__((noinline)) static void throw_int() { throw 7; }

int main() {
  check("static constructor", global.value == 42);

  destroyed = 0;
  try {
    deep(3, 99);
    check("throw", false);
  } catch (Derived &d) {
    check("catch by type", d.code == 99);
    check("destructors while unwinding", destroyed == 4);
  }

  try {
    deep(0, 5);
  } catch (const Base &b) {
    check("catch by base class", std::strcmp(b.name(), "Derived") == 0);
  }

  {
    int a = 2, b = 3;   /* x = 6, y = 15: 7 + 17 + 90 - 9 + 7 */
    check("registers restored", keep_registers(a, b) == 112);
  }

  for (int kind = 0; kind < 5; kind++) {
    char what[40];
    int got = catch_kind(kind);
    std::snprintf(what, sizeof what, "catch only by type %d: %d", kind, got);
    check(what, got == kind);
  }

#ifdef __powerpc__
  {
    // An exception table names a type by the offset of its TOC entry from
    // r2, and 0 is catch (...): the linker leaves the word at r2 empty.
    void *const *toc;
    __asm__("mr %0, 2" : "=r"(toc));
    check("no TOC entry at r2", *toc == nullptr);
  }
#endif

  int caught = 0;
  try {
    try {
      throw_int();
    } catch (...) {
      caught = 1;
      throw;
    }
  } catch (int v) {
    check("catch (...) and rethrow", caught == 1 && v == 7);
  }

  // A pointer is caught as the pointer, not as the address of the
  // exception object. The handler for double must not catch an int.
  {
    Derived *thrown = new Derived(5);
    Base *got = nullptr;
    try {
      throw thrown;
    } catch (Base *b) {
      got = b;
    }
    check("catch by pointer", got == thrown && got->name()[0] == 'D');
    delete thrown;
  }
  int which = 0;
  try {
    try {
      throw_int();
    } catch (double) {
      which = 1;
    }
  } catch (int v) {
    which = v;
  }
  check("handler of another type skipped", which == 7);

  try {
    std::vector<int> v(3);
    v.at(10) = 1;
    check("std::out_of_range", false);
  } catch (const std::out_of_range &) {
    check("std::out_of_range", true);
  }

  try {
    throw std::runtime_error("message");
  } catch (const std::exception &e) {
    check("std::runtime_error", std::strcmp(e.what(), "message") == 0);
  }

  {
    Base *p = new Derived(3);
    check("typeid", typeid(*p) == typeid(Derived) &&
                        std::strcmp(typeid(int).name(), "i") == 0);
    Derived *d = dynamic_cast<Derived *>(p);
    check("dynamic_cast", d != nullptr && d->code == 3);
    Base other;
    check("dynamic_cast fails", dynamic_cast<Derived *>(&other) == nullptr);
    check("virtual call", std::strcmp(p->name(), "Derived") == 0);
    delete p;
  }

  {
    std::string s = "Hello";
    s += ", Mac";
    check("std::string", s == "Hello, Mac" && s.size() == 10 &&
                             s.find("Mac") == 7);
    std::vector<int> v = {5, 3, 9, 1};
    std::sort(v.begin(), v.end());
    check("std::vector and std::sort",
          v.size() == 4 && v[0] == 1 && v[3] == 9);
    std::map<std::string, int> m;
    m["one"] = 1;
    m["two"] = 2;
    check("std::map", m.size() == 2 && m["two"] == 2);
    std::unique_ptr<Base> u(new Derived(4));
    std::shared_ptr<int> sp = std::make_shared<int>(8);
    std::shared_ptr<int> sp2 = sp;
    check("smart pointers", u->name()[0] == 'D' && *sp2 == 8 &&
                                sp.use_count() == 2);
    std::function<int(int)> f = [&](int x) { return x + v[3]; };
    check("std::function", f(1) == 10);
  }

  {
    std::ostringstream os;
    os << "n=" << 12 << " f=" << 2.5;
    check("std::ostringstream", os.str() == "n=12 f=2.5");
    std::istringstream is("34 56");
    int x = 0, y = 0;
    is >> x >> y;
    check("std::istringstream", x == 34 && y == 56);
  }

  {
    // A fixed mt19937 has entropy() 0 and gives 3499211612 first.
    std::random_device rd;
    unsigned a = rd(), b = rd();
    check("std::random_device", rd.entropy() > 0 && a != b && a != 3499211612u);
    // steady_clock is CLOCK_MONOTONIC: the simulators' fine clocks move
    // tens of microseconds at each call, a tick is 16667.
    auto t0 = std::chrono::steady_clock::now();
    auto t1 = std::chrono::steady_clock::now();
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
    check("std::chrono::steady_clock", us > 0 && us < 1000);
  }

  std::cout << "std::cout works" << std::endl;
  std::printf(failures ? "FAILED\n" : "all ok\n");
  return 0;
}
