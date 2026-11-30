// A tiny test harness: no framework, no dependencies.
#pragma once

#include <iostream>
#include <string_view>

namespace test {

inline int failures = 0;
inline int total = 0;

template <typename Actual, typename Expected>
void expectEqual(std::string_view name, const Actual& actual, const Expected& expected)
{
    ++total;
    if (actual == expected)
        return;
    ++failures;
    std::cerr << "FAIL: " << name << "\n"
              << "  expected: " << expected << "\n"
              << "  actual:   " << actual << "\n";
}

inline void expect(std::string_view name, bool condition)
{
    ++total;
    if (condition)
        return;
    ++failures;
    std::cerr << "FAIL: " << name << "\n";
}

inline int summary(std::string_view suite)
{
    if (failures == 0) {
        std::cout << suite << ": all " << total << " tests passed\n";
        return 0;
    }
    std::cerr << suite << ": " << failures << " of " << total << " tests failed\n";
    return 1;
}

} // namespace test
