// expect: dereference of nullable pointer 'U' (aka 'std::unique_ptr<int>')
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
void z(U _Nullable &r);
int f(){ U p=mk(); auto g=[&]{ z(p); }; g(); return *p; }
