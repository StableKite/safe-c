// expect: dereferencing 'o', which may be null here
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ auto g=[o=std::optional<int>(1)]() mutable { int x=*o; o.reset(); return x; }; g(); return g(); }
