// 极简测试框架：不依赖 GTest，避免在虚拟机上折腾 libgtest-dev。
//
// 用法：
//   check::begin("用例名");
//   CHECK_TRUE(cond);
//   CHECK_EQ(a, b);
//   check::end("用例名");
//   ...
//   return check::summary();

#pragma once

#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>

namespace check {

inline int g_checks = 0;
inline int g_failures = 0;
inline const char* g_current = "";
/// 命令行过滤：非空时只运行名字包含该子串的用例
inline const char* g_filter = nullptr;

inline bool selected(const char* name) {
    if (g_filter == nullptr || g_filter[0] == '\0') {
        return true;
    }
    return std::strstr(name, g_filter) != nullptr;
}

inline void begin(const char* name) {
    g_current = name;
    std::printf("[ RUN      ] %s\n", name);
}

inline void end(const char* name) {
    std::printf("[     DONE ] %s\n", name);
}

inline void pass() { ++g_checks; }

inline void fail(const char* file, int line, const std::string& detail) {
    ++g_checks;
    ++g_failures;
    std::fprintf(stderr,
                 "\n[     FAIL ] %s\n"
                 "             at %s:%d\n"
                 "             %s\n",
                 g_current, file, line, detail.c_str());
}

template <typename T>
std::string show(const T& value) {
    std::ostringstream os;
    os << value;
    return os.str();
}

inline std::string show(bool value) { return value ? "true" : "false"; }

inline std::string show(const std::string& value) { return '"' + value + '"'; }

inline int summary() {
    std::printf("\n========================================\n");
    std::printf("  checks: %d   failures: %d\n", g_checks, g_failures);
    std::printf("========================================\n");
    return g_failures == 0 ? 0 : 1;
}

}  // namespace check

#define CHECK_TRUE(expr)                                          \
    do {                                                          \
        if (expr) {                                               \
            ::check::pass();                                      \
        } else {                                                  \
            ::check::fail(__FILE__, __LINE__, #expr " 为 false"); \
        }                                                         \
    } while (0)

#define CHECK_FALSE(expr)                                          \
    do {                                                           \
        if (!(expr)) {                                             \
            ::check::pass();                                       \
        } else {                                                   \
            ::check::fail(__FILE__, __LINE__, #expr " 为 true");   \
        }                                                          \
    } while (0)

#define CHECK_EQ(a, b)                                                        \
    do {                                                                      \
        /* 按值捕获，不用 const auto&                                         \
         * 原因：若实参是「临时对象的成员」（如 opt().value 或 ptr_temp->x）， \
         * 绑定 const 引用不会延长临时对象的生命周期，比较时读到的是垃圾值。  \
         * 按值拷贝让这个陷阱不可能再出现。                                   \
         * 代价/边界：要求实参可拷贝（不要传 atomic/unique_ptr/mutex）；      \
         * 也不要用 CHECK_EQ("a", "a") —— auto 会把字符数组退化成指针，比的是地址。 */ \
        const auto check_lhs_ = (a);                                          \
        const auto check_rhs_ = (b);                                          \
        if (check_lhs_ == check_rhs_) {                                       \
            ::check::pass();                                                  \
        } else {                                                              \
            ::check::fail(__FILE__, __LINE__,                                 \
                          std::string(#a " == " #b "  (left=") +              \
                              ::check::show(check_lhs_) + ", right=" +        \
                              ::check::show(check_rhs_) + ")");               \
        }                                                                     \
    } while (0)

// 浮点数不要用 == 比（例如 4660 * 0.01 并不精确等于 46.6）
#define CHECK_NEAR(a, b, tol)                                                  \
    do {                                                                       \
        const double check_lhs_ = static_cast<double>(a);                      \
        const double check_rhs_ = static_cast<double>(b);                      \
        const double check_diff_ = check_lhs_ - check_rhs_;                    \
        const double check_abs_ = check_diff_ < 0 ? -check_diff_ : check_diff_; \
        if (check_abs_ <= (tol)) {                                             \
            ::check::pass();                                                   \
        } else {                                                               \
            ::check::fail(__FILE__, __LINE__,                                  \
                          std::string(#a " ≈ " #b "  (left=") +                \
                              ::check::show(check_lhs_) + ", right=" +         \
                              ::check::show(check_rhs_) + ", diff=" +          \
                              ::check::show(check_diff_) + ")");               \
        }                                                                      \
    } while (0)
