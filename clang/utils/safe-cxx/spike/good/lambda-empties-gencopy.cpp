#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ auto g=[s=mk()](auto) mutable { ++*s; return *s; }; g(1); return g(1); }
