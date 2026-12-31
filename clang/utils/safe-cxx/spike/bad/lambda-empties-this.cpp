// expect: resetting non-null member 'p'
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
struct B{ U p=mk(); int f(){ auto g=[this]{ p.reset(); }; g(); return *p; } };
