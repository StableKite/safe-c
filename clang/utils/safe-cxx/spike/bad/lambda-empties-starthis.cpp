// expect: resetting non-null member 'p'
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
struct B{ std::shared_ptr<int> p=std::make_shared<int>(1); int f(){ auto g=[*this]() mutable { int x=*p; p.reset(); return x; }; g(); return g(); } };
