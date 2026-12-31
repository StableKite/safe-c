// expect: 'g' holds a borrow inside a class that doesn't declare lifetime parameters
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(int *_Nonnull q){ int *_Nullable p=q; auto g=[&]{ p=nullptr; }; if(p){ g(); return *p; } return 0; }
