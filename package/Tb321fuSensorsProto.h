// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-integer Qualcomm SEE (SNS_CLIENT_SVC 0x190) Protobuf + IEEE-754 codec.
// Zero kernel dependencies so host ASan+UBSan unit tests exercise the exact kernel code.
#ifndef TB321FU_SENSORS_PROTO_H
#define TB321FU_SENSORS_PROTO_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

namespace tb321fusens {

static inline uint16_t le16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
static inline uint32_t le32(const uint8_t *p) {
    return static_cast<uint32_t>(le16(p)) | (static_cast<uint32_t>(le16(p + 2)) << 16);
}
static inline uint64_t le64(const uint8_t *p) {
    return static_cast<uint64_t>(le32(p)) | (static_cast<uint64_t>(le32(p + 4)) << 32);
}
static inline void put16(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}
static inline void put32(uint8_t *p, uint32_t v) {
    put16(p, v);
    put16(p + 2, v >> 16);
}

// Pure-integer IEEE-754 binary32 -> signed milli-units (val * 1000), saturating at +-2,000,000,000.
// Avoids FP/NEON instructions inside kernel paths.
static inline int32_t ieee754ToMilli(uint32_t bits) {
    const bool neg = (bits >> 31) != 0;
    const int exp = static_cast<int>((bits >> 23) & 0xffu) - 127;
    const uint32_t frac = bits & 0x7fffffu;
    if (exp == 128) return 0; // NaN / Inf
    if (exp == -127 && frac == 0) return 0;
    const uint64_t mant = (exp == -127)
        ? static_cast<uint64_t>(frac)
        : (static_cast<uint64_t>(frac) | (1ULL << 23));
    const int shift = (exp == -127 ? -126 : exp) - 23;
    const uint64_t scaled = mant * 1000ULL;
    uint64_t mag = 0;
    if (shift >= 0) {
        if (shift >= 30) mag = 2000000000ULL;
        else mag = scaled << shift;
    } else {
        const int rshift = -shift;
        if (rshift >= 63) mag = 0;
        else mag = (scaled + (1ULL << (rshift - 1))) >> rshift;
    }
    if (mag > 2000000000ULL) mag = 2000000000ULL;
    const int32_t s = static_cast<int32_t>(mag);
    return neg ? -s : s;
}

struct PbWriter {
    uint8_t *buf;
    uint32_t pos;
    uint32_t cap;
    bool err;

    void putByte(uint8_t v) {
        if (pos < cap) buf[pos++] = v;
        else err = true;
    }
    void putVarint(uint64_t v) {
        do {
            uint8_t b = static_cast<uint8_t>(v & 0x7fu);
            v >>= 7;
            if (v) b |= 0x80u;
            putByte(b);
        } while (v);
    }
    void putFixed32(uint32_t v) {
        for (int i = 0; i < 4; ++i) putByte(static_cast<uint8_t>(v >> (8 * i)));
    }
    void putFixed64(uint64_t v) {
        for (int i = 0; i < 8; ++i) putByte(static_cast<uint8_t>(v >> (8 * i)));
    }
    void putBytes(uint32_t field, const void *data, uint32_t len) {
        putVarint((static_cast<uint64_t>(field) << 3) | 2u);
        putVarint(len);
        if (len <= cap - pos) {
            if (len && data) memcpy(buf + pos, data, len);
            pos += len;
        } else {
            err = true;
        }
    }
};

struct PbReader {
    const uint8_t *buf;
    uint32_t pos;
    uint32_t len;

    bool readVarint(uint64_t &out) {
        out = 0;
        for (unsigned shift = 0; shift < 64u && pos < len; shift += 7u) {
            const uint8_t b = buf[pos++];
            out |= static_cast<uint64_t>(b & 0x7fu) << shift;
            if (!(b & 0x80u)) return true;
        }
        return false;
    }
    bool readFixed32(uint32_t &out) {
        if (len - pos < 4u) return false;
        out = le32(buf + pos);
        pos += 4u;
        return true;
    }
    bool readFixed64(uint64_t &out) {
        if (len - pos < 8u) return false;
        out = le64(buf + pos);
        pos += 8u;
        return true;
    }
    bool skip(uint32_t wire) {
        uint64_t v = 0;
        switch (wire) {
        case 0u: return readVarint(v);
        case 1u: if (len - pos < 8u) return false; pos += 8u; return true;
        case 2u: if (!readVarint(v) || v > len - pos) return false; pos += static_cast<uint32_t>(v); return true;
        case 5u: if (len - pos < 4u) return false; pos += 4u; return true;
        default: return false;
        }
    }
};

static inline bool decodeSuidMsg(const uint8_t *buf, uint32_t len, uint64_t &lo, uint64_t &hi) {
    PbReader r{buf, 0, len};
    bool gotLo = false, gotHi = false;
    while (r.pos < r.len) {
        uint64_t tag = 0;
        if (!r.readVarint(tag)) return false;
        const uint32_t field = static_cast<uint32_t>(tag >> 3);
        const uint32_t wire = static_cast<uint32_t>(tag & 7u);
        if (field == 1u && wire == 1u) { if (!r.readFixed64(lo)) return false; gotLo = true; }
        else if (field == 1u && wire == 0u) { if (!r.readVarint(lo)) return false; gotLo = true; }
        else if (field == 2u && wire == 1u) { if (!r.readFixed64(hi)) return false; gotHi = true; }
        else if (field == 2u && wire == 0u) { if (!r.readVarint(hi)) return false; gotHi = true; }
        else if (!r.skip(wire)) return false;
    }
    return gotLo && gotHi;
}

struct StdSensorSample {
    uint32_t count;
    uint32_t rawBits[4];
    int32_t valMilli[4];
    uint32_t status;
};

static inline bool decodeStdSensorSample(const uint8_t *buf, uint32_t len, StdSensorSample &out) {
    memset(&out, 0, sizeof(out));
    PbReader r{buf, 0, len};
    while (r.pos < r.len) {
        uint64_t tag = 0;
        if (!r.readVarint(tag)) return false;
        const uint32_t field = static_cast<uint32_t>(tag >> 3);
        const uint32_t wire = static_cast<uint32_t>(tag & 7u);
        if (field == 1u && wire == 5u) {
            uint32_t bits = 0;
            if (!r.readFixed32(bits)) return false;
            if (out.count < 4u) {
                out.rawBits[out.count] = bits;
                out.valMilli[out.count] = ieee754ToMilli(bits);
            }
            out.count++;
        } else if (field == 1u && wire == 2u) {
            uint64_t plen = 0;
            if (!r.readVarint(plen) || plen > r.len - r.pos) return false;
            const uint32_t end = r.pos + static_cast<uint32_t>(plen);
            while (r.pos + 4u <= end) {
                uint32_t bits = 0;
                if (!r.readFixed32(bits)) return false;
                if (out.count < 4u) {
                    out.rawBits[out.count] = bits;
                    out.valMilli[out.count] = ieee754ToMilli(bits);
                }
                out.count++;
            }
            r.pos = end;
        } else if (field == 2u && wire == 0u) {
            uint64_t st = 0;
            if (!r.readVarint(st)) return false;
            out.status = static_cast<uint32_t>(st);
        } else if (!r.skip(wire)) {
            return false;
        }
    }
    return out.count > 0u;
}

// Compute adaptive ALS delta threshold to avoid spamming corebrightnessd on tiny 1-LSB jitter.
static inline bool alsShouldPublish(int32_t curMlux, int32_t lastMlux, uint64_t nowMs, uint64_t lastMs) {
    if (lastMlux < 0) return true;
    const int64_t diff = curMlux > lastMlux
        ? static_cast<int64_t>(curMlux) - static_cast<int64_t>(lastMlux)
        : static_cast<int64_t>(lastMlux) - static_cast<int64_t>(curMlux);
    const int64_t thresh = (lastMlux > 25000) ? (static_cast<int64_t>(lastMlux) / 50) : 500;
    return diff >= thresh || nowMs >= lastMs + 1000ULL;
}

} // namespace tb321fusens

#endif // TB321FU_SENSORS_PROTO_H
