// Exercise the emitted expressions at the signed ABI boundary and page transitions.
#include "../src/module_handles.hpp"
#include <climits>
#include <initializer_list>
#include <cstdio>

using namespace rutis::handles;
static_assert(LLONG_MAX==9223372036854775807LL);
static_assert(last_page()==36028797018963967ULL);
static_assert(pack(last_page(),255)==LLONG_MAX);
static_assert(pack(1,0)>0);

int main() {
    for (unsigned long long p : {1ULL,2ULL,257ULL,last_page()-1,last_page()}) {
        for (unsigned s=0;s<256;++s) {
            auto id=pack(p,s);
            if (id>LLONG_MAX || page(id)!=p || slot(id)!=s ||
                index(id,0)!=s || index(id,p-1)!=id-256) return 1;
        }
    }
    std::puts("PASS native handle arithmetic");
}
