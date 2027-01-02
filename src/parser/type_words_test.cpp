// The words that take the place of types no program can write.

#include "src/parser/type_words.h"

#include <string>
#include <string_view>

#include "src/parser/diagnostic.h"
#include "src/testing/test_assert.h"
#include "src/testing/unwritable_code.h"

namespace {

using cinder::described_mark;
using cinder::diagnostic;
using cinder::diagnostic_level;
using cinder::testing::expect;
using cinder::unknown_mark;
using cinder::unwritable;

/// `message`, then each note that reading it added.
auto read(std::string message) -> std::string {
  const auto out = cinder::in_writable_words(
      diagnostic(diagnostic_level::error, std::move(message)));
  auto text = out.message;
  for (const auto &child : out.children) {
    text += " | " + child.message;
  }
  return text;
}

auto expect_read(std::string message, std::string_view wanted) -> void {
  const auto got = read(std::move(message));
  expect(got == wanted,
         "expected \"" + std::string(wanted) + "\", got \"" + got + "\"");
}

} // namespace

auto main() -> int {
  const auto a = unknown_mark(unwritable::type, 7);
  const auto b = unknown_mark(unwritable::type, 8);
  const auto n = unknown_mark(unwritable::number, 9);
  const auto iter = described_mark("the iterator of a loop over `&C`");

  // The whole of a quoted type becomes words.
  expect_read("expected `" + iter + "`, found `int32`",
              "expected the iterator of a loop over `&C`, found `int32`");
  expect_read("a value of type `" + a + "`",
              "a value of a type that is not known yet");
  expect_read("no method `f` on type `" + iter + "`",
              "no method `f` on the iterator of a loop over `&C`");
  expect_read("Stop. `" + iter + "` is not `copy`",
              "Stop. The iterator of a loop over `&C` is not `copy`");

  // A part of a larger type gets a name, and a note explains it.
  expect_read("found `list[" + a + "]`",
              "found `list[T1]` | `T1` stands for a type that is not known yet");
  expect_read("`list[" + a + "]` and `list[" + b + "]` and `&" + a + "`",
              "`list[T1]` and `list[T2]` and `&T1` | `T1` and `T2` stand for "
              "types that are not known yet");
  expect_read("found `array[T1, " + n + "]`",
              "found `array[T1, N1]` | `N1` stands for a number that is not "
              "known yet");
  expect_read("`T1` is not `option[" + a + "]`",
              "`T1` is not `option[T2]` | `T2` stands for a type that is not "
              "known yet");
  expect_read("found `option[" + iter + "]`",
              "found `option[T1]` | `T1` stands for the iterator of a loop over "
              "`&C`");

  // Words that hold a mark themselves.
  expect_read(
      "found `" +
          described_mark("the iterator of a loop over `&list[" + a + "]`") + "`",
      "found the iterator of a loop over `&list[T1]` | `T1` stands for a type "
      "that is not known yet");

  // Words do not fit everywhere.
  expect_read("a `" + a + "` value",
              "a `T1` value | `T1` stands for a type that is not known yet");

  // The compiler's names for its copies.
  expect_read("`first$int32$m1` calls `list::push$list_int32_`",
              "`first` calls `list::push`");
  expect_read("unexpected `$` and `\"a$b\"` and a$b",
              "unexpected `$` and `\"a$b\"` and a$b");

  // What the tests of rendered diagnostics look for.
  using cinder::testing::unwritable_code;
  for (const auto *const bad :
       {"found `list[_]`", "found `result[_, int32]`", "found `array[int32, _]`",
        "as `first$int32`", "found \x01t1\x02"}) {
    expect(!unwritable_code(bad).empty(), std::string("not seen: ") + bad);
  }
  for (const auto *const good :
       {"found `list[T1]`", "a parameter `F[_]`", "`@some(_)` and `(_, 1)`",
        "   12 |   let _ = f$x", "unexpected `$`", "`xs[_x]`"}) {
    expect(unwritable_code(good).empty(), std::string("refused: ") + good);
  }
  return 0;
}
