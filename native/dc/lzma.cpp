#include "lzma.h"

#include <cstring>

namespace g64dc {
namespace {

constexpr int kNumBitModelTotalBits = 11;
constexpr uint32_t kBitModelTotal = 1u << kNumBitModelTotalBits;
constexpr int kNumMoveBits = 5;
constexpr uint32_t kTopValue = 1u << 24;
constexpr uint16_t kProbInit = kBitModelTotal / 2;

constexpr int kNumStates = 12;
constexpr int kNumPosBitsMax = 4;
constexpr int kNumLenToPosStates = 4;
constexpr int kNumAlignBits = 4;
constexpr int kStartPosModelIndex = 4;
constexpr int kEndPosModelIndex = 14;
constexpr int kNumFullDistances = 1 << (kEndPosModelIndex >> 1);
constexpr int kMatchMinLen = 2;

class RangeDecoder {
public:
    RangeDecoder(const uint8_t* data, size_t size) : data_(data), end_(data + size) {}

    // The stream starts with a zero byte and the first four bytes of the code.
    bool init() {
        if (end_ - data_ < 5 || data_[0] != 0) return false;
        for (int i = 1; i < 5; ++i) code_ = (code_ << 8) | data_[i];
        data_ += 5;
        return code_ != range_;
    }

    bool overrun() const { return overrun_; }

    unsigned decodeBit(uint16_t& prob) {
        normalize();
        const uint32_t bound = (range_ >> kNumBitModelTotalBits) * prob;
        unsigned bit;
        if (code_ < bound) {
            range_ = bound;
            prob = static_cast<uint16_t>(prob + ((kBitModelTotal - prob) >> kNumMoveBits));
            bit = 0;
        } else {
            range_ -= bound;
            code_ -= bound;
            prob = static_cast<uint16_t>(prob - (prob >> kNumMoveBits));
            bit = 1;
        }
        return bit;
    }

    uint32_t decodeDirectBits(int count) {
        uint32_t result = 0;
        for (; count > 0; --count) {
            normalize();
            range_ >>= 1;
            code_ -= range_;
            const uint32_t negative = 0u - (code_ >> 31);
            code_ += range_ & negative;
            result = (result << 1) + (negative + 1);
        }
        return result;
    }

    unsigned bitTree(uint16_t* probs, int bits) {
        unsigned m = 1;
        for (int i = 0; i < bits; ++i) m = (m << 1) + decodeBit(probs[m]);
        return m - (1u << bits);
    }

    unsigned bitTreeReverse(uint16_t* probs, int bits) {
        unsigned m = 1, symbol = 0;
        for (int i = 0; i < bits; ++i) {
            const unsigned bit = decodeBit(probs[m]);
            m = (m << 1) + bit;
            symbol |= bit << i;
        }
        return symbol;
    }

private:
    void normalize() {
        if (range_ >= kTopValue) return;
        range_ <<= 8;
        if (data_ == end_) {
            overrun_ = true;
            code_ <<= 8;
            return;
        }
        code_ = (code_ << 8) | *data_++;
    }

    const uint8_t* data_;
    const uint8_t* end_;
    uint32_t range_ = 0xFFFFFFFFu;
    uint32_t code_ = 0;
    bool overrun_ = false;
};

struct LenDecoder {
    uint16_t choice = kProbInit, choice2 = kProbInit;
    uint16_t low[1 << kNumPosBitsMax][1 << 3];
    uint16_t mid[1 << kNumPosBitsMax][1 << 3];
    uint16_t high[1 << 8];

    LenDecoder() {
        for (auto& row : low) for (auto& p : row) p = kProbInit;
        for (auto& row : mid) for (auto& p : row) p = kProbInit;
        for (auto& p : high) p = kProbInit;
    }

    unsigned decode(RangeDecoder& rc, unsigned posState) {
        if (!rc.decodeBit(choice)) return rc.bitTree(low[posState], 3);
        if (!rc.decodeBit(choice2)) return 8 + rc.bitTree(mid[posState], 3);
        return 16 + rc.bitTree(high, 8);
    }
};

bool decodeStream(const uint8_t* props, const uint8_t* stream, size_t streamSize, uint8_t* out, size_t outSize) {
    unsigned d = props[0];
    if (d >= 9 * 5 * 5) return false;
    const unsigned lc = d % 9;
    d /= 9;
    const unsigned lp = d % 5;
    const unsigned pb = d / 5;

    RangeDecoder rc(stream, streamSize);
    if (!rc.init()) return false;

    std::vector<uint16_t> literal(static_cast<size_t>(0x300) << (lc + lp), kProbInit);
    uint16_t posSlot[kNumLenToPosStates][1 << 6];
    uint16_t posDecoders[1 + kNumFullDistances - kEndPosModelIndex];
    uint16_t align[1 << kNumAlignBits];
    uint16_t isMatch[kNumStates << kNumPosBitsMax], isRep[kNumStates], isRepG0[kNumStates], isRepG1[kNumStates],
        isRepG2[kNumStates], isRep0Long[kNumStates << kNumPosBitsMax];
    for (auto& row : posSlot) for (auto& p : row) p = kProbInit;
    for (auto& p : posDecoders) p = kProbInit;
    for (auto& p : align) p = kProbInit;
    for (auto& p : isMatch) p = kProbInit;
    for (auto& p : isRep) p = kProbInit;
    for (auto& p : isRepG0) p = kProbInit;
    for (auto& p : isRepG1) p = kProbInit;
    for (auto& p : isRepG2) p = kProbInit;
    for (auto& p : isRep0Long) p = kProbInit;
    LenDecoder lenDecoder, repLenDecoder;

    size_t pos = 0;
    unsigned state = 0;
    uint32_t rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0;
    const unsigned pbMask = (1u << pb) - 1;
    const unsigned lpMask = (1u << lp) - 1;

    while (pos < outSize) {
        const unsigned posState = static_cast<unsigned>(pos) & pbMask;
        if (!rc.decodeBit(isMatch[(state << kNumPosBitsMax) + posState])) {
            const unsigned prev = pos ? out[pos - 1] : 0;
            uint16_t* probs = &literal[static_cast<size_t>(0x300) * (((static_cast<unsigned>(pos) & lpMask) << lc) + (prev >> (8 - lc)))];
            unsigned symbol = 1;
            if (state >= 7) {
                unsigned matchByte = out[pos - rep0 - 1];
                do {
                    const unsigned matchBit = (matchByte >> 7) & 1;
                    matchByte <<= 1;
                    const unsigned bit = rc.decodeBit(probs[((1 + matchBit) << 8) + symbol]);
                    symbol = (symbol << 1) | bit;
                    if (matchBit != bit) break;
                } while (symbol < 0x100);
            }
            while (symbol < 0x100) symbol = (symbol << 1) | rc.decodeBit(probs[symbol]);
            out[pos++] = static_cast<uint8_t>(symbol);
            state = state < 4 ? 0 : (state < 10 ? state - 3 : state - 6);
            if (rc.overrun()) return false;
            continue;
        }

        unsigned len;
        if (rc.decodeBit(isRep[state])) {
            if (pos == 0) return false;
            if (!rc.decodeBit(isRepG0[state])) {
                if (!rc.decodeBit(isRep0Long[(state << kNumPosBitsMax) + posState])) {
                    state = state < 7 ? 9 : 11;
                    if (rep0 >= pos) return false;
                    out[pos] = out[pos - rep0 - 1];
                    ++pos;
                    continue;
                }
            } else {
                uint32_t dist;
                if (!rc.decodeBit(isRepG1[state])) {
                    dist = rep1;
                } else {
                    if (!rc.decodeBit(isRepG2[state])) {
                        dist = rep2;
                    } else {
                        dist = rep3;
                        rep3 = rep2;
                    }
                    rep2 = rep1;
                }
                rep1 = rep0;
                rep0 = dist;
            }
            len = repLenDecoder.decode(rc, posState);
            state = state < 7 ? 8 : 11;
        } else {
            rep3 = rep2;
            rep2 = rep1;
            rep1 = rep0;
            len = lenDecoder.decode(rc, posState);
            state = state < 7 ? 7 : 10;
            const unsigned lenState = len < kNumLenToPosStates ? len : kNumLenToPosStates - 1;
            const unsigned slot = rc.bitTree(posSlot[lenState], 6);
            if (slot < kStartPosModelIndex) {
                rep0 = slot;
            } else {
                const int directBits = static_cast<int>(slot >> 1) - 1;
                rep0 = (2 | (slot & 1)) << directBits;
                if (slot < kEndPosModelIndex) {
                    rep0 += rc.bitTreeReverse(posDecoders + rep0 - slot, directBits);
                } else {
                    rep0 += rc.decodeDirectBits(directBits - kNumAlignBits) << kNumAlignBits;
                    rep0 += rc.bitTreeReverse(align, kNumAlignBits);
                    if (rep0 == 0xFFFFFFFFu) return rc.overrun() ? false : pos == outSize;   // end marker
                }
            }
        }
        len += kMatchMinLen;
        if (rep0 >= pos || rc.overrun()) return false;
        if (len > outSize - pos) return false;
        for (unsigned i = 0; i < len; ++i, ++pos) out[pos] = out[pos - rep0 - 1];
    }
    return !rc.overrun();
}

struct ContainerHeader {
    uint32_t id, actualSize, lzmaSize;
    uint8_t properties[5];
};

}   // namespace

bool isLzmaContainer(const uint8_t* data, size_t size) {
    uint32_t id = 0;
    if (size < kLzmaHeaderSize) return false;
    std::memcpy(&id, data, 4);
    return id == kLzmaId;
}

LzmaResult lzmaDecompress(const uint8_t* data, size_t size, size_t maxOutput, std::vector<uint8_t>& out) {
    if (!isLzmaContainer(data, size)) return LzmaResult::NotCompressed;
    ContainerHeader header;
    std::memcpy(&header.id, data, 4);
    std::memcpy(&header.actualSize, data + 4, 4);
    std::memcpy(&header.lzmaSize, data + 8, 4);
    std::memcpy(header.properties, data + 12, 5);
    if (header.actualSize > maxOutput || header.lzmaSize > size - kLzmaHeaderSize) return LzmaResult::BadHeader;

    out.resize(header.actualSize);
    if (!decodeStream(header.properties, data + kLzmaHeaderSize, header.lzmaSize, out.data(), out.size())) {
        out.clear();
        return LzmaResult::BadStream;
    }
    return LzmaResult::Ok;
}

}   // namespace g64dc
