// SPDX-License-Identifier: MIT
// A deliberately tiny test harness (no external dependencies, so the repo builds offline).
#pragma once

#include <cmath>
#include <cstdio>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace tt {

struct Case {
    const char* name;
    std::function<void()> fn;
};

inline std::vector<Case>& registry() {
    static std::vector<Case> r;
    return r;
}

struct Failure {
    std::string msg;
};

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) { registry().push_back({name, std::move(fn)}); }
};

template <class A, class B>
std::string describe(const A& a, const B& b) {
    std::ostringstream os;
    if constexpr (requires { os << a; os << b; }) os << " (" << a << " vs " << b << ")";
    return os.str();
}

}  // namespace tt

#define TT_CAT2(a, b) a##b
#define TT_CAT(a, b) TT_CAT2(a, b)
#define TEST(name)                                                         \
    static void TT_CAT(test_fn_, name)();                                  \
    static tt::Registrar TT_CAT(test_reg_, name)(#name, TT_CAT(test_fn_, name)); \
    static void TT_CAT(test_fn_, name)()

#define TT_FAIL(text)                                                                  \
    throw tt::Failure {                                                                \
        std::string(__FILE__) + ":" + std::to_string(__LINE__) + ": " + (text)         \
    }

#define CHECK(cond)                                  \
    do {                                             \
        if (!(cond)) TT_FAIL("CHECK(" #cond ")");    \
    } while (0)

#define CHECK_EQ(a, b)                                                        \
    do {                                                                      \
        const auto& tt_a = (a);                                               \
        const auto& tt_b = (b);                                               \
        if (!(tt_a == tt_b))                                                  \
            TT_FAIL("CHECK_EQ(" #a ", " #b ")" + tt::describe(tt_a, tt_b));   \
    } while (0)

#define CHECK_NEAR(a, b, tol)                                                          \
    do {                                                                               \
        const double tt_a = static_cast<double>(a), tt_b = static_cast<double>(b);     \
        if (!(std::fabs(tt_a - tt_b) <= (tol)))                                        \
            TT_FAIL("CHECK_NEAR(" #a ", " #b ")" + tt::describe(tt_a, tt_b));          \
    } while (0)

#define CHECK_THROWS(expr)                               \
    do {                                                 \
        bool tt_threw = false;                           \
        try {                                            \
            (void)(expr);                                \
        } catch (...) {                                  \
            tt_threw = true;                             \
        }                                                \
        if (!tt_threw) TT_FAIL("expected throw: " #expr); \
    } while (0)
