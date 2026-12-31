// expect: capturing a non-const object by reference is not allowed
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ U p=mk(); [&]{ p.reset(); }(); return *p; }
