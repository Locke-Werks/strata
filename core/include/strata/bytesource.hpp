// Read-only access to the file under inspection. The file is memory-mapped
// whole: a 64-bit address space holds a 100 GB view without committing any of
// it, and pages fault in only as parsers touch them, which is what makes a
// huge file open fast.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

#include "strata/model.hpp"

namespace strata {

class ByteSource {
public:
    virtual ~ByteSource() = default;
    [[nodiscard]] virtual uint64_t size() const = 0;
    // Returns at most `len` bytes starting at `offset`; shorter (possibly
    // empty) when the request runs past the end. Never throws for range.
    [[nodiscard]] virtual std::span<const uint8_t> view(uint64_t offset, uint64_t len) const = 0;
    [[nodiscard]] std::span<const uint8_t> view(ByteRange r) const { return view(r.offset, r.size); }

    // Opens a file mapping. Throws std::runtime_error with a readable message.
    static std::unique_ptr<ByteSource> openFile(const std::string& utf8Path);
    // Wraps a caller-owned buffer; used by tests and fuzzers.
    static std::unique_ptr<ByteSource> fromMemory(std::span<const uint8_t> data);
};

// Bounds-checked cursor over a ByteSource. Reads past the end set `ok=false`
// and return zero rather than throwing, so parsers of damaged files can keep
// going and report truncation instead of dying.
class Reader {
public:
    Reader(const ByteSource& src, uint64_t offset, uint64_t end);
    Reader(const ByteSource& src, ByteRange r) : Reader(src, r.offset, r.end()) {}

    [[nodiscard]] uint64_t pos() const { return pos_; }
    [[nodiscard]] uint64_t end() const { return end_; }
    [[nodiscard]] uint64_t remaining() const { return pos_ < end_ ? end_ - pos_ : 0; }
    [[nodiscard]] bool ok() const { return ok_; }
    void seek(uint64_t p) { pos_ = p; }
    void skip(uint64_t n);

    uint8_t u8();
    uint16_t u16be(); uint32_t u24be(); uint32_t u32be(); uint64_t u64be();
    uint16_t u16le(); uint32_t u24le(); uint32_t u32le(); uint64_t u64le();
    int16_t s16be() { return static_cast<int16_t>(u16be()); }
    int32_t s32be() { return static_cast<int32_t>(u32be()); }
    int64_t s64be() { return static_cast<int64_t>(u64be()); }
    uint64_t uintBE(unsigned bytes);  // 1..8
    uint64_t uintLE(unsigned bytes);
    double f32be(); double f64be(); double f32le(); double f64le();
    std::string fourcc();             // 4 bytes, non-printables escaped
    std::string str(uint64_t n);      // raw bytes, trailing NULs stripped
    std::span<const uint8_t> bytes(uint64_t n);

private:
    const ByteSource& src_;
    uint64_t pos_, end_;
    bool ok_ = true;
    bool need(uint64_t n);
};

// MSB-first bit reader for codec headers (SPS, PES headers, FLAC frames).
class BitReader {
public:
    explicit BitReader(std::span<const uint8_t> data) : d_(data) {}
    uint64_t bits(unsigned n);  // n <= 64
    bool flag() { return bits(1) != 0; }
    uint64_t ue();               // Exp-Golomb
    int64_t se();
    void skip(uint64_t n) { pos_ += n; }
    [[nodiscard]] uint64_t pos() const { return pos_; }
    [[nodiscard]] uint64_t left() const { return d_.size() * 8 > pos_ ? d_.size() * 8 - pos_ : 0; }
    [[nodiscard]] bool ok() const { return ok_; }
    void byteAlign() { pos_ = (pos_ + 7) & ~uint64_t{7}; }

private:
    std::span<const uint8_t> d_;
    uint64_t pos_ = 0;
    bool ok_ = true;
};

// Strips H.264/HEVC emulation prevention bytes (00 00 03 -> 00 00).
std::string unescapeRbsp(std::span<const uint8_t> nal);

std::string hexString(std::span<const uint8_t> b, size_t max = 64);

}  // namespace strata
