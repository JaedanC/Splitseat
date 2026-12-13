// Minimal little-endian binary encoding for IPC messages. Readers never
// throw: a short or malformed message flips good() to false and every later
// read returns a default value, so handlers check good() once at the end.
#pragma once
#include <multiseat/protocol.h>

#include <cstdint>
#include <cstring>
#include <string>

namespace multiseat {

class Writer {
public:
    explicit Writer(MsgType type) { u16((uint16_t)type); }
    void u8(uint8_t v) { buf_.push_back((char)v); }
    void u16(uint16_t v) { raw(&v, 2); }
    void u32(uint32_t v) { raw(&v, 4); }
    void u64(uint64_t v) { raw(&v, 8); }
    void str(const std::string& s) { u32((uint32_t)s.size()); buf_.append(s); }
    const std::string& data() const { return buf_; }

private:
    void raw(const void* p, size_t n) { buf_.append((const char*)p, n); }
    std::string buf_;
};

class Reader {
public:
    explicit Reader(const std::string& msg) : p_(msg.data()), end_(msg.data() + msg.size()) { type_ = (MsgType)u16(); }
    MsgType type() const { return type_; }
    bool good() const { return ok_; }
    bool atEnd() const { return p_ == end_; }

    uint8_t u8() { uint8_t v = 0; raw(&v, 1); return v; }
    uint16_t u16() { uint16_t v = 0; raw(&v, 2); return v; }
    uint32_t u32() { uint32_t v = 0; raw(&v, 4); return v; }
    uint64_t u64() { uint64_t v = 0; raw(&v, 8); return v; }
    std::string str()
    {
        const uint32_t n = u32();
        if (!ok_ || (size_t)(end_ - p_) < n) { ok_ = false; return {}; }
        std::string s(p_, n);
        p_ += n;
        return s;
    }
    // Counts read from the wire are clamped so a corrupt message cannot make
    // the reader reserve gigabytes.
    uint32_t count(uint32_t max = 100000) { const uint32_t n = u32(); if (n > max) ok_ = false; return ok_ ? n : 0; }

private:
    void raw(void* out, size_t n)
    {
        if (!ok_ || (size_t)(end_ - p_) < n) { ok_ = false; return; }
        memcpy(out, p_, n);
        p_ += n;
    }
    const char* p_;
    const char* end_;
    bool ok_ = true;
    MsgType type_;
};

} // namespace multiseat
