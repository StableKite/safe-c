// expect: passing a smart pointer that may be null to parameter 'p', which is not declared _Nullable
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ U p=mk(); auto g=[&]{ eat(std::move(p)); }; g(); g(); return *p; }
