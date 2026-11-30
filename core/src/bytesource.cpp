#include "strata/bytesource.hpp"

#include <bit>
#include <cstring>
#include <format>
#include <stdexcept>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace strata {
namespace {

class SpanSource : public ByteSource {
public:
    explicit SpanSource(std::span<const uint8_t> d) : d_(d) {}
    uint64_t size() const override { return d_.size(); }
    std::span<const uint8_t> view(uint64_t off, uint64_t len) const override {
        if (off >= d_.size()) return {};
        uint64_t n = std::min<uint64_t>(len, d_.size() - off);
        return d_.subspan(static_cast<size_t>(off), static_cast<size_t>(n));
    }

protected:
    std::span<const uint8_t> d_;
};

#ifdef _WIN32
std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

class MappedFile final : public SpanSource {
public:
    explicit MappedFile(const std::string& path) : SpanSource({}) {
        file_ = CreateFileW(widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE)
            throw std::runtime_error(std::format("cannot open {} (error {})", path, GetLastError()));
        LARGE_INTEGER sz{};
        GetFileSizeEx(file_, &sz);
        if (sz.QuadPart == 0) return;  // empty file: nothing to map
        map_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!map_) throw std::runtime_error(std::format("cannot map {} (error {})", path, GetLastError()));
        base_ = MapViewOfFile(map_, FILE_MAP_READ, 0, 0, 0);
        if (!base_) throw std::runtime_error(std::format("cannot view {} (error {})", path, GetLastError()));
        d_ = {static_cast<const uint8_t*>(base_), static_cast<size_t>(sz.QuadPart)};
    }
    ~MappedFile() override {
        if (base_) UnmapViewOfFile(base_);
        if (map_) CloseHandle(map_);
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
    HANDLE map_ = nullptr;
    void* base_ = nullptr;
};
#else
class MappedFile final : public SpanSource {
public:
    explicit MappedFile(const std::string& path) : SpanSource({}) {
        fd_ = ::open(path.c_str(), O_RDONLY);
        if (fd_ < 0) throw std::runtime_error("cannot open " + path);
        struct stat st{};
        fstat(fd_, &st);
        len_ = static_cast<size_t>(st.st_size);
        if (len_ == 0) return;
        base_ = mmap(nullptr, len_, PROT_READ, MAP_PRIVATE, fd_, 0);
        if (base_ == MAP_FAILED) throw std::runtime_error("cannot map " + path);
        d_ = {static_cast<const uint8_t*>(base_), len_};
    }
    ~MappedFile() override {
        if (base_ && base_ != MAP_FAILED) munmap(base_, len_);
        if (fd_ >= 0) ::close(fd_);
    }
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

private:
    int fd_ = -1;
    void* base_ = nullptr;
    size_t len_ = 0;
};
#endif

}  // namespace

std::unique_ptr<ByteSource> ByteSource::openFile(const std::string& p) { return std::make_unique<MappedFile>(p); }
std::unique_ptr<ByteSource> ByteSource::fromMemory(std::span<const uint8_t> d) { return std::make_unique<SpanSource>(d); }

Reader::Reader(const ByteSource& src, uint64_t offset, uint64_t end)
    : src_(src), pos_(offset), end_(std::min(end, src.size())) {}

bool Reader::need(uint64_t n) {
    if (!ok_ || pos_ > end_ || end_ - pos_ < n) {
        ok_ = false;
        pos_ = end_;
        return false;
    }
    return true;
}

void Reader::skip(uint64_t n) {
    if (need(n)) pos_ += n;
}

uint64_t Reader::uintBE(unsigned n) {
    if (n == 0 || n > 8 || !need(n)) return 0;
    auto b = src_.view(pos_, n);
    uint64_t v = 0;
    for (auto c : b) v = (v << 8) | c;
    pos_ += n;
    return v;
}

uint64_t Reader::uintLE(unsigned n) {
    if (n == 0 || n > 8 || !need(n)) return 0;
    auto b = src_.view(pos_, n);
    uint64_t v = 0;
    for (size_t i = b.size(); i-- > 0;) v = (v << 8) | b[i];
    pos_ += n;
    return v;
}

uint8_t Reader::u8() { return static_cast<uint8_t>(uintBE(1)); }
uint16_t Reader::u16be() { return static_cast<uint16_t>(uintBE(2)); }
uint32_t Reader::u24be() { return static_cast<uint32_t>(uintBE(3)); }
uint32_t Reader::u32be() { return static_cast<uint32_t>(uintBE(4)); }
uint64_t Reader::u64be() { return uintBE(8); }
uint16_t Reader::u16le() { return static_cast<uint16_t>(uintLE(2)); }
uint32_t Reader::u24le() { return static_cast<uint32_t>(uintLE(3)); }
uint32_t Reader::u32le() { return static_cast<uint32_t>(uintLE(4)); }
uint64_t Reader::u64le() { return uintLE(8); }
double Reader::f32be() { return std::bit_cast<float>(u32be()); }
double Reader::f64be() { return std::bit_cast<double>(u64be()); }
double Reader::f32le() { return std::bit_cast<float>(u32le()); }
double Reader::f64le() { return std::bit_cast<double>(u64le()); }

std::string Reader::fourcc() {
    auto b = bytes(4);
    std::string s;
    for (auto c : b) {
        if (c >= 0x20 && c < 0x7f) s += static_cast<char>(c);
        else s += std::format("\\x{:02x}", c);
    }
    return s;
}

std::string Reader::str(uint64_t n) {
    auto b = bytes(n);
    std::string s(reinterpret_cast<const char*>(b.data()), b.size());
    while (!s.empty() && s.back() == '\0') s.pop_back();
    return s;
}

std::span<const uint8_t> Reader::bytes(uint64_t n) {
    if (!need(n)) return {};
    auto b = src_.view(pos_, n);
    pos_ += n;
    return b;
}

uint64_t BitReader::bits(unsigned n) {
    uint64_t v = 0;
    for (unsigned i = 0; i < n; ++i) {
        if (pos_ >= d_.size() * 8) {
            ok_ = false;
            return v << (n - i);
        }
        v = (v << 1) | ((d_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1u);
        ++pos_;
    }
    return v;
}

uint64_t BitReader::ue() {
    unsigned zeros = 0;
    while (ok_ && bits(1) == 0) {
        if (++zeros > 63) {
            ok_ = false;
            return 0;
        }
    }
    if (!ok_) return 0;
    return ((uint64_t{1} << zeros) - 1) + bits(zeros);
}

int64_t BitReader::se() {
    uint64_t k = ue();
    return (k & 1) ? static_cast<int64_t>((k + 1) / 2) : -static_cast<int64_t>(k / 2);
}

std::string unescapeRbsp(std::span<const uint8_t> nal) {
    std::string out;
    out.reserve(nal.size());
    int zeros = 0;
    for (auto c : nal) {
        if (zeros >= 2 && c == 0x03) {
            zeros = 0;
            continue;
        }
        zeros = (c == 0) ? zeros + 1 : 0;
        out += static_cast<char>(c);
    }
    return out;
}

std::string hexString(std::span<const uint8_t> b, size_t max) {
    std::string s;
    for (size_t i = 0; i < b.size() && i < max; ++i) s += std::format("{:02x}", b[i]);
    if (b.size() > max) s += "...";
    return s;
}

}  // namespace strata
