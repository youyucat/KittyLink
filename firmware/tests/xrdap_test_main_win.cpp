// SPDX-License-Identifier: Apache-2.0
#include <cstdio>

#include "check.hpp"

int main()
{
  int failed = 0;
  for (const auto& test : XrDapTest::Cases())
  {
    XrDapTest::CurrentCase() = test.name;
    const int before = XrDapTest::Failures();
    test.fn();
    const bool ok = XrDapTest::Failures() == before;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", test.name);
    failed += ok ? 0 : 1;
  }
  std::printf("%zu cases, %d failed\n", XrDapTest::Cases().size(), failed);
  return failed == 0 ? 0 : 1;
}
