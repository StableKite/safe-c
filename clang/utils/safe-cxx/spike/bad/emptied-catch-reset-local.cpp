// expect: dereferencing 'a', which may be null here
#include <memory>
#include <stdexcept>
void g();
int f(){ auto a = std::make_unique<int>(1); try { a.reset(); g(); } catch (const std::exception &) { return *a; } return 0; }
int main() { return 0; }
