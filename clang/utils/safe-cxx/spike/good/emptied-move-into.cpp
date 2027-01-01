#include <memory>
#include <utility>
#include <vector>
void g();
struct A { int v = 0; bool valid() const { return v > 0; } int n() const { return v; } }; int f(std::vector<std::shared_ptr<const A>> &v, std::shared_ptr<const A> a){ if (!a->valid()) return 0; int n = a->n(); g(); n += a->n(); v.push_back(std::move(a)); return n; }
int main() { return 0; }
