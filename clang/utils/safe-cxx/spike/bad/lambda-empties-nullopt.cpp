// expect: dereferencing 'o', which may be null here
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ std::optional<int> o=1; auto g=[&]{ o=std::nullopt; }; if(o){ g(); return *o; } return 0; }
