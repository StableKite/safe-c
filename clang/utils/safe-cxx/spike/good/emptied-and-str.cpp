#include <optional>
#include <string>
int f(std::optional<std::string> o){ if (o && o->substr(1) == "a") return int(o->size()); return 0; }
int main() { return 0; }
