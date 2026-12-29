// A code image stays alive through all copied service and cleanup closures.
// Never load the watched file itself (file locks, and dlopen path caching).
#include "module_engine.hpp"
#include "paths.hpp"
#include "local.hpp"
#include <memory>
#include <stdexcept>
#ifdef __ftl_windows__
extern "C" {
int __k32_MultiByteToWideChar(unsigned,unsigned,const char*,int,unsigned short*,int);
void* rust_load(const unsigned short*,void*,unsigned) __attribute__((import_module("kernel32.dll"),import_name("LoadLibraryExW")));
void* rust_symbol(void*,const char*) __attribute__((import_module("kernel32.dll"),import_name("GetProcAddress")));
int rust_free(void*) __attribute__((import_module("kernel32.dll"),import_name("FreeLibrary")));
int rust_invoke(void*,rutis::Module*) __attribute__((import_module("*")));
}
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bit>
#else
#include <dlfcn.h>
#include <stdlib.h>
#include <unistd.h> // mkdtemp on Darwin
#endif

namespace rutis::detail {
namespace {
struct RustImage {
    fs::path file;
#ifdef __ftl_windows__
    void *lib=nullptr,*entry=nullptr;
#else
    using Entry=int(*)(Module*);
    Entry entry=nullptr;
#ifdef _WIN32
    HMODULE lib=nullptr;
#else
    void* lib=nullptr;
#endif
#endif
    void open(const fs::path& path) {
        auto root=full_path(fs::temp_directory_path());
#if defined(_WIN32) || defined(__ftl_windows__)
        auto dir=root/("rutis-native-"+local_image_id());
        if (!fs::create_directory(dir)) throw std::runtime_error("cannot stage native Rust plugin");
#else
        auto pattern=(root/"rutis-native-XXXXXX").string();
        if (!mkdtemp(pattern.data())) throw std::runtime_error("cannot stage native Rust plugin");
        fs::path dir(pattern);
#endif
        file=dir/path.filename();
        std::error_code ec;
        if (!fs::copy_file(path,file,ec)) throw std::runtime_error("cannot copy native Rust plugin: "+utf8(path));
        constexpr auto symbol="rutis_native_v1";
#ifdef __ftl_windows__
        auto s=utf8(file);
        std::u16string w(s.size(),u'\0');
        auto n=__k32_MultiByteToWideChar(65001,8,s.data(),int(s.size()),reinterpret_cast<unsigned short*>(w.data()),int(w.size()));
        if (!n) throw std::runtime_error("invalid plugin path");
        w.resize(n);
        lib=rust_load(reinterpret_cast<const unsigned short*>(w.c_str()),nullptr,0x900);
        if (lib) entry=rust_symbol(lib,symbol);
#elif defined(_WIN32)
        lib=LoadLibraryExW(file.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (lib) entry=std::bit_cast<Entry>(GetProcAddress(lib,symbol));
#else
        lib=dlopen(file.c_str(),RTLD_NOW|RTLD_LOCAL);
        if (!lib) throw std::runtime_error(dlerror());
        entry=reinterpret_cast<Entry>(dlsym(lib,symbol));
#endif
        if (!lib) throw std::runtime_error("cannot load native Rust plugin: "+utf8(path));
        if (!entry) throw std::runtime_error("missing rutis_native_v1");
    }
    ~RustImage() {
#ifdef __ftl_windows__
        if (lib) rust_free(lib);
#elif defined(_WIN32)
        if (lib) FreeLibrary(lib);
#else
        if (lib) dlclose(lib);
#endif
        if (!file.empty()) {
            std::error_code ec;
            fs::remove(file,ec);
            fs::remove(file.parent_path(),ec);
        }
    }
};
}
Image rust_image(const fs::path& path) {
    auto img=std::make_shared<RustImage>();
    img->open(path);
    return [img](Module& frame) {
#ifdef __ftl_windows__
        auto ok=rust_invoke(img->entry,&frame);
#else
        auto ok=img->entry(&frame);
#endif
        if (ok!=1) throw std::runtime_error("incompatible native Rust module");
    };
}
} // namespace rutis::detail
