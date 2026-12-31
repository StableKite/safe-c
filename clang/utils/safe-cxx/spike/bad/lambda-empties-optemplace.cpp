// expect: dereferencing 'o', which may be null here
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ std::optional<int> o; auto g=[&]{ o.emplace(1); }; o.emplace(2); auto h=[&]{ o.reset(); }; h(); return *o; }
