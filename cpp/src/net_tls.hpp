#pragma once
#include <cstdlib>
#include <string>
#include <stdexcept>
#ifndef __ftl_windows__
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#else
// Keep the FTLC executable usable for local projects without a TLS install.
// Only load a matching pair from the executable's directory or an explicit
// absolute directory. Never search a project's working directory or PATH.
namespace rutis::net {
extern "C" {
void* LoadLibraryExA(const char*,void*,unsigned) __attribute__((import_module("kernel32.dll"))) __attribute__((import_name("LoadLibraryExA")));
void* GetProcAddress(void*,const char*) __attribute__((import_module("kernel32.dll"))) __attribute__((import_name("GetProcAddress")));
int FreeLibrary(void*) __attribute__((import_module("kernel32.dll"))) __attribute__((import_name("FreeLibrary")));
}
struct Libraries {
    void *crypto=nullptr,*ssl=nullptr;
    Libraries() {
        auto dir=std::getenv("RUTIS_OPENSSL_DIR");
        std::string prefix=dir ? dir : "";
        if (!prefix.empty()) {
            if (prefix.size()<3 || prefix[1]!=':' || (prefix[2]!='/' && prefix[2]!='\\'))
                throw std::runtime_error("RUTIS_OPENSSL_DIR must be absolute");
            prefix+='/';
        }
        auto flags=prefix.empty() ? 0xa00u : 0x900u;
        for (auto ver : {"4","3"}) {
            auto suffix=std::string("-")+ver+"-x64.dll";
            crypto=LoadLibraryExA((prefix+"libcrypto"+suffix).c_str(),nullptr,flags);
            if (!crypto) continue;
            ssl=LoadLibraryExA((prefix+"libssl"+suffix).c_str(),nullptr,flags);
            if (ssl) return;
            FreeLibrary(crypto);
        }
        throw std::runtime_error("remote connections need OpenSSL 3 or 4 (RUTIS_OPENSSL_DIR)");
    }
};
inline void* symbol(const char* name) {
    static Libraries libs;
    auto address=GetProcAddress(libs.ssl,name);
    if (!address) address=GetProcAddress(libs.crypto,name);
    if (!address) throw std::runtime_error(std::string("OpenSSL missing ")+name);
    return address;
}
struct SSL_CTX;
struct SSL;
constexpr int SSL_VERIFY_PEER=1,SSL_FILETYPE_PEM=1,SSL_ERROR_WANT_READ=2,SSL_ERROR_WANT_WRITE=3,
              SSL_CTRL_SET_TLSEXT_HOSTNAME=55, TLSEXT_NAMETYPE_host_name=0,
              SSL_CTRL_SET_MIN_PROTO_VERSION=123,TLS1_2_VERSION=0x303;
#define NET_FN(ret,name,definition,signature,arguments) \
    extern "C" ret win_##name signature __attribute__((import_module("*"))); \
    inline ret name definition { static auto fn=symbol(#name); return win_##name arguments; }
NET_FN(int,RAND_bytes,(unsigned char* b,int n),(void*,unsigned char*,int),(fn,b,n))
NET_FN(int,EVP_EncodeBlock,(unsigned char* a,const unsigned char* b,int n),(void*,unsigned char*,const unsigned char*,int),(fn,a,b,n))
NET_FN(unsigned char*,SHA1,(const unsigned char* b,size_t n,unsigned char* d),(void*,const unsigned char*,size_t,unsigned char*),(fn,b,n,d))
NET_FN(int,CRYPTO_memcmp,(const void* x,const void* y,size_t n),(void*,const void*,const void*,size_t),(fn,x,y,n))
NET_FN(void*,TLS_method,(),(void*),(fn))
NET_FN(SSL_CTX*,SSL_CTX_new,(void* m),(void*,void*),(fn,m))
NET_FN(void,SSL_CTX_free,(SSL_CTX* c),(void*,SSL_CTX*),(fn,c))
NET_FN(int,SSL_CTX_ctrl,(SSL_CTX* c,int i,int n,void* p),(void*,SSL_CTX*,int,int,void*),(fn,c,i,n,p))
NET_FN(int,SSL_CTX_use_certificate_chain_file,(SSL_CTX* c,const char* f),(void*,SSL_CTX*,const char*),(fn,c,f))
NET_FN(int,SSL_CTX_use_PrivateKey_file,(SSL_CTX* c,const char* f,int t),(void*,SSL_CTX*,const char*,int),(fn,c,f,t))
NET_FN(int,SSL_CTX_check_private_key,(SSL_CTX* c),(void*,SSL_CTX*),(fn,c))
NET_FN(void,SSL_CTX_set_verify,(SSL_CTX* c,int m,void* p),(void*,SSL_CTX*,int,void*),(fn,c,m,p))
NET_FN(int,SSL_CTX_load_verify_locations,(SSL_CTX* c,const char* f,const char* d),(void*,SSL_CTX*,const char*,const char*),(fn,c,f,d))
NET_FN(int,SSL_CTX_set_default_verify_paths,(SSL_CTX* c),(void*,SSL_CTX*),(fn,c))
NET_FN(SSL*,SSL_new,(SSL_CTX* c),(void*,SSL_CTX*),(fn,c))
NET_FN(void,SSL_free,(SSL* s),(void*,SSL*),(fn,s))
NET_FN(int,SSL_set_fd,(SSL* s,int f),(void*,SSL*,int),(fn,s,f))
NET_FN(int,SSL_ctrl,(SSL* s,int c,int n,void* p),(void*,SSL*,int,int,void*),(fn,s,c,n,p))
NET_FN(int,X509_VERIFY_PARAM_set1_host,(void* p,const char* h,size_t n),(void*,void*,const char*,size_t),(fn,p,h,n))
NET_FN(void*,SSL_get0_param,(SSL* s),(void*,SSL*),(fn,s))
NET_FN(int,X509_VERIFY_PARAM_set1_ip_asc,(void* p,const char* h),(void*,void*,const char*),(fn,p,h))
NET_FN(int,SSL_accept,(SSL* s),(void*,SSL*),(fn,s))
NET_FN(int,SSL_connect,(SSL* s),(void*,SSL*),(fn,s))
NET_FN(int,SSL_get_error,(SSL* s,int r),(void*,SSL*,int),(fn,s,r))
NET_FN(int,SSL_get_verify_result,(SSL* s),(void*,SSL*),(fn,s))
NET_FN(int,SSL_read,(SSL* s,void* p,int n),(void*,SSL*,void*,int),(fn,s,p,n))
NET_FN(int,SSL_write,(SSL* s,const void* p,int n),(void*,SSL*,const void*,int),(fn,s,p,n))
NET_FN(void,ERR_clear_error,(),(void*),(fn))
#undef NET_FN
} // namespace rutis::net
#endif
