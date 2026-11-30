#include <pyvec/pyvec.hpp>

int main() {
    auto values = pyvec::PyVec<int>::adopt({3, 1, 2});
    values.sort();
    return values.size() == 3 && values.front() == 1 && values.back() == 3 ? 0 : 1;
}
