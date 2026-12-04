#pragma once
#include <cstdlib>
namespace nano {
// Fault-injection and trace switches read from NANO_TEST_* variables. They are
// compiled out unless the build defines NANO_ENABLE_TEST_HOOKS, so production
// binaries ignore these variables entirely.
inline const char* test_hook(const char* name) {
#ifdef NANO_ENABLE_TEST_HOOKS
  return std::getenv(name);
#else
  (void)name;
  return nullptr;
#endif
}
} // namespace nano
