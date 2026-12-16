// Host stand-in for util/Logger.hpp, for tests/test_privacy_cover.cpp only.
#pragma once
#include <iostream>
#include <sstream>

namespace privacy_test {
inline bool verbose = false;
inline void log(const char *level, const std::string &msg) {
  if (verbose)
    std::cerr << level << ": " << msg << "\n";
}
} // namespace privacy_test

#define PRIVACY_TEST_LOG(level, msg)                                           \
  do {                                                                         \
    std::ostringstream privacy_test_os;                                        \
    privacy_test_os << msg;                                                    \
    privacy_test::log(level, privacy_test_os.str());                           \
  } while (0)
#define LOG_ERROR(msg) PRIVACY_TEST_LOG("ERROR", msg)
#define LOG_WARN(msg) PRIVACY_TEST_LOG("WARN", msg)
#define LOG_INFO(msg) PRIVACY_TEST_LOG("INFO", msg)
#define LOG_DEBUG(msg) PRIVACY_TEST_LOG("DEBUG", msg)
