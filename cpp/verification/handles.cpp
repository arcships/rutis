// Exercise the emitted expressions at the signed ABI boundary and page transitions.
#include "../src/module_handles.hpp"
#include "../src/contracts.hpp"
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
    namespace rule=rutis_checked;
    for (unsigned a=0;a<9;++a) for (unsigned b=0;b<9;++b) {
        auto accepts=a==b || (a==4 && b==3);
        if (rule::accepts(a,b)!=accepts || rule::deferred(a,b)!=(!b || accepts) ||
            rule::outlives(a,b)!=(a<b) || rule::unique(a,b)!=(!a && !b) || rule::linked(a,b)!=(a==1 && b==1) ||
            rule::escapes(a,b)!=(a==1 && b==1) ||
            rule::pick(a,b)!=((!a && b==1) || (a==1 && !b))) return 2;
        for (unsigned c=0;c<9;++c) for (unsigned d=0;d<9;++d) {
            if (rule::reusable(a,b,c,d)!=(a==1 && b==1 && !c && d==1)) return 3;
            if (a>=b || c>=d) continue;
            bool hit=false,all=true;
            for (auto slot=c;slot<d;++slot) {
                bool inside=a<=slot && slot<b;
                hit=hit || inside;
                all=all && inside;
            }
            if (rule::overlap(a,b,c,d)!=hit || rule::covers(a,b,c,d)!=all) return 4;
        }
    }
    std::puts("PASS native contract predicates");
}
