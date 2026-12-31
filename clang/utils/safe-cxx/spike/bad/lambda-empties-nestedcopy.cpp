// expect: 'h' holds a borrow inside a class that doesn't declare lifetime parameters
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ auto g=[s=mk()]() mutable { auto h=[&]{ s.reset(); }; int x=*s; h(); return x; }; g(); return g(); }
