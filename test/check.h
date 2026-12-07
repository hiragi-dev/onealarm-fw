// テスト用の最小限の仕組み。外部のテストフレームワークを取得せずにMacでビルドするため
#pragma once

#include <stdio.h>

#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace check {

struct Case {
  const char *name;
  std::function<void()> body;
};

inline std::vector<Case> &cases() {
  static std::vector<Case> list;
  return list;
}

inline int &failures() {
  static int n = 0;
  return n;
}

struct Register {
  Register(const char *name, std::function<void()> body) {
    cases().push_back({name, std::move(body)});
  }
};

template <typename A, typename B>
void expectEq(const A &actual, const B &expected, const char *expr,
              const char *file, int line) {
  if (actual == expected)
    return;
  std::ostringstream a, e;
  a << actual;
  e << expected;
  printf("  %s:%d: %s\n    実際: %s\n    期待: %s\n", file, line, expr,
         a.str().c_str(), e.str().c_str());
  failures()++;
}

inline int runAll() {
  int failedCases = 0;
  for (const auto &c : cases()) {
    int before = failures();
    c.body();
    bool ok = failures() == before;
    if (!ok)
      failedCases++;
    printf("%s %s\n", ok ? "ok  " : "FAIL", c.name);
  }
  printf("\n%zu件中%d件が失敗\n", cases().size(), failedCases);
  return failedCases == 0 ? 0 : 1;
}

} // namespace check

#define CHECK_CONCAT2(a, b) a##b
#define CHECK_CONCAT(a, b) CHECK_CONCAT2(a, b)
// TEST_CASE("名前") { ... } の形で書く
#define TEST_CASE(name)                                                        \
  static void CHECK_CONCAT(test_fn_, __LINE__)();                              \
  static check::Register CHECK_CONCAT(test_reg_, __LINE__)(                    \
      name, CHECK_CONCAT(test_fn_, __LINE__));                                 \
  static void CHECK_CONCAT(test_fn_, __LINE__)()
#define CHECK_EQ(actual, expected)                                             \
  check::expectEq((actual), (expected), #actual " == " #expected, __FILE__,     \
                  __LINE__)
#define CHECK(cond) CHECK_EQ((bool)(cond), true)
