#pragma once
#include <filesystem>
#include <string>

namespace rutis::detail {
namespace fs = std::filesystem;
inline std::string utf8(const fs::path& path) {
    auto s = path.u8string();
    return {s.begin(),s.end()};
}
inline fs::path path_of(const std::string& s) {
    auto text=std::u8string(s.begin(),s.end());
#ifdef __ftl_windows__
    // FTLC implements POSIX filesystem semantics even for drive paths.
    for (auto& c : text) if (c==u8'\\') c=u8'/';
#endif
    return fs::path(text);
}
inline bool rooted(const fs::path& path) {
#ifdef __ftl_windows__
    auto s=path.string();
    if (s.size()>=3 && s[1]==':' && s[2]=='/') return true;
#endif
    return path.is_absolute();
}
inline fs::path resolve_path(const fs::path& base,const fs::path& path) {
    return rooted(path) ? path : base/path;
}
inline fs::path full_path(const fs::path& path) {
    auto clean=path_of(utf8(path));
    return rooted(clean) ? clean : fs::absolute(clean);
}
} // namespace rutis::detail
