#include "session.hpp"
#include <algorithm>
#include <string_view>

namespace rutis {
namespace {
constexpr std::string_view alphabet="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
std::string base64(std::string_view bytes) {
    std::string output;
    output.reserve(4*((bytes.size()+2)/3));
    for (size_t i=0;i<bytes.size();i+=3) {
        unsigned v=static_cast<unsigned char>(bytes[i])<<16;
        if (i+1<bytes.size()) v|=static_cast<unsigned char>(bytes[i+1])<<8;
        if (i+2<bytes.size()) v|=static_cast<unsigned char>(bytes[i+2]);
        output+=alphabet[v>>18];
        output+=alphabet[(v>>12)&63];
        output+=i+1<bytes.size() ? alphabet[(v>>6)&63] : '=';
        output+=i+2<bytes.size() ? alphabet[v&63] : '=';
    }
    return output;
}
void append(std::string& result,const std::string& text,uint64_t limit) {
    if (text.size()%4) throw std::runtime_error("invalid chunk length");
    int decode[256];
    std::fill_n(decode,256,-1);
    for (int i=0;i<64;++i) decode[static_cast<unsigned char>(alphabet[i])]=i;
    for (size_t i=0;i<text.size();i+=4) {
        unsigned v=0,padding=0;
        for (size_t j=0;j<4;++j) {
            auto c=static_cast<unsigned char>(text[i+j]);
            v<<=6;
            if (c=='=' && j>=2 && i+4==text.size()) {++padding; continue;}
            if (decode[c]<0 || padding) throw std::runtime_error("invalid base64 chunk");
            v|=decode[c];
        }
        if (padding && (v & ((1u<<(8*padding))-1))) throw std::runtime_error("noncanonical chunk");
        if (result.size()+3-padding>limit) throw std::runtime_error("chunked transfer over the limit");
        result+=char(v>>16);
        if (padding<2) result+=char(v>>8);
        if (!padding) result+=char(v);
    }
}
}
std::string message_base64(std::string_view bytes) {return base64(bytes);}
std::string message_bytes(const std::string& encoded,size_t limit) {
    std::string bytes;
    append(bytes,encoded,limit);
    return bytes;
}
size_t message_slice(const std::string& id,size_t limit) {
    // Budget escaped metadata, the longest decimal sequence and a complete
    // base64 group. This bound also applies at sequence digit transitions.
    auto overhead=Json{{"op","chunk"},{"transfer",id},{"seq",UINT64_MAX},{"last",false},{"data",""}}.dump().size();
    if (limit<overhead+4) throw std::invalid_argument("bad-argument: maxMessage cannot fit chunk metadata");
    return std::min<size_t>(8*1024*1024,((limit-overhead)/4)*3);
}
std::string Transfer::next() {
    if (!slice) {
        offset=bytes.size();
        return std::move(bytes);
    }
    auto data=base64(std::string_view(bytes).substr(offset,slice));
    Json part={{"op","chunk"},{"transfer",id},{"seq",offset/slice},{"last",offset+slice>=bytes.size()},{"data",data}};
    offset+=slice;
    return part.dump();
}
void Session::send(const Json& frame) {
    bool writing=false;
    try {
        auto line=frame.dump();
        if (line.size()>max_transfer_) throw std::runtime_error("transfer over the limit");
        if (line.size()<=channel_.max_message()) {
            writing=true;
            channel_.send_line(line);
            return;
        }
        if (!caps_.contains("chunked")) throw std::runtime_error("bad-value: frame exceeds channel maxMessage without chunked support");
        auto id=local_+std::to_string(++transfers_);
        auto slice=message_slice(id,channel_.max_message());
        writing=true;
        channel_.send_chunks({std::move(line),std::move(id),slice});
    } catch (...) {
        if (writing) fault=endpoint+": send failed";
        for (auto key : {"args","value"}) if (frame.contains(key)) refs_.revoke(*this,frame.at(key));
        throw;
    }
}
void Session::accept(std::string line) {
    auto frame=Json::parse(line);
    if (frame.at("op")!="chunk") {
        if (chunk_index_) throw std::runtime_error("interrupted chunked transfer");
        if (line.size()>max_transfer_) throw std::runtime_error("transfer over the limit");
        consume(frame);
        return;
    }
    if (!caps_.contains("chunked") || frame.size()!=5) throw std::runtime_error("unexpected chunk");
    auto id=frame.at("transfer").text();
    if (id.empty() || (chunk_index_ && id!=transfer_) || frame.at("seq").get<uint64_t>()!=chunk_index_)
        throw std::runtime_error("out of order chunk");
    transfer_=id;
    append(bytes_,frame.at("data").text(),max_transfer_);
    ++chunk_index_;
    if (!frame.at("last").get<bool>()) return;
    auto whole=Json::parse(bytes_);
    std::string().swap(bytes_);
    chunk_index_=0;
    transfer_.clear();
    if (whole.at("op")=="chunk") throw std::runtime_error("nested chunk");
    consume(whole);
}
} // namespace rutis
