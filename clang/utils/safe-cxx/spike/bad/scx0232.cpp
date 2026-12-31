// expect: [SCX0232]
// example: SCX0232
#include <cctype>
bool letter(char c) { return std::isalpha(c); }
int main() { return letter(static_cast<char>(200)); }
