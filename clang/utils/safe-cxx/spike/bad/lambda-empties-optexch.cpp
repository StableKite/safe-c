// expect: dereferencing 'o', which may be null here
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ std::optional<int> o=1; auto g=[&]{ return std::exchange(o,std::nullopt).has_value(); }; g(); return *o; }
