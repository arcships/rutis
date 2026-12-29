#include "module_engine.hpp"
#include <stdexcept>
#include <mutex>
#include <memory>
#if defined(RUTIS_CPP_ENGINE) || defined(RUTIS_PORTABLE_MODULES)
#include "rutis_module_sdk.inc"
#endif
#ifdef RUTIS_CPP_ENGINE
#include "compiler.hpp"
namespace rutis::detail {
const char* module_backend() {return "ftlc-memory";}
Image compile_module(const std::string& source) {
    // FTLC owns a single compiler arena. No lock is held during plugin work.
    static std::mutex lock;
    std::lock_guard guard(lock);
    static resident::Compiler compiler;
    auto unit=std::string("#define RUTIS_IMAGE\n")+module_sdk+"\n"+source+R"cpp(
extern "C" __attribute__((export_name("rutis_entry")))
long long rutis_apply(int lo,int hi,int,int) {
    unsigned long long ptr=(unsigned long long)(unsigned)lo |
                           ((unsigned long long)(unsigned)hi<<32);
    plugin(*reinterpret_cast<rutis::Module*>(ptr));
    return 1;
}
)cpp";
    std::shared_ptr<resident::Transform> image=compiler.module(unit);
    return [image](Module& frame) {
        auto ptr=reinterpret_cast<unsigned long long>(&frame);
        if(image->eval(int(ptr),int(ptr>>32))!=1) throw std::runtime_error("bad module entry");
    };
}
}
#elif defined(RUTIS_PORTABLE_MODULES)
#include "portable_module.inc"
#else
namespace rutis::detail {
const char* module_backend() {return "unavailable";}
Image compile_module(const std::string&) {
    throw std::runtime_error("source plugins require the module-enabled Rutis host");
}
}
#endif
