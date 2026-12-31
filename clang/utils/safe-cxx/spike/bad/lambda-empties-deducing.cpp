// expect: dereferencing 's', which may be null here
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ auto g=[s=mk()](this auto &self,int n)->int{ int x=*s; if(n) return self(n-1); s.reset(); return x; }; g(0); return g(0); }
