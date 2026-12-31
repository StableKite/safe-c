// expect: a std::function holding a reference, view, iterator or a lambda that borrows
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
void run(const std::function<void()>&g){ g(); }
int f(){ U p=mk(); if(p){ run([&]{ p.reset(); }); return *p; } return 0; }
