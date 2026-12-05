#include "test_framework.hpp"

int main(int argc, char** argv) {
    const std::string_view filter = argc > 1 ? argv[1] : "";
    return toy::test::run_all(filter);
}
