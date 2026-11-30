#include <pyvec.hpp>

int main() {
    pycontainer::pyvec<int> values{3, 1, 2};
    values.sort();
    return values.size() == 3 && values.front() == 1 && values.back() == 3 ? 0 : 1;
}
