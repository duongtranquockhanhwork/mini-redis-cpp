#include "test.hpp"

// Optional argument: only run tests whose name contains it.
int main(int argc, char** argv) {
    const std::string filter = argc > 1 ? argv[1] : "";
    int ran = 0;
    int failed = 0;
    for (const auto& [name, body] : test::cases()) {
        if (name.find(filter) == std::string::npos) continue;
        const int before = test::failures;
        body();
        const bool ok = test::failures == before;
        std::cout << (ok ? "ok    " : "FAIL  ") << name << "\n";
        ++ran;
        failed += !ok;
    }
    std::cout << ran - failed << "/" << ran << " tests passed\n";
    return failed == 0 && ran > 0 ? 0 : 1;
}
