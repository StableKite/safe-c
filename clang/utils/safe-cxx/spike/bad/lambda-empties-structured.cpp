// expect: moving out of element 't.first'
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ auto g=[t=std::pair<U,int>(mk(),1)]() mutable { int x=*t.first; eat(std::move(t.first)); return x; }; g(); return g(); }
