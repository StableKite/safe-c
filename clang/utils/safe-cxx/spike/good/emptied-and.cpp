#include <optional>
int use(int);
int f(std::optional<int> o, bool b){ if (o && b && use(*o)) return *o; return 0; }
int main() { return 0; }
