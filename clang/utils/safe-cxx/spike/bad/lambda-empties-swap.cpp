// expect: dereferencing 'p', which may be null here
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ U p=mk(); auto g=[&]{ U _Nullable q; std::swap(p,q); }; g(); return *p; }
