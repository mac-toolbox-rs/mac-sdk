// Checks C++26 with LLVM's C++ library (runtime/build-libcxx.sh): the
// ranges and views of C++20 to C++26, std::format and std::print,
// coroutines, std::expected, std::flat_map, std::mdspan, the saturation
// arithmetic, std::text_encoding, std::generator, views::chunk,
// views::slide and std::inplace_vector when the library has them, std::filesystem (over runtime/libc/at.c), and the C++26
// language: pack indexing, "= delete" with a
// reason, the placeholder variable "_", structured bindings as a
// condition and static_assert with a computed message. tests/run.sh runs
// it in the simulators and checks the console output: one "ok" line per
// check, then "all ok".
//
// Copyright (C) clang-retro contributors.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
#include <algorithm>
#include <coroutine>
#include <cstdio>
#include <exception>
#include <expected>
#include <filesystem>
#include <flat_map>
#include <format>
#include <fstream>
#include <mdspan>
#include <numeric>
#include <print>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <text_encoding>
#include <utility>
#include <vector>
#include <version>
#if __cpp_lib_inplace_vector
#include <inplace_vector>
#endif
#if __cpp_lib_generator
#include <generator>
#endif

#if __cplusplus <= 202302L
#error "compile this test as C++26 (-std=gnu++26)"
#endif

static int failures;

// Prints one check's result, and counts the failures.
static void check(const char *what, bool ok) {
  std::printf("%s %s\n", ok ? "ok" : "FAILED", what);
  if (!ok)
    failures++;
}

// A generator coroutine: each co_yield gives one value to the caller,
// which reads the values as a range.
template <class T> class Generator {
public:
  // The state of the coroutine: the value of the last co_yield, and the
  // exception that left the body.
  struct promise_type {
    T value{};
    std::exception_ptr error;

    // Gives the caller the generator of this coroutine.
    Generator get_return_object() {
      return Generator(std::coroutine_handle<promise_type>::from_promise(*this));
    }
    // Starts suspended: the first value comes at the first begin().
    std::suspend_always initial_suspend() noexcept { return {}; }
    // Stays suspended at the end, so the generator can destroy it.
    std::suspend_always final_suspend() noexcept { return {}; }
    // Keeps the value and gives control back to the caller.
    std::suspend_always yield_value(T v) noexcept {
      value = v;
      return {};
    }
    // The body ended without a value.
    void return_void() noexcept {}
    // Keeps the exception for the caller.
    void unhandled_exception() { error = std::current_exception(); }
  };

  // The end of the values.
  struct sentinel {};

  // Reads the values of the coroutine, one at each increment.
  struct iterator {
    std::coroutine_handle<promise_type> h;
    using difference_type = std::ptrdiff_t;
    using value_type = T;

    // Gives the current value.
    const T &operator*() const { return h.promise().value; }
    // Resumes the coroutine for the next value.
    iterator &operator++() {
      h.resume();
      if (h.promise().error)
        std::rethrow_exception(h.promise().error);
      return *this;
    }
    // Resumes the coroutine for the next value (postfix).
    void operator++(int) { ++*this; }
    // Tells if the coroutine has ended.
    friend bool operator==(const iterator &i, sentinel) { return i.h.done(); }
  };

  // Takes ownership of the coroutine.
  explicit Generator(std::coroutine_handle<promise_type> h) : h_(h) {}
  // Moves the ownership of the coroutine.
  Generator(Generator &&o) noexcept : h_(std::exchange(o.h_, {})) {}
  Generator(const Generator &) = delete("a coroutine has one owner");
  // Destroys the coroutine frame.
  ~Generator() {
    if (h_)
      h_.destroy();
  }
  // Starts the coroutine and gives the first value.
  iterator begin() {
    iterator i{h_};
    ++i;
    return i;
  }
  // Gives the end of the values.
  sentinel end() { return {}; }

private:
  std::coroutine_handle<promise_type> h_;
};

// Yields the Fibonacci numbers below a limit.
static Generator<int> fibonacci(int limit) {
  for (int a = 0, b = 1; a < limit; a = std::exchange(b, a + b))
    co_yield a;
}

// Yields one value, then throws.
static Generator<int> throws_after_one() {
  co_yield 1;
  throw 7;
}

#if __cpp_lib_generator
// Yields the numbers from first up to last, with std::generator.
static std::generator<int> count(int first, int last) {
  for (int i = first; i <= last; ++i)
    co_yield i;
}

// Yields the nodes of a tree of the given depth: each generator yields the
// elements of the next one, as deep as the tree.
static std::generator<int> tree(int depth) {
  co_yield depth;
  if (depth > 0)
    co_yield std::ranges::elements_of(tree(depth - 1));
}
#endif

// Gives the last of a pack (C++26 pack indexing).
template <class... Ts> constexpr auto last(Ts... ts) {
  return ts...[sizeof...(Ts) - 1];
}

// Parses a decimal number, or tells why it cannot.
static std::expected<int, std::string> parse(std::string_view s) {
  if (s.empty())
    return std::unexpected("empty");
  int n = 0;
  for (char c : s) {
    if (c < '0' || c > '9')
      return std::unexpected(std::format("bad digit '{}'", c));
    n = n * 10 + (c - '0');
  }
  return n;
}

// A message for static_assert, made by a constant expression (C++26).
struct Message {
  // The number of characters of the message.
  constexpr std::size_t size() const { return 6; }
  // The characters of the message.
  constexpr const char *data() const { return "C++26!"; }
};
static_assert(sizeof(int) >= 2, Message{});

// A quotient and a remainder, true when the division is not exact.
struct DivMod {
  int q, r;
  // Tells if there is a remainder: the condition of a structured binding.
  explicit operator bool() const { return r != 0; }
};

// Divides a by b.
static DivMod divmod(int a, int b) { return {a / b, a % b}; }

int main() {
  namespace rv = std::views;
  {
    // C++20 views, and ranges::to and fold_left of C++23.
    auto squares = rv::iota(1, 11) | rv::filter([](int i) { return i % 2; }) |
                   rv::transform([](int i) { return i * i; }) |
                   std::ranges::to<std::vector>();
    check("views::filter, views::transform, ranges::to",
          squares == std::vector{1, 9, 25, 49, 81});
    check("ranges::fold_left",
          std::ranges::fold_left(squares, 0, std::plus{}) == 165);
  }
  {
    // C++23 views: zip, enumerate, chunk_by, adjacent, join_with, repeat,
    // stride and cartesian_product.
    std::vector<int> a{1, 2, 3};
    std::vector<char> b{'x', 'y', 'z'};
    std::string s;
    for (auto [i, p] : rv::zip(a, b) | rv::enumerate)
      s += std::format("{}{}{} ", i, std::get<0>(p), std::get<1>(p));
    check("views::zip, views::enumerate", s == "01x 12y 23z ");
    std::vector<int> runs{1, 2, 3, 2, 3, 1};
    check("views::chunk_by",
          std::ranges::distance(runs | rv::chunk_by(std::ranges::less{})) == 3);
    check("views::adjacent",
          std::ranges::distance(rv::iota(0, 5) | rv::adjacent<2>) == 4);
    std::vector<std::string> words{"System", "7", "Mac", "OS", "9"};
    check("views::join_with",
          std::ranges::to<std::string>(words | rv::join_with(' ')) ==
              "System 7 Mac OS 9");
    check("views::repeat",
          std::ranges::fold_left(rv::repeat(3, 4), 0, std::plus{}) == 12);
    check("views::stride",
          std::ranges::equal(rv::iota(0, 10) | rv::stride(4),
                             std::vector{0, 4, 8}));
    check("views::cartesian_product",
          std::ranges::distance(rv::cartesian_product(a, b)) == 9);
#if __cpp_lib_ranges_chunk
    std::string chunks;
    for (auto c : rv::iota(1, 8) | rv::chunk(3))
      chunks += std::format("{} ", c);
    check("views::chunk", chunks == "[1, 2, 3] [4, 5, 6] [7] ");
#endif
#if __cpp_lib_ranges_slide
    int windows = 0;
    for (auto w : rv::iota(1, 6) | rv::slide(3))
      windows += std::ranges::fold_left(w, 0, std::plus{});
    check("views::slide", windows == 6 + 9 + 12);
#endif
  }
  {
    // C++26 views: concat and indices.
    std::vector<int> a{1, 2}, b{3, 4, 5};
    check("views::concat (C++26)",
          std::ranges::equal(rv::concat(a, b), rv::iota(1, 6)));
    int sum = 0;
    for (auto i : rv::indices(4))
      sum += static_cast<int>(i);
    check("views::indices (C++26)", sum == 6);
  }
  {
    // std::format: widths, bases, floating point, ranges and tuples.
    check("std::format integers",
          std::format("[{:>5}|{:<4}|{:#x}|{:08b}]", 42, -7, 255, 5) ==
              "[   42|-7  |0xff|00000101]");
    check("std::format floating point",
          std::format("{:.3f} {:e} {}", 3.14159, 1234.5, 0.1) ==
              "3.142 1.234500e+03 0.1");
    check("std::format ranges",
          std::format("{} {}", std::vector{1, 2, 3}, std::pair{'a', 2.5}) ==
              "[1, 2, 3] ('a', 2.5)");
    std::string out;
    std::format_to(std::back_inserter(out), "{:*^9}", "mac");
    check("std::format_to", out == "***mac***");
    std::print("std::print {} {}\n", "works", 26);
  }
  {
    // Coroutines: a generator, read as a range, and an exception that
    // leaves the coroutine body.
    std::vector<int> fib;
    for (int f : fibonacci(100))
      fib.push_back(f);
    check("coroutine generator",
          fib == std::vector{0, 1, 1, 2, 3, 5, 8, 13, 21, 34, 55, 89});
    int got = 0, thrown = 0;
    try {
      for (int v : throws_after_one())
        got += v;
    } catch (int e) {
      thrown = e;
    }
    check("exception out of a coroutine", got == 1 && thrown == 7);
  }
#if __cpp_lib_generator
  {
    // std::generator, with a nested generator.
    check("std::generator",
          std::ranges::fold_left(count(1, 10), 0, std::plus{}) == 55);
    check("std::generator, ranges::elements_of",
          std::ranges::equal(tree(4), std::vector{4, 3, 2, 1, 0}));
  }
#endif
  {
    // std::expected and its monadic functions.
    auto twice = parse("21").transform([](int n) { return n * 2; });
    auto bad = parse("4x");
    check("std::expected", twice && *twice == 42 && !bad &&
                               bad.error() == "bad digit 'x'");
    check("std::expected::or_else",
          parse("").or_else([](const std::string &) {
                     return std::expected<int, std::string>(-1);
                   }).value() == -1);
  }
  {
    // std::flat_map and std::mdspan of C++23, and span::at of C++26.
    std::flat_map<std::string, int> m{{"b", 2}, {"a", 1}, {"c", 3}};
    check("std::flat_map", m.begin()->first == "a" && m.at("c") == 3);
    std::vector<int> v(12);
    std::iota(v.begin(), v.end(), 0);
    std::mdspan grid(v.data(), 3, 4);
    check("std::mdspan", grid[2, 1] == 9 && grid.extent(1) == 4);
    std::span sp(v);
    bool threw = false;
    try {
      (void)sp.at(12);
    } catch (const std::out_of_range &) {
      threw = true;
    }
    check("std::span::at (C++26)", sp.at(11) == 11 && threw);
  }
  {
    // The saturation arithmetic of C++26.
    check("std::saturating_add, std::saturating_mul (C++26)",
          std::saturating_add<signed char>(100, 100) == 127 &&
              std::saturating_mul<short>(-300, 300) == -32768 &&
              std::saturating_cast<unsigned char>(-5) == 0);
  }
  {
    // std::text_encoding (C++26) names the literal encoding. Its enum has
    // a member Macintosh, which is also a macro of the compiler: the
    // header keeps the macro out while it is read, and gives it back.
    constexpr auto lit = std::text_encoding::literal();
    check("std::text_encoding (C++26)",
          lit.mib() == std::text_encoding::UTF8 && lit.name() == std::string_view("UTF-8") &&
              Macintosh == 1);
  }
  {
    // std::filesystem: folders, files, listings, sizes and removal.
    namespace fs = std::filesystem;
    std::error_code ec;
    check("filesystem::create_directories",
          fs::create_directories("fs/a/b") && fs::is_directory("fs/a/b"));
    std::ofstream("fs/a/b/one.txt") << "classic";
    std::ofstream("fs/two.txt") << "Mac";
    check("filesystem::file_size", fs::file_size("fs/a/b/one.txt") == 7 &&
                                       fs::file_size("fs/two.txt") == 3);
    int files = 0;
    for (const auto &e : fs::recursive_directory_iterator("fs"))
      files += e.is_regular_file();
    check("filesystem::recursive_directory_iterator", files == 2);
    fs::rename("fs/two.txt", "fs/a/three.txt");
    check("filesystem::rename",
          !fs::exists("fs/two.txt") && fs::exists("fs/a/three.txt"));
    fs::resize_file("fs/a/three.txt", 1);
    check("filesystem::resize_file", fs::file_size("fs/a/three.txt") == 1);
    auto space = fs::space("fs", ec);
    check("filesystem::space", !ec && space.capacity >= space.free &&
                                   space.free > 0);
    fs::create_symlink("a", "fs/link", ec);
    check("filesystem::create_symlink",
          !ec && fs::is_symlink("fs/link") && fs::read_symlink("fs/link") == "a" &&
              fs::exists("fs/link/three.txt"));
    check("filesystem::remove_all",
          fs::remove_all("fs") == 6 && !fs::exists("fs"));
  }
#if __cpp_lib_inplace_vector
  {
    // std::inplace_vector (C++26): a vector with a fixed capacity.
    std::inplace_vector<int, 4> iv{1, 2, 3};
    iv.push_back(4);
    check("std::inplace_vector (C++26)",
          iv.size() == 4 && iv.try_push_back(5) == nullptr);
  }
#endif
  {
    // The C++26 language: pack indexing, "_" more than once in a scope,
    // and a structured binding as a condition.
    auto _ = 1;
    auto _ = 2;
    check("pack indexing (C++26)", last(1, 'x', 3.5) == 3.5);
    if (auto [q, r] = divmod(17, 5))
      check("structured binding as a condition (C++26)", q == 3 && r == 2);
    else
      check("structured binding as a condition (C++26)", false);
  }
  std::printf(failures ? "FAILED\n" : "all ok\n");
  return failures != 0;
}
