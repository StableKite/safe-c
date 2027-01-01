#include <optional>
#include <string>
int f(){ std::optional<std::string> o; o.emplace(3, 'x'); return int(o->size()); }
int main() { return 0; }
