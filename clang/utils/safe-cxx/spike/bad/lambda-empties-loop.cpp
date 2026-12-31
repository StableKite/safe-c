// expect: dereferencing 'p', which may be null here
#include <memory>
#include <functional>
#include <vector>
#include <utility>
#include <optional>
using U = std::unique_ptr<int>;
void eat(U p);
U mk();
int f(){ U p=mk(); auto g=[&]{ p.reset(); }; int s=0; for(int i=0;i<2;++i){ if(p) { s+=1; } g(); s+=*p; } return s; }
