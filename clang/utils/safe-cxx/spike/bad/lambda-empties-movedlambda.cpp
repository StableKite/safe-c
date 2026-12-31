// expect: 'g' is used after it was moved from
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ auto g=[s=mk()]{ return *s; }; auto h=std::move(g); return g(); }
