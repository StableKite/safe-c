// expect: a std::function holding a reference, view, iterator or a lambda that borrows
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ U p=mk(); std::function<void()> g=[&]{ p.reset(); }; if(p){ g(); return *p; } return 0; }
