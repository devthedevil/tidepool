// SPDX-License-Identifier: MIT
#include <chrono>
#include <cstring>
#include <exception>

#include "test_framework.hpp"

int main(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int passed = 0, failed = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (const auto& c : tt::registry()) {
        if (filter && !std::strstr(c.name, filter)) continue;
        try {
            c.fn();
            ++passed;
            std::printf("[ PASS ] %s\n", c.name);
        } catch (const tt::Failure& f) {
            ++failed;
            std::printf("[ FAIL ] %s\n         %s\n", c.name, f.msg.c_str());
        } catch (const std::exception& e) {
            ++failed;
            std::printf("[ FAIL ] %s\n         unexpected exception: %s\n", c.name, e.what());
        }
    }
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("\n%d passed, %d failed (%.2fs)\n", passed, failed, secs);
    return failed == 0 ? 0 : 1;
}
