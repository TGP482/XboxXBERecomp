// zlib streams, RFC 1950 and 1951
#include "core/inflate.h"

#include <algorithm>
#include <iterator>

namespace core {

namespace {

constexpr int kLongestCode = 15;
constexpr int kEndOfBlock = 256;

class Bits {
public:
    Bits(const uint8_t* data, size_t size) : at_(data), end_(data + size) {}

    uint32_t Take(int count) {
        while (have_ < count) {
            if (at_ == end_) {
                failed_ = true;
                return 0;
            }
            held_ |= uint32_t(*at_++) << have_;
            have_ += 8;
        }
        uint32_t value = held_ & ((1u << count) - 1);
        held_ >>= count;
        have_ -= count;
        return value;
    }
    // to the next whole byte
    void Align() { Take(have_ & 7); }
    bool Failed() const { return failed_; }

private:
    const uint8_t* at_;
    const uint8_t* end_;
    uint32_t held_ = 0;
    int have_ = 0;
    bool failed_ = false;
};

// codes of one length are consecutive numbers, given to the symbols in order
class Codes {
public:
    Codes(const uint8_t* lengths, int count) {
        for (int length = 1; length <= kLongestCode; length++) {
            for (int symbol = 0; symbol < count; symbol++) {
                if (lengths[symbol] != length) continue;
                symbols_.push_back(uint16_t(symbol));
                counts_[length]++;
            }
        }
    }
    // -1 when no symbol has the code
    int Read(Bits& bits) const {
        int code = 0;
        int first = 0;
        int before = 0;  // symbols with shorter codes
        for (int length = 1; length <= kLongestCode; length++) {
            code |= int(bits.Take(1));
            int count = counts_[length];
            if (code - first < count) return bits.Failed() ? -1 : symbols_[size_t(before + code - first)];
            before += count;
            first = (first + count) * 2;
            code *= 2;
        }
        return -1;
    }

private:
    std::vector<uint16_t> symbols_;
    int counts_[kLongestCode + 1] = {};
};

bool Stored(Bits& bits, std::vector<uint8_t>& out) {
    bits.Align();
    uint32_t size = bits.Take(16);
    uint32_t inverted = bits.Take(16);
    if (size != (inverted ^ 0xFFFF)) return false;
    for (uint32_t i = 0; i < size && !bits.Failed(); i++) out.push_back(uint8_t(bits.Take(8)));
    return !bits.Failed();
}

// start: where this stream's data begins in out
bool Packed(Bits& bits, const Codes& literals, const Codes& distances, size_t start, std::vector<uint8_t>& out) {
    static constexpr uint16_t kLength[] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                           31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr uint8_t kLengthBits[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                              2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr uint16_t kDistance[] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,
                                             33,  49,  65,  97,  129, 193,  257,  385,  513,  769,
                                             1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    for (;;) {
        int symbol = literals.Read(bits);
        if (symbol < 0) return false;
        if (symbol == kEndOfBlock) return true;
        if (symbol < kEndOfBlock) {
            out.push_back(uint8_t(symbol));
            continue;
        }
        size_t length_code = size_t(symbol - kEndOfBlock - 1);
        if (length_code >= std::size(kLength)) return false;
        size_t length = kLength[length_code] + bits.Take(kLengthBits[length_code]);
        int distance_code = distances.Read(bits);
        if (distance_code < 0 || distance_code >= int(std::size(kDistance))) return false;
        size_t distance = kDistance[distance_code] + bits.Take(std::max(0, distance_code / 2 - 1));
        if (bits.Failed() || distance > out.size() - start) return false;
        // byte by byte: a copy may read what it has just written
        for (size_t i = 0; i < length; i++) out.push_back(out[out.size() - distance]);
    }
}

bool FixedCodes(Bits& bits, size_t start, std::vector<uint8_t>& out) {
    uint8_t lengths[288];
    std::fill(lengths, lengths + 144, uint8_t(8));
    std::fill(lengths + 144, lengths + 256, uint8_t(9));
    std::fill(lengths + 256, lengths + 280, uint8_t(7));
    std::fill(lengths + 280, lengths + 288, uint8_t(8));
    uint8_t distances[30];
    std::fill(distances, distances + 30, uint8_t(5));
    return Packed(bits, Codes(lengths, 288), Codes(distances, 30), start, out);
}

// the block brings its own codes, their lengths packed too
bool OwnCodes(Bits& bits, size_t start, std::vector<uint8_t>& out) {
    static constexpr uint8_t kOrder[] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    int literals = int(bits.Take(5)) + 257;
    int distances = int(bits.Take(5)) + 1;
    int packed = int(bits.Take(4)) + 4;
    uint8_t length_lengths[19] = {};
    for (int i = 0; i < packed; i++) length_lengths[kOrder[i]] = uint8_t(bits.Take(3));
    Codes length_codes(length_lengths, 19);

    std::vector<uint8_t> lengths;
    size_t total = size_t(literals + distances);
    while (lengths.size() < total) {
        int symbol = length_codes.Read(bits);
        if (symbol < 0) return false;
        if (symbol < 16) {
            lengths.push_back(uint8_t(symbol));
            continue;
        }
        if (symbol == 16) {
            if (lengths.empty()) return false;
            uint8_t last = lengths.back();
            lengths.insert(lengths.end(), 3 + bits.Take(2), last);
            continue;
        }
        uint32_t zeros = symbol == 17 ? 3 + bits.Take(3) : 11 + bits.Take(7);
        lengths.insert(lengths.end(), zeros, uint8_t(0));
    }
    if (bits.Failed() || lengths.size() != total) return false;
    return Packed(bits, Codes(lengths.data(), literals), Codes(lengths.data() + literals, distances), start, out);
}

}  // namespace

bool Inflate(const uint8_t* data, size_t size, std::vector<uint8_t>& out) {
    constexpr uint8_t kDeflate = 8;
    constexpr uint8_t kDictionary = 0x20;
    if (size < 2 || (data[0] & 15) != kDeflate || (data[1] & kDictionary)) return false;
    Bits bits(data + 2, size - 2);
    size_t start = out.size();
    bool last = false;
    while (!last) {
        last = bits.Take(1) != 0;
        uint32_t type = bits.Take(2);
        bool read = false;
        if (type == 0) read = Stored(bits, out);
        if (type == 1) read = FixedCodes(bits, start, out);
        if (type == 2) read = OwnCodes(bits, start, out);
        if (!read) return false;
    }
    return true;
}

}  // namespace core
