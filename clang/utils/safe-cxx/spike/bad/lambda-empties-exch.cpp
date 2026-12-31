// expect: returning a value that may be null from a function whose result is not declared _Nullable
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ U p=mk(); auto g=[&]{ return std::exchange(p,nullptr); }; auto q=g(); return *p; }
