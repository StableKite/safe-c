// expect: a lambda that borrows and may outlive the call
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
template<class F> void run(F &&g){ g(); }
int f(){ U p=mk(); run([&]{ p.reset(); }); return *p; }
