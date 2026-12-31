// expect: 'g' holds a borrow inside a class that doesn't declare lifetime parameters
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ U p=mk(); auto g=[&r=p]{ r.reset(); }; g(); return *p; }
