// A test harness with no dependencies, because the engine has none either.
#include <cstdint>
#pragma once
#include <cstdio>
#include <cstring>
#include <vector>

namespace t {

struct Case { const char* name; void (*fn)(); };
inline std::vector<Case>& cases() { static std::vector<Case> v; return v; }
inline int checks = 0, failures = 0;
inline const char* current = "";

struct Reg { Reg(const char* n, void (*f)()) { cases().push_back({n, f}); } };

inline void fail(const char* file, int line, const char* expr) {
    ++failures;
    std::printf("  FAIL %s:%d  %s\n", file, line, expr);
}

inline int run() {
    for (auto& c : cases()) {
        current = c.name;
        const int before = failures;
        c.fn();
        std::printf("%s %s\n", failures == before ? "  ok  " : "  XX  ", c.name);
    }
    std::printf("\n%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}

}  // namespace t

#define TEST(name)                                                   \
    static void name();                                              \
    static ::t::Reg reg_##name(#name, &name);                        \
    static void name()

#define CHECK(expr)                                                  \
    do { ++::t::checks;                                              \
         if (!(expr)) ::t::fail(__FILE__, __LINE__, #expr); } while (0)

#define CHECK_EQ(a, b)                                               \
    do { ++::t::checks;                                              \
         auto va_ = (a); auto vb_ = (b);                             \
         if (!(va_ == vb_)) {                                        \
             ::t::fail(__FILE__, __LINE__, #a " == " #b);            \
             std::printf("       lhs=%lld rhs=%lld\n",               \
                         (long long)va_, (long long)vb_);            \
         } } while (0)

// Iteration counts are divided by this so sanitizer builds -- which run 10-20x
// slower -- still exercise the same code paths in seconds rather than minutes.
namespace t {
#if defined(VTX_SANITIZED)
inline constexpr std::uint64_t kScale = 40;
#else
inline constexpr std::uint64_t kScale = 1;
#endif
}
