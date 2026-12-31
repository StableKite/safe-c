// example: SCX0232
#include <cctype>
bool letter(char c) { return std::isalpha(static_cast<unsigned char>(c)); }
int main() { return letter('a') ? 0 : 1; }
