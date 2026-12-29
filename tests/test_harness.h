#pragma once

#include <cstdio>
#include <vector>

namespace test_harness {

struct TestEntry {
  const char* name;
  void (*fn)();
};

inline std::vector<TestEntry>& Tests() {
  static std::vector<TestEntry> tests;
  return tests;
}

inline int& Failures() {
  static int failures = 0;
  return failures;
}

struct Registrar {
  Registrar(const char* name, void (*fn)()) { Tests().push_back({name, fn}); }
};

inline int RunAll() {
  int failed_tests = 0;
  for (const TestEntry& test : Tests()) {
    const int before = Failures();
    test.fn();
    if (Failures() != before) {
      ++failed_tests;
      std::printf("[ FAIL ] %s\n", test.name);
    } else {
      std::printf("[  OK  ] %s\n", test.name);
    }
  }
  std::printf("%zu tests, %d failed, %d failed checks\n", Tests().size(),
              failed_tests, Failures());
  return Failures() == 0 ? 0 : 1;
}

}  // namespace test_harness

#define TEST(name)                                                    \
  static void name();                                                 \
  static ::test_harness::Registrar test_registrar_##name(#name, name); \
  static void name()

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "  check failed at %s:%d: %s\n", __FILE__,       \
                   __LINE__, #cond);                                         \
      ++::test_harness::Failures();                                          \
    }                                                                        \
  } while (0)
