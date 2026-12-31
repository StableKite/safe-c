#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ U p=mk(); auto g=[&]{ p.reset(); }; g(); return p?*p:0; }
